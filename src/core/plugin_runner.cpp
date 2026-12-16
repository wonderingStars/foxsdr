// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include "core/plugin_runner.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

#include "core/companion_programs.hpp"
#include "core/diag_log.hpp"
#include "core/plugin_calls.hpp"
#include "core/plugin_marker.hpp"
#include "core/utf8_text.hpp"  // utf8Floor: audioPathSnapshot cuts a name on a character
#include "core/plugin_run.hpp"

namespace cascade::core {
namespace {

// Big enough that a decoder emitting a burst of lines empties in one poll,
// small enough to sit on the DSP thread's working set. The ABI guarantees the
// host passes at least 256.
constexpr std::size_t kPollBufBytes = 8192;

// THE MOST poll_text() CALLS ONE DECODER GETS PER BLOCK (128 KiB of text at
// kPollBufBytes a call). The drain loops run on the real-time DSP thread with
// mutex_ held, and they used to loop until the decoder answered 0 - so one
// decoder whose poll_text kept answering a positive count (a read cursor that
// never advances) spun the DSP thread for ever and froze the audio, every
// other decoder and every GUI reader of this runner behind it. Whatever is
// still pending after the budget is simply read on the next block: nothing is
// lost, a well-behaved decoder never comes near the limit, and a broken one
// costs a bounded slice of each block instead of the whole thread. Same idea
// as the patch runner's pollText (8 tries of 1 KiB).
constexpr int kMaxPollsPerBlock = 16;

std::string rateSentence(const std::string& name, double want, double have,
                         const char* stream) {
    char buf[320];
    std::snprintf(buf, sizeof buf,
                  "\"%s\" needs %.0f Hz %s and the receiver is producing %.0f Hz, so it "
                  "is not being fed.",
                  name.c_str(), want, stream, have);
    return std::string(buf);
}

std::string rateWord(double hz) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.0f Hz", hz);
    return std::string(buf);
}

// The Running sentence for a decoder that is fed through a resampler. It
// names both rates, because "is decoding the tuned audio" would hide the one
// fact that separates this instance from a plain one when a decode goes
// wrong: the samples it sees are not the samples the pipeline made.
std::string resampleSentence(const std::string& name, double have, double want) {
    return "\"" + name + "\" is decoding the tuned audio, resampled from " + rateWord(have) +
           " to " + rateWord(want) + ".";
}

// Builds the resampler from the pipeline's audio rate to the decoder's.
// Rates are integers by the ABI (Hz), so the ratio is exact and the
// resampler reduces it by the gcd itself: 48000 -> 22050 becomes 147/320.
// The scratch buffer is sized for a generous first block up front, so the
// audio thread does not allocate on its first call either.
void setUpResample(PluginRunner::AudioResample& r, double haveHz, double wantHz) {
    r.rateHz = wantHz;
    r.resampler = std::make_unique<cascade::dsp::RationalResampler>(
        static_cast<unsigned>(wantHz), static_cast<unsigned>(haveHz));
    r.out.resize(r.resampler->maxOut(8192));
}

// THE RAW I/Q RATES. Within half a hertz is the same rate (the device's readback of the very rate asked for): fed directly, no converter.
bool sameIqRate(double a, double b) { return std::fabs(a - b) < 0.5; }

// A rate as a person reads a radio's: "2.048 MS/s", "10 MS/s", "192 kS/s".
std::string msps(double hz) {
    char buf[32];
    if (hz >= 1.0e6) {
        std::snprintf(buf, sizeof buf, "%.7g MS/s", hz / 1.0e6);
    } else if (hz >= 1.0e3) {
        std::snprintf(buf, sizeof buf, "%.7g kS/s", hz / 1.0e3);
    } else {
        std::snprintf(buf, sizeof buf, "%.0f S/s", hz);
    }
    return std::string(buf);
}

// THE RADIO IS TOO SLOW: the one raw I/Q case no software can fix, so it names the rate that is needed. Short on purpose: the engine API's
// list items cut a detail at 159 bytes.
std::string slowRadioSentence(const std::string& name, double want, double have) {
    return "\"" + name + "\" needs raw I/Q at " + msps(want) + " or more; the radio's " + msps(have) +
           " is too low, so it is not being fed.";
}

// The conversion a raw I/Q instance of this stage reads, shared with an instance of the SAME stage that already asked for this rate
// (a plugin with a text and a picture decoder at one rate has one converter). Called with NO lock: it designs a filter and starts a thread.
template <class Stage>
std::shared_ptr<IqRateFeed> feedForStage(Stage& s, double want) {
    for (const auto& i : s.iqInstances) {
        if (i.feed && i.feed->outRateHz() == want) { return i.feed; }
    }
    auto feed = std::make_shared<IqRateFeed>(s.iqRateHz, want);
    diagLogf("iq-convert: %s to %s for a decoder that needs that rate, on its own thread", msps(s.iqRateHz).c_str(), msps(want).c_str());
    return feed;
}

// Resamples one pipeline block into r.out and returns how many samples are
// there. Grows the buffer only when a block larger than any before arrives.
std::size_t resampleBlock(PluginRunner::AudioResample& r, const float* in, std::size_t n) {
    const std::size_t need = r.resampler->maxOut(n);
    if (r.out.size() < need) { r.out.resize(need); }
    return r.resampler->process(in, n, r.out.data(), r.out.size());
}

// Said in the same voice as the create() failure above, and deliberately
// says what the user can do about it: the two things that build a fresh
// instance are stopping and starting the module, and scanning again.
std::string failureSentence(const std::string& name) {
    return "\"" + name +
           "\" has failed and stopped decoding (it reported a permanent error), so it "
           "is being fed nothing further. Stop and start it, or scan again, to try it "
           "once more.";
}

// What the row says when the plugin was SWITCHED OFF (core/plugin_fault.hpp) rather than reporting a permanent error itself: it faulted,
// threw or stopped answering, the host contained it, and nothing of it is called again this session.
std::string quarantineSentence(const std::string& name, const fault::Slot* slot) {
    const fault::Why why = fault::quarantineWhy(slot);
    const char* what = why == fault::Why::Wedge       ? "stopped answering"
                       : why == fault::Why::Exception ? "threw an error"
                                                      : "faulted";
    return "\"" + name + "\" " + what + " in " + fault::entryWord(fault::quarantineEntry(slot)) +
           " and was switched off for this session, so it is being fed nothing further. RE-ENABLE it in Fitted modules to try it again.";
}

// The host clock an epoch is stamped with (CascadeStreamInfo::epochStartUnixMs).
std::int64_t nowUnixMs() {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count());
}

// One instance's destroy(), as a guarded call: the marker says `unload` for the length of it, a plugin that faults in it is switched off
// (its other instances are then not destroyed at all, and are leaked with their module), and an instance of a plugin that was already
// switched off is simply dropped - nothing of it is called again.
template <class Api>
void destroyOne(fault::Slot* slot, const std::string& key, const Api* api, void* handle) {
    if (api == nullptr || handle == nullptr) { return; }
    marker::CallPhase inUnload(key, marker::Phase::Unload);
    calls::destroy(slot, api, handle);
}

}  // namespace

PluginRunner::~PluginRunner() { clear(); }

namespace {
// The radio whose plugin code the calling thread is inside (PluginRunner::currentRadio).
thread_local std::uint32_t t_currentRadio = 0;
}  // namespace

std::uint32_t PluginRunner::currentRadio() { return t_currentRadio; }
PluginRunner::CurrentRadioScope::CurrentRadioScope(std::uint32_t radio) : previous_(t_currentRadio) { t_currentRadio = radio; }
PluginRunner::CurrentRadioScope::~CurrentRadioScope() { t_currentRadio = previous_; }

void PluginRunner::setStopped(std::vector<std::string> keys) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    stopped_.set(std::move(keys));
}

bool PluginRunner::isStopped(const std::string& pluginKey) const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return stopped_.contains(pluginKey);
}

void PluginRunner::setDormant(std::vector<std::string> keys) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    dormant_.set(std::move(keys));
}

bool PluginRunner::isDormant(const std::string& pluginKey) const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return dormant_.contains(pluginKey);
}

bool PluginRunner::hasInstances(const std::string& pluginKey) const {
    if (pluginKey.empty()) { return false; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    for (const Instance& i : instances_) {
        if (i.key == pluginKey) { return true; }
    }
    for (const IqInstance& i : iqInstances_) {
        if (i.key == pluginKey) { return true; }
    }
    for (const ImageInstance& i : imageInstances_) {
        if (i.key == pluginKey) { return true; }
    }
    for (const ProcessorInstance& p : processors_) {
        if (p.key == pluginKey) { return true; }
    }
    return false;
}

void PluginRunner::rebuild(const std::vector<LoadedPlugin>& plugins, double audioRateHz,
                           double iqRateHz, double centreHz) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("rebuild");   // (what a freeze report says this thread held the runner's lock for)
    std::unique_lock<stall::TaggedMutex> lock(mutex_);
    // Drops the lock while the OLD instances' destroy() runs and retakes it
    // before returning - see its declaration.
    destroyInstances(lock);
    audioRateHz_ = audioRateHz;
    iqRateHz_ = iqRateHz;
    centreHz_ = centreHz;
    ++buildEpoch_;   // a start that was building against the old rates is stale from here
    // The caller read this centre from the source just now, so it is newer than any
    // retune() that was waiting for the lock.
    pendingCentre_.store(false, std::memory_order_relaxed);
    pollBuf_.resize(kPollBufBytes);
    // A NEW EPOCH BEFORE ANY create(), so a decoder that reads the stream
    // clock from inside its create() sees the stream it is about to be fed.
    if (clock_) { clock_->beginEpoch(iqRateHz, audioRateHz, nowUnixMs()); }
    processorNonFinite_ = 0;
    chainBuf_.reserve(2u * kChainReserveFrames);

    std::vector<const LoadedPlugin*> wanted;
    for (const LoadedPlugin& lp : plugins) {
        if (!lp.loaded) { continue; }
        // STOPPED BY THE USER: no instance, and therefore no samples, no text
        // and no picture. Skipped BEFORE any create() and before any status
        // line, because a stopped plugin is not idle for a reason the user
        // needs explaining - the row they stopped it from says so already, and
        // an orange "not being fed" warning for a deliberate choice would
        // train them to ignore the ones that matter.
        //
        // AND A DORMANT ONE (0.99.73): AUTO and not wanted, so it is given no
        // instance either, and for the same reason no status line - it is not
        // idle for a fault, and the Fitted modules window says IDLE against it
        // from the run state, not from a row it does not have.
        if (stopped_.contains(lp) || dormant_.contains(lp)) { continue; }
        // A start already running on another thread builds (or rebuilds) its own: two creates of one plugin at once would be two sets of instances.
        const std::string key = pluginKey(lp);
        // (A plugin with no path has the empty key, which is every path-less plugin's: it cannot be told apart, so it is not deduplicated.)
        if (!key.empty() && std::find(starting_.begin(), starting_.end(), key) != starting_.end()) { continue; }
        try {
            markStartingLocked(lp);
        } catch (...) {
            unmarkStartingLocked(wanted);   // (an allocation failed part-way: the marks already made come off)
            throw;
        }
        wanted.push_back(&lp);
    }
    if (wanted.empty()) { return; }
    // THE CREATES RUN WITH THE LOCK DROPPED (buildAndPublishLocked). The runner is empty meanwhile, which the code already calls "the truth" during destroy(), and
    // the stream clock stands still: nothing is being fed, and an instance is promised that the count is what it has received.
    // (A scope guard: a throw out of the build must not leave the flag set, or the stream clock never advances again. The lock is held again whenever the guard runs.)
    struct RebuildingScope {
        bool& flag;
        explicit RebuildingScope(bool& f) : flag(f) { flag = true; }
        ~RebuildingScope() { flag = false; }
    } rebuildingScope(rebuilding_);
    buildAndPublishLocked(std::move(wanted), lock);
}

bool PluginRunner::startPlugin(const LoadedPlugin& lp) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("start");   // (what a freeze report says this thread held the runner's lock for)
    std::unique_lock<stall::TaggedMutex> lock(mutex_);
    if (!lp.loaded) { return false; }
    // A stop is a decision; only the owner's setStopped() reverses it.
    if (stopped_.contains(lp)) { return false; }
    const std::string key = pluginKey(lp);
    // Awake from here on, so a later rebuild() builds it too.
    {
        const std::string id = pluginRunId(key);
        std::vector<std::string> rest;
        for (const std::string& k : dormant_.keys()) {
            if (k != id) { rest.push_back(k); }
        }
        dormant_.set(std::move(rest));
    }
    // The rates are the last rebuild()'s: until one has run there is nothing to
    // create an instance against.
    if (!(audioRateHz_ > 0.0) && !(iqRateHz_ > 0.0)) { return false; }
    // Already running: a second set of instances would feed the plugin twice. (Or already STARTING: its create() is running on another thread.)
    if (!key.empty() && std::find(starting_.begin(), starting_.end(), key) != starting_.end()) { return false; }
    for (const Instance& i : instances_) {
        if (i.key == key) { return false; }
    }
    for (const IqInstance& i : iqInstances_) {
        if (i.key == key) { return false; }
    }
    for (const ImageInstance& i : imageInstances_) {
        if (i.key == key) { return false; }
    }
    for (const ProcessorInstance& p : processors_) {
        if (p.key == key) { return false; }
    }
    if (pollBuf_.size() < kPollBufBytes) { pollBuf_.resize(kPollBufBytes); }
    chainBuf_.reserve(2u * kChainReserveFrames);
    // A tune that arrived while the lock was busy is the receiver's real centre:
    // the instance must be created against it, not against the one before.
    applyPendingCentreLocked();
    // MARKED "STARTING" UNDER THE LOCK, BUILT WITHOUT IT, PUBLISHED UNDER IT AGAIN (buildAndPublishLocked): the window and the sound go on while create() runs.
    markStartingLocked(lp);
    buildAndPublishLocked({&lp}, lock);
    return true;
}

void PluginRunner::stopPlugin(const std::string& pluginKey) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("stop");   // (what a freeze report says this thread held the runner's lock for)
    std::unique_lock<stall::TaggedMutex> lock(mutex_);
    // Down until startPlugin(): a rebuild() in between must not bring it back.
    std::vector<std::string> keys = dormant_.keys();
    keys.push_back(pluginKey);
    dormant_.set(std::move(keys));
    removePluginLocked(pluginKey, lock);
}

namespace {
std::atomic<void (*)(const LoadedPlugin&)> g_buildHook{nullptr};
}  // namespace

void PluginRunner::setBuildHookForTest(void (*hook)(const LoadedPlugin&)) { g_buildHook.store(hook, std::memory_order_relaxed); }

