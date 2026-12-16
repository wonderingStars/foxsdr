// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "core/iq_decode_worker.hpp"

#include <algorithm>

#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
#include <xmmintrin.h>
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/plugin_api.hpp"
#include "core/plugin_calls.hpp"
#include "core/plugin_runner.hpp"
#include "core/thread_priority.hpp"
#include "core/thread_beats.hpp"

namespace cascade::core {
namespace {

constexpr std::size_t kTextBufBytes = 8192;
constexpr int kMaxPollsPerBlock = 16;
constexpr std::size_t kMaxOutboxBytes = 256u * 1024u;   // a decoder whose lines nobody collects must not grow this without bound
constexpr std::size_t kAudioAsk = 4096;                 // frames asked of pull() at once
constexpr std::size_t kHeads = 8192;                    // 200 ms of 256-frame blocks at 8 MS/s is 6250
// A slow stream may queue this many samples whatever their duration: a rate conversion hands over several chunks at once (its budget is
// never less than four of 16384).
constexpr std::size_t kMinDepthFrames = std::size_t{1} << 16;

std::atomic<std::size_t> g_threadsRunning{0};

// Counts the thread from its first line to its last, whichever way it ends.
struct RunningCount {
    RunningCount() { g_threadsRunning.fetch_add(1, std::memory_order_acq_rel); }
    ~RunningCount() { g_threadsRunning.fetch_sub(1, std::memory_order_acq_rel); }
};

std::size_t depthFramesFor(double rateHz) {
    const double rate = rateHz > 0.0 ? rateHz : 2400000.0;
    const double frames = std::min(rate * DecodeLane::kDepthSeconds, static_cast<double>(DecodeLane::kMaxDepthFrames));
    return std::max<std::size_t>(1, static_cast<std::size_t>(frames));
}

constexpr std::size_t kMonoHeads = std::size_t{1} << 16;   // 5 s in blocks of as little as 4 frames at 48 kHz
// How long a stopped thread still decodes what its audio decoders had queued: with the call in flight (at most 1.5 s) inside the 3 s the
// stopper waits (PluginRunner::kIqStopWait).
constexpr std::chrono::milliseconds kStopDrain{1500};

std::size_t limitFramesFor(double rateHz, std::size_t inputFloats) {
    if (inputFloats != 1 || rateHz <= 0.0) { return std::max(depthFramesFor(rateHz), kMinDepthFrames); }
    const double frames = std::min(rateHz * DecodeLane::kMonoDepthSeconds, static_cast<double>(DecodeLane::kMaxDepthFrames));
    return std::max(static_cast<std::size_t>(frames), kMinDepthFrames);
}

std::size_t powerOfTwoAtLeast(std::size_t n) {
    std::size_t p = 1;
    while (p < n) { p <<= 1; }
    return p;
}

// One of the plugin's unguarded real-time calls is in flight on this thread. A freeze or crash report reads the scope to name the
// plugin (hang_watchdog.cpp, fault::attributeCrash). No budget of its own: the thread's heartbeat is what times it.
class CallMark {
public:
    CallMark(std::atomic<bool>& inCall, fault::Slot* slot) noexcept
        : inCall_(inCall), scope_(slot, fault::publicIdOf(slot), fault::entryWord(fault::Entry::Process), 0, 0) {
        inCall_.store(true, std::memory_order_release);
    }
    ~CallMark() { inCall_.store(false, std::memory_order_release); }
    CallMark(const CallMark&) = delete;
    CallMark& operator=(const CallMark&) = delete;

private:
    std::atomic<bool>& inCall_;
    beats::CallScope scope_;
};

}  // namespace

// ---------------------------------------------------------------------------
// The lane
// ---------------------------------------------------------------------------

DecodeLane::DecodeLane(fault::Slot* slot, void* handle, double rateHz, double centreHz, std::size_t inputFloats)
    : slot_(slot),
      inputFloats_(inputFloats),
      handle_(handle),
      depthFrames_(depthFramesFor(rateHz)),
      limitFrames_(limitFramesFor(rateHz, inputFloats)),
      data_(powerOfTwoAtLeast(inputFloats * limitFrames_)),
      heads_(inputFloats == 1 ? kMonoHeads : kHeads),
      centreHz_(centreHz) {}

DecodeLane::DecodeLane(fault::Slot* slot, const CascadeIqDecoderApi* api, void* handle, double rateHz, double centreHz)
    : DecodeLane(slot, handle, rateHz, centreHz, 2) {
    iq_ = api;
}

DecodeLane::DecodeLane(fault::Slot* slot, const CascadeImageDecoderApi* api, void* handle, double rateHz, double centreHz, bool monoInput)
    : DecodeLane(slot, handle, rateHz, centreHz, monoInput ? 1 : 2) {
    image_ = api;
}

DecodeLane::DecodeLane(fault::Slot* slot, const CascadeDecoderApi* api, void* handle, double rateHz)
    : DecodeLane(slot, handle, rateHz, 0.0, 1) {
    decoder_ = api;
}

void DecodeLane::setAudio(const CascadeAudioOutApi* api) {
    if (api == nullptr || api->sampleRateHz == 0) { return; }
    audioApi_ = api;
    audioChannels_ = api->channels == 2u ? 2u : 1u;
    audioTargetFrames_ = std::max<std::size_t>(1, static_cast<std::size_t>(static_cast<double>(api->sampleRateHz) * kAudioSeconds));
    audio_ = std::make_unique<dsp::SpscRing<float>>(powerOfTwoAtLeast(audioTargetFrames_ * audioChannels_ * 2));
}

bool DecodeLane::push(const float* interleaved, std::size_t frames) {
    if (frames == 0) { return true; }
    const std::size_t floats = frames * inputFloats_;
    const std::size_t limit = inputFloats_ * std::max(limitFrames_, 2 * frames);   // in floats
    if (data_.size() + floats > limit || data_.freeSpace() < floats || heads_.freeSpace() == 0) { return false; }
    (void)data_.write(interleaved, floats);
    const Head head{frames, gen_.load(std::memory_order_relaxed), centreHz_.load(std::memory_order_relaxed)};
    (void)heads_.write(&head, 1);   // after the samples: a head that can be read has its block behind it
    return true;
}

void DecodeLane::retune(double centreHz) {
    centreHz_.store(centreHz, std::memory_order_relaxed);
    gen_.fetch_add(1, std::memory_order_release);
}

bool DecodeLane::takeText(std::string& out) {
    out.clear();
    if (!hasText_.load(std::memory_order_acquire)) { return false; }
    std::unique_lock<std::mutex> lock(textMutex_, std::try_to_lock);
    if (!lock.owns_lock()) { return false; }
    out.swap(text_);
    hasText_.store(false, std::memory_order_release);
    return !out.empty();
}

std::int32_t DecodeLane::readAudio(float* interleaved, std::size_t frames) {
    if (!audio_) { return -1; }
    // (read first: a plugin that has stopped has written all it will)
    const bool stopped = audioStopped_.load(std::memory_order_acquire);
    const std::size_t n = std::min(frames, audio_->size() / audioChannels_);
    if (n == 0) { return stopped ? -1 : 0; }
    (void)audio_->read(interleaved, n * audioChannels_);
    return static_cast<std::int32_t>(n);
}

void DecodeLane::holdAudio(bool held) {
    if (audioHeld_.load(std::memory_order_relaxed) == held) { return; }
    if (!held) {
        audioHeld_.store(false, std::memory_order_release);
        audioAsked_.store(false, std::memory_order_release);
        discardAudio();
        return;
    }
    audioHeld_.store(true, std::memory_order_release);
}

void DecodeLane::discardAudio() {
    if (!audio_) { return; }
    float scratch[512];
    while (audio_->read(scratch, 512) != 0) {}
}

// ---------------------------------------------------------------------------
// The worker
// ---------------------------------------------------------------------------

DecodeWorker::~DecodeWorker() {
    // Reached with a thread still attached only when the thread itself dropped the last reference.
    if (thread_.joinable()) { thread_.detach(); }
}

void DecodeWorker::start(const std::shared_ptr<DecodeWorker>& self) {
    self->textBuf_.resize(kTextBufBytes);
    self->audioBuf_.resize(kAudioAsk * 2);
    self->thread_ = std::thread([self] { self->run(); });
}

std::size_t DecodeWorker::threadsRunning() noexcept { return g_threadsRunning.load(std::memory_order_acquire); }

void DecodeWorker::requestStop() noexcept {
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        stop_.store(true, std::memory_order_release);
    }
    wake_.notify_all();
}

