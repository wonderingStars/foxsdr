// THE DECODERS' OWN THREADS (I/Q since 0.99.119; audio-input decoders since 0.99.122, lane SF2).
//
// A plugin's I/Q decoder used to be called inline on the DSP thread, so the time the radio's own samples had to wait was the sum of
// every awake decoder's process(). Now the DSP thread copies the block into a bounded queue per decoder handle (a DecodeLane) and goes
// back to the radio; one thread per plugin (a DecodeWorker) takes the blocks out and makes the calls. A queue that is full costs THAT
// plugin the block, and nobody else anything.
//
// AUDIO-INPUT DECODERS (CascadeDecoderApi, and an image decoder that takes audio) were still called inline, on the thread that also makes the
// sound: one 200 ms process() left the speakers 200 ms without samples. They have a lane too, of mono samples (setMonoInput).
//
// WHAT THE PLUGIN INTERFACE PROMISED STILL HOLDS (plugin_abi.h; nothing in it changes):
//   - process(), retune() and poll_text() of a handle are never concurrent, and neither are active() and pull() of its AUDIO_OUT:
//     all five are made by the plugin's one worker. The handle's "real-time thread" is that worker.
//   - one thread per PLUGIN, not per handle: a plugin with two I/Q handles (a decoder and its picture) was never in both at once.
//   - poll_image(), release_image() and press() stay on the threads they were on; hold() keeps the worker out while they run.
//   - blocks arrive in order; retune() is made before the first block received at the new centre, and no older block is handed over
//     after it (what was still queued is thrown away).
//   - destroy() is made only after the worker has ended. A worker that does not end is abandoned: its handles are never destroyed and
//     its module is kept (core/plugin_fault.hpp noteAbandonedCall).
//
// The worker never takes the runner's lock and holds nothing of the runner's: an abandoned one cannot reach a runner that has gone.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_abi.h"
#include "core/plugin_fault.hpp"
#include "dsp/spsc_ring.hpp"

namespace cascade::core {

// One decoder handle's queue and what comes back out of it.
class DecodeLane {
public:
    // How much of its stream a decoder may be behind: 500 ms (0.99.120, lane DT2; J1B had 200 ms). A decoder that keeps up on average still
    // loses a block when the PC does not run it for as long as the queue holds: with other programs at 90 % of the processors the stand-in of the
    // owner's DAB decoder was held off for 114 to 290 ms at a time (tests/test_plugin_workers_dab_case.cpp) and a 200 ms queue dropped 3 to 14
    // percent of its stream. Capped in frames because the memory is per decoder, and only for an awake I/Q decoder (500 ms at 2.048 MS/s is
    // 8 MiB; 131 ms at 8 MS/s, 8 MiB).
    static constexpr double kDepthSeconds = 0.5;
    static constexpr std::size_t kMaxDepthFrames = std::size_t{1} << 20;
    // AN AUDIO DECODER'S QUEUE HOLDS 5 s (0.99.122). Its sound is small (48000 floats a second: 1 MiB of samples at 48 kHz and 1.5 MiB of block
    // heads a lane, and lanes are made only for awake decoders), and with every processor taken by other programs ten audio decoders were held
    // off for longer than the 1.4 s the queue then held: up to 123 of 7009 blocks lost. I/Q lanes are as they were. When the thread counts itself
    // behind (queueFill, the raise to above normal) is measured against kDepthSeconds as before, not against this.
    static constexpr double kMonoDepthSeconds = 5.0;
    // How much of its own sound is made ahead of the speakers: longer than the longest block a decoder is expected to work on.
    static constexpr double kAudioSeconds = 0.1;

    DecodeLane(fault::Slot* slot, const CascadeIqDecoderApi* api, void* handle, double rateHz, double centreHz);
    DecodeLane(fault::Slot* slot, const CascadeImageDecoderApi* api, void* handle, double rateHz, double centreHz, bool monoInput = false);
    DecodeLane(fault::Slot* slot, const CascadeDecoderApi* api, void* handle, double rateHz);   // audio input: one float a frame
    DecodeLane(const DecodeLane&) = delete;
    DecodeLane& operator=(const DecodeLane&) = delete;

    bool monoInput() const { return inputFloats_ == 1; }
    // The handle also answers for the plugin's AUDIO_OUT. Before the worker starts.
    void setAudio(const CascadeAudioOutApi* api);

    // ---- The producer: one caller at a time (the runner, under its lock). Never waits, never allocates. ----
    // false: the queue is full and the block was not taken.
    bool push(const float* interleaved, std::size_t frames);
    // The centre of every block pushed from now on.
    void retune(double centreHz);

    // ---- What the decoder did. ----
    // The text polled since the last call, into `out`. false: none (or the worker is writing it this instant).
    bool takeText(std::string& out);
    bool failed() const { return failed_.load(std::memory_order_acquire); }
    void markFailed() { failed_.store(true, std::memory_order_release); }
    std::uint64_t takeCostNs() { return costNs_.exchange(0, std::memory_order_relaxed); }
    // The same time, never taken: the total the decoder has spent inside process() since the lane was made (a reader that wants a rate takes two
    // readings; takeCostNs() belongs to the log digest and must not be disturbed).
    std::uint64_t totalCostNs() const { return totalCostNs_.load(std::memory_order_relaxed); }
    // How full the queue is, 0.0 to 1.0 of what it may hold (read from the worker's thread; the number is the consumer's own view).
    double queueFill() const { return depthFrames_ == 0 ? 0.0 : static_cast<double>(data_.size() / inputFloats_) / static_cast<double>(depthFrames_); }