void PluginRunner::buildPlugin(const LoadedPlugin& lp, Stage& s) {
    if (void (*hook)(const LoadedPlugin&) = g_buildHook.load(std::memory_order_relaxed)) { hook(lp); }
    // NO LOCK IS HELD HERE AND NONE IS TAKEN, and no member of the runner is touched (freeze diagnosis P1/P6): everything lands in `s`, which nobody else can see
    // until publishLocked() appends it. A create() that takes ten seconds therefore holds up nothing but the thread that called it.
    //
    // STAMPED ON EVERY LINE THIS PLUGIN PRODUCES, at the end of the loop
    // body rather than at each of the eight places a DecoderStatus is
    // built. One assignment cannot be forgotten by the ninth; eight can,
    // and the one that was forgotten would be a plugin isFeeding could
    // never see.
    const std::string key = pluginKey(lp);
    fault::Slot* const slot = fault::slotFor(key);
    // A plugin that was switched off this session gets no instance, whoever asks (a rebuild, a wake): the engine's pass has already put
    // it down, and the module is only still mapped because nothing may unmap it.
    if (fault::isQuarantined(slot)) { return; }
    // THE CHECK BEFORE A COMPANION RUNS (core/companion_programs.hpp): a catalogue companion's bridge starts its separate program from create(), so the program is checked
    // against the checksum recorded at install BEFORE any instance is made. Changed on disk, gone, or recorded with no checksum: no instance, a plain sentence on the
    // plugin's row, and the refusal counted on the companion fault path. A plugin with no companion record is not asked anything.
    {
        const companion::StartVerdict gate = companion::checkBeforeStart(lp.path);
        if (!gate.allowed) {
            DecoderStatus st;
            st.plugin = lp.name;
            st.reason = DecoderIdleReason::CreateFailed;
            st.stream = (lp.iqDecoder != nullptr && lp.decoder == nullptr) ? DecoderStream::Iq : DecoderStream::Audio;
            st.detail = "\"" + lp.name + "\" did not start. " + gate.sentence;
            st.key = key;
            s.status.push_back(std::move(st));
            return;
        }
    }
    const fault::Origin origin = faultOriginOf(lp.origin);
    // THE CRASH-LOOP MARKER (core/plugin_marker.hpp): this plugin is inside create() from here to the end of this function - a BRACKET, so that another thread
    // building or destroying instances of the same plugin at the same time (the window's plugin UI, the unload) cannot leave the phase stuck in `create` by
    // restoring the one it found (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). The plugin rests in first-pass if THIS call made an instance.
    marker::CallPhase inCreate(key, marker::Phase::Create, lp.version, origin);
    const std::size_t statusBegin = s.status.size();
    // A plugin may declare both. Each declared capability gets its own
    // instance and its own stream, which is why this is two independent
    // blocks rather than an else-if.
    bool started = false;
    // Whether THIS plugin made an audio processor instance (s.processors holds every plugin's, so its emptiness says nothing about this one).
    bool madeProcessor = false;

    // THE HANDLE CASCADE_CAP_AUDIO_OUT RIDES ON. That table has no
    // create() of its own - the sound a decoder makes is the same object
    // as the decode - so it borrows the first instance this plugin
    // produces, in the fixed order the ABI states: decoder, then I/Q
    // decoder, then image decoder. Taken here, once, rather than at three
    // call sites, so the order cannot drift from what the header promises.
    void* audioHandle = nullptr;

    if (lp.decoder != nullptr) {
        // requiredRateHz == 0 means "any rate"; anything else is the rate
        // the decoder is BUILT around, and the host resamples the pipeline's
        // audio to it (plugin_abi.h promises exactly that). Feeding a
        // 48 kHz decoder 44.1 kHz audio and hoping is how a bit clock
        // drifts; feeding it 44.1 kHz audio resampled to 48 kHz is how a
        // decoder written for one clock runs on any receiver.
        const double want = static_cast<double>(lp.decoder->requiredRateHz);
        const bool resample = want != 0.0 && want != s.audioRateHz;
        {
            void* h = calls::create(slot, lp.decoder,
                                    want != 0.0 ? static_cast<uint32_t>(want) : static_cast<uint32_t>(s.audioRateHz));
            if (h == nullptr) {
                DecoderStatus st;
                st.plugin = lp.name;
                st.reason = DecoderIdleReason::CreateFailed;
                st.stream = DecoderStream::Audio;
                st.detail =
                    "\"" + lp.name + "\" failed to start (its create() returned nothing).";
                s.status.push_back(std::move(st));
            } else {
                Instance inst;
                inst.api = lp.decoder;
                inst.handle = h;
                inst.slot = slot;
                inst.name = lp.name;
                inst.key = key;
                if (resample) { setUpResample(inst.resample, s.audioRateHz, want); }
                // The row pushed immediately below, taken BEFORE the push
                // so the instance can rewrite its own reason later if the
                // decoder gives up mid-run.
                inst.statusIndex = s.status.size();
                if (audioHandle == nullptr) { audioHandle = h; }
                s.instances.push_back(std::move(inst));
                DecoderStatus st;
                st.plugin = lp.name;
                st.reason = DecoderIdleReason::Running;
                st.stream = DecoderStream::Audio;
                st.detail = resample ? resampleSentence(lp.name, s.audioRateHz, want)
                                     : "\"" + lp.name + "\" is decoding the tuned audio.";
                s.status.push_back(std::move(st));
                started = true;
            }
        }
    }

    if (lp.iqDecoder != nullptr) {
        // A radio FASTER than the decoder needs is converted down to its rate; a slower one cannot be converted up into a band it never
        // received, so that stays idle with the reason.
        const double want = lp.iqDecoder->requiredRateHz;
        const bool differs = want != 0.0 && !sameIqRate(want, s.iqRateHz);
        if (differs && !(s.iqRateHz > want)) {
            DecoderStatus st;
            st.plugin = lp.name;
            st.reason = DecoderIdleReason::RateMismatch;
            st.stream = DecoderStream::Iq;
            st.wantRateHz = want;
            st.detail = s.iqRateHz > 0.0 ? slowRadioSentence(lp.name, want, s.iqRateHz) : rateSentence(lp.name, want, s.iqRateHz, "raw I/Q");
            s.status.push_back(std::move(st));
        } else {
            // Built BEFORE create(): if it cannot be, no handle has been made that would be left without its destroy().
            std::shared_ptr<IqRateFeed> feed = differs ? feedForStage(s, want) : nullptr;
            void* h = calls::create(slot, lp.iqDecoder, want != 0.0 ? want : s.iqRateHz, s.centreHz);
            if (h == nullptr) {
                DecoderStatus st;
                st.plugin = lp.name;
                st.reason = DecoderIdleReason::CreateFailed;
                st.stream = DecoderStream::Iq;
                st.detail =
                    "\"" + lp.name + "\" failed to start (its create() returned nothing).";
                s.status.push_back(std::move(st));
            } else {
                IqInstance inst;
                inst.api = lp.iqDecoder;
                inst.handle = h;
                inst.slot = slot;
                inst.name = lp.name;
                inst.key = key;
                inst.statusIndex = s.status.size();
                inst.feed = feed;
                if (audioHandle == nullptr) { audioHandle = h; }
                s.iqInstances.push_back(std::move(inst));
                DecoderStatus st;
                st.plugin = lp.name;
                st.reason = DecoderIdleReason::Running;
                st.stream = DecoderStream::Iq;
                st.detail = "\"" + lp.name + "\" is decoding the raw receiver band" +
                            (feed ? ", resampled from " + msps(s.iqRateHz) + " to " + msps(want) : std::string()) +
                            " (it ignores the VFO).";
                s.status.push_back(std::move(st));
                started = true;
            }
        }
    }

    if (lp.imageDecoder != nullptr) {
        // WHICH STREAM is the plugin's own declaration, and it decides
        // everything else here: an SSTV decoder asks for demodulated audio
        // and an LRPT decoder for complex baseband, and the rate it is
        // matched against has to be the rate of the stream it asked for.
        const bool isIq = lp.imageDecoder->inputKind == CASCADE_INPUT_IQ;
        const double have = isIq ? s.iqRateHz : s.audioRateHz;
        const double want = lp.imageDecoder->requiredRateHz;
        // Audio is resampled to what the decoder asked for, as for the
        // text decoders above; raw I/Q is too when the device runs FASTER
        // than the decoder needs, and not otherwise: a band the radio never
        // received cannot be made from the one it did.
        const bool resample = !isIq && want != 0.0 && want != have;
        const bool differs = isIq && want != 0.0 && !sameIqRate(want, have);
        DecoderStatus st;
        st.plugin = lp.name;
        st.output = DecoderOutput::Image;
        st.stream = isIq ? DecoderStream::Iq : DecoderStream::Audio;
        if (differs && !(have > want)) {
            st.reason = DecoderIdleReason::RateMismatch;
            st.wantRateHz = want;
            st.detail = have > 0.0 ? slowRadioSentence(lp.name, want, have) : rateSentence(lp.name, want, have, "raw I/Q");
            s.status.push_back(std::move(st));
        } else {
            std::shared_ptr<IqRateFeed> feed = differs ? feedForStage(s, want) : nullptr;
            // centerHz is 0 for an audio-input decoder, per the ABI: the
            // audio it receives has already been tuned and demodulated, so
            // an RF frequency would be a number it could only misuse.
            void* h = calls::create(slot, lp.imageDecoder, want != 0.0 ? want : have, isIq ? s.centreHz : 0.0);
            if (h == nullptr) {
                st.reason = DecoderIdleReason::CreateFailed;
                st.detail =
                    "\"" + lp.name + "\" failed to start (its create() returned nothing).";
                s.status.push_back(std::move(st));
            } else {
                ImageInstance inst;
                inst.api = lp.imageDecoder;
                inst.input = lp.imageInput;
                inst.handle = h;
                inst.slot = slot;
                inst.name = lp.name;
                inst.key = key;
                inst.inputKind = isIq ? CASCADE_INPUT_IQ : CASCADE_INPUT_AUDIO;
                if (resample) { setUpResample(inst.resample, have, want); }
                inst.feed = feed;
                inst.statusIndex = s.status.size();
                if (audioHandle == nullptr) { audioHandle = h; }
                s.imageInstances.push_back(std::move(inst));
                if (isIq) { ++s.iqImageCount; } else { ++s.audioImageCount; }
                st.reason = DecoderIdleReason::Running;
                st.detail = "\"" + lp.name + "\" is building an image from the " +
                            (isIq ? "raw receiver band" +
                                        (feed ? ", resampled from " + msps(have) + " to " + msps(want) : std::string()) +
                                        " (it ignores the VFO)."
                                  : resample ? "tuned audio, resampled from " +
                                                   rateWord(have) + " to " +
                                                   rateWord(want) + "."
                                             : std::string("tuned audio."));
                s.status.push_back(std::move(st));
                started = true;
            }
        }
    }

    // THE SPEAKERS. Registered last, because it needs an instance to ride
    // on and the three blocks above are what produce one. A plugin that
    // declares the capability but got no instance (its create() failed,
    // or its decoder wants a rate this receiver is not producing) is
    // simply not registered: it has nothing to play from, and the status
    // row its decoder already pushed says why in the words the user needs.
    if (lp.audioOut != nullptr && audioHandle != nullptr) {
        AudioInstance a;
        a.api = lp.audioOut;
        a.handle = audioHandle;
        a.slot = slot;
        a.name = lp.name;
        a.key = key;
        a.rateHz = lp.audioOut->sampleRateHz;
        a.channels = lp.audioOut->channels;
        // The plugin's rate is validated non-zero and in range at load
        // time, so this ratio is always meaningful. Built once here, not
        // on the first block: the audio thread must not construct a
        // resampler (it allocates, and it computes a filter).
        if (static_cast<double>(a.rateHz) != s.audioRateHz && s.audioRateHz > 0.0) {
            a.rsL = std::make_unique<cascade::dsp::RationalResampler>(
                static_cast<unsigned>(s.audioRateHz), a.rateHz);
            a.rsR = std::make_unique<cascade::dsp::RationalResampler>(
                static_cast<unsigned>(s.audioRateHz), a.rateHz);
        }
        // Reserved, never resized down: every append below stays inside
        // this capacity, so the steady-state path allocates nothing.
        a.fifoL.reserve(kAudioFifoFrames);
        a.fifoR.reserve(kAudioFifoFrames);
        a.pullBuf.reserve(kAudioFifoFrames * 2u);
        a.inL.reserve(kAudioFifoFrames);
        a.inR.reserve(kAudioFifoFrames);
        s.audioInstances.push_back(std::move(a));
    }

    // THE PLUGIN'S TRANSMIT AUDIO (host API level 2). Rides on the same borrowed
    // handle the audio-out table does, and is registered under the same rule: a
    // plugin whose decoder did not start has nothing to pull from, and the status
    // row its decoder already pushed says why. Registering it asks nothing of the
    // plugin and keys nothing: pollTxAudio only ever calls active() until the host
    // has keyed the transmitter for it.
    if (lp.txAudio != nullptr && audioHandle != nullptr) {
        TxInstance t;
        t.api = lp.txAudio;
        t.handle = audioHandle;
        t.slot = slot;
        t.name = lp.name;
        t.key = key;
        // (txPullBuf_ is reserved by publishLocked, under the lock: the real-time pull never allocates.)
        s.txInstances.push_back(std::move(t));
    }

    // AN IN-CHAIN AUDIO PROCESSOR (host API level 1). Its own instance,
    // not riding on a decoder's the way the audio-out table does: it is
    // fed the audio the user hears, not a decoder's stream, and a plugin
    // that only processes has no decoder to ride on. Stereo at the audio
    // rate, because that is the shape of the chain where it runs (see
    // processAudioChain and the ABI's CascadeAudioProcessorApi).
    if (lp.audioProcessor != nullptr && s.audioRateHz > 0.0) {
        void* h = calls::create(slot, lp.audioProcessor, static_cast<uint32_t>(s.audioRateHz), 2u);
        if (h != nullptr) {
            ProcessorInstance p;
            p.api = lp.audioProcessor;
            p.handle = h;
            p.slot = slot;
            p.name = lp.name;
            p.key = key;
            p.title = lp.audioProcessor->title != nullptr ? lp.audioProcessor->title
                                                          : lp.name;
            s.processors.push_back(std::move(p));
            madeProcessor = true;
            // A ROW LIKE ANY DECODER'S, so the module reads FED on its
            // plate while its processor runs (isFeeding answers from these
            // rows) instead of "takes no signal" - which a module rewriting
            // the audio the user hears plainly does not deserve.
            DecoderStatus st;
            st.plugin = lp.name;
            st.reason = DecoderIdleReason::Running;
            st.stream = DecoderStream::Audio;
            st.detail = "\"" + lp.name + "\" is processing the audio you hear.";
            s.status.push_back(std::move(st));
        } else {
            DecoderStatus st;
            st.plugin = lp.name;
            st.reason = DecoderIdleReason::CreateFailed;
            st.stream = DecoderStream::None;
            st.detail = "\"" + lp.name +
                        "\" failed to start its audio processor (its create() returned "
                        "nothing), so the audio is not being processed.";
            s.status.push_back(std::move(st));
        }
    }

    // No table this runner drives: say so rather than leaving the plugin
    // looking loaded-and-working. A plugin that ONLY processes audio is
    // driven all the same - it is simply not a decoder.
    if (!started && lp.audioProcessor == nullptr && lp.decoder == nullptr &&
        lp.iqDecoder == nullptr && lp.imageDecoder == nullptr) {
        DecoderStatus st;
        st.plugin = lp.name;
        st.reason = DecoderIdleReason::NoAudioTable;
        st.stream = DecoderStream::None;
        st.detail = "\"" + lp.name + "\" provides no decoder this build can drive.";
        s.status.push_back(std::move(st));
    }

    for (std::size_t i = statusBegin; i < s.status.size(); ++i) {
        s.status[i].key = key;
    }
    // Out of create(): an instance of THIS plugin exists and has not yet been fed (`first-pass`; the engine's pass promotes it to `running` once it has survived a few
    // seconds), or none was made and the plugin is not in play at all - the bracket puts it back where it rests. (The test used `!s.processors.empty()`, which is every
    // plugin's: while a noise filter ran, a decoder whose create() returned nothing was marked first-pass with no instance behind it, took a strike if the application
    // died for its own reasons within five seconds, and was graduated off probation after them although it had never run.)
    if (started || madeProcessor) { inCreate.settle(marker::Phase::FirstPass); }
}

void PluginRunner::markStartingLocked(const LoadedPlugin& lp) {
    const std::string key = pluginKey(lp);
    starting_.push_back(key);
    DecoderStatus st;
    st.plugin = lp.name;
    st.key = key;
    st.reason = DecoderIdleReason::Starting;
    st.stream = DecoderStream::None;
    st.detail = "\"" + lp.name + "\" is starting.";
    status_.push_back(std::move(st));
    statusGen_.fetch_add(1, std::memory_order_release);
}

void PluginRunner::unmarkStartingLocked(const std::vector<const LoadedPlugin*>& plugins) {
    for (const LoadedPlugin* lp : plugins) {
        const std::string key = pluginKey(*lp);
        dropStartingRowLocked(key);
        starting_.erase(std::remove(starting_.begin(), starting_.end(), key), starting_.end());
    }
}

void PluginRunner::dropStartingRowLocked(const std::string& key) {
    // The "starting" row goes, and the rows after it move up: an instance reports through the index it was created with, so the survivors follow (as in
    // removePluginLocked).
    constexpr std::size_t kGone = static_cast<std::size_t>(-1);
    bool any = false;
    for (const DecoderStatus& st : status_) {
        if (st.key == key && st.reason == DecoderIdleReason::Starting) { any = true; break; }
    }
    if (!any) { return; }
    std::vector<std::size_t> moved(status_.size(), kGone);
    std::vector<DecoderStatus> kept;
    kept.reserve(status_.size());
    for (std::size_t i = 0; i < status_.size(); ++i) {
        if (status_[i].key == key && status_[i].reason == DecoderIdleReason::Starting) { continue; }
        moved[i] = kept.size();
        kept.push_back(std::move(status_[i]));
    }
    status_ = std::move(kept);
    const auto follow = [&moved, kGone](std::size_t idx) { return idx < moved.size() && moved[idx] != kGone ? moved[idx] : idx; };
    for (Instance& i : instances_) { i.statusIndex = follow(i.statusIndex); }
    for (IqInstance& i : iqInstances_) { i.statusIndex = follow(i.statusIndex); }
    for (ImageInstance& i : imageInstances_) { i.statusIndex = follow(i.statusIndex); }
    statusGen_.fetch_add(1, std::memory_order_release);
}

bool PluginRunner::stageStillWantedLocked(const LoadedPlugin& lp, const Stage& s) const {
    if (s.clearEpoch != clearEpoch_) { return false; }   // clear(): the modules are going
    if (stopped_.contains(lp) || dormant_.contains(lp)) { return false; }   // stopPlugin / setStopped / setDormant since the build was claimed
    // (A plugin switched off while its create() ran is NOT refused here: its rows - "failed to start" for a create() that faulted - are the truth the panel shows, and
    // the instances of a quarantined plugin are never fed and are put down by the engine's pass, exactly as when create() ran under the lock.)
    return true;
}