bool DecodeWorker::finishStop(std::chrono::steady_clock::time_point deadline, std::chrono::steady_clock::time_point hardEnd, unsigned waitedMs) {
    std::int64_t starvedSeen = beats::starvedMs();
    bool done = false;
    {
        std::unique_lock<std::mutex> lock(waitMutex_);
        for (;;) {
            done = ended_.wait_until(lock, deadline, [this] { return done_; });
            if (done) { break; }
            // The wait is over. For every millisecond the PC kept the decoders' priority from running since the last look, the thread was not stuck,
            // it was not run: that time is added to the wait, up to `hardEnd`, and no more than the PC took. Nothing taken since the last look ends it.
            const std::int64_t starvedNow = beats::starvedMs();
            const std::int64_t grew = starvedNow - starvedSeen;
            starvedSeen = starvedNow;
            if (grew <= 0) { break; }
            const std::chrono::steady_clock::time_point extended = std::min(hardEnd, deadline + std::chrono::milliseconds(grew));
            if (extended <= deadline) { break; }
            deadline = extended;
        }
    }
    if (done) {
        thread_.join();
        // An outsider that got in before the stop is waited for; one that comes later sees the stop and does not call.
        std::lock_guard<std::timed_mutex> lock(callMutex_);
        return true;
    }
    thread_.detach();
    for (const std::shared_ptr<DecodeLane>& lane : lanes_) { fault::pin(lane->slot_); }
    if (inCall_.load(std::memory_order_acquire) && !lanes_.empty()) { fault::noteAbandonedCall(lanes_.front()->slot_, waitedMs); }
    return false;
}