    // The size of the last picture taken from this handle: what a click is checked against.
    void setPictureSize(std::uint32_t width, std::uint32_t height) {
        width_.store(width, std::memory_order_relaxed);
        height_.store(height, std::memory_order_relaxed);
    }
    std::uint32_t pictureWidth() const { return width_.load(std::memory_order_relaxed); }
    std::uint32_t pictureHeight() const { return height_.load(std::memory_order_relaxed); }

    // ---- The sound: the consumer is one caller at a time (the runner, under its lock). ----
    bool audioActive() const { return audioActive_.load(std::memory_order_acquire); }
    std::size_t audioQueued() const { return audio_ ? audio_->size() : 0; }   // samples
    // Whether this handle holds the speakers. pull() is made only while it does, as before; releasing throws away what was made ahead.
    void holdAudio(bool held);
    // pull() has been made at least once since the handle was given the speakers.
    bool audioAsked() const { return audioAsked_.load(std::memory_order_acquire); }
    // As the ABI's pull(): frames written, 0 for none, -1 once the plugin has stopped for good and everything it made was read.
    std::int32_t readAudio(float* interleaved, std::size_t frames);
private:
    void discardAudio();
    friend class DecodeWorker;
    struct Head {
        std::size_t frames;
        std::uint32_t gen;   // which retune the block was received under
        double centreHz;
    };

    DecodeLane(fault::Slot* slot, void* handle, double rateHz, double centreHz, std::size_t inputFloats);

    fault::Slot* const slot_;
    const CascadeIqDecoderApi* iq_ = nullptr;        // exactly one of these three is set
    const CascadeImageDecoderApi* image_ = nullptr;
    const CascadeDecoderApi* decoder_ = nullptr;
    const std::size_t inputFloats_;                  // floats a frame: 2 for I/Q, 1 for audio
    const CascadeAudioOutApi* audioApi_ = nullptr;
    void* const handle_;

    std::size_t depthFrames_ = 0;    // what "behind" is measured against (queueFill)
    std::size_t limitFrames_ = 0;    // what the queue takes before it refuses a block
    dsp::SpscRing<float> data_;
    dsp::SpscRing<Head> heads_;
    std::atomic<std::uint32_t> gen_{0};
    std::atomic<double> centreHz_;
    std::uint32_t seenGen_ = 0;   // the worker's

    std::unique_ptr<dsp::SpscRing<float>> audio_;   // interleaved, at the plugin's rate
    std::size_t audioTargetFrames_ = 0;
    std::uint32_t audioChannels_ = 1;
    std::atomic<bool> audioActive_{false};
    std::atomic<bool> audioStopped_{false};
    std::atomic<bool> audioHeld_{false};
    std::atomic<bool> audioAsked_{false};

    std::mutex textMutex_;
    std::string text_;
    std::atomic<bool> hasText_{false};
    std::atomic<bool> failed_{false};
    std::atomic<std::uint64_t> costNs_{0};
    std::atomic<std::uint64_t> totalCostNs_{0};
    std::atomic<std::uint32_t> width_{0};
    std::atomic<std::uint32_t> height_{0};
};

// One plugin's thread. Held by shared_ptr: the running thread keeps its own reference, so an abandoned one stays whole.
class DecodeWorker {
public:
    explicit DecodeWorker(std::uint32_t radio) : radio_(radio) {}
    ~DecodeWorker();
    DecodeWorker(const DecodeWorker&) = delete;
    DecodeWorker& operator=(const DecodeWorker&) = delete;

    // Before start().
    void add(std::shared_ptr<DecodeLane> lane) { lanes_.push_back(std::move(lane)); }
    static void start(const std::shared_ptr<DecodeWorker>& self);

    // Ends the thread after the call it is in; what is queued is thrown away.
    void requestStop() noexcept;
    // Waits for it until `deadline`, and past it for as long as the machine is keeping the decoders' priority from running at all
    // (beats::starvedMs(): a thread that has not been scheduled is waiting, not stuck), but never past `hardEnd`. false: it did not end and
    // has been left to itself, the plugin's module is kept and, if it is inside one of the plugin's calls, the plugin is switched off for
    // the session.
    bool finishStop(std::chrono::steady_clock::time_point deadline, std::chrono::steady_clock::time_point hardEnd, unsigned waitedMs);
    // How many decoder threads are running now, process-wide (tests: none may be left behind at the end of a stop).
    static std::size_t threadsRunning() noexcept;

    // The worker out of the plugin for as long as the returned lock is held (it is asked to stand back after the block it is on).
    // Not owned: it was still busy after `wait`, or it is ending.
    std::unique_lock<std::timed_mutex> hold(std::chrono::milliseconds wait);

    // Tests: everything queued so far has been handed over and its results are out.
    bool settle(std::chrono::steady_clock::time_point deadline);

private:
    void run();
    bool service(DecodeLane& lane);
    void serviceAudio(DecodeLane& lane);
    // One of the plugin's unguarded calls, marked for the reports. false: it threw, and the plugin is switched off.
    template <class Fn>
    bool contained(DecodeLane& lane, Fn&& fn);
    void pollText(DecodeLane& lane);
    static void discardQueued(DecodeLane& lane, std::vector<float>& scratch);

    const std::uint32_t radio_;
    std::vector<std::shared_ptr<DecodeLane>> lanes_;
    std::thread thread_;
    std::timed_mutex callMutex_;
    std::atomic<int> outsiders_{0};
    std::atomic<bool> stop_{false};
    std::atomic<bool> inCall_{false};   // inside one of the plugin's real-time calls
    std::atomic<std::uint64_t> passes_{0};
    std::mutex waitMutex_;
    std::condition_variable wake_;
    std::condition_variable ended_;
    bool nudged_ = false;
    bool done_ = false;
    std::vector<float> block_;
    std::vector<float> audioBuf_;
    std::vector<char> textBuf_;
};

}  // namespace cascade::core