void PluginRunner::publishLocked(Stage& s) {
    startWorkersLocked(s);
    const std::size_t offset = status_.size();
    for (Instance& i : s.instances) { i.statusIndex += offset; }
    for (IqInstance& i : s.iqInstances) { i.statusIndex += offset; }
    for (ImageInstance& i : s.imageInstances) { i.statusIndex += offset; }
    for (Instance& i : s.instances) { instances_.push_back(std::move(i)); }
    // ONE CONVERSION PER RATE: an instance whose rate the runner already converts to (another plugin's) joins that conversion, and the
    // one built for it goes back with the stage, to be ended with the lock down.
    const auto share = [this, &s](std::shared_ptr<IqRateFeed>& feed) {
        if (!feed) { return; }
        std::shared_ptr<IqRateFeed> running = findFeedLocked(feed->inRateHz(), feed->outRateHz());
        if (running && running != feed) {
            s.retiredFeeds.push_back(std::move(feed));
            feed = std::move(running);
        }
        if (iqDeliverBuf_.size() < kIqDeliverChunk) { iqDeliverBuf_.resize(kIqDeliverChunk); }
    };
    for (IqInstance& i : s.iqInstances) {
        share(i.feed);
        iqInstances_.push_back(std::move(i));
    }
    for (ImageInstance& i : s.imageInstances) {
        share(i.feed);
        imageInstances_.push_back(std::move(i));
    }
    for (AudioInstance& a : s.audioInstances) { audioInstances_.push_back(std::move(a)); }
    if (!s.txInstances.empty() && txPullBuf_.size() < TxAudioLink::kMaxPullFrames) {
        txPullBuf_.resize(TxAudioLink::kMaxPullFrames);   // reserved here, under the lock: the real-time pull never allocates
    }
    for (TxInstance& t : s.txInstances) { txInstances_.push_back(std::move(t)); }
    for (ProcessorInstance& p : s.processors) { processors_.push_back(std::move(p)); }
    for (DecoderStatus& st : s.status) { status_.push_back(std::move(st)); }
    audioImageCount_ += s.audioImageCount;
    iqImageCount_ += s.iqImageCount;
    s.instances.clear(); s.iqInstances.clear(); s.imageInstances.clear(); s.audioInstances.clear(); s.txInstances.clear(); s.processors.clear(); s.status.clear();
    s.audioImageCount = 0;
    s.iqImageCount = 0;
    statusGen_.fetch_add(1, std::memory_order_release);
}

void PluginRunner::retuneStageLocked(Stage& s) {
    // A tune that found the lock busy while the build ran is applied to what is published; then the stage is told the centre it was not built against.
    applyPendingCentreLocked();
    if (centreHz_ == s.centreHz) { return; }
    s.centreHz = centreHz_;
    for (IqInstance& i : s.iqInstances) {
        if (!fault::isQuarantined(i.slot) && i.api->retune != nullptr) { i.api->retune(i.handle, centreHz_); }
    }
    for (ImageInstance& i : s.imageInstances) {
        if (i.inputKind == CASCADE_INPUT_IQ && i.api->retune != nullptr && !fault::isQuarantined(i.slot)) { i.api->retune(i.handle, centreHz_); }
    }
}

void PluginRunner::discardStage(Stage& s) {
    // The ABI's order: a handle is destroyed once, after the last call of anything else on it. The speakers and the transmit claim borrow a decoder's handle and
    // hold no handle of their own, so they are simply dropped first.
    s.audioInstances.clear();
    s.txInstances.clear();
    for (Instance& i : s.instances) { destroyOne(i.slot, i.key, i.api, i.handle); }
    for (IqInstance& i : s.iqInstances) { destroyOne(i.slot, i.key, i.api, i.handle); }
    for (ImageInstance& i : s.imageInstances) { destroyOne(i.slot, i.key, i.api, i.handle); }
    for (ProcessorInstance& p : s.processors) { destroyOne(p.slot, p.key, p.api, p.handle); }
    s.instances.clear(); s.iqInstances.clear(); s.imageInstances.clear(); s.processors.clear(); s.status.clear();
}

void PluginRunner::buildAndPublishLocked(std::vector<const LoadedPlugin*> wanted, std::unique_lock<stall::TaggedMutex>& lock) {
    // THE CREATES RUN WITH THE LOCK DROPPED (freeze diagnosis P1/P6). What the lock protected, and how each is kept:
    //  I1 a handle is in one call at a time: the stage is private until published, so nothing else can call into it.
    //  I2 destroy() runs once, after the last other call: a published instance is destroyed by the existing paths; a discarded stage is destroyed here, never published.
    //  I3 the vectors and the status rows agree: publishLocked() appends instances and rows together, shifting the indices, under the lock; the "starting" row is removed
    //     (with the indices of the survivors following) in the same critical section.
    //  I4 an instance is fed at the rate and centre it was created against: the stage records them and the epoch; a rebuild() meanwhile makes it stale and it is built
    //     again against the new ones; a centre that moved is told to the I/Q instances before the first block (retuneStageLocked).
    //  I5/I6 a stopped, dormant or switched-off plugin never gets an instance, and one set per plugin: starting_ keeps a second start and a rebuild() off a key whose
    //     create() is running; stopped_/dormant_ are asked again under the lock at publish and the stage is discarded when they say no (the quarantine is asked
    //     before the build, by buildPlugin, as it always was; one that arrives during the create is the engine's pass to act on, as before).
    //  I7 the stream clock has one writer: still only under the lock (rebuild() holds it back while it builds; see rebuilding_).
    //  I8 unchanged: nothing here touches the transmit path's keying.
    for (int round = 0; round < 3 && !wanted.empty(); ++round) {
        std::vector<Stage> stages(wanted.size());
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            Stage& s = stages[k];
            s.audioRateHz = audioRateHz_;
            s.iqRateHz = iqRateHz_;
            s.centreHz = centreHz_;
            s.epoch = buildEpoch_;
            s.clearEpoch = clearEpoch_;
            s.key = pluginKey(*wanted[k]);
        }
        lock.unlock();
        try {
            for (std::size_t k = 0; k < wanted.size(); ++k) { buildPlugin(*wanted[k], stages[k]); }
        } catch (...) {
            // A throw out of the build (an allocation, the companion check): what was built so far is destroyed (a handle is never dropped without destroy()), the marks of every
            // plugin of this round come off - a start that is still "starting" for ever is refused for ever - and the exception goes on to the caller, with the lock held again
            // (review of fix/freezes, finding 7).
            for (Stage& built : stages) { discardStage(built); }
            lock.lock();
            unmarkStartingLocked(wanted);
            throw;
        }
        lock.lock();

        std::vector<const LoadedPlugin*> again;
        std::vector<Stage> dead;
        std::vector<std::shared_ptr<IqRateFeed>> retired;
        for (std::size_t k = 0; k < wanted.size(); ++k) {
            Stage& s = stages[k];
            const LoadedPlugin& lp = *wanted[k];
            const bool rebuiltMeanwhile = s.epoch != buildEpoch_ && s.clearEpoch == clearEpoch_;
            if (rebuiltMeanwhile && stageStillWantedLocked(lp, s) && (audioRateHz_ > 0.0 || iqRateHz_ > 0.0) && round + 1 < 3) {
                // Built against rates that have since changed: build again, against the new ones. The starting mark stays.
                again.push_back(wanted[k]);
                dead.push_back(std::move(s));
                continue;
            }
            dropStartingRowLocked(s.key);
            starting_.erase(std::remove(starting_.begin(), starting_.end(), s.key), starting_.end());
            if (s.epoch == buildEpoch_ && stageStillWantedLocked(lp, s)) {
                retuneStageLocked(s);
                publishLocked(s);
                for (std::shared_ptr<IqRateFeed>& f : s.retiredFeeds) { retired.push_back(std::move(f)); }
                s.retiredFeeds.clear();
            } else {
                dead.push_back(std::move(s));
            }
        }
        if (!dead.empty() || !retired.empty()) {
            lock.unlock();
            for (Stage& d : dead) { discardStage(d); }
            dead.clear();
            retired.clear();
            lock.lock();
        }
        wanted = std::move(again);
    }
    // Anything still wanted after the last round is let go unstarted (rebuilds kept moving the rates under it): the marks come off.
    for (const LoadedPlugin* lp : wanted) {
        const std::string key = pluginKey(*lp);
        dropStartingRowLocked(key);
        starting_.erase(std::remove(starting_.begin(), starting_.end(), key), starting_.end());
    }
}

bool PluginRunner::isFeeding(const std::string& pluginKey) const {
    // An empty key matches nothing, the same rule PluginStopSet applies: a
    // record with no path yields "", and one path-less plugin must not answer
    // for every other.
    if (pluginKey.empty()) { return false; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    for (const DecoderStatus& s : status_) {
        if (s.key == pluginKey && s.reason == DecoderIdleReason::Running) { return true; }
    }
    return false;
}

namespace {
std::atomic<bool> g_shedEnabled{true};
using ShedClock = std::chrono::steady_clock;
inline std::uint64_t nsSince(ShedClock::time_point t0) {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ShedClock::now() - t0).count());
}
}  // namespace

void PluginRunner::setShedEnabledForTest(bool on) { g_shedEnabled.store(on, std::memory_order_relaxed); }

// ---------------------------------------------------------------------------
// The I/Q decoders' own threads (core/iq_decode_worker.hpp)
// ---------------------------------------------------------------------------

namespace {
std::atomic<bool> g_iqWorkers{true};
std::atomic<bool> g_iqSettle{false};
std::atomic<unsigned> g_iqStopWaitMs{static_cast<unsigned>(PluginRunner::kIqStopWait.count())};
std::atomic<unsigned> g_iqStopExtraMs{static_cast<unsigned>(PluginRunner::kIqStopStarvedExtra.count())};

// The window every stop of a StopBudget shares: begun at the first stop that waits, so the radios cleared after it get what is left.
struct SharedStop {
    std::mutex m;
    int depth = 0;
    bool begun = false;
    std::chrono::steady_clock::time_point deadline;
    std::chrono::steady_clock::time_point hardEnd;
};
SharedStop& sharedStop() {
    static SharedStop* const s = new SharedStop();   // (leaked: a stop can run while the process ends)
    return *s;
}
}  // namespace

PluginRunner::StopBudget::StopBudget() {
    SharedStop& s = sharedStop();
    std::lock_guard<std::mutex> lock(s.m);
    if (s.depth++ == 0) { s.begun = false; }
}
PluginRunner::StopBudget::~StopBudget() {
    SharedStop& s = sharedStop();
    std::lock_guard<std::mutex> lock(s.m);
    if (--s.depth == 0) { s.begun = false; }
}

void PluginRunner::setIqWorkersEnabledForTest(bool on) { g_iqWorkers.store(on, std::memory_order_relaxed); }
void PluginRunner::setIqSettleForTest(bool on) { g_iqSettle.store(on, std::memory_order_relaxed); }
void PluginRunner::setIqStopWaitMsForTest(unsigned ms) { g_iqStopWaitMs.store(ms, std::memory_order_relaxed); }
void PluginRunner::setIqStopStarvedExtraMsForTest(unsigned ms) { g_iqStopExtraMs.store(ms, std::memory_order_relaxed); }

void PluginRunner::startWorkersLocked(Stage& s) {
    if (!g_iqWorkers.load(std::memory_order_relaxed)) { return; }
    // A PLUGIN THE TRANSMIT PATH ALSO CALLS STAYS INLINE, all of its handles: they are never in two calls at once while they are all on the
    // DSP thread, and the transmit key's own promise is made under this lock. So does one that decodes audio AND is in the audio chain: its
    // processor has to run on the DSP thread, on the block being made. Every other decoder has its own thread (audio-input ones since 0.99.122:
    // a slow call there was a gap in the sound).
    const auto staysInline = [&s](const std::string& key) {
        for (const TxInstance& t : s.txInstances) {
            if (t.key == key) { return true; }
        }
        bool inChain = false;
        for (const ProcessorInstance& p : s.processors) { inChain = inChain || p.key == key; }
        if (!inChain) { return false; }
        for (const Instance& i : s.instances) {
            if (i.key == key) { return true; }
        }
        for (const ImageInstance& i : s.imageInstances) {
            if (i.key == key && i.inputKind != CASCADE_INPUT_IQ) { return true; }
        }
        return false;
    };
    std::vector<std::pair<std::string, std::shared_ptr<DecodeWorker>>> made;
    const auto workerOf = [&](const std::string& key) -> std::shared_ptr<DecodeWorker> {
        for (const auto& m : made) {
            if (m.first == key) { return m.second; }
        }
        made.emplace_back(key, std::make_shared<DecodeWorker>(radio()));
        return made.back().second;
    };
    // The handle also answers for the plugin's AUDIO_OUT: its sound is made on the same thread.
    const auto adopt = [&](auto& i) {
        i.worker = workerOf(i.key);
        for (AudioInstance& a : s.audioInstances) {
            if (a.key == i.key && a.handle == i.handle && !a.lane) {
                i.lane->setAudio(a.api);
                a.lane = i.lane;
                break;
            }
        }
        i.worker->add(i.lane);
    };
    const auto join = [&](auto& i) {
        if (staysInline(i.key)) { return; }
        const double rateHz = i.feed ? i.feed->outRateHz() : s.iqRateHz;
        i.lane = std::make_shared<DecodeLane>(i.slot, i.api, i.handle, rateHz, s.centreHz);
        adopt(i);
    };
    for (IqInstance& i : s.iqInstances) { join(i); }
    for (ImageInstance& i : s.imageInstances) {
        if (i.inputKind == CASCADE_INPUT_IQ) { join(i); }
    }
    for (Instance& i : s.instances) {
        if (staysInline(i.key)) { continue; }
        const double want = static_cast<double>(i.api->requiredRateHz);
        i.lane = std::make_shared<DecodeLane>(i.slot, i.api, i.handle, want != 0.0 ? want : s.audioRateHz);
        adopt(i);
    }
    for (ImageInstance& i : s.imageInstances) {
        if (i.inputKind == CASCADE_INPUT_IQ || staysInline(i.key)) { continue; }
        const double want = i.api->requiredRateHz;
        i.lane = std::make_shared<DecodeLane>(i.slot, i.api, i.handle, want != 0.0 ? want : s.audioRateHz, 0.0);
        i.lane->setMonoInput();
        adopt(i);
    }
    for (const auto& m : made) { DecodeWorker::start(m.second); }
}

void PluginRunner::collectWorkersLocked() {
    std::string text;
    const auto collect = [&](auto& i) {
        if (!i.lane) { return; }
        if (i.lane->takeText(text)) { absorbLocked(i.name, i.partial, text.data(), text.size()); }
        // (after the text: what a decoder said before it gave up is in the log before the sentence that says it did)
        if (!i.failed && (i.lane->failed() || fault::isQuarantined(i.slot))) {
            i.failed = true;
            failLocked(i.statusIndex, i.name, i.slot);
        }
    };
    for (Instance& i : instances_) { collect(i); }
    for (IqInstance& i : iqInstances_) { collect(i); }
    for (ImageInstance& i : imageInstances_) { collect(i); }
}