std::unique_lock<std::timed_mutex> DecodeWorker::hold(std::chrono::milliseconds wait) {
    std::unique_lock<std::timed_mutex> lock(callMutex_, std::defer_lock);
    if (stop_.load(std::memory_order_acquire)) { return lock; }
    outsiders_.fetch_add(1, std::memory_order_acq_rel);
    const bool got = lock.try_lock_for(wait);
    outsiders_.fetch_sub(1, std::memory_order_acq_rel);
    if (got && stop_.load(std::memory_order_acquire)) { lock.unlock(); }
    return lock;
}

bool DecodeWorker::settle(std::chrono::steady_clock::time_point deadline) {
    const auto nudge = [this] {
        {
            std::lock_guard<std::mutex> lock(waitMutex_);
            nudged_ = true;
        }
        wake_.notify_all();
        std::this_thread::yield();   // (not a sleep: a short one lasts a whole timer tick on Windows, and a test waits here per block)
    };
    const auto queued = [this] {
        for (const std::shared_ptr<DecodeLane>& lane : lanes_) {
            if (lane->heads_.size() != 0) { return true; }
        }
        return false;
    };
    while (queued()) {
        if (stop_.load(std::memory_order_acquire)) { return true; }   // (stopped under the caller: nothing more will be taken)
        if (std::chrono::steady_clock::now() > deadline) { return false; }
        nudge();
    }
    // Two passes from here: one may already have been under way, and it may still have been in the last block's call.
    const std::uint64_t from = passes_.load(std::memory_order_acquire);
    while (passes_.load(std::memory_order_acquire) < from + 2) {
        if (stop_.load(std::memory_order_acquire)) { return true; }
        if (std::chrono::steady_clock::now() > deadline) { return false; }
        nudge();
    }
    return true;
}