void PluginRunner::signalWorkersStop() {
    std::vector<std::shared_ptr<DecodeWorker>> workers;
    {
        std::lock_guard<stall::TaggedMutex> lock(mutex_);
        for (const Instance& i : instances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
        for (const IqInstance& i : iqInstances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
        for (const ImageInstance& i : imageInstances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
    }
    for (const std::shared_ptr<DecodeWorker>& w : workers) { w->requestStop(); }
}

namespace {
// WHAT A STOPPED AUDIO DECODER'S THREAD HAD SAID AND NOBODY HAD COLLECTED (0.99.122): taken once the thread has ended, with the runner's lock
// down, and put in the list once it is held again. Without this the last lines before a stop, a new rate or an unload were lost.
struct LastWords {
    std::string name;
    std::string partial;
    std::string text;
};
template <class Instances>
void takeLastWords(Instances& dead, std::vector<LastWords>& out) {
    for (auto& i : dead) {
        std::string text;
        if (i.lane && i.lane->monoInput() && i.lane->takeText(text)) { out.push_back({i.name, std::move(i.partial), std::move(text)}); }
    }
}
}  // namespace

std::vector<const DecodeWorker*> PluginRunner::stopWorkers(const std::vector<Instance>& audio, const std::vector<IqInstance>& iq,
                                                          const std::vector<ImageInstance>& image) {
    std::vector<DecodeWorker*> workers;
    const auto add = [&workers](const std::shared_ptr<DecodeWorker>& w) {
        if (w && std::find(workers.begin(), workers.end(), w.get()) == workers.end()) { workers.push_back(w.get()); }
    };
    for (const Instance& i : audio) { add(i.worker); }
    for (const IqInstance& i : iq) { add(i.worker); }
    for (const ImageInstance& i : image) { add(i.worker); }
    // ALL ASKED FIRST, THEN ONE WAIT FOR ALL OF THEM: thirty plugins do not make the person wait thirty times.
    for (DecodeWorker* w : workers) { w->requestStop(); }
    const unsigned waitMs = g_iqStopWaitMs.load(std::memory_order_relaxed);
    const unsigned extraMs = g_iqStopExtraMs.load(std::memory_order_relaxed);
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(waitMs);
    std::chrono::steady_clock::time_point hardEnd = deadline + std::chrono::milliseconds(extraMs);
    if (!workers.empty()) {
        SharedStop& shared = sharedStop();
        std::lock_guard<std::mutex> lock(shared.m);
        if (shared.depth > 0) {
            if (!shared.begun) {
                shared.begun = true;
                shared.deadline = deadline;
                shared.hardEnd = hardEnd;
            }
            deadline = shared.deadline;
            hardEnd = shared.hardEnd;
        }
    }
    std::vector<const DecodeWorker*> abandoned;
    for (DecodeWorker* w : workers) {
        if (!w->finishStop(deadline, hardEnd, waitMs)) { abandoned.push_back(w); }
    }
    return abandoned;
}

bool PluginRunner::settleIqWorkersForTest(int timeoutMs) {
    std::vector<std::shared_ptr<DecodeWorker>> workers;
    {
        std::lock_guard<stall::TaggedMutex> lock(mutex_);
        for (const Instance& i : instances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
        for (const IqInstance& i : iqInstances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
        for (const ImageInstance& i : imageInstances_) {
            if (i.worker) { workers.push_back(i.worker); }
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool ok = true;
    for (const std::shared_ptr<DecodeWorker>& w : workers) { ok = w->settle(deadline) && ok; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    collectWorkersLocked();
    return ok;
}

// ONE BLOCK'S SHEDDING GATE (see processIq in the header). `on` is false when the ring is not backlogged: nothing below then refuses anything.
//
// A CREDIT, NOT A PER-BLOCK CAP, because one decoder can cost more than a whole block (a DAB-class decoder at 2.4 MS/s costs about twice the block's
// duration on a PC that holds the rest of the chain in a quarter of it): every shedding block adds `allowNs` to the credit, a decoder runs only when
// the credit covers what it cost the last time it ran, and what it costs is taken off. So the decoders together spend kShedSharePercent of real time
// however they are made up, a heavy one runs every few blocks instead of every one, and the DSP thread's time per block averages inside its budget. The
// credit is capped (a long quiet run does not store up a burst) and its debt is capped (a stall in one call is not charged for ever). A decoder that
// is refused for lack of credit RESERVES the credit it needs, so the light ones behind it cannot spend it before it has saved up.
struct PluginRunner::ShedGate {
    bool on = false;
    std::int64_t* credit = nullptr;   // the runner's shedCreditNs_
    std::int64_t cap = 0;
    std::int64_t reserve = 0;         // what the first decoder refused this block needs
    std::size_t firstShed = static_cast<std::size_t>(-1);   // the rotation index of the first decoder refused this block
    // True when a decoder that cost `need` last time may run now.
    bool refuses(std::int64_t need) const { return on && *credit < need + reserve; }
    void refused(std::int64_t need, std::size_t k) {
        if (firstShed == static_cast<std::size_t>(-1)) { firstShed = k; reserve = need; }
    }
    void charge(std::uint64_t tookNs) {
        if (!on) { return; }
        *credit = std::max(*credit - static_cast<std::int64_t>(tookNs), -cap);
    }
};

void PluginRunner::processIq(const float* interleaved, std::size_t frames, std::size_t backlogFrames, std::size_t ringFrames) {
    processIqNow(interleaved, frames, backlogFrames, ringFrames);
    if (g_iqSettle.load(std::memory_order_relaxed)) { (void)settleIqWorkersForTest(5000); }
}

void PluginRunner::processIqNow(const float* interleaved, std::size_t frames, std::size_t backlogFrames, std::size_t ringFrames) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("process-iq");   // (what a freeze report says this thread held the runner's lock for)
    if (interleaved == nullptr || frames == 0) { return; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    // A RETUNE THAT FOUND THE LOCK BUSY lands here, between two blocks and before
    // this one's samples are handed out, so a decoder never sees half a block at
    // each centre. Before the early return below: the centre has to move even when
    // nothing is running, or the next instance would be created against the old one.
    // One atomic load when there is nothing to do.
    if (pendingCentre_.load(std::memory_order_acquire)) { applyPendingCentreLocked(); }
    // Counted whether or not anything takes these samples: the clock times
    // the STREAM, and every instance created this epoch is handed every block
    // from here on, so the count is also what each of them has received.
    if (clock_ && !rebuilding_) { clock_->addIq(frames); }   // (not while rebuild() builds outside the lock: nothing is fed)
    if (iqInstances_.empty() && iqImageCount_ == 0) { return; }
    // Same two rules as processAudio: a permanently failed instance is fed
    // nothing, and the count only moves when something was actually fed.
    bool fedAny = false;
    const std::uint64_t block = ++iqBlock_;
    std::size_t budget = 0;   // the most converted samples one conversion may hand over in this call; 0 = no conversion in use
    // An instance at the device's own rate is handed the block itself. One that is fed through a conversion only has the block copied to
    // the converter's ring here, once per conversion: the arithmetic runs on its thread, so this thread goes straight back to the radio.
    const auto toConverter = [&](IqRateFeed& feed) {
        if (feed.pushStamp == block) { return; }
        feed.pushStamp = block;
        feed.push(interleaved, frames);
        // Twice what this block can make, and never less than a few chunks: a converter that fell behind catches up over the next
        // blocks instead of handing a decoder a tenth of a second at once on the real-time thread.
        const double made = static_cast<double>(frames) * feed.outRateHz() / feed.inRateHz();
        budget = std::max(budget, std::max(4 * kIqDeliverChunk, 2 * static_cast<std::size_t>(made)));
    };
    // THE GATE: on only when the radio's ring is backlogged by kShedBacklogPercent or more (and the rate is known, so the block's duration is).
    ShedGate gate;
    gate.on = g_shedEnabled.load(std::memory_order_relaxed) && ringFrames != 0 && iqRateHz_ > 0.0 &&
              backlogFrames * 100u >= ringFrames * kShedBacklogPercent;
    if (gate.on) {
        const double blockNs = 1.0e9 * static_cast<double>(frames) / iqRateHz_;
        const std::int64_t allowNs = static_cast<std::int64_t>(blockNs * static_cast<double>(kShedSharePercent) / 100.0);
        gate.credit = &shedCreditNs_;
        gate.cap = 16 * allowNs;
        shedCreditNs_ = std::min(shedCreditNs_ + allowNs, gate.cap);
    } else {
        shedCreditNs_ = 0;   // (a later backlog starts from nothing)
    }
    const std::size_t nIq = iqInstances_.size();
    const std::size_t nAll = nIq + imageInstances_.size();
    // Not backlogged: the order it always was. Backlogged: the rotation starts where the last shedding block stopped.
    const std::size_t start = gate.on && nAll != 0 ? shedStart_ % nAll : 0;
    for (std::size_t step = 0; step < nAll; ++step) {
        const std::size_t k = (start + step) % nAll;
        const auto feedOne = [&](auto& i) {
            if (i.failed || fault::isQuarantined(i.slot)) { return; }
            if (i.feed) {
                toConverter(*i.feed);
                fedAny = true;
                return;
            }
            // ITS OWN THREAD: the block is copied into its queue. A full queue is this plugin's loss and nobody else's.
            if (i.lane) {
                if (!i.lane->push(interleaved, frames)) { i.shedFrames += frames; }
                fedAny = true;
                return;
            }
            const std::int64_t need = static_cast<std::int64_t>(i.lastNs);
            if (gate.refuses(need)) {
                i.shedFrames += frames;
                gate.refused(need, k);
                fedAny = true;   // (it was due this block: what it was not handed is counted above)
                return;
            }
            const auto t0 = ShedClock::now();
            i.api->process(i.handle, interleaved, frames);
            const std::uint64_t took = nsSince(t0);
            i.costNs += took;
            i.lastNs = took;
            gate.charge(took);
            fedAny = true;
        };
        if (k < nIq) {
            feedOne(iqInstances_[k]);
        } else if (imageInstances_[k - nIq].inputKind == CASCADE_INPUT_IQ) {
            feedOne(imageInstances_[k - nIq]);
        }
    }
    if (fedAny) { iqFed_ += frames; }
    if (budget != 0) { deliverIqLocked(block, budget, gate.on ? &gate : nullptr); }
    // The next shedding block starts with the first decoder this one had to refuse, so the same ones are not refused every time.
    if (gate.on && gate.firstShed != static_cast<std::size_t>(-1)) { shedStart_ = gate.firstShed; }
    pollIqLocked();
    pollImageTextLocked(CASCADE_INPUT_IQ);
    collectWorkersLocked();
}

std::size_t PluginRunner::deliverIqLocked(std::uint64_t block, std::size_t budget, ShedGate* gate) {
    std::size_t taken = 0;
    if (iqDeliverBuf_.empty()) { return taken; }
    const auto live = [](const auto& i) { return i.feed != nullptr && !i.failed && !fault::isQuarantined(i.slot); };
    // A SHED CONVERSION IS LEFT UNDRAINED THIS BLOCK, not dropped: its converter's ring holds what it made (and drops, counted by the converter, what it
    // cannot hold), and the next block drains it - the decoder is late, not short.
    const auto drain = [&](IqRateFeed& feed, std::size_t k) {
        if (feed.pullStamp == block) { return; }
        if (gate != nullptr) {
            // What the first decoder on this conversion cost the last time it was drained.
            std::int64_t need = 0;
            for (const IqInstance& i : iqInstances_) {
                if (i.feed.get() == &feed) { need = static_cast<std::int64_t>(i.lastNs); break; }
            }
            if (need == 0) {
                for (const ImageInstance& i : imageInstances_) {
                    if (i.feed.get() == &feed) { need = static_cast<std::int64_t>(i.lastNs); break; }
                }
            }
            if (gate->refuses(need)) {
                gate->refused(need, k);
                return;
            }
        }
        feed.pullStamp = block;
        std::size_t left = budget;
        while (left != 0) {
            const std::size_t n = feed.pull(iqDeliverBuf_.data(), std::min(left, iqDeliverBuf_.size()));
            if (n == 0) { break; }
            left -= n;
            taken += n;
            // std::complex<float> is laid out as float[2]: this is the ABI's interleaved I,Q,I,Q.
            const float* converted = reinterpret_cast<const float*>(iqDeliverBuf_.data());
            for (IqInstance& i : iqInstances_) {
                if (live(i) && i.feed.get() == &feed) {
                    if (i.lane) {
                        // (counted in the radio's own frames, which is what the log turns into milliseconds)
                        if (!i.lane->push(converted, n)) {
                            i.shedFrames += static_cast<std::uint64_t>(static_cast<double>(n) * feed.inRateHz() / feed.outRateHz());
                        }
                        continue;
                    }
                    const auto t0 = ShedClock::now();
                    i.api->process(i.handle, converted, n);
                    const std::uint64_t took = nsSince(t0);
                    i.costNs += took;
                    i.lastNs = took;
                    if (gate != nullptr) { gate->charge(took); }
                }
            }
            for (ImageInstance& i : imageInstances_) {
                if (live(i) && i.feed.get() == &feed) {
                    if (i.lane) {
                        // (counted in the radio's own frames, which is what the log turns into milliseconds)
                        if (!i.lane->push(converted, n)) {
                            i.shedFrames += static_cast<std::uint64_t>(static_cast<double>(n) * feed.inRateHz() / feed.outRateHz());
                        }
                        continue;
                    }
                    const auto t0 = ShedClock::now();
                    i.api->process(i.handle, converted, n);
                    const std::uint64_t took = nsSince(t0);
                    i.costNs += took;
                    i.lastNs = took;
                    if (gate != nullptr) { gate->charge(took); }
                }
            }
        }
    };
    const std::size_t nIq = iqInstances_.size();
    const std::size_t nAll = nIq + imageInstances_.size();
    const std::size_t start = gate != nullptr && nAll != 0 ? shedStart_ % nAll : 0;
    for (std::size_t step = 0; step < nAll; ++step) {
        const std::size_t k = (start + step) % nAll;
        if (k < nIq) {
            if (live(iqInstances_[k])) { drain(*iqInstances_[k].feed, k); }
        } else if (live(imageInstances_[k - nIq])) {
            drain(*imageInstances_[k - nIq].feed, k);
        }
    }
    return taken;
}

std::shared_ptr<IqRateFeed> PluginRunner::findFeedLocked(double inRateHz, double outRateHz) const {
    for (const IqInstance& i : iqInstances_) {
        if (i.feed && i.feed->inRateHz() == inRateHz && i.feed->outRateHz() == outRateHz) { return i.feed; }
    }
    for (const ImageInstance& i : imageInstances_) {
        if (i.feed && i.feed->inRateHz() == inRateHz && i.feed->outRateHz() == outRateHz) { return i.feed; }
    }
    return nullptr;
}

std::vector<PluginRunner::IqConversion> PluginRunner::iqConversions() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    std::vector<IqConversion> out;
    forEachFeedLocked([&](IqRateFeed& feed) {
        IqConversion c;
        c.inRateHz = feed.inRateHz();
        c.outRateHz = feed.outRateHz();
        c.droppedFrames = feed.droppedFrames();
        for (const IqInstance& i : iqInstances_) {
            if (i.feed.get() == &feed) { ++c.decoders; }
        }
        for (const ImageInstance& i : imageInstances_) {
            if (i.feed.get() == &feed) { ++c.decoders; }
        }
        out.push_back(c);
    });
    return out;
}

bool PluginRunner::settleIqConversionsForTest(int timeoutMs) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        bool settled = true;
        std::size_t taken = 0;
        {
            const CurrentRadioScope radioScope(radio());
            std::lock_guard<stall::TaggedMutex> lock(mutex_);
            // Caught up BEFORE the drain: whatever a caught-up converter has made is in its ring by then, so the drains take all of it.
            forEachFeedLocked([&](IqRateFeed& feed) { settled = settled && feed.caughtUp(); });
            // No more at a time than a decoder's queue is sure to hold (iq_decode_worker.cpp kMinDepthFrames), and its thread is waited
            // for before the next lot.
            taken = deliverIqLocked(++iqBlock_, 4 * kIqDeliverChunk);
            pollIqLocked();
        }
        const bool decoded = settleIqWorkersForTest(timeoutMs);
        if (settled && taken == 0) { return decoded; }
        if (std::chrono::steady_clock::now() > until) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void PluginRunner::setIqConversionsStalledForTest(bool stalled) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    forEachFeedLocked([&](IqRateFeed& feed) { feed.setStalledForTest(stalled); });
}

void PluginRunner::retune(double centreHz) {
    const CurrentRadioScope radioScope(radio());
    // TRY, never wait: see the declaration. A destroy()-time re-entry arrives here
    // with the lock dropped and takes whichever branch the DSP thread leaves it.
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        pendingCentreHz_.store(centreHz, std::memory_order_relaxed);
        pendingCentre_.store(true, std::memory_order_release);
        return;
    }
    // The lock is ours, so the DSP thread is not between its flag test and its apply:
    // a centre left pending by an EARLIER call is older than this one and must never
    // be applied after it.
    pendingCentre_.store(false, std::memory_order_relaxed);
    retuneLocked(centreHz);
    lock.unlock();
    if (g_iqSettle.load(std::memory_order_relaxed)) { (void)settleIqWorkersForTest(5000); }
}

void PluginRunner::applyPendingCentreLocked() {
    if (!pendingCentre_.exchange(false, std::memory_order_acq_rel)) { return; }
    retuneLocked(pendingCentreHz_.load(std::memory_order_relaxed));
}

void PluginRunner::retuneLocked(double centreHz) {
    if (centreHz == centreHz_) { return; }
    centreHz_ = centreHz;
    // WHAT A CONVERSION STILL HOLDS WAS RECEIVED AT THE OLD CENTRE: thrown away before any decoder hears of the new one, so none is
    // handed old samples after its retune().
    for (IqInstance& i : iqInstances_) {
        if (i.feed) { i.feed->flush(); }
    }
    for (ImageInstance& i : imageInstances_) {
        if (i.feed) { i.feed->flush(); }
    }
    for (IqInstance& i : iqInstances_) {
        if (fault::isQuarantined(i.slot)) { continue; }
        // retune is OPTIONAL in the ABI - a decoder working on the envelope
        // usually does not care - so it is null-checked at the call site,
        // which is the contract the header states.
        if (i.api->retune == nullptr) { continue; }
        // On its own thread the call is made there, in its place between the blocks.
        if (i.lane) {
            i.lane->retune(centreHz);
        } else {
            i.api->retune(i.handle, centreHz);
        }
    }
    for (ImageInstance& i : imageInstances_) {
        // Only the I/Q ones. An audio-input image decoder was created with
        // centerHz 0 by the ABI's own rule, so handing it a real RF frequency
        // now would contradict what it was told at create().
        if (i.inputKind == CASCADE_INPUT_IQ && i.api->retune != nullptr && !fault::isQuarantined(i.slot)) {
            if (i.lane) {
                i.lane->retune(centreHz);
            } else {
                i.api->retune(i.handle, centreHz);
            }
        }
    }
}

void PluginRunner::clear() {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("clear");   // (what a freeze report says this thread held the runner's lock for)
    std::unique_lock<stall::TaggedMutex> lock(mutex_);
    // The modules are about to be unloaded: a create() still running on another thread is stale for good (its stage is destroyed, never rebuilt or published).
    ++clearEpoch_;
    starting_.clear();
    destroyInstances(lock);
    // THE STREAM ENDS HERE. A new epoch with no rates says so: a plugin still
    // reading the clock (a patch-page instance, a worker thread) sees the
    // epoch move and both rates at zero rather than a count frozen mid-run.
    if (clock_) { clock_->beginEpoch(0.0, 0.0, nowUnixMs()); }
}

void PluginRunner::setStreamClock(std::shared_ptr<StreamClock> clock) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    clock_ = std::move(clock);
}

void PluginRunner::processAudioChain(float* left, float* right, std::size_t frames) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("audio-chain");   // (what a freeze report says this thread held the runner's lock for)
    if (left == nullptr || right == nullptr || frames == 0) { return; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (processors_.empty()) { return; }
    // Reserved at rebuild; only a block larger than any before grows it.
    if (chainBuf_.size() < 2u * frames) { chainBuf_.resize(2u * frames); }
    float* ilv = chainBuf_.data();
    for (std::size_t i = 0; i < frames; ++i) {
        ilv[2u * i] = left[i];
        ilv[2u * i + 1u] = right[i];
    }
    for (ProcessorInstance& p : processors_) {
        if (fault::isQuarantined(p.slot)) { continue; }   // a switched-off processor passes the audio through untouched
        p.api->process(p.handle, ilv, frames);
        // AFTER EACH ONE, so the next processor is never handed a NaN either:
        // a processor that divides by its input would turn one into a block.
        for (std::size_t i = 0; i < 2u * frames; ++i) {
            if (!std::isfinite(ilv[i])) {
                ilv[i] = 0.0f;
                ++processorNonFinite_;
            }
        }
    }
    for (std::size_t i = 0; i < frames; ++i) {
        left[i] = ilv[2u * i];
        right[i] = ilv[2u * i + 1u];
    }
}

std::vector<std::string> PluginRunner::processorTitles() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    std::vector<std::string> out;
    for (const ProcessorInstance& p : processors_) {
        out.push_back(p.title + " (" + p.name + ")");
    }
    return out;
}

std::uint64_t PluginRunner::processorNonFinite() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return processorNonFinite_;
}

void PluginRunner::destroyInstances(std::unique_lock<stall::TaggedMutex>& lock) {
    // FIRST, BEFORE ANY destroy(). An AudioInstance holds no handle of its
    // own: it borrows a decoder instance's. Dropping these after the loops
    // below would leave a borrowed pointer to a destroyed instance in the
    // vector, and the very next block on the audio thread would pull through
    // it. The events and counters go with them - they describe a set of
    // instances that no longer exists.
    audioInstances_.clear();
    playing_ = kNoAudio;
    audioEventCount_ = 0;
    audioGaps_ = 0;
    audioGapFrames_ = 0;
    audioGapsReported_ = 0;
    audioGapFramesReported_ = 0;
    // THE TRANSMIT CLAIMS GO FIRST TOO, for the same reason, and what the GUI has
    // been told about the holder goes with them: with no instance nobody wants the key.
    foldTxAskedLocked();
    txInstances_.clear();
    txHolder_ = kNoTx;
    if (txLink_) { txLink_->publishNone(TxAudioLink::nowMs()); }

    // MOVED OUT, THEN DESTROYED WITH THE LOCK DROPPED. See the declaration in
    // the header for why: a plugin's destroy() may ask the host for the time
    // or for a retune, and the tune service comes straight back into
    // PluginRunner::retune() and this same mutex_. The runner is left holding
    // nothing before the lock goes, so anything that takes it in the gap - the
    // DSP thread, or a host service re-entered by the very destroy() running
    // below - sees an empty runner, which is the truth.
    std::vector<Instance> deadAudio;
    std::vector<IqInstance> deadIq;
    std::vector<ImageInstance> deadImage;
    std::vector<ProcessorInstance> deadProc;
    deadProc.swap(processors_);
    deadAudio.swap(instances_);
    deadIq.swap(iqInstances_);
    deadImage.swap(imageInstances_);
    audioImageCount_ = 0;
    iqImageCount_ = 0;
    status_.clear();
    statusGen_.fetch_add(1, std::memory_order_release);
    audioFed_ = 0;
    iqFed_ = 0;

    lock.unlock();
    // THE DECODERS' THREADS END BEFORE ANY OF THEIR HANDLES IS DESTROYED.
    const std::vector<const DecodeWorker*> abandoned = stopWorkers(deadAudio, deadIq, deadImage);
    const auto stillInside = [&abandoned](const std::shared_ptr<DecodeWorker>& w) {
        return w && std::find(abandoned.begin(), abandoned.end(), w.get()) != abandoned.end();
    };
    // THE ORDER IS THE ABI'S: a handle is destroyed exactly once, after the
    // last call of anything else on it. An instance that failed permanently
    // kept its handle for precisely this moment.
    for (Instance& i : deadAudio) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (IqInstance& i : deadIq) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (ImageInstance& i : deadImage) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (ProcessorInstance& p : deadProc) { destroyOne(p.slot, p.key, p.api, p.handle); }
    std::vector<LastWords> last;
    takeLastWords(deadAudio, last);
    takeLastWords(deadImage, last);
    // The moved-out vectors are released here, with the lock still down: a
    // resampler's buffers are a free() and belong outside it too.
    deadAudio.clear();
    deadIq.clear();
    deadImage.clear();
    deadProc.clear();
    lock.lock();
    for (LastWords& w : last) { absorbLocked(w.name, w.partial, w.text.data(), w.text.size()); }
}

namespace {

// Moves every element of `live` whose key is `key` into `dead`, keeping the rest in order.
template <typename T>
void moveOutKey(std::vector<T>& live, const std::string& key, std::vector<T>& dead) {
    std::vector<T> keep;
    keep.reserve(live.size());
    for (T& t : live) {
        if (t.key == key) {
            dead.push_back(std::move(t));
        } else {
            keep.push_back(std::move(t));
        }
    }
    live = std::move(keep);
}

}  // namespace

void PluginRunner::removePluginLocked(const std::string& key,
                                      std::unique_lock<stall::TaggedMutex>& lock) {
    if (key.empty()) { return; }

    // THE SPEAKERS FIRST, as destroyInstances does it: an AudioInstance borrows
    // a decoder instance's handle, so it has to go before the instance does. If
    // this plugin was the one playing, that is said (the log line of the
    // takeover transition) and the demodulated audio returns; otherwise the
    // playing index is re-pointed at the same instance in the shorter vector.
    {
        std::vector<AudioInstance> keep;
        keep.reserve(audioInstances_.size());
        std::size_t newPlaying = kNoAudio;
        for (std::size_t i = 0; i < audioInstances_.size(); ++i) {
            if (audioInstances_[i].key == key) {
                if (i == playing_) {
                    noteAudioEventLocked(AudioEvent::Kind::Stopped, audioInstances_[i], nullptr);
                }
                continue;
            }
            if (i == playing_) { newPlaying = keep.size(); }
            keep.push_back(std::move(audioInstances_[i]));
        }
        audioInstances_ = std::move(keep);
        playing_ = newPlaying;
    }
    // ...AND ITS TRANSMIT CLAIM, with the holder re-pointed (or dropped) the same way.
    {
        foldTxAskedLocked();
        std::vector<TxInstance> keep;
        keep.reserve(txInstances_.size());
        std::size_t newHolder = kNoTx;
        for (std::size_t i = 0; i < txInstances_.size(); ++i) {
            if (txInstances_[i].key == key) { continue; }
            if (i == txHolder_) { newHolder = keep.size(); }
            keep.push_back(std::move(txInstances_[i]));
        }
        const bool lostHolder = txHolder_ != kNoTx && newHolder == kNoTx;
        txInstances_ = std::move(keep);
        txHolder_ = newHolder;
        if (lostHolder && txLink_) { txLink_->publishNone(TxAudioLink::nowMs()); }
    }

    // THIS PLUGIN'S INSTANCES OUT, everyone else's left exactly as they are.
    std::vector<Instance> deadAudio;
    std::vector<IqInstance> deadIq;
    std::vector<ImageInstance> deadImage;
    std::vector<ProcessorInstance> deadProc;
    moveOutKey(instances_, key, deadAudio);
    moveOutKey(iqInstances_, key, deadIq);
    moveOutKey(imageInstances_, key, deadImage);
    moveOutKey(processors_, key, deadProc);

    // ITS STATUS ROWS OUT, and the survivors' row indices follow: an instance
    // reports through the index it was created with (see Instance::statusIndex),
    // and the rows after the removed ones have moved up.
    {
        constexpr std::size_t kGone = static_cast<std::size_t>(-1);
        std::vector<std::size_t> moved(status_.size(), kGone);
        std::vector<DecoderStatus> kept;
        kept.reserve(status_.size());
        for (std::size_t i = 0; i < status_.size(); ++i) {
            if (status_[i].key == key) { continue; }
            moved[i] = kept.size();
            kept.push_back(std::move(status_[i]));
        }
        // (the counter moves with EVERY write of the rows: publishStatus() keeps its copy until it does)
        if (kept.size() != status_.size()) { statusGen_.fetch_add(1, std::memory_order_release); }
        status_ = std::move(kept);
        const auto follow = [&moved, kGone](std::size_t idx) {
            return idx < moved.size() && moved[idx] != kGone ? moved[idx] : idx;
        };
        for (Instance& i : instances_) { i.statusIndex = follow(i.statusIndex); }
        for (IqInstance& i : iqInstances_) { i.statusIndex = follow(i.statusIndex); }
        for (ImageInstance& i : imageInstances_) { i.statusIndex = follow(i.statusIndex); }
    }
    audioImageCount_ = 0;
    iqImageCount_ = 0;
    for (const ImageInstance& i : imageInstances_) {
        if (i.inputKind == CASCADE_INPUT_IQ) {
            ++iqImageCount_;
        } else {
            ++audioImageCount_;
        }
    }

    // DESTROYED WITH THE LOCK DROPPED, for the reason destroyInstances gives: a
    // plugin's destroy() may call the host back, and the host's tune service
    // comes straight back into retune() and this mutex.
    lock.unlock();
    const std::vector<const DecodeWorker*> abandoned = stopWorkers(deadAudio, deadIq, deadImage);   // as destroyInstances
    const auto stillInside = [&abandoned](const std::shared_ptr<DecodeWorker>& w) {
        return w && std::find(abandoned.begin(), abandoned.end(), w.get()) != abandoned.end();
    };
    for (Instance& i : deadAudio) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (IqInstance& i : deadIq) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (ImageInstance& i : deadImage) {
        if (!stillInside(i.worker)) { destroyOne(i.slot, i.key, i.api, i.handle); }
    }
    for (ProcessorInstance& p : deadProc) { destroyOne(p.slot, p.key, p.api, p.handle); }
    std::vector<LastWords> last;
    takeLastWords(deadAudio, last);
    takeLastWords(deadImage, last);
    deadAudio.clear();
    deadIq.clear();
    deadImage.clear();
    deadProc.clear();
    lock.lock();
    for (LastWords& w : last) { absorbLocked(w.name, w.partial, w.text.data(), w.text.size()); }
}

void PluginRunner::processAudio(const float* mono, std::size_t frames) {
    processAudioNow(mono, frames);
    if (g_iqSettle.load(std::memory_order_relaxed)) { (void)settleIqWorkersForTest(5000); }
}

void PluginRunner::processAudioNow(const float* mono, std::size_t frames) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("process-audio");   // (what a freeze report says this thread held the runner's lock for)
    if (mono == nullptr || frames == 0) { return; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (clock_ && !rebuilding_) { clock_->addAudio(frames); }  // see processIq
    if (instances_.empty() && audioImageCount_ == 0) { return; }
    // NOTHING IS HANDED TO AN INSTANCE THAT HAS FAILED PERMANENTLY, and the
    // frame count is only raised if something actually took the samples. The
    // count exists to separate "it was never fed" from "it was fed and found
    // nothing", so a number that climbed while every decoder was dead would
    // answer that question with the wrong one of the two.
    bool fedAny = false;
    for (Instance& i : instances_) {
        if (i.failed || fault::isQuarantined(i.slot)) { continue; }
        fedAny = feedAudioLocked(i, mono, frames) || fedAny;
    }
    for (ImageInstance& i : imageInstances_) {
        if (i.failed || i.inputKind != CASCADE_INPUT_AUDIO || fault::isQuarantined(i.slot)) { continue; }
        fedAny = feedAudioLocked(i, mono, frames) || fedAny;
    }
    if (fedAny) { audioFed_ += frames; }
    pollLocked();
    pollImageTextLocked(CASCADE_INPUT_AUDIO);
    collectWorkersLocked();
}

// One block to one audio-input decoder: copied into its own thread's queue, or (a plugin that stays inline) handed to it here.
// false: its queue is full and the block was not taken - that decoder's loss, counted, and nobody else's.
template <class Inst>
bool PluginRunner::feedAudioLocked(Inst& i, const float* mono, std::size_t frames) {
    const float* samples = mono;
    std::size_t n = frames;
    if (i.resample.resampler) {
        n = resampleBlock(i.resample, mono, frames);
        samples = i.resample.out.data();
        if (n == 0) { return true; }
    }
    if (i.lane) {
        if (i.lane->push(samples, n)) { return true; }
        i.shedFrames += frames;
        return false;
    }
    i.api->process(i.handle, samples, n);
    return true;
}

// ---------------------------------------------------------------------------
// The plugin audio path
// ---------------------------------------------------------------------------

void PluginRunner::noteAudioEventLocked(AudioEvent::Kind kind, const AudioInstance& a,
                                        const AudioInstance* holder) {
    // DROPPED RATHER THAN QUEUED WITHOUT BOUND. This array is written by the
    // audio thread and emptied by the GUI thread; a GUI that has stopped
    // draining (minimised, modal) must not make the audio path grow anything.
    // Eight transitions between two drains is already a plugin flapping.
    if (audioEventCount_ >= kMaxAudioEvents) { return; }
    AudioEvent& e = audioEvents_[audioEventCount_++];
    e = AudioEvent{};
    e.kind = kind;
    std::snprintf(e.name, sizeof e.name, "%s", a.name.c_str());
    if (holder != nullptr) {
        std::snprintf(e.holder, sizeof e.holder, "%s", holder->name.c_str());
    }
    e.rateHz = a.rateHz;
    e.channels = a.channels;
    e.sinkRateHz = static_cast<std::uint32_t>(audioRateHz_);
}

void PluginRunner::pullAudioLocked(AudioInstance& a, float* left, float* right,
                                   std::size_t frames) {
    // TOP UP FIRST, THEN SERVE. The plugin's clock is not the sink's, so a
    // resampler hands back a variable number of samples per call while the
    // block below needs an exact count; the FIFO is what absorbs the
    // difference. Only the shortfall is asked for, so the buffer never runs
    // ahead and the plugin's own latency is not added to.
    if (fault::isQuarantined(a.slot)) { a.stopped = true; }
    const std::size_t have = a.fifoL.size() - a.fifoHead;
    if (have < frames && !a.stopped) {
        const std::size_t shortfall = frames - have;
        std::size_t needIn = shortfall;
        if (a.rsL) {
            // Ceiling plus two: a polyphase resampler's output count per block
            // depends on its stream phase, so asking for the exact ratio can
            // come up one sample short and charge a gap for arithmetic.
            needIn = static_cast<std::size_t>(
                         std::ceil(static_cast<double>(shortfall) *
                                   static_cast<double>(a.rateHz) / audioRateHz_)) +
                     2u;
        }
        if (a.pullBuf.size() < needIn * a.channels) { a.pullBuf.resize(needIn * a.channels); }
        const std::int32_t got = a.lane ? a.lane->readAudio(a.pullBuf.data(), needIn) : a.api->pull(a.handle, a.pullBuf.data(), needIn);
        if (got < 0) {
            // The ABI's "stopped producing for good": never pulled again, and
            // whatever is still in the FIFO is played out below rather than
            // cut off mid-word.
            a.stopped = true;
        } else if (got > 0) {
            std::size_t n = static_cast<std::size_t>(got);
            if (n > needIn) { n = needIn; }  // a plugin that overstated itself
            if (a.inL.size() < n) {
                a.inL.resize(n);
                a.inR.resize(n);
            }
            if (a.channels == 2u) {
                for (std::size_t i = 0; i < n; ++i) {
                    a.inL[i] = a.pullBuf[2 * i];
                    a.inR[i] = a.pullBuf[2 * i + 1];
                }
            } else {
                // MONO GOES TO BOTH EARS, not to one. Halving it into a centre
                // image would make every mono service quieter than every
                // stereo one, which is the sort of difference a user blames on
                // the plugin.
                for (std::size_t i = 0; i < n; ++i) {
                    a.inL[i] = a.pullBuf[i];
                    a.inR[i] = a.pullBuf[i];
                }
            }

            // Compact before appending: the head is consumed audio, and an
            // index that only ever grows would walk the buffer off its
            // reserve. The tail being moved is always less than one block.
            if (a.fifoHead != 0) {
                a.fifoL.erase(a.fifoL.begin(),
                              a.fifoL.begin() + static_cast<std::ptrdiff_t>(a.fifoHead));
                a.fifoR.erase(a.fifoR.begin(),
                              a.fifoR.begin() + static_cast<std::ptrdiff_t>(a.fifoHead));
                a.fifoHead = 0;
            }
            const std::size_t base = a.fifoL.size();
            const std::size_t room = a.rsL ? a.rsL->maxOut(n) : n;
            a.fifoL.resize(base + room);
            a.fifoR.resize(base + room);
            std::size_t produced = n;
            if (a.rsL) {
                const std::size_t kL =
                    a.rsL->process(a.inL.data(), n, a.fifoL.data() + base, room);
                const std::size_t kR =
                    a.rsR->process(a.inR.data(), n, a.fifoR.data() + base, room);
                produced = std::min(kL, kR);
            } else {
                std::memcpy(a.fifoL.data() + base, a.inL.data(), n * sizeof(float));
                std::memcpy(a.fifoR.data() + base, a.inR.data(), n * sizeof(float));
            }
            a.fifoL.resize(base + produced);
            a.fifoR.resize(base + produced);
        }
    }

    const std::size_t avail = a.fifoL.size() - a.fifoHead;
    const std::size_t take = std::min(avail, frames);
    if (take != 0) {
        std::memcpy(left, a.fifoL.data() + a.fifoHead, take * sizeof(float));
        std::memcpy(right, a.fifoR.data() + a.fifoHead, take * sizeof(float));
        a.fifoHead += take;
    }
    if (take < frames) {
        // A GAP, NOT AN END. The plugin is still the thing playing; it simply
        // had nothing this block. Silence for the shortfall and a counter, so
        // "the DAB audio keeps breaking up" is a number somebody can read
        // rather than a description.
        std::fill(left + take, left + frames, 0.0f);
        std::fill(right + take, right + frames, 0.0f);
        ++audioGaps_;
        audioGapFrames_ += frames - take;
    }
    if (a.fifoHead == a.fifoL.size()) {
        a.fifoL.clear();
        a.fifoR.clear();
        a.fifoHead = 0;
    }
}

bool PluginRunner::pullPluginAudio(float* left, float* right, std::size_t frames) {
    const CurrentRadioScope radioScope(radio());
    if (left == nullptr || right == nullptr || frames == 0) { return false; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (audioInstances_.empty()) { return false; }

    // EVERY INSTANCE IS ASKED EVERY BLOCK, including ones not being pulled
    // from. That is how a second plugin gets the speakers after the first lets
    // go - and active() is defined as a read of state the plugin has already
    // decided, so asking costs nothing.
    std::size_t want = kNoAudio;
    for (std::size_t i = 0; i < audioInstances_.size(); ++i) {
        AudioInstance& a = audioInstances_[i];
        if (!a.stopped && fault::isQuarantined(a.slot)) { a.stopped = true; }   // switched off: it stops producing, as the ABI's negative pull
        if (a.stopped) { continue; }
        // (one on the plugin's own thread: active() and pull() are made there, and what they gave is read here)
        // (an audio-input decoder's sound is made 100 ms ahead: when it stops asking, what is queued is still played, or the end of every
        // transmission would be cut off)
        const bool wants = a.lane ? a.lane->audioActive() || (i == playing_ && a.lane->monoInput() && a.lane->audioAsked() && a.lane->audioQueued() > 0)
                                  : a.api->active(a.handle) != 0;
        if (!wants) {
            if (a.lane) { a.lane->holdAudio(false); }
            a.contentionLogged = false;
            continue;
        }
        if (want == kNoAudio) {
            want = i;
            continue;
        }
        // FIRST WINS, in load order, and the loser is told once. Deciding it
        // by load order rather than by whichever asked most recently is what
        // keeps the speaker from being handed back and forth every block when
        // two decoders are both running.
        if (!a.contentionLogged) {
            a.contentionLogged = true;
            noteAudioEventLocked(AudioEvent::Kind::Contended, a, &audioInstances_[want]);
        }
    }

    // A HOLDER ON ITS OWN THREAD IS FIRST TOLD SO, and takes the speakers once its pull() has been asked there: until then they stay
    // where they are, rather than start with a gap the thread's turn would put there.
    for (std::size_t i = 0; i < audioInstances_.size(); ++i) {
        if (audioInstances_[i].lane) { audioInstances_[i].lane->holdAudio(i == want); }
    }
    if (want != kNoAudio && want != playing_ && audioInstances_[want].lane && !audioInstances_[want].lane->audioAsked()) { want = kNoAudio; }

    if (want != playing_) {
        if (playing_ != kNoAudio) {
            noteAudioEventLocked(AudioEvent::Kind::Stopped, audioInstances_[playing_], nullptr);
        }
        if (want != kNoAudio) {
            // Start from empty: whatever is in the FIFO is from the last time
            // this plugin played, and playing it now would put a fragment of
            // an old programme in front of the new one.
            AudioInstance& a = audioInstances_[want];
            a.fifoL.clear();
            a.fifoR.clear();
            a.fifoHead = 0;
            if (a.rsL) {
                a.rsL->reset();
                a.rsR->reset();
            }
            noteAudioEventLocked(AudioEvent::Kind::Started, a, nullptr);
        }
        playing_ = want;
    }

    if (playing_ == kNoAudio) { return false; }
    AudioInstance& a = audioInstances_[playing_];
    // A plugin that gave up with an empty FIFO hands the speakers back in this
    // same block rather than after one of silence: there is nothing of its to
    // play out, so there is nothing to wait for.
    if (a.stopped && a.fifoL.size() == a.fifoHead) {
        noteAudioEventLocked(AudioEvent::Kind::Stopped, a, nullptr);
        playing_ = kNoAudio;
        return false;
    }
    pullAudioLocked(a, left, right, frames);
    return true;
}

std::string PluginRunner::playingPlugin() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (playing_ == kNoAudio) { return std::string(); }
    return audioInstances_[playing_].name;
}

std::string PluginRunner::playingPluginKey() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (playing_ == kNoAudio) { return std::string(); }
    return audioInstances_[playing_].key;
}

std::uint64_t PluginRunner::audioGaps() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return audioGaps_;
}

std::uint64_t PluginRunner::audioGapFrames() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return audioGapFrames_;
}

bool PluginRunner::audioPathSnapshot(std::uint64_t& gaps, std::uint64_t& gapFrames, char* playing,
                                     std::size_t cap) const {
    bool any = false;
    {
        std::lock_guard<stall::TaggedMutex> lock(mutex_);
        gaps = audioGaps_;
        gapFrames = audioGapFrames_;
        any = playing_ != kNoAudio;
        if (playing != nullptr && cap > 0) {
            playing[0] = '\0';
            if (any) {
                // A copy of bytes, no formatting and no allocation: the cut
                // onto a whole character is made after the lock is let go.
                const std::string& n = audioInstances_[playing_].name;
                const std::size_t k = std::min(n.size(), cap - 1);
                std::memcpy(playing, n.data(), k);
                playing[k] = '\0';
            }
        }
    }
    if (playing != nullptr && cap > 0) {
        const std::size_t len = std::strlen(playing);
        playing[utf8Floor(playing, len)] = '\0';
    }
    return any;
}

void PluginRunner::setPlayingForTest(const std::string& name, std::uint64_t gaps, std::uint64_t gapFrames) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    audioGaps_ = gaps;
    audioGapFrames_ = gapFrames;
    audioInstances_.clear();
    playing_ = kNoAudio;
    if (name.empty()) { return; }
    AudioInstance a;
    a.name = name;
    a.key = name;
    a.stopped = true;
    audioInstances_.push_back(std::move(a));
    playing_ = 0;
}