void DecodeWorker::run() {
    const RunningCount counted;
    // A hybrid PC (fast and slow cores): not background work, so not the slow cores (thread_priority.hpp, FastCoresScope; a PC whose processors
    // are alike and every other platform are left as they were).
    const FastCoresScope fastCores;
    // PRIORITY (0.99.120, lane DT2): the application's own, not lowered. J1B ran this thread below normal "so that nothing but decoder blocks is
    // lost"; on a PC with other processes at about 90 % that gave a decoder costing two thirds of real time 1.75 times its own cost per block and
    // stalls of 180 ms, and the owner's DAB decoder was handed 85 % of the stream (tests/test_plugin_workers_dab_case.cpp). The DSP thread
    // and the audio thread are raised above ordinary work (thread_priority.hpp), so a decoder at the same level as every other program cannot
    // take their turn; it only stops being the program the PC makes wait first.
    // AN AUDIO DECODER'S THREAD IS THEREFORE BELOW THE THREAD THAT CALLED IT UNTIL 0.99.121 (the DSP thread, raised), for the same reason: its
    // calls must not keep the sound waiting. What a PC too busy to run it costs is made up by its queue (DecodeLane::kMonoDepthSeconds).
    // As the DSP thread's (pipeline.cpp): denormals flushed, which also keeps a decoder's output what it was when it ran there; marked
    // real-time, so the settings store refuses it as before; and told which radio it serves, for the host services a decoder calls.
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
    _mm_setcsr(_mm_getcsr() | 0x8040u);
#endif
    const RealtimeThreadScope realtime;
    const PluginRunner::CurrentRadioScope radioScope(radio_);
    beats::Registration beat(beats::kThreadDecoder);
    int empty = 0;
    bool catchingUp = false;
    while (!stop_.load(std::memory_order_acquire)) {
        beat.beat("decode");
        bool worked = false;
        for (const std::shared_ptr<DecodeLane>& lane : lanes_) {
            while (outsiders_.load(std::memory_order_acquire) > 0 && !stop_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            const std::lock_guard<std::timed_mutex> call(callMutex_);
            if (stop_.load(std::memory_order_acquire)) { break; }
            worked = service(*lane) || worked;
            beat.beat("decode");   // (a beat between blocks too: a pass over several handles is not one long silence)
        }
        passes_.fetch_add(1, std::memory_order_release);
#if defined(_WIN32)
        // CATCHING UP: a decoder that is a quarter of its queue behind is being kept from running (other programs at the ordinary priority on every
        // core), and the queue is all that stands between that and a refused block. Until it is nearly empty again the thread runs one step above
        // the ordinary priority; this is the only time it does. (tests/test_plugin_workers_dab_case.cpp, 90 % load.)
        {
            double fill = 0.0;
            for (const std::shared_ptr<DecodeLane>& lane : lanes_) { fill = std::max(fill, lane->queueFill()); }
            if (!catchingUp && fill >= 0.25) {
                catchingUp = ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) != 0;
            } else if (catchingUp && fill < 0.05) {
                (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_NORMAL);
                catchingUp = false;
            }
        }
#endif
        if (worked) {
            empty = 0;
            continue;
        }
        // THE DSP THREAD DOES NOT WAKE ANYONE (a wake is a system call on the real-time thread): the queue is looked at again shortly,
        // and less often when nothing has come for a while (the receiver stopped).
        empty = std::min(empty + 1, 1000);
        beat.wait(beats::kWaitJob);
        std::unique_lock<std::mutex> lock(waitMutex_);
        (void)wake_.wait_for(lock, std::chrono::milliseconds(empty > 100 ? 20 : 4),
                             [this] { return nudged_ || stop_.load(std::memory_order_acquire); });
        nudged_ = false;
    }
    // WHAT WAS QUEUED FOR AN AUDIO DECODER IS STILL DECODED (0.99.122). Handed over inline it would have been before the stop could happen, and
    // the end of a message is in those blocks. Bounded, well inside the wait the stopper gives this thread: a decoder that is hopelessly
    // behind loses what is left, as it was already losing blocks.
    {
        const auto until = std::chrono::steady_clock::now() + kStopDrain;
        for (const std::shared_ptr<DecodeLane>& lane : lanes_) {
            if (!lane->monoInput()) { continue; }
            while (std::chrono::steady_clock::now() < until) {
                const std::lock_guard<std::timed_mutex> call(callMutex_);
                beat.beat("decode");
                if (!service(*lane)) { break; }
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(waitMutex_);
        done_ = true;
    }
    ended_.notify_all();
}

void DecodeWorker::discardQueued(DecodeLane& lane, std::vector<float>& scratch) {
    DecodeLane::Head head{};
    while (lane.heads_.read(&head, 1) == 1) {
        const std::size_t floats = head.frames * lane.inputFloats_;
        if (scratch.size() < floats) { scratch.resize(floats); }
        (void)lane.data_.read(scratch.data(), floats);
    }
}

bool DecodeWorker::service(DecodeLane& lane) {
    if (lane.failed() || fault::isQuarantined(lane.slot_)) {   // never called again; the runner says why
        discardQueued(lane, block_);
        lane.audioActive_.store(false, std::memory_order_release);
        lane.audioStopped_.store(true, std::memory_order_release);
        return false;
    }
    const auto retune = [this, &lane](double centreHz) {
        void (*const fn)(void*, double) = lane.iq_ != nullptr ? lane.iq_->retune : lane.image_ != nullptr ? lane.image_->retune : nullptr;
        if (fn == nullptr) { return true; }
        return contained(lane, [&] { fn(lane.handle_, centreHz); });
    };
    // THE NEXT BLOCK RECEIVED SINCE THE LAST RETUNE. What was queued before it is thrown away, as a rate conversion throws away what it
    // still holds (IqRateFeed::flush): so a decoder that is behind is told of the new centre after the call it is in, not after the whole
    // backlog, and is never handed old samples after retune().
    DecodeLane::Head head{};
    bool have = false;
    bool took = false;
    while (!have && lane.heads_.read(&head, 1) == 1) {
        const std::size_t floats = head.frames * lane.inputFloats_;
        if (block_.size() < floats) { block_.resize(floats); }
        (void)lane.data_.read(block_.data(), floats);
        took = true;
        have = head.gen == lane.gen_.load(std::memory_order_acquire);
    }
    // (with nothing left queued the call is made at once)
    const std::uint32_t gen = have ? head.gen : lane.gen_.load(std::memory_order_acquire);
    if (gen != lane.seenGen_) {
        lane.seenGen_ = gen;
        if (!retune(have ? head.centreHz : lane.centreHz_.load(std::memory_order_relaxed))) { return took; }
    }
    if (have) {
        const auto t0 = std::chrono::steady_clock::now();
        const bool ran = contained(lane, [&] {
            if (lane.iq_ != nullptr) {
                lane.iq_->process(lane.handle_, block_.data(), head.frames);
            } else if (lane.decoder_ != nullptr) {
                lane.decoder_->process(lane.handle_, block_.data(), head.frames);
            } else {
                lane.image_->process(lane.handle_, block_.data(), head.frames);
            }
        });
        const auto tookNs =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        lane.costNs_.fetch_add(tookNs, std::memory_order_relaxed);
        lane.totalCostNs_.fetch_add(tookNs, std::memory_order_relaxed);
        if (!ran) { return took; }
        pollText(lane);
    }
    if (lane.audio_) { serviceAudio(lane); }
    return took;
}

template <class Fn>
bool DecodeWorker::contained(DecodeLane& lane, Fn&& fn) {
    try {
        const CallMark mark(inCall_, lane.slot_);
        fn();
        return true;
    } catch (...) {
        // On the DSP thread an exception stopped the receiver; on a thread of the plugin's own, unhandled, it would end the program.
        (void)fault::detail::noteThrown(lane.slot_, fault::Entry::Process);
        return false;
    }
}

void DecodeWorker::pollText(DecodeLane& lane) {
    for (int k = 0; k < kMaxPollsPerBlock; ++k) {
        const std::int32_t n = lane.iq_ != nullptr ? calls::pollText(lane.slot_, lane.iq_, lane.handle_, textBuf_.data(), textBuf_.size())
                               : lane.decoder_ != nullptr
                                   ? calls::pollText(lane.slot_, lane.decoder_, lane.handle_, textBuf_.data(), textBuf_.size())
                                   : calls::pollText(lane.slot_, lane.image_, lane.handle_, textBuf_.data(), textBuf_.size());
        if (n < 0) {
            lane.markFailed();
            return;
        }
        if (n == 0) { return; }
        const std::size_t got = std::min(static_cast<std::size_t>(n), textBuf_.size());
        std::lock_guard<std::mutex> lock(lane.textMutex_);
        if (lane.text_.size() + got <= kMaxOutboxBytes) { lane.text_.append(textBuf_.data(), got); }
        lane.hasText_.store(true, std::memory_order_release);
    }
}

void DecodeWorker::serviceAudio(DecodeLane& lane) {
    if (lane.audioStopped_.load(std::memory_order_relaxed)) { return; }
    bool active = false;
    if (!contained(lane, [&] { active = lane.audioApi_->active(lane.handle_) != 0; })) { return; }
    if (active && lane.audioHeld_.load(std::memory_order_acquire)) {
        std::size_t have = lane.audio_->size() / lane.audioChannels_;
        while (have < lane.audioTargetFrames_ && !stop_.load(std::memory_order_acquire)) {
            const std::size_t ask = std::min(lane.audioTargetFrames_ - have, kAudioAsk);
            std::int32_t got = 0;
            if (!contained(lane, [&] { got = lane.audioApi_->pull(lane.handle_, audioBuf_.data(), ask); })) { return; }
            if (got < 0) {
                lane.audioStopped_.store(true, std::memory_order_release);
                break;
            }
            if (got == 0) { break; }
            const std::size_t n = std::min(static_cast<std::size_t>(got), ask);   // (a plugin that overstated itself)
            (void)lane.audio_->write(audioBuf_.data(), n * lane.audioChannels_);
            have += n;
            if (n < ask) { break; }
        }
        lane.audioAsked_.store(true, std::memory_order_release);
    }
    lane.audioActive_.store(active, std::memory_order_release);
}

}  // namespace cascade::core