// ---------------------------------------------------------------------------
// The plugin transmit path
// ---------------------------------------------------------------------------

void PluginRunner::setTxLink(std::shared_ptr<TxAudioLink> link) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    txLink_ = std::move(link);
}

void PluginRunner::setTxGranted(std::vector<std::string> keys) {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    txGranted_ = std::move(keys);
    // A GRANT TAKEN BACK TAKES THE HOLDER WITH IT AT ONCE, not at the next audio block: the
    // GUI thread reads who holds the transmitter every frame, and a holder it was told about
    // a block ago must not outlive the permission it was holding by.
    if (txHolder_ != kNoTx && txHolder_ < txInstances_.size() &&
        std::find(txGranted_.begin(), txGranted_.end(), txInstances_[txHolder_].key) ==
            txGranted_.end()) {
        txHolder_ = kNoTx;
        if (txLink_) { txLink_->publishNone(TxAudioLink::nowMs()); }
    }
}

void PluginRunner::setTxKeyed(bool keyed) {
    // UNDER THE LOCK, which is the point. pollTxAudio holds it for the whole of a block
    // including the pull(), so once this returns false no pull is in flight and none
    // will start: the caller can then empty the ring knowing nothing is still arriving.
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (txLink_) { txLink_->setKeyed(keyed); }
}

void PluginRunner::pollTxAudio() {
    const CurrentRadioScope radioScope(radio());
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    pollTxAudioLocked();
}

void PluginRunner::pollTxAudioLocked() {
    if (txInstances_.empty() || !txLink_) { return; }
    const std::int64_t now = TxAudioLink::nowMs();
    const auto granted = [this](const TxInstance& t) {
        return std::find(txGranted_.begin(), txGranted_.end(), t.key) != txGranted_.end();
    };

    // EVERY INSTANCE IS ASKED active() EVERY BLOCK, granted or not, keyed or not. That
    // is how a plugin comes to have ASKED (and so to be offered the grant), and how a
    // second plugin gets the transmitter after the first lets go. active() is defined
    // as a read of state the plugin has already decided, so asking costs nothing and
    // puts nothing on the air.
    for (TxInstance& t : txInstances_) {
        // A plugin that was switched off stops here, as if its pull() had said "stopped for good": it never holds the transmitter again
        // this session, and the key it held goes up with it (the GUI thread unkeys when the link says nobody wants it).
        if (!t.stopped && fault::isQuarantined(t.slot)) { t.stopped = true; }
        if (t.stopped) {
            t.active = false;
            continue;
        }
        t.active = t.api->active(t.handle) != 0;
        if (t.active) { t.asked = true; }
    }

    // WHO HOLDS THE TRANSMITTER. Decided afresh while the key is open - the first
    // plugin in load order that is granted and wants it, so two asking at once is
    // settled by load order and not by which block the question was asked in - and
    // STICKY while it is closed on one: a second plugin that starts wanting the key in
    // the middle of a transmission waits for the next one.
    const bool keyed = txLink_->keyed();
    if (!keyed) {
        txHolder_ = kNoTx;
        for (std::size_t i = 0; i < txInstances_.size(); ++i) {
            const TxInstance& t = txInstances_[i];
            if (!t.stopped && t.active && granted(t)) {
                txHolder_ = i;
                break;
            }
        }
    } else if (txHolder_ != kNoTx && txInstances_[txHolder_].stopped) {
        // A holder that has stopped for good stops holding at once. (One whose grant is taken
        // back is dropped by setTxGranted, under this same lock, before any block can see it.)
        txHolder_ = kNoTx;
    }

    if (txHolder_ == kNoTx) {
        txLink_->publishNone(now);
        return;
    }
    TxInstance& h = txInstances_[txHolder_];
    txLink_->publishActive(h.active, now);

    // PULL ONLY WHILE KEYED FOR THIS PLUGIN AND IT WANTS THE KEY. Being the holder IS having
    // the grant (a holder is chosen among the granted, and dropped the moment the grant goes);
    // being keyed is the host's decision, and wanting the key is the plugin's. With active()
    // zero the host stops asking and lets the ring play out.
    if (!keyed || !h.active) { return; }
    const std::size_t fill = txLink_->backlog();
    if (fill >= TxAudioLink::kLeadFrames) { return; }
    const std::size_t ask = std::min(TxAudioLink::kLeadFrames - fill, TxAudioLink::kMaxPullFrames);
    if (txPullBuf_.size() < ask) { return; }  // not reserved: never grow on this thread
    const std::int32_t got = h.api->pull(h.handle, txPullBuf_.data(), ask);
    if (got < 0) {
        // The ABI's "stopped for good": never pulled or asked again, and nothing queued
        // is worth sending. The link says nobody wants the key; the GUI thread unkeys.
        h.stopped = true;
        h.active = false;
        txHolder_ = kNoTx;
        txLink_->publishNone(now);
        return;
    }
    if (got > 0) {
        std::size_t n = static_cast<std::size_t>(got);
        if (n > ask) { n = ask; }  // a plugin that overstated itself
        txLink_->write(txPullBuf_.data(), n);
    }
}

void PluginRunner::foldTxAskedLocked() {
    for (const TxInstance& t : txInstances_) {
        if (!t.asked) { continue; }
        if (std::find(txAsked_.begin(), txAsked_.end(), t.key) == txAsked_.end()) {
            txAsked_.push_back(t.key);
        }
    }
}

PluginRunner::TxPluginState PluginRunner::txState(const std::string& pluginKey) const {
    TxPluginState s;
    if (pluginKey.empty()) { return s; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    s.asked = std::find(txAsked_.begin(), txAsked_.end(), pluginKey) != txAsked_.end();
    for (std::size_t i = 0; i < txInstances_.size(); ++i) {
        const TxInstance& t = txInstances_[i];
        if (t.key != pluginKey) { continue; }
        s.declared = true;
        s.name = t.name;
        s.asked = s.asked || t.asked;
        s.stopped = t.stopped;
        s.holder = (i == txHolder_);
        const bool isGranted =
            std::find(txGranted_.begin(), txGranted_.end(), t.key) != txGranted_.end();
        s.waiting = isGranted && t.active && !s.holder && txHolder_ != kNoTx;
        break;
    }
    return s;
}

std::uint32_t PluginRunner::txBits(const std::string& pluginKey) const {
    if (pluginKey.empty()) { return 0u; }
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return txBitsLocked(pluginKey);
}

std::uint32_t PluginRunner::txBitsLocked(const std::string& pluginKey) const {
    std::uint32_t bits = 0u;
    if (std::find(txAsked_.begin(), txAsked_.end(), pluginKey) != txAsked_.end()) { bits |= kTxAsked; }
    for (std::size_t i = 0; i < txInstances_.size(); ++i) {
        const TxInstance& t = txInstances_[i];
        if (t.key != pluginKey) { continue; }
        bits |= kTxDeclared;
        if (t.asked) { bits |= kTxAsked; }
        if (t.stopped) { bits |= kTxStopped; }
        const bool holder = (i == txHolder_);
        if (holder) { bits |= kTxHolder; }
        const bool isGranted = std::find(txGranted_.begin(), txGranted_.end(), t.key) != txGranted_.end();
        if (isGranted && t.active && !holder && txHolder_ != kNoTx) { bits |= kTxWaiting; }
        break;
    }
    return bits;
}

bool PluginRunner::txHolderKeyInto(std::string& out) const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    if (txHolder_ == kNoTx) {
        out.clear();
        return false;
    }
    out.assign(txInstances_[txHolder_].key);
    return true;
}

std::vector<std::string> PluginRunner::txAskers() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    std::vector<std::string> out = txAsked_;
    for (const TxInstance& t : txInstances_) {
        if (t.asked && std::find(out.begin(), out.end(), t.key) == out.end()) {
            out.push_back(t.key);
        }
    }
    return out;
}

std::string PluginRunner::txHolderName() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return txHolder_ == kNoTx ? std::string() : txInstances_[txHolder_].name;
}

std::string PluginRunner::txHolderKey() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return txHolder_ == kNoTx ? std::string() : txInstances_[txHolder_].key;
}

std::string PluginRunner::txFirstGrantedName() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    for (const TxInstance& t : txInstances_) {
        if (std::find(txGranted_.begin(), txGranted_.end(), t.key) != txGranted_.end()) {
            return t.name;
        }
    }
    return std::string();
}

void PluginRunner::pollAudioDiagnostics() {
    // COPIED OUT UNDER THE LOCK, WRITTEN OUT WITHOUT IT. diagLogf takes a
    // mutex and writes a file; holding this lock across that would put the
    // audio thread behind a disk write at exactly the moment it is asking for
    // the next block.
    std::array<AudioEvent, kMaxAudioEvents> events{};
    std::size_t count = 0;
    std::uint64_t gaps = 0;
    std::uint64_t gapFrames = 0;
    double sinkRate = 0.0;
    std::string playing;
    // THE I/Q CONVERSIONS THAT LOST SAMPLES, at most one line each in ten seconds: a decoder that lost some looks exactly like one on
    // a bad signal, and this line is what tells them apart.
    struct IqLoss {
        double inHz = 0.0;
        double outHz = 0.0;
        std::uint64_t frames = 0;
    };
    std::vector<IqLoss> iqLosses;
    struct ShedLoss {
        std::string name;
        double ms = 0.0;        // of the radio's stream it was not handed
        bool queued = false;    // its own queue was full (a decoder on its own thread), not the DSP thread behind
    };
    std::vector<ShedLoss> shedLosses;
    {
        std::lock_guard<stall::TaggedMutex> lock(mutex_);
        const auto at = std::chrono::steady_clock::now();
        if (at - iqDigestAt_ >= std::chrono::seconds(10)) {
            // Instance by instance, with nothing allocated on the frames that have no news: a shared conversion is up to date once its
            // first reader has been looked at, so it is said once.
            const auto note = [&](const std::shared_ptr<IqRateFeed>& feed) {
                if (feed && feed->droppedFrames() > feed->droppedReported) {
                    iqLosses.push_back({feed->inRateHz(), feed->outRateHz(), feed->droppedFrames() - feed->droppedReported});
                    feed->droppedReported = feed->droppedFrames();
                    iqDigestAt_ = at;
                }
            };
            for (const IqInstance& i : iqInstances_) { note(i.feed); }
            for (const ImageInstance& i : imageInstances_) { note(i.feed); }
            // THE DECODERS THAT WENT SHORT (a queue that was full, or processIq's shedding of an inline one): each one that missed blocks since the
            // last time, in milliseconds of the radio's stream.
            const auto noteShed = [&](auto& i, double rateHz) {
                if (i.shedFrames <= i.shedReported || rateHz <= 0.0) { return; }
                shedLosses.push_back({i.name, 1000.0 * static_cast<double>(i.shedFrames - i.shedReported) / rateHz, i.lane != nullptr});
                i.shedReported = i.shedFrames;
                iqDigestAt_ = at;
            };
            for (Instance& i : instances_) { noteShed(i, audioRateHz_); }
            for (IqInstance& i : iqInstances_) { noteShed(i, iqRateHz_); }
            for (ImageInstance& i : imageInstances_) { noteShed(i, i.inputKind == CASCADE_INPUT_IQ ? iqRateHz_ : audioRateHz_); }
        }
        events = audioEvents_;
        count = audioEventCount_;
        audioEventCount_ = 0;
        gaps = audioGaps_;
        gapFrames = audioGapFrames_;
        sinkRate = audioRateHz_;
        if (playing_ != kNoAudio) { playing = audioInstances_[playing_].name; }
    }

    for (const IqLoss& l : iqLosses) {
        diagLogf("iq-convert: the %s to %s conversion could not keep up: %llu samples were not converted, so the decoders it feeds "
                 "missed them (the radio's own samples were not affected)",
                 msps(l.inHz).c_str(), msps(l.outHz).c_str(), static_cast<unsigned long long>(l.frames));
    }

    // At most four decoders by name, then a count: a machine this far behind has many.
    for (std::size_t k = 0; k < shedLosses.size() && k < 4u; ++k) {
        diagLogf("iq-shed: %.60s was not handed %.0f ms of the stream: %s, so the radio's own samples were kept", shedLosses[k].name.c_str(),
                 shedLosses[k].ms, shedLosses[k].queued ? "it was still working on earlier blocks" : "the DSP thread was behind");
    }
    if (shedLosses.size() > 4u) {
        diagLogf("iq-shed: and %zu more decoders missed some of the stream for the same reason", shedLosses.size() - 4u);
    }

    for (std::size_t i = 0; i < count; ++i) {
        const AudioEvent& e = events[i];
        const char* chans = e.channels == 2u ? "stereo" : "mono";
        switch (e.kind) {
            case AudioEvent::Kind::Started:
                if (e.rateHz == e.sinkRateHz) {
                    diagLogf("audio: %s is playing (%u Hz %s, no resampling needed)", e.name,
                             static_cast<unsigned>(e.rateHz), chans);
                } else {
                    diagLogf("audio: %s is playing (%u Hz %s, resampled to %u)", e.name,
                             static_cast<unsigned>(e.rateHz), chans,
                             static_cast<unsigned>(e.sinkRateHz));
                }
                break;
            case AudioEvent::Kind::Stopped:
                diagLogf("audio: %s stopped; demodulated audio returns", e.name);
                break;
            case AudioEvent::Kind::Contended:
                diagLogf("audio: %s also wants the speakers; %s has them and keeps them",
                         e.name, e.holder);
                break;
        }
    }

    // The gap digest, once a minute and silent unless something actually
    // broke up - the sibling of the sink's own starvation line, and the same
    // "quiet unless it has news" posture. The clock starts at the first call
    // rather than at construction, so a runner nobody drains never reports a
    // minute that did not happen.
    const auto now = std::chrono::steady_clock::now();
    if (audioDigestAt_.time_since_epoch().count() == 0) {
        audioDigestAt_ = now;
        audioGapsReported_ = gaps;
        audioGapFramesReported_ = gapFrames;
        return;
    }
    if (now - audioDigestAt_ < std::chrono::seconds(60)) { return; }
    if (gaps > audioGapsReported_ && sinkRate > 0.0) {
        const double silentMs =
            1000.0 * static_cast<double>(gapFrames - audioGapFramesReported_) / sinkRate;
        diagLogf("audio: plugin audio (%s) came up short in %llu blocks in the last minute "
                 "(%.0f ms of silence)",
                 playing.empty() ? "none playing now" : playing.c_str(),
                 static_cast<unsigned long long>(gaps - audioGapsReported_), silentMs);
    }
    audioGapsReported_ = gaps;
    audioGapFramesReported_ = gapFrames;
    audioDigestAt_ = now;
}

void PluginRunner::absorbLocked(const std::string& name, std::string& partial,
                                const char* data, std::size_t bytes) {
    partial.append(data, bytes);

    // '\n' separates lines and no NUL is written, so split here and keep any
    // tail for the next poll rather than emitting a half-line the user would
    // see flicker and change.
    std::size_t start = 0;
    for (;;) {
        const std::size_t nl = partial.find('\n', start);
        if (nl == std::string::npos) { break; }
        if (nl > start) { pending_.push_back({name, partial.substr(start, nl - start)}); }
        start = nl + 1;
    }
    partial.erase(0, start);

    // A decoder that never emits a newline must not grow this without bound.
    // Flush what it has as one line and carry on.
    if (partial.size() > 4096) {
        pending_.push_back({name, partial});
        partial.clear();
    }
    while (pending_.size() > kMaxPendingLines) { pending_.pop_front(); }
}

void PluginRunner::failLocked(std::size_t statusIndex, const std::string& name, const fault::Slot* slot) {
    const std::string sentence = (slot != nullptr && fault::isQuarantined(slot)) ? quarantineSentence(name, slot) : failureSentence(name);

    // The row this instance was created with. The index cannot go stale -
    // status_ is only ever emptied together with the instance vectors - but it
    // is bounds-checked anyway, because the cost of the check is nothing and
    // the cost of being wrong is a failure sentence written into a different
    // module's row, blaming a plugin that is working perfectly well.
    if (statusIndex < status_.size()) {
        status_[statusIndex].reason = DecoderIdleReason::PollFailed;
        status_[statusIndex].detail = sentence;
        statusGen_.fetch_add(1, std::memory_order_release);
    }

    // AND SAID OUT LOUD, ONCE, in the decoder log - the same place the
    // decoder's own text goes, for the same reason image decoders report
    // their progress there: a failure that only tints a chip on a panel is a
    // failure nobody reads. This allocates on the real-time path, which is the
    // trade absorbLocked already makes for every decoded line, and here it is
    // paid exactly once per instance rather than once per line.
    pending_.push_back({name, sentence});
    while (pending_.size() > kMaxPendingLines) { pending_.pop_front(); }
}

void PluginRunner::pollLocked() {
    for (Instance& i : instances_) {
        // A DECODER THAT HAS FAILED PERMANENTLY IS NEVER ASKED AGAIN. The
        // negative return below is the ABI saying so, and this loop used to
        // read it as "nothing pending" - which left the runner polling and
        // feeding a dead instance for the rest of the session while every
        // panel went on describing it as decoding.
        if (i.failed || i.lane) { continue; }   // (one on its own thread is polled there)
        // Bounded - see kMaxPollsPerBlock. The rest waits for the next block.
        for (int k = 0; k < kMaxPollsPerBlock; ++k) {
            const int32_t n = calls::pollText(i.slot, i.api, i.handle, pollBuf_.data(), pollBuf_.size());
            if (n < 0) {  // failed for good (or switched off: the guard answers the same)
                i.failed = true;
                failLocked(i.statusIndex, i.name, i.slot);
                break;
            }
            if (n == 0) { break; }  // nothing pending, the ordinary case
            const std::size_t got =
                std::min(static_cast<std::size_t>(n), pollBuf_.size());
            absorbLocked(i.name, i.partial, pollBuf_.data(), got);
        }
    }
}

void PluginRunner::pollIqLocked() {
    for (IqInstance& i : iqInstances_) {
        // Same rule as pollLocked: negative is permanent failure, not silence.
        if (i.failed || i.lane) { continue; }   // (one on its own thread is polled there)
        // And the same bound (kMaxPollsPerBlock).
        for (int k = 0; k < kMaxPollsPerBlock; ++k) {
            const int32_t n = calls::pollText(i.slot, i.api, i.handle, pollBuf_.data(), pollBuf_.size());
            if (n < 0) {
                i.failed = true;
                failLocked(i.statusIndex, i.name, i.slot);
                break;
            }
            if (n == 0) { break; }
            const std::size_t got =
                std::min(static_cast<std::size_t>(n), pollBuf_.size());
            absorbLocked(i.name, i.partial, pollBuf_.data(), got);
        }
    }
}

void PluginRunner::pollImageTextLocked(std::uint32_t inputKind) {
    for (ImageInstance& i : imageInstances_) {
        // Same rule again, and it stops the pictures as well as the text: the
        // flag is one per instance because a permanent failure is a property
        // of the decoder, not of the call that happened to report it.
        if (i.failed || i.lane || i.inputKind != inputKind) { continue; }
        // And the same bound (kMaxPollsPerBlock).
        for (int k = 0; k < kMaxPollsPerBlock; ++k) {
            const int32_t n = calls::pollText(i.slot, i.api, i.handle, pollBuf_.data(), pollBuf_.size());
            if (n < 0) {
                i.failed = true;
                failLocked(i.statusIndex, i.name, i.slot);
                break;
            }
            if (n == 0) { break; }
            const std::size_t got =
                std::min(static_cast<std::size_t>(n), pollBuf_.size());
            absorbLocked(i.name, i.partial, pollBuf_.data(), got);
        }
    }
}

void PluginRunner::pollImages(std::vector<HostImage>& out) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("poll-images");   // (what a freeze report says this thread held the runner's lock for)
    // TRY, NEVER WAIT (freeze diagnosis P1): the window calls this every frame, and the lock is held across every I/Q decoder's process() and every other poll. A frame
    // that finds it taken keeps the pictures it has (`out` is left exactly as it stands, which is what "the last picture stands" below already means) and asks again next
    // frame.
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) { return; }
    // A REBUILD IS IN PROGRESS (review of fix/freezes, finding 6): its creates run with the lock dropped and the runner is empty meanwhile, so the walk below would find no image
    // instances, take that for "every plugin has gone" and blank the pictures the window holds - for as long as the slowest create(). The pictures stand until the new set
    // is published; the entries are then matched by name as for any change of the set.
    if (rebuilding_) { return; }

    // Re-seed `out` whenever the instance set changed under it - a rescan, a
    // source switch, a plugin woken or put to sleep. Comparing the NAMES rather
    // than just the count is what makes a swap of one plugin for another
    // impossible to miss: the count alone would leave the new decoder's picture
    // labelled with the old plugin's name.
    //
    // AN ENTRY THAT SURVIVES THE CHANGE KEEPS ITS PICTURE (0.99.73). Re-seeding
    // every slot from empty was harmless while the set changed only wholesale,
    // but a plugin woken or put to sleep changes it under every OTHER plugin's
    // picture, and a decoder offers a picture only when it changes: the one
    // already received would never be offered again, and a window showing it
    // would go blank. So the entries are matched by name and carried over; only
    // a name with no entry yet starts empty, and a plugin that has gone loses
    // its entry (its picture is part of the instance that made it).
    bool shapeChanged = out.size() != imageInstances_.size();
    for (std::size_t i = 0; !shapeChanged && i < imageInstances_.size(); ++i) {
        if (out[i].plugin != imageInstances_[i].name) { shapeChanged = true; }
    }
    if (shapeChanged) {
        std::vector<HostImage> next(imageInstances_.size());
        std::vector<bool> taken(out.size(), false);
        for (std::size_t i = 0; i < imageInstances_.size(); ++i) {
            for (std::size_t k = 0; k < out.size(); ++k) {
                if (!taken[k] && out[k].plugin == imageInstances_[i].name) {
                    taken[k] = true;
                    next[i] = std::move(out[k]);
                    break;
                }
            }
            next[i].plugin = imageInstances_[i].name;
        }
        out = std::move(next);
    }

    // THE ONES ON THEIR OWN THREAD ARE ASKED AFTER THIS LOCK IS DOWN: holding their thread back can take as long as the block it is on,
    // and the DSP thread must not stand behind that.
    struct Queued {
        std::size_t index;
        std::shared_ptr<DecodeWorker> worker;
        std::shared_ptr<DecodeLane> lane;
        const CascadeImageDecoderApi* api;
        void* handle;
        fault::Slot* slot;
    };
    std::vector<Queued> queued;
    for (std::size_t i = 0; i < imageInstances_.size(); ++i) {
        ImageInstance& ii = imageInstances_[i];
        out[i].interactive = ii.input != nullptr && !ii.failed;
        // A decoder that has failed permanently is not polled again. Its entry
        // in `out` is left exactly as it stands, because half a weather image
        // is still the last thing that decoder saw and throwing it away would
        // punish the user for the plugin's fault.
        if (ii.failed) { continue; }
        if (ii.lane) {
            queued.push_back({i, ii.worker, ii.lane, ii.api, ii.handle, ii.slot});
            continue;
        }
        if (!takePicture(ii.slot, ii.api, ii.handle, out[i], ii.width, ii.height)) {
            ii.failed = true;
            out[i].interactive = false;
            failLocked(ii.statusIndex, ii.name, ii.slot);
        }
    }
    lock.unlock();
    bool gaveUp = false;
    for (const Queued& q : queued) {
        // Not had in time: the picture it has stands, as when the runner's lock is busy.
        const std::unique_lock<std::timed_mutex> held = q.worker->hold(std::chrono::milliseconds(2));
        if (!held.owns_lock() || q.lane->failed()) { continue; }
        std::uint32_t width = q.lane->pictureWidth();
        std::uint32_t height = q.lane->pictureHeight();
        if (takePicture(q.slot, q.api, q.handle, out[q.index], width, height)) {
            q.lane->setPictureSize(width, height);
        } else {
            q.lane->markFailed();   // (collectWorkersLocked writes the sentence)
            out[q.index].interactive = false;
            gaveUp = true;
        }
    }
    // Said at once, as for one polled here (not left for the next block, which a stopped receiver never brings). Tried, never waited for.
    if (gaveUp && lock.try_lock()) { collectWorkersLocked(); }
}

bool PluginRunner::takePicture(fault::Slot* slot, const CascadeImageDecoderApi* api, void* handle, HostImage& hi, std::uint32_t& width,
                               std::uint32_t& height) {
    CascadeImage img{};
    img.structSize = static_cast<std::uint32_t>(sizeof(CascadeImage));
    const std::int32_t got = calls::pollImage(slot, api, handle, &img);
    if (got < 0) {
        // NEGATIVE IS NOT "NO PICTURE YET". The ABI defines it as the
        // decoder having failed permanently, and this line used to fold it
        // in with 0 - so the row said WAIT for ever, nothing reached the
        // log, and the runner went on handing samples to a decoder that
        // had given up. No borrow is taken on a negative return, so there
        // is nothing to release here.
        return false;
    }
    if (got == 0) { return true; }  // nothing new; the last picture stands
    bool lent = true;

    // Validate before believing any of it. These are third-party numbers
    // and they are about to size an allocation and bound a read.
    const bool sane =
        img.pixels != nullptr && img.width > 0 && img.height > 0 &&
        img.width <= CASCADE_IMAGE_MAX_DIM && img.height <= CASCADE_IMAGE_MAX_DIM &&
        (img.format == CASCADE_IMAGE_GRAY8 || img.format == CASCADE_IMAGE_RGB24);
    const std::size_t bpp = img.format == CASCADE_IMAGE_RGB24 ? 3u : 1u;
    const std::size_t rowBytes = static_cast<std::size_t>(img.width) * bpp;
    // A stride SHORTER than a row would make the host read rows that
    // overlap and, at the last row, past the end of the plugin buffer.
    const bool strideOk = sane && img.stride >= rowBytes;
    const bool sizeOk =
        strideOk && static_cast<std::size_t>(img.width) * img.height <= kMaxImagePixels;

    if (sizeOk) {
        // Copied ROW BY ROW into a tightly packed buffer: the plugin may
        // pad its rows for alignment, and everything downstream (the
        // texture upload, the file writer) is simpler if the host copy
        // never does. THE READ IS GUARDED (plugin containment P2,
        // fault::copyRowsFromPlugin): the numbers above are checked, but a
        // pointer cannot be - one that is wild, or readable for less than
        // width x height says, is the plugin's fault, not the process's.
        std::vector<std::uint8_t> packed(rowBytes * img.height);
        if (fault::copyRowsFromPlugin(slot, fault::Entry::PollImage, packed.data(), rowBytes, img.pixels, img.stride,
                                      img.height)) {
            width = img.width;
            height = img.height;
            hi.width = img.width;
            hi.height = img.height;
            hi.format = img.format;
            hi.complete = img.complete != 0;
            hi.sequence = img.sequence;
            hi.pixels = std::move(packed);
            ++hi.revision;
        } else {
            // The plugin lent memory it did not have: switched off by the read, so its instance is finished here as a failed poll is.
            lent = false;
        }
    } else {
        fault::noteMisuse(slot, fault::Misuse::BadReturn);   // a picture whose numbers cannot be believed
    }
    // Released either way, and immediately: the borrow is over the moment
    // the copy is taken, so a plugin is never waiting on the GUI to finish
    // looking at a picture.
    calls::releaseImage(slot, api, handle, &img);
    return lent;
}

bool PluginRunner::imagePress(const std::string& plugin, std::uint32_t x, std::uint32_t y) {
    const CurrentRadioScope radioScope(radio());
    const stall::SiteScope lockSite("press");   // (what a freeze report says this thread held the runner's lock for)
    // THE LOCK IS TAKEN, NOT TRIED (review of fix/freezes, finding 2). This runs on the control thread, as the engine's command for a click on a plugin's picture, and a
    // press that found the lock busy was dropped with nothing to retry it - the person clicked and nothing happened, and the DSP thread is inside the lock nearly all of the
    // time on a loaded PC. The control thread waits for this same lock in a dozen getters every pass; since no create() runs under it any more, it is only ever held for a block
    // or a poll. (pollImages, called by the window every frame, keeps its try: a late picture is shown next frame.)
    std::unique_lock<stall::TaggedMutex> lock(mutex_);
    for (const ImageInstance& image : imageInstances_) {
        const std::uint32_t width = image.lane ? image.lane->pictureWidth() : image.width;
        const std::uint32_t height = image.lane ? image.lane->pictureHeight() : image.height;
        // (one on its own thread may have given up since the last block was collected: it gets no click either)
        if (image.name == plugin && !image.failed && !(image.lane && image.lane->failed()) && image.input != nullptr &&
            x < width && y < height) {
            if (!image.worker) {
                calls::press(image.slot, image.input, x, y);
                return true;
            }
            // ON ITS OWN THREAD: that thread is held back for the press, and waited for with this lock down.
            const std::shared_ptr<DecodeWorker> worker = image.worker;
            const CascadeImageInputApi* const input = image.input;
            fault::Slot* const slot = image.slot;
            lock.unlock();
            const std::unique_lock<std::timed_mutex> held = worker->hold(std::chrono::milliseconds(1000));   // (a click is not retried)
            if (!held.owns_lock()) { return false; }
            calls::press(slot, input, x, y);
            return true;
        }
    }
    return false;
}

std::vector<DecodedLine> PluginRunner::drainText() {
    const CurrentRadioScope radioScope(radio());
    // The audio path's diagnostics ride out on the call the GUI already makes
    // every frame, so a takeover line appears in the log without a single new
    // call site. Taken BEFORE the lock below, because it takes the lock
    // itself.
    pollAudioDiagnostics();
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    collectWorkersLocked();   // (what was decoded from the last blocks of a stream that has stopped)
    std::vector<DecodedLine> out(pending_.begin(), pending_.end());
    pending_.clear();
    return out;
}

std::vector<DecoderStatus> PluginRunner::status() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return status_;
}

std::size_t PluginRunner::audioFramesFed() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return audioFed_;
}

std::size_t PluginRunner::iqFramesFed() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    return iqFed_;
}

std::size_t PluginRunner::activeCount() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    // INSTANCES STILL BEING FED, which is what the header promises. One that
    // reported permanent failure is kept only so its handle can be destroyed
    // in the right order; counting it would keep "DECODING" on the waterfall
    // and keep the decoder output button on the rail for a decoder that has
    // stopped, which is the same lie in a second place.
    std::size_t n = 0;
    for (const Instance& i : instances_) {
        if (!i.failed) { ++n; }
    }
    for (const IqInstance& i : iqInstances_) {
        if (!i.failed) { ++n; }
    }
    for (const ImageInstance& i : imageInstances_) {
        if (!i.failed) { ++n; }
    }
    return n;
}

void PluginRunner::feedSnapshot(std::size_t& active, std::vector<std::string>& feedingKeys) const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    feedSnapshotLocked(active, feedingKeys);
}

void PluginRunner::feedSnapshotLocked(std::size_t& active, std::vector<std::string>& feedingKeys) const {
    // activeCount()'s count, inline (it takes the same lock).
    std::size_t n = 0;
    for (const Instance& i : instances_) {
        if (!i.failed) { ++n; }
    }
    for (const IqInstance& i : iqInstances_) {
        if (!i.failed) { ++n; }
    }
    for (const ImageInstance& i : imageInstances_) {
        if (!i.failed) { ++n; }
    }
    active = n;
    // isFeeding()'s answer for every key at once: a key is feeding when any
    // status line with it reads Running; an empty key never is.
    std::size_t k = 0;
    for (const DecoderStatus& s : status_) {
        if (s.key.empty() || s.reason != DecoderIdleReason::Running) { continue; }
        bool seen = false;
        for (std::size_t j = 0; j < k && !seen; ++j) { seen = feedingKeys[j] == s.key; }
        if (seen) { continue; }
        if (k < feedingKeys.size()) {
            feedingKeys[k].assign(s.key);
        } else {
            feedingKeys.push_back(s.key);
        }
        ++k;
    }
    feedingKeys.resize(k);
}

// ---------------------------------------------------------------------------
// The publish reads (plugin_runner.hpp, lane E28): mutex_ within kPublishWait, else what was read last.
// ---------------------------------------------------------------------------

std::uint64_t PluginRunner::iqShedFrames() const {
    std::lock_guard<stall::TaggedMutex> lock(mutex_);
    std::uint64_t n = 0;
    for (const IqInstance& i : iqInstances_) { n += i.shedFrames; }
    for (const ImageInstance& i : imageInstances_) { if (i.inputKind != CASCADE_INPUT_AUDIO) { n += i.shedFrames; } }
    return n;
}

bool PluginRunner::iqWorkerStates(std::vector<IqWorkerState>& out) const {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    if (!lockForPublish(lock)) { return false; }
    out.clear();
    const auto row = [&out](const auto& i) {
        if (i.failed) { return; }
        IqWorkerState s;
        s.key = i.key;
        s.name = i.name;
        // These are the I/Q decoders' figures: a picture decoder that takes audio reads as it did before it had a thread (0.99.122).
        const bool iqLane = i.lane != nullptr && !i.lane->monoInput();
        s.ownThread = iqLane;
        s.queueFill = iqLane ? i.lane->queueFill() : 0.0;
        s.shedFrames = i.lane != nullptr && !iqLane ? 0u : i.shedFrames;
        s.costNs = iqLane ? i.lane->totalCostNs() : 0;
        out.push_back(std::move(s));
    };
    for (const IqInstance& i : iqInstances_) { row(i); }
    for (const ImageInstance& i : imageInstances_) { row(i); }
    return true;
}

std::string PluginRunner::takeIqCostText(std::size_t max) {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    if (!lockForPublish(lock)) { return std::string(); }
    struct Row {
        std::string id;
        std::uint64_t ns;
    };
    std::vector<Row> rows;
    const auto take = [&](auto& i) {
        if (i.lane && !i.lane->monoInput()) { i.costNs += i.lane->takeCostNs(); }
        if (i.costNs != 0) {
            std::string id = pluginRunId(i.key);
            if (id.empty()) { id = i.name; }
            rows.push_back({std::move(id), i.costNs});
        }
        i.costNs = 0;
    };
    for (IqInstance& i : iqInstances_) { take(i); }
    for (ImageInstance& i : imageInstances_) { take(i); }
    lock.unlock();
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ns > b.ns; });
    std::string text;
    for (std::size_t k = 0; k < rows.size() && k < max; ++k) {
        const std::uint64_t ms = rows[k].ns / 1000000u;
        if (ms == 0) { break; }
        if (!text.empty()) { text += ','; }
        text += rows[k].id + ":" + std::to_string(ms);
    }
    return text;
}

namespace {
// The processor's "this is a spin-wait" hint; nothing where there is none.
inline void spinPause() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}
}  // namespace

bool PluginRunner::lockForPublish(std::unique_lock<stall::TaggedMutex>& lock) const {
    if (lock.try_lock()) {
        if (publishMissNs_.load(std::memory_order_relaxed) != 0) { publishMissNs_.store(0, std::memory_order_relaxed); }
        return true;
    }
    const auto began = std::chrono::steady_clock::now();
    const std::int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(began.time_since_epoch()).count();
    const std::int64_t missNs = publishMissNs_.load(std::memory_order_relaxed);
    const bool backingOff = missNs != 0 && nowNs - missNs < std::chrono::duration_cast<std::chrono::nanoseconds>(kPublishBackoff).count();
    if (!backingOff) {
        publishWaits_.fetch_add(1, std::memory_order_relaxed);
        // TRIED AGAIN AT ONCE, NOT SLEPT, AND NOT YIELDED: between two blocks the DSP thread holds nothing for microseconds, which a thread asleep for a millisecond
        // misses; and a thread that yields on a loaded computer is not run again until every other ready thread has had its turn - the 0.99.118 field reports show this
        // very wait lasting seconds, with none of the thread's own time in it. The pause only tells the processor this is a spin.
        const auto until = began + kPublishWait;
        do {
            spinPause();
            if (lock.try_lock()) {
                publishMissNs_.store(0, std::memory_order_relaxed);
                return true;
            }
        } while (std::chrono::steady_clock::now() < until);
        publishMissNs_.store(nowNs, std::memory_order_relaxed);
    }
    const std::uint64_t skipped = publishSkipped_.fetch_add(1, std::memory_order_relaxed) + 1;
    noteSkippedPublish(nowNs, skipped);
    return false;
}

// ONE LOG LINE A MINUTE AT MOST, and only while reads are going without the lock: how many since the last line (a count, nothing about what the plugin was doing).
void PluginRunner::noteSkippedPublish(std::int64_t nowNs, std::uint64_t skipped) const {
    std::int64_t last = publishLogNs_.load(std::memory_order_relaxed);
    if (last == 0) {
        publishLogNs_.store(nowNs, std::memory_order_relaxed);   // the first miss starts the minute
        return;
    }
    if (nowNs - last < publishLogEveryNs_.load(std::memory_order_relaxed) || !publishLogNs_.compare_exchange_strong(last, nowNs, std::memory_order_relaxed)) { return; }
    const std::uint64_t before = publishLogged_.exchange(skipped, std::memory_order_relaxed);
    // WHO HAS IT, as the freeze report would say (core/stall_context.hpp): the role of the holding thread and the site it took the lock at - fixed words - and for how long.
    const stall::LockReading held = mutex_.read(0);
    // (kept short: the log's ring cuts a line at about 200 characters)
    diagLogf("plugins: %llu publish read(s) of the plugin runner went without its lock in the last minute (held: %s, %s, %lld ms)",
             static_cast<unsigned long long>(skipped - before), held.holderTid == 0 ? "free again" : stall::roleWord(stall::roleOfThread(held.holderTid)),
             held.holderTid == 0 || held.site == nullptr ? "-" : held.site, static_cast<long long>(held.heldMs));
}

void PluginRunner::publishFeedSnapshot(std::size_t& active, std::vector<std::string>& feedingKeys) const {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        feedSnapshotLocked(publishKept_.active, publishKept_.feeding);
        lock.unlock();
    }
    active = publishKept_.active;
    // In place, as feedSnapshot writes them: a steady set allocates nothing.
    const std::size_t n = publishKept_.feeding.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i < feedingKeys.size()) {
            feedingKeys[i].assign(publishKept_.feeding[i]);
        } else {
            feedingKeys.push_back(publishKept_.feeding[i]);
        }
    }
    feedingKeys.resize(n);
}

bool PluginRunner::publishAudioPathSnapshot(std::uint64_t& gaps, std::uint64_t& gapFrames, char* playing, std::size_t cap) const {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        publishKept_.gaps = audioGaps_;
        publishKept_.gapFrames = audioGapFrames_;
        publishKept_.playing = playing_ != kNoAudio;
        if (publishKept_.playing) {
            publishKept_.audioName.assign(audioInstances_[playing_].name);
        } else {
            publishKept_.audioName.clear();
        }
        lock.unlock();
    }
    gaps = publishKept_.gaps;
    gapFrames = publishKept_.gapFrames;
    if (playing != nullptr && cap > 0) {
        const std::size_t k = std::min(publishKept_.audioName.size(), cap - 1);
        std::memcpy(playing, publishKept_.audioName.data(), k);
        playing[k] = '\0';
        playing[utf8Floor(playing, k)] = '\0';
    }
    return publishKept_.playing;
}

std::string PluginRunner::publishPlayingPlugin() const {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        if (playing_ != kNoAudio) {
            publishKept_.playingName.assign(audioInstances_[playing_].name);
        } else {
            publishKept_.playingName.clear();
        }
        lock.unlock();
    }
    return publishKept_.playingName;
}

std::uint32_t PluginRunner::publishTxBits(const std::string& pluginKey) const {
    if (pluginKey.empty()) { return 0u; }
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        const std::uint32_t bits = txBitsLocked(pluginKey);
        lock.unlock();
        publishKept_.txBits[pluginKey] = bits;   // (allocates the first time a key is asked and never again)
        return bits;
    }
    const auto found = publishKept_.txBits.find(pluginKey);
    return found != publishKept_.txBits.end() ? found->second : 0u;
}

std::uint64_t PluginRunner::publishStatusGeneration() const {
    {
        const std::lock_guard<std::mutex> kept(publishMutex_);
        if (publishKept_.statusGen == statusGen_.load(std::memory_order_acquire)) { return publishKept_.statusGen; }
    }
    // The rows moved: take them now if the lock allows, so the number answered and the rows publishStatus() answers with are the same read.
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        publishKept_.status = status_;
        publishKept_.statusGen = statusGen_.load(std::memory_order_acquire);
    }
    return publishKept_.statusGen;
}

bool PluginRunner::publishIqShed(std::vector<IqShedRow>& rows, double& rateHz) const {
    std::unique_lock<stall::TaggedMutex> lock(mutex_, std::defer_lock);
    const bool fresh = lockForPublish(lock);
    const std::lock_guard<std::mutex> kept(publishMutex_);
    if (fresh) {
        publishKept_.shed.clear();
        const auto take = [&](const auto& i) { publishKept_.shed.push_back({i.key, i.name, i.shedFrames}); };
        for (const IqInstance& i : iqInstances_) { take(i); }
        for (const ImageInstance& i : imageInstances_) {
            if (i.inputKind != CASCADE_INPUT_AUDIO) { take(i); }   // (an audio-input picture decoder is never shed)
        }
        publishKept_.shedRateHz = iqRateHz_;
        publishKept_.shedRead = true;
        lock.unlock();
    }
    rows = publishKept_.shed;
    rateHz = publishKept_.shedRateHz;
    return publishKept_.shedRead;
}

std::vector<DecoderStatus> PluginRunner::publishStatus() const {
    (void)publishStatusGeneration();
    const std::lock_guard<std::mutex> kept(publishMutex_);
    return publishKept_.status;
}

}  // namespace cascade::core
