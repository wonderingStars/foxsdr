// plugin_runner.hpp - drives loaded decoder plugins with real samples.
//
// The missing half of the plugin system. plugin_host loads and validates a
// plugin and hands back its API tables; nothing until this class ever CALLED
// them, so an installed decoder sat in the list and decoded nothing.
//
// THREADING, which is the whole difficulty here:
//
//   rebuild()/clear()   control thread. Creates and destroys instances.
//   startPlugin()/stopPlugin()
//                       control thread. Create or destroy ONE plugin's instances
//                       (a create() runs with the lock DROPPED and is published under it), leaving every other plugin's state and
//                       the stream epoch as they are (0.99.73, see below).
//   processAudio()      DSP thread, real-time. Must not block or allocate.
//   pullPluginAudio()   DSP thread, real-time, the same thread and the same
//                       lock as processAudio - which is what lets the ABI
//                       promise a plugin that pull() never runs concurrently
//                       with process() on its handle.
//   drainText()         GUI thread, once per frame.
//   pollImages()        GUI thread, once per frame.
//
// IMAGE DECODERS LIVE HERE, not in PluginUi where they were first created.
// They consume samples like every other decoder - the only difference is that
// what comes back is a picture instead of a line of text - and a decoder that
// is never handed a sample cannot produce anything at all.
//
// A decoder instance is owned by exactly one thread at a time, as the ABI
// requires. That is enforced by never touching instances_ from the GUI thread
// and by taking the same lock in rebuild() that the DSP thread takes, so a
// rescan cannot destroy a handle that process() is inside.
//
// SINCE 0.99.119 AN I/Q DECODER HAS A THREAD OF ITS OWN (core/iq_decode_worker.hpp).
// processIq() queues the block and returns; that thread makes every real-time call
// into the plugin's I/Q handles, and the GUI's poll_image/press take that thread's
// lock. It is joined before a handle is destroyed. A plugin that also takes audio or
// transmits is not moved: its handles stay on the DSP thread as above.
//
// The lock on the audio path is deliberate and is the honest trade. A
// lock-free handoff would be nicer, but rebuild() happens on a user action
// (a rescan, an install) perhaps once a minute, holds the lock only to swap a
// vector, and never blocks on I/O; the DSP thread's wait is bounded by that.
// The alternative - a wait-free structure guarding pointers whose lifetime is
// controlled by another thread - is where use-after-free bugs live.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#ifndef CASCADE_CORE_PLUGIN_RUNNER_HPP
#define CASCADE_CORE_PLUGIN_RUNNER_HPP

#include <array>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>

#include "core/stall_context.hpp"
#include <string>
#include <vector>

#include "core/host_image.hpp"
#include "core/iq_decode_worker.hpp"
#include "core/iq_loss_watch.hpp"
#include "core/iq_rate_feed.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_fault.hpp"
#include "core/plugin_api.hpp"
#include "core/plugin_host.hpp"
#include "core/tx_audio.hpp"
#include "dsp/resampler.hpp"

namespace cascade::core {

// One line of decoder output, tagged with which plugin said it. Without the
// tag a user running POCSAG and APRS together sees one undifferentiated stream
// and cannot tell which decoder is working.
struct DecodedLine {
    std::string plugin;  // the plugin's short descriptor name, e.g. "POCSAG"
    std::string text;    // one line, no trailing newline
    // The PATCH decoder node that said it (API 0.3 8.12, DECODER_LINES value[0]); 0 for the receiver's own decoders.
    std::uint64_t node = 0;
    // The RADIO whose runner said it (1..8; multi-radio engine stage 7, DECODER_LINES value[1]): stamped by the engine when it drains a runner. 0 for a patch decoder's line.
    std::uint32_t radio = 0;
    // The plugin set CASCADE_FLAG_PRIVATE_DATA (stamped by the engine when it drains a runner): the web mirror, a remote API session and the
    // copied diagnostics do not carry this line's text.
    bool privateData = false;
};

// Why a loaded plugin is not currently being fed. Reported rather than
// silently ignored: "my decoder is installed and produces nothing" is the
// support question this exists to pre-empt.
enum class DecoderIdleReason {
    Running = 0,
    RateMismatch,   // wants a fixed rate the pipeline is not delivering
    CreateFailed,   // its create() returned NULL
    NoAudioTable,   // declares no capability this runner can drive
    // A NEGATIVE RETURN FROM poll_text OR poll_image, which the ABI defines as
    // "the decoder has failed permanently; the host stops polling it"
    // (plugin_abi.h, CascadeDecoderApi::poll_text and
    // CascadeImageDecoderApi::poll_image). The runner used to collapse that
    // into "nothing pending" at every one of the four poll sites: no status
    // line changed, nothing was written to the decoder log, and the runner
    // went on feeding samples to a decoder that had given up. An image row
    // therefore said WAIT for ever, which is the most misleading thing the
    // panel can say - a decoder that has failed looks exactly like one still
    // building a picture, and only one of the two is worth waiting for.
    PollFailed,
    // THE PLUGIN'S create() IS RUNNING and has not returned (freeze diagnosis P1/P6): the runner marks the plugin "starting" under its lock and builds the
    // instances OUTSIDE it, so the window and the sound go on while a slow create() runs. The row is replaced by the real ones when the instances are published,
    // or removed when the start was cancelled.
    Starting,
};

// What a running instance produces. Text and image decoders are fed
// identically and differ only in what comes back out, so the status panel says
// which - "installed and silent" reads very differently once you know the
// plugin's output is a picture that takes a minute to build.
enum class DecoderOutput {
    Text = 0,
    Image,
};

// Which stream a running decoder is being fed, so the panel can say so: a
// user who tuned the VFO and sees an I/Q decoder ignore it should be able to
// find out that it works on the whole band instead.
enum class DecoderStream {
    Audio = 0,
    Iq,
    None,
};

struct DecoderStatus {
    std::string plugin;
    // The module file name (pluginKey), because `plugin` is a DISPLAY name and
    // two installed modules may legitimately carry the same one - a plugin
    // upgraded in one directory while an older copy sits in another is the
    // ordinary case. Anything that has to act on the plugin this line is about
    // (isFeeding, and through it the audio mute) has to ask by identity.
    std::string key;
    DecoderIdleReason reason = DecoderIdleReason::Running;
    DecoderStream stream = DecoderStream::None;
    DecoderOutput output = DecoderOutput::Text;
    double wantRateHz = 0.0;  // meaningful for RateMismatch
    std::string detail;       // ready-to-display sentence
};

class PluginRunner {
public:
    PluginRunner() = default;
    ~PluginRunner();

    // Per-instance resampling state; public only so the file-local helpers
    // in plugin_runner.cpp can build and drive it. See the note above
    // Instance for why it exists.
    struct AudioResample {
        std::unique_ptr<cascade::dsp::RationalResampler> resampler;
        std::vector<float> out;
        double rateHz = 0.0;  // the decoder's rate; 0 when no resampling
    };

    PluginRunner(const PluginRunner&) = delete;
    PluginRunner& operator=(const PluginRunner&) = delete;

    // ----- Which radio this runner feeds (multi-radio engine, stage 6; docs/multi-radio-records/engine-stages-5-6.md) -----
    //
    // Every receiver has its own runner (the first radio's is the engine's `pluginRunner_`): a decoder instance is fed the I/Q, the audio and the decoder taps of ITS radio,
    // and of no other. The number is a LABEL the runner puts on every call it makes into plugin code, so that a host service a plugin calls from inside create(),
    // process() or destroy() can tell which radio it runs on: currentRadio() is that number on the calling thread, 0 anywhere else (a plugin's own thread, the window's
    // poll), and the host falls back to the plugin's chosen radio there. It changes nothing about what a runner does.
    void setRadio(std::uint32_t radio) { radio_.store(radio, std::memory_order_release); }
    std::uint32_t radio() const { return radio_.load(std::memory_order_acquire); }
    static std::uint32_t currentRadio();
    class CurrentRadioScope {
    public:
        explicit CurrentRadioScope(std::uint32_t radio);
        ~CurrentRadioScope();
        CurrentRadioScope(const CurrentRadioScope&) = delete;
        CurrentRadioScope& operator=(const CurrentRadioScope&) = delete;

    private:
        std::uint32_t previous_;
    };

    // Creates one instance per loaded plugin that declares a decoder this
    // runner can feed. Destroys whatever existed before. Safe to call while
    // the DSP thread is running.
    //
    // audioRateHz is the post-demodulation audio rate; iqRateHz is the raw
    // device rate and centreHz the RF frequency currently at DC, both of which
    // an I/Q decoder needs at create().
    void rebuild(const std::vector<LoadedPlugin>& plugins, double audioRateHz,
                 double iqRateHz, double centreHz);

    // The plugins the user has STOPPED, by module file name. Applied by the
    // next rebuild(): a stopped plugin gets no instance, is fed no samples,
    // and produces no line of text or picture, while its module stays mapped
    // and its row stays on the panel.
    //
    // A SETTER RATHER THAN AN ARGUMENT to rebuild, and the set SURVIVES
    // clear(), because a stop is a decision about a plugin and not about one
    // set of instances. rebuild() is called on every source change, and
    // clear() runs before every rescan; if the set travelled as an argument or
    // were dropped by clear(), a plugin the user stopped would come back to
    // life the first time they changed the sample rate.
    // Takes the same lock rebuild() does: both run on the control thread
    // today, but a set that is read under a lock and written without one is a
    // race waiting for the first caller who forgets that.
    //
    // KEYED ON THE PLUGIN'S ID (core/plugin_run.hpp), so what is handed in may
    // be file names or ids, and a stop outlives an update of the module.
    void setStopped(std::vector<std::string> keys);
    bool isStopped(const std::string& pluginKey) const;

    // ----- Per-plugin start and stop (0.99.73) --------------------------------
    //
    // A FITTED PLUGIN RUNS ONLY WHILE IT IS USED (core/plugin_run.hpp). The
    // owner decides, once a frame, which plugins are wanted; these two make the
    // decision real for ONE plugin without the wholesale rebuild:
    //
    //   startPlugin(lp)   creates that plugin's instances, against the rates
    //                     and centre the last rebuild() and retune() left, and
    //                     appends their status rows. Every other plugin's
    //                     instances, counters and status rows are untouched and
    //                     so is the stream epoch - which means a plugin started
    //                     mid-epoch has been handed only the frames since its
    //                     start, while the clock counts the stream. Returns
    //                     false, and creates nothing, when the plugin did not
    //                     load, is STOPPED, already has instances, or no
    //                     rebuild() has given the runner a rate yet.
    //   stopPlugin(key)   destroys exactly that plugin's instances (with the
    //                     lock dropped, as destroyInstances does), removes its
    //                     status rows and its claim on the speakers, and leaves
    //                     every other plugin as it was. Safe for a key with no
    //                     instances.
    //
    // rebuild() stays for the wholesale cases: a new source, rate, centre or
    // rescan, where every instance has to be created again anyway.
    //
    // THE DORMANT SET is the plugins the owner has put to sleep (AUTO and not
    // wanted): like the stop set it is applied by rebuild() - a dormant plugin
    // gets no instance - and survives clear(); stopPlugin() adds its plugin to
    // it and startPlugin() takes it out, so a later rebuild() keeps the runner
    // as the per-plugin calls left it. Keyed on id, like the stop set.
    bool startPlugin(const LoadedPlugin& lp);
    void stopPlugin(const std::string& pluginKey);
    void setDormant(std::vector<std::string> keys);
    bool isDormant(const std::string& pluginKey) const;
    // Whether this plugin (by module file name) has any instance at all,
    // working or failed. A dormant or stopped plugin has none.
    bool hasInstances(const std::string& pluginKey) const;

    // Whether this plugin has at least one instance the runner is ACTUALLY
    // FEEDING - created, and matched to the rate the pipeline is delivering.
    //
    // WHY THIS IS NOT "IS IT STOPPED". They differ in exactly the case that
    // matters: a plugin the user never stopped, whose required rate the
    // receiver is not producing, is idle and says so in orange on its own row.
    // The audio mute used the stop list alone and therefore silenced the
    // speakers on behalf of such a plugin - reproduced on the running
    // application with the generator at 2 MS/s and the receiver on 162.000
    // MHz, where the Sinks panel read "Muted by AIS" while the Plugins panel
    // read "\"AIS\" needs 192000 Hz raw I/Q and the receiver is producing
    // 2000000 Hz, so it is not being fed". Two panels contradicting each other,
    // and the sound taken away for a decoder the application itself said was
    // doing nothing.
    //
    // Answered from the same status list the panel draws, so the two can never
    // disagree again: whatever the row says is idle, this says is not feeding.
    bool isFeeding(const std::string& pluginKey) const;

    // Destroys every instance. Must be called BEFORE the plugin host unloads
    // the modules, or the handles would outlive the code that owns them.
    void clear();

    // DSP thread. `mono` is post-demod, post-AGC, post-squelch audio at the
    // rate passed to rebuild().
    //
    // EACH PLUGIN'S DECODERS OF THIS AUDIO RUN ON ITS OWN THREAD (0.99.122, lane SF2), as its I/Q decoders do (processIq below): what this call
    // does for them is convert the rate and copy the block into their queues. A queue that is full costs that plugin the block. The call never
    // waits for a plugin, except one that stays inline (it transmits, or it is also in the audio chain).
    void processAudio(const float* mono, std::size_t frames);

    // DSP thread. `interleaved` is 2*frames floats, I,Q,I,Q..., raw device
    // baseband at the iqRateHz passed to rebuild() - NOT the tuned, decimated
    // channel. An I/Q decoder does its own tuning and filtering; handing it
    // the VFO's narrow channel would throw away the band it needs (ADS-B alone
    // wants 2 MHz of it).
    //
    // EACH PLUGIN'S I/Q DECODERS RUN ON A THREAD OF ITS OWN (0.99.119, core/iq_decode_worker.hpp): what this call does for them is copy the
    // block into their queues. A queue that is full costs that plugin the block, counted in shedFrames like the ones below. Still called
    // here, inline: the decoders of a plugin that also takes audio, or whose transmit audio rides on an I/Q decoder.
    //
    // WHEN THE DSP THREAD IS BEHIND (0.99.118; field groups 5A76C1 and 25B7DE: `plugin-iq` was the largest phase in 59 of 90 ringdrop reports,
    // with 32 plugins fitted). The INLINE decoders run HERE, one after another, so a pile of awake decoders is a block that takes longer than the radio's
    // samples take to arrive, the ring overflows and the radio's samples are lost for EVERYTHING - the spectrum, the sound, every other decoder.
    // `backlogFrames` is what the radio's ring holds unread and `ringFrames` its capacity (the pipeline passes both; 0 = not known, never behind).
    // At or past kShedBacklogPercent of the ring the decoders may spend only kShedSharePercent of the block's own duration, in rotation (the
    // first one that missed its turn goes first next block), and a decoder that is not fed a block is COUNTED (shedFrames, said in the log by
    // pollAudioDiagnostics) rather than the radio's samples being lost. A decoder that sits behind a conversion is not fed later instead, and what
    // its conversion cannot hold is dropped and counted there as before. With the ring not backlogged this does nothing at all: every decoder is
    // handed every block, in the order it always was.
    void processIq(const float* interleaved, std::size_t frames, std::size_t backlogFrames = 0, std::size_t ringFrames = 0);
    static constexpr std::size_t kShedBacklogPercent = 50;
    static constexpr std::int64_t kShedSharePercent = 25;
    // TESTS ONLY: switches the behaviour above off, so a test can show the fault it ends.
    static void setShedEnabledForTest(bool on);
    // TESTS ONLY. Off: every I/Q decoder is called inline, as before 0.99.119 (for plugins started from then on).
    static void setIqWorkersEnabledForTest(bool on);
    // TESTS ONLY. On: processIq() and retune() return only when the decoders' threads have caught up and their text is in.
    static void setIqSettleForTest(bool on);
    // TESTS ONLY. Waits for the decoders' threads to have taken everything queued. false: one did not in `timeoutMs`.
    bool settleIqWorkersForTest(int timeoutMs);
    // HOW LONG STOPPING WAITS FOR THE DECODERS' THREADS before it leaves one behind and switches its plugin off. Both are charged to the shutdown
    // (tests/test_shutdown_budget.cpp, HangWatchdog::kShutdownBoundedWaitsMs): the plugin runners of a teardown share ONE window (StopBudget).
    //   kIqStopWait         the wait a thread that is running gets, longer than the 1.5 s the longest honest block of a plugin takes.
    //   kIqStopStarvedExtra at most this much more, and only for as long as the PC is keeping threads of the decoders' priority from running at all
    //                       (beats::starvedMs): a thread that has not been scheduled is waiting, not stuck, and switching its plugin off for the
    //                       session for that would be false. A thread that IS stuck gets neither.
    // Tests shorten both.
    static constexpr std::chrono::milliseconds kIqStopWait{3000};
    static constexpr std::chrono::milliseconds kIqStopStarvedExtra{2000};
    static void setIqStopWaitMsForTest(unsigned ms);
    static void setIqStopStarvedExtraMsForTest(unsigned ms);
    // While one of these lives, every stopWorkers() in the process spends the same window: a teardown that clears the main runner and then each
    // added radio's waits once for a decoder that never returns, not once per radio. Engine::detachAndUnloadPlugins holds one.
    // Asks every decoder thread of this runner to end, and waits for none. A teardown asks every runner first and then clears them one by one, so
    // the threads of all of them end side by side and the one shared window (StopBudget) is spent once, not once per radio.
    void signalWorkersStop();
    class StopBudget {
    public:
        StopBudget();
        ~StopBudget();
        StopBudget(const StopBudget&) = delete;
        StopBudget& operator=(const StopBudget&) = delete;
    };

    // THE DSP THREAD'S TIME PER I/Q DECODER (the `dsp minute` log line): up to `max` plugins that took the most time in process() since the last call,
    // as "<id>:<ms>" joined by commas, largest first; empty when none took a millisecond or the runner's lock was busy (never waits for it). The
    // totals start again at each call. Plugin ids and milliseconds only.
    std::string takeIqCostText(std::size_t max);

    // The receiver moved; effective from the next process call. Cheap and safe to
    // call when nothing has changed.
    //
    // NEVER WAITS FOR THE RUNNER'S LOCK. The DSP thread holds it across every decoder
    // call it makes itself (before 0.99.119 every I/Q decoder's process(): with thirty
    // of them on a machine that cannot keep up it was inside nearly all of the time); std::mutex is not fair, so a caller that
    // waited could lose the race for seconds (the GUI thread did, in
    // Pipeline::resetRds, on the very next line of AppWindow::applyRetuneNow). So:
    // retune() TRIES the lock. Got it: apply now, exactly as before. Did not: leave
    // the centre in pendingCentreHz_ (the newest call overwrites the older, so the
    // last tune wins) and return; the DSP thread applies it under the lock at the top
    // of its next processIq() - from there the new centre reaches each decoder on the
    // thread that calls its process() (plugin_abi.h: serialised with it) - and
    // startPlugin() applies it before it creates, so no instance is ever created
    // against a centre older than the last tune.
    //
    // What does NOT change: the lock is still non-recursive and a plugin must still
    // not call the host's tune service from inside process() (that re-enters this lock
    // on the thread that owns it, as it always did). A call from create() or destroy()
    // is fine: no create() runs under the lock any more (the stage is private until it is
    // published), and destroyInstances() drops the lock before it runs destroy().
    void retune(double centreHz);

    // ----- The stream clock (host API level 1, CascadeStreamInfo) -----------
    //
    // Where the runner records what a plugin cannot see from inside process():
    // an EPOCH that begins at every rebuild (a rate change, a source change,
    // a rescan - exactly when decoders are destroyed and re-created) and ends
    // at clear(), and how many frames each tap has been handed in it. Written
    // only under mutex_, which is what makes the clock single-writer; read
    // lock-free by PluginApiCore::getStreamInfo from any thread - including
    // from inside a plugin's process(), where taking mutex_ would deadlock.
    // Null (the default) records nothing.
    void setStreamClock(std::shared_ptr<StreamClock> clock);

    // ----- In-chain audio processors (CASCADE_CAP_AUDIO_PROCESSOR) ----------
    //
    // DSP thread, real-time, under the same lock as processAudio. `left` and
    // `right` are `frames` of the audio the user is about to hear, at the
    // audio rate rebuild() was given; every processor runs over them IN
    // PLACE, in load order, each fed the previous one's output. With no
    // processor loaded this returns at once and touches nothing.
    //
    // A processor's non-finite output is replaced with silence before the
    // next processor or the speakers see it, and counted (processorNonFinite):
    // one NaN reaching a sound device can silence it until it is reopened.
    void processAudioChain(float* left, float* right, std::size_t frames);

    // Any thread. The processors running now, "<title> (<plugin>)" in chain
    // order, for the status card; and the non-finite samples replaced since
    // the last rebuild.
    std::vector<std::string> processorTitles() const;
    std::uint64_t processorNonFinite() const;

    // ----- The plugin audio path (CASCADE_CAP_AUDIO_OUT) --------------------
    //
    // DSP thread, real-time, and the SAME thread as processAudio/processIq -
    // which is the whole reason the ABI can promise a plugin that pull() is
    // never concurrent with process() on its handle. Serialised with them by
    // the same lock either way, so a rebuild still cannot destroy a handle a
    // pull is inside.
    //
    // Fills `left` and `right` with `frames` of the playing plugin's audio at
    // the audio rate rebuild() was given, resampled and channel-converted, and
    // returns TRUE. Returns FALSE when no plugin wants the speakers, leaving
    // both buffers untouched - the caller keeps its demodulated audio.
    //
    // A plugin that has nothing to hand over right now still counts as
    // playing: the shortfall is filled with silence and charged as a gap (see
    // audioGaps below), because a decoder between superframes has not stopped
    // being the thing the user is listening to.
    bool pullPluginAudio(float* left, float* right, std::size_t frames);

    // Which plugin currently holds the speakers, by descriptor name; empty
    // when the demodulated audio is playing. This is what the Sinks card and
    // /api/status read - any thread, cheap.
    std::string playingPlugin() const;
    // ...and its module file name, for anything that has to act on the plugin
    // rather than print it (the same identity every other per-plugin decision
    // is keyed on - see pluginKey).
    std::string playingPluginKey() const;

    // Blocks in which the playing plugin handed over less than a full block,
    // and how many frames of silence that cost. Cumulative since the last
    // rebuild. The sibling of AudioOut::underruns() for the plugin path: a
    // decoder that is playing but cannot keep up sounds exactly like a device
    // that is starving, and without these two numbers side by side there is no
    // way to tell which of the two is happening.
    std::uint64_t audioGaps() const;
    std::uint64_t audioGapFrames() const;

    // THE AUDIO PATH'S THREE FIGURES FOR THE ENGINE'S PER-PASS PUBLISH, in ONE
    // acquisition of the lock (audioGaps(), audioGapFrames() and
    // playingPlugin() are one each, and the last allocates): the gap counters,
    // and the playing plugin's descriptor name copied into `playing` (cap
    // bytes, cut on a character, always NUL-terminated; "" when the
    // demodulated audio plays). Returns whether a plugin holds the speakers.
    // `playing` may be null when only the counters and the answer are wanted.
    bool audioPathSnapshot(std::uint64_t& gaps, std::uint64_t& gapFrames, char* playing,
                           std::size_t cap) const;

    // TEST HOOK (the engine API's test hooks, testHooks=1 only): make the
    // runner report a plugin of this name as holding the speakers (an empty
    // name hands them back), with these gap counters. The instance is a
    // stopped one with no API table, so the DSP thread never calls into it
    // and its first block drops it; no test can load an audio-out module
    // here, and the status column's PLUGIN_PLAYING / audioPlayingPlugin / gap
    // figures have to be drivable. Never called by the application.
    void setPlayingForTest(const std::string& name, std::uint64_t gaps = 0, std::uint64_t gapFrames = 0);
    // TESTS ONLY (tests/test_plugin_runner_review.cpp scans that nothing under src/ calls it): a function buildPlugin() calls first, with the plugin about to be built, so a
    // test can make a build THROW (an allocation failing, the companion check) and show the runner is left clean. nullptr takes it away.
    static void setBuildHookForTest(void (*hook)(const LoadedPlugin&));

    // ----- The plugin TRANSMIT path (CASCADE_CAP_TX_AUDIO, host API level 2) -----
    //
    // The runner's half of a plugin transmitting: it asks each TX_AUDIO instance
    // whether it wants the transmitter, decides which ONE plugin holds it, and - only
    // while the host has keyed the transmitter FOR that plugin - pulls its audio into
    // the ring the Transmitter reads. It never keys anything: the key is the GUI
    // thread's, from core/tx_audio.hpp's pluginMayKey(), and this class is told the
    // result (setTxKeyed) and tells the GUI what the plugin wants (the link).
    //
    //   setTxLink      the ring and the facts shared with the Transmitter. Once.
    //   setTxGranted   the module file names holding the TRANSMIT grant. An instance
    //                  whose module is not in it is polled (so it can be said to have
    //                  ASKED) and is never pulled from, whatever else is true.
    //   setTxKeyed     the host has keyed the transmitter for the holder: pull() may be
    //                  called. Takes the runner's lock, so when it returns false nothing
    //                  is still being pulled and nothing more will be - which is what
    //                  lets the caller empty the ring afterwards.
    //   pollTxAudio    DSP thread, real-time, once per audio block, under the same
    //                  lock and on the same thread as process()/pull() of AUDIO_OUT,
    //                  which is what the ABI promises a plugin: never concurrent.
    //
    // THE HOLDER is the first plugin in load order that is granted and has active()
    // non-zero, and it is STICKY while the transmitter is keyed: a second plugin that
    // starts wanting the key mid-transmission does not take it over - it waits, is
    // told so (txState), and is considered again when the key is next open.
    void setTxLink(std::shared_ptr<TxAudioLink> link);
    void setTxGranted(std::vector<std::string> keys);
    void setTxKeyed(bool keyed);
    void pollTxAudio();

    // What the plate and the log are told about one plugin (by module file name).
    struct TxPluginState {
        bool declared = false;   // it has a TX_AUDIO instance at all
        bool asked = false;      // its active() has been non-zero at least once
        bool holder = false;     // it holds the transmitter now
        bool waiting = false;    // granted and wanting the key, but another plugin holds it
        bool stopped = false;    // its pull() returned a negative number: stopped for good
        std::string name;        // its descriptor name
    };
    TxPluginState txState(const std::string& pluginKey) const;
    // Module file names whose active() has been non-zero at least once, this session -
    // what the TRANSMIT key on a plate is offered to. Survives a rebuild.
    std::vector<std::string> txAskers() const;
    // The holder's descriptor name and module file name; empty when nobody holds it.
    std::string txHolderName() const;
    std::string txHolderKey() const;
    // THE SAME STATE AS BITS, FOR THE ENGINE'S PASS (stub campaign B13): one module's TxPluginState without its name, so a settled pass reads it
    // without allocating (the engine publishes it once a pass for every module that declares CASCADE_CAP_TX_AUDIO, and takes the runner's lock for it).
    // 0 for a key the runner knows nothing of. Bits: kTxDeclared | kTxAsked | kTxHolder | kTxWaiting | kTxStopped, as txState() sets them.
    static constexpr std::uint32_t kTxDeclared = 1u;
    static constexpr std::uint32_t kTxAsked = 2u;
    static constexpr std::uint32_t kTxHolder = 4u;
    static constexpr std::uint32_t kTxWaiting = 8u;
    static constexpr std::uint32_t kTxStopped = 16u;
    std::uint32_t txBits(const std::string& pluginKey) const;
    // The holder's module file name copied into `out` (empty when nobody holds it): txHolderKey() without a new string each time the pass asks.
    // Returns whether anyone holds it.
    bool txHolderKeyInto(std::string& out) const;
    // The first granted TX_AUDIO plugin in load order, holder or not: the plugin the
    // TRANSMIT page names beside the arming window. Empty when none is granted.
    std::string txFirstGrantedName() const;

    // GUI thread. Writes the diagnostics the audio path recorded: one line per
    // takeover transition, and a once-a-minute gap digest when there is
    // anything to say.
    //
    // CALLED BY drainText(), which the GUI already calls every frame, so this
    // needs no new wiring to work - and is public so the status card can call
    // it explicitly if the frame loop ever stops draining text. The real-time
    // path only records fixed-size events; the formatting, the clock and the
    // log write all happen here, on a thread that is allowed to do them.
    void pollAudioDiagnostics();

    // GUI thread. Moves out whatever has been decoded since the last call.
    std::vector<DecodedLine> drainText();

    // GUI thread. Refreshes `out` from the image decoders: one entry per image
    // decoder instance, in rebuild order, each carrying the newest picture that
    // decoder has produced.
    //
    // `out` BELONGS TO THE CALLER and persists across calls, which is the whole
    // design. An entry is rewritten only when its decoder offers a new image,
    // so a megapixel weather frame is copied once per change rather than once
    // per rendered frame, and the GUI keeps drawing the last picture in between
    // without asking the plugin for it again.
    //
    // The plugin's poll_image/release_image pair runs under the same lock the
    // DSP thread takes, because the borrow must not overlap a process() call on
    // that instance. The copy therefore happens with the lock held; it is only
    // paid when an image actually changed.
    //
    // WHEN THE SET OF IMAGE INSTANCES CHANGES (a rebuild, or one plugin started
    // or stopped, 0.99.73), `out` is re-seeded BY NAME: an entry whose plugin is
    // still there keeps its picture and revision - a decoder offers a picture
    // when it changes, so one already received would otherwise never come back -
    // and only a plugin with no entry yet starts empty.
    void pollImages(std::vector<HostImage>& out);

    // Control thread (the engine's command for a click on a plugin's picture). Delivers native-pixel input only to a live image instance
    // with a valid picture; serialized with its lifecycle and DSP callbacks. TAKES THE LOCK (waits for it): a press is never lost to a busy lock.
    bool imagePress(const std::string& plugin, std::uint32_t x, std::uint32_t y);

    // GUI thread. What each loaded decoder is doing, or why it is not.
    std::vector<DecoderStatus> status() const;

    // Number of instances currently being fed.
    std::size_t activeCount() const;

    // activeCount() AND the keys isFeeding() answers true for, under ONE
    // acquisition of the runner's mutex - the lock the DSP thread takes per
    // block - for the once-a-frame receiver snapshot (engine stage 2), which
    // otherwise took it once per loaded decoder. `feedingKeys` is reused:
    // its strings are overwritten in place, so a steady set allocates
    // nothing. Keys come out in status order, unique, never empty.
    void feedSnapshot(std::size_t& active, std::vector<std::string>& feedingKeys) const;

    // THE ENGINE'S PUBLISH READS, WHICH WAIT ON NO MODULE (lane E28). mutex_ is held on the DSP thread across every module's process() - for as long as the
    // slowest module takes, which one field minute put at 2.3 s for one block - and publish took it three times a control pass and more with the readers above,
    // so the engine stopped for as long as a module did (tests/test_publish_cost.cpp, D: 4 s of a decoder that did not return was 4 s of publish). Each of these
    // waits at most kPublishWait for the lock and otherwise answers with what it read the last time it had it. With the lock free the answer is the plain
    // reader's. Publish's alone: a caller that must see what a rebuild has just done uses the plain readers. Other pass steps (drainText) still wait.
    static constexpr std::chrono::microseconds kPublishWait{500};
    // A read that has just found the lock held past kPublishWait does not wait again for kPublishBackoff: the rest of that pass's reads, and the next passes', try the
    // lock once each (RT1). One pass makes five reads; each of them waiting its own turn was five waits for the same plugin's block.
    static constexpr std::chrono::milliseconds kPublishBackoff{250};
    // HOW OFTEN THE ENGINE'S PUBLISH READS HAD TO GO WITHOUT THE LOCK (RT1): the number of reads (any of the ones below, and takeIqCostText) that answered from what
    // they read last because a module held the lock, and the number that waited for it at all. Counters only: nothing is sent.
    std::uint64_t publishSkipped() const noexcept { return publishSkipped_.load(std::memory_order_relaxed); }
    std::uint64_t publishWaits() const noexcept { return publishWaits_.load(std::memory_order_relaxed); }
    // TEST ONLY: how often the skipped reads are written to the log (a minute).
    void setPublishLogEveryForTest(std::chrono::milliseconds every) { publishLogEveryNs_.store(std::chrono::duration_cast<std::chrono::nanoseconds>(every).count(), std::memory_order_relaxed); }
    void publishFeedSnapshot(std::size_t& active, std::vector<std::string>& feedingKeys) const;   // feedSnapshot
    bool publishAudioPathSnapshot(std::uint64_t& gaps, std::uint64_t& gapFrames, char* playing, std::size_t cap) const;   // audioPathSnapshot
    std::string publishPlayingPlugin() const;                                                    // playingPlugin
    std::uint32_t publishTxBits(const std::string& pluginKey) const;                              // txBits
    std::vector<DecoderStatus> publishStatus() const;                                            // the rows publishStatusGeneration() last answered for, or newer
    // THE FRAMES EACH RUNNING I/Q DECODER WAS NOT HANDED (shedFrames, cumulative) and the rate of the stream they are fed at, for core/iq_loss_watch.hpp (lane MU1:
    // the window's "<plugin> missed part of the signal"). READS counts that already exist and changes nothing. Waits at most kPublishWait for mutex_ like the
    // reads above and otherwise answers with what it read the last time it had it; false when the runner has never been read.
    bool publishIqShed(std::vector<IqShedRow>& rows, double& rateHz) const;
    // statusGeneration() OF THE ROWS publishStatus() WILL ANSWER WITH, for the list fingerprint: hashing the live counter beside rows that could not be read
    // would build a block from the old rows under the new number, and nothing would ever build it again. Takes the new rows when the lock allows.
    std::uint64_t publishStatusGeneration() const;

    // A counter that moves whenever the status rows do (a rebuild, a clear, an instance that failed): so a
    // reader that wants "did any module's idle sentence change?" every pass - the engine's list fingerprint,
    // API 0.3 8.8 - asks one atomic and not status(), which copies every row with its strings. Any thread.
    std::uint64_t statusGeneration() const { return statusGen_.load(std::memory_order_acquire); }

    // How many samples have actually been handed to decoders since the last
    // rebuild. Diagnostic, but the important one: "the decoder produced
    // nothing" has two completely different causes - it was never fed, or it
    // was fed and found nothing - and without a count they are
    // indistinguishable from the outside.
    std::size_t audioFramesFed() const;
    std::size_t iqFramesFed() const;

    // THE RAW I/Q RATE CONVERSIONS RUNNING NOW (see "the rate a decoder asked for" below): one per distinct decoder rate, however many
    // instances read it. droppedFrames counts the radio samples a conversion did not take because its thread was behind. Any thread.
    struct IqConversion {
        double inRateHz = 0.0;
        double outRateHz = 0.0;
        std::uint64_t droppedFrames = 0;
        std::size_t decoders = 0;   // instances reading it
    };
    std::vector<IqConversion> iqConversions() const;
    // TESTS ONLY. The converters work on their own threads, so a test waits for them: returns once every converter has taken all it was
    // handed AND its output has been handed to the decoders (false after timeoutMs). processIq() delivers whatever is ready on its own.
    bool settleIqConversionsForTest(int timeoutMs = 5000);
    // TESTS ONLY: every running converter stops taking input, as one starved of the processor would.
    void setIqConversionsStalledForTest(bool stalled);

private:
    // THE RATE A DECODER ASKED FOR IS THE RATE IT GETS. The ABI promises "the
    // host resamples to it", and until 0.83.0 the host did not: a decoder
    // asking for anything but the pipeline's own audio rate was idled with a
    // RateMismatch, which stranded every decoder built around a different
    // clock (a 16 kHz tone decoder, a 22.05 kHz pager decoder). Now each such
    // instance owns a rational resampler from the pipeline rate to its own,
    // fed in processAudio, and a mismatch is a thing the runner does rather
    // than a thing it reports. The scratch buffer is sized on the first block
    // and grows only if a larger block ever arrives, so the audio thread does
    // not allocate per call.
    //
    // RAW I/Q TOO, DOWNWARDS ONLY. A decoder (text or image) that needs a rate
    // LOWER than the device's is fed through a complex down-converter, centred
    // where the device is tuned, on a thread of its own (core/iq_rate_feed.hpp
    // says why that thread and not this one). Instances that want the same rate
    // share one conversion. A rate HIGHER than the device's cannot be made
    // from what the radio delivers and stays a RateMismatch.
    struct Instance {
        const CascadeDecoderApi* api = nullptr;
        void* handle = nullptr;
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        // The module file name (pluginKey): which plugin owns this instance,
        // so stopPlugin() can take out exactly its instances and no one else's.
        std::string key;
        AudioResample resample;
        // poll_text writes no NUL and splits only on code-point boundaries,
        // so a line can arrive across two polls. Carried here between calls.
        std::string partial;
        // WHICH status_ ROW THIS INSTANCE IS REPORTED THROUGH. Fixed when the
        // instance is created and valid for exactly as long as the instance
        // is: the only thing that empties status_ is destroyInstances(), which
        // empties these vectors in the same breath, so the index cannot come
        // to point at another plugin's row.
        std::size_t statusIndex = 0;
        // Set once, when a poll returns negative - the ABI's "failed
        // permanently". From then on the instance is handed no samples and
        // polled no further, but its handle is KEPT until the next
        // rebuild()/clear() so destroy() still runs exactly once, after the
        // last call of anything else on that handle, as the ABI requires.
        bool failed = false;
        // The plugin's own thread and this handle's queue on it, as IqInstance::lane (0.99.122); both null for a decoder called inline.
        std::shared_ptr<DecodeLane> lane;
        std::shared_ptr<DecodeWorker> worker;
        // Audio frames a full queue did not take, and what the log digest has already said.
        std::uint64_t shedFrames = 0;
        std::uint64_t shedReported = 0;
    };

    // Same two trailing fields as Instance above, for the same reasons.
    struct IqInstance {
        const CascadeIqDecoderApi* api = nullptr;
        void* handle = nullptr;
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;  // as Instance::key
        std::string partial;
        std::size_t statusIndex = 0;
        bool failed = false;
        // The rate conversion this instance is fed through; null when it takes the device's own rate.
        std::shared_ptr<IqRateFeed> feed;
        // THE DSP THREAD'S TIME IN THIS INSTANCE'S process() since takeIqCostText() last said, and the frames it was NOT handed because the DSP
        // thread was behind (processIq): counted, never silent. shedReported is what the log digest has already said.
        std::uint64_t costNs = 0;
        std::uint64_t lastNs = 0;   // what its latest process() call cost: the credit it needs to run again while shedding
        std::uint64_t shedFrames = 0;
        std::uint64_t shedReported = 0;
        // The plugin's own thread and this handle's queue on it (core/iq_decode_worker.hpp); both null for a decoder called inline.
        // Held by pointer: instances move between vectors while the thread runs.
        std::shared_ptr<DecodeLane> lane;
        std::shared_ptr<DecodeWorker> worker;
    };

    // An image decoder takes EITHER stream (SSTV wants demodulated audio, LRPT
    // wants complex baseband), so unlike the two above, the instance has to
    // carry which one it asked for.
    struct ImageInstance {
        const CascadeImageDecoderApi* api = nullptr;
        const CascadeImageInputApi* input = nullptr;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
        void* handle = nullptr;
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;  // as Instance::key
        std::string partial;
        std::uint32_t inputKind = CASCADE_INPUT_AUDIO;
        AudioResample resample;  // audio-input image decoders only
        std::shared_ptr<IqRateFeed> feed;  // I/Q-input image decoders only, as IqInstance::feed
        std::uint64_t costNs = 0;        // as IqInstance (I/Q-input only)
        std::uint64_t lastNs = 0;
        std::uint64_t shedFrames = 0;
        std::uint64_t shedReported = 0;
        std::size_t statusIndex = 0;
        // ONE FLAG FOR BOTH POLLS. A permanent failure is a property of the
        // instance and not of the call that reported it, so an image decoder
        // whose poll_text gives up stops being asked for pictures too.
        bool failed = false;
        std::shared_ptr<DecodeLane> lane;      // as IqInstance (I/Q-input only)
        std::shared_ptr<DecodeWorker> worker;
    };

    // ONE PLUGIN'S CLAIM ON THE SPEAKERS, riding on a decoder instance.
    //
    // It holds no handle of its own because CASCADE_CAP_AUDIO_OUT has no
    // create(): `handle` is borrowed from whichever decoder instance this
    // plugin produced, and destroyInstances() must therefore drop these BEFORE
    // it destroys the instances they point at.
    //
    // Everything else here exists so the real-time pull allocates nothing. The
    // plugin's rate is almost never the sink's, and a resampler emits a
    // variable number of samples per call while the sink needs an exact block,
    // so the converted audio lands in a small FIFO and the block is taken from
    // that. `fifoHead` is an index rather than an erase: at 48 kHz this runs
    // every few milliseconds for as long as the user is listening.
    struct AudioInstance {
        const CascadeAudioOutApi* api = nullptr;
        void* handle = nullptr;  // borrowed from a decoder instance
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;
        std::uint32_t rateHz = 0;
        std::uint32_t channels = 1;
        // Set when pull() returns negative - the ABI's "stopped producing for
        // good". The instance is never pulled or asked active() again.
        bool stopped = false;
        // Said once, when this instance asked for the speakers while another
        // already had them. Cleared when it stops asking, so a plugin that
        // contends again after a real change of mind is heard from again.
        bool contentionLogged = false;
        // One resampler per output channel, from rateHz to the sink rate; null
        // when the two agree. Two of them for the same reason the pipeline has
        // two: a resampler is a state machine and one instance cannot carry
        // two signals.
        std::unique_ptr<cascade::dsp::RationalResampler> rsL;
        std::unique_ptr<cascade::dsp::RationalResampler> rsR;
        std::vector<float> pullBuf;  // interleaved, handed to the plugin
        std::vector<float> inL, inR;
        std::vector<float> fifoL, fifoR;
        std::size_t fifoHead = 0;
        // Set when the borrowed handle is served by the plugin's own thread: active() and pull() are made there, and what they gave is
        // read from this lane.
        std::shared_ptr<DecodeLane> lane;
    };

    // ONE PLUGIN'S TRANSMIT CLAIM, riding on a decoder instance exactly as an
    // AudioInstance does and for the same reason: it holds no handle of its own, so
    // destroyInstances()/removePluginLocked() drop these BEFORE the instance whose
    // handle they borrow.
    struct TxInstance {
        const CascadeTxAudioApi* api = nullptr;
        void* handle = nullptr;  // borrowed from a decoder instance
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;
        bool active = false;   // the last active() reading
        bool asked = false;    // active() has been non-zero at least once
        bool stopped = false;  // pull() returned negative: never pulled or asked again
    };
    static constexpr std::size_t kNoTx = static_cast<std::size_t>(-1);
    // Lock held; the real-time body of pollTxAudio.
    void pollTxAudioLocked();
    // Folds each instance's `asked` into txAsked_ (so a rebuild does not forget it).
    void foldTxAskedLocked();

    // Recorded by the real-time path, written out by pollAudioDiagnostics on
    // the GUI thread. FIXED STORAGE and a fixed-size array, because the thread
    // that fills one of these is not allowed to allocate - a std::string here
    // would put a heap call in the audio path for the sake of a log line.
    struct AudioEvent {
        enum class Kind { Started, Stopped, Contended } kind = Kind::Started;
        char name[64] = {0};
        // Whoever has the speakers, for a Contended event - a line that names
        // only the loser leaves the user hunting for which plugin to stop.
        char holder[64] = {0};
        std::uint32_t rateHz = 0;
        std::uint32_t channels = 0;
        std::uint32_t sinkRateHz = 0;
    };
    static constexpr std::size_t kMaxAudioEvents = 8;

    // Enough converted audio to absorb one large block plus the ragged
    // remainder a resampler leaves. Sized once, at rebuild.
    static constexpr std::size_t kAudioFifoFrames = 16384;

    // No plugin is playing. std::size_t, not -1 in an int, because it indexes
    // audioInstances_.
    static constexpr std::size_t kNoAudio = static_cast<std::size_t>(-1);

    // Fills one instance's FIFO and takes `frames` out of it. Called with the
    // lock held, from the real-time path only.
    void pullAudioLocked(AudioInstance& a, float* left, float* right, std::size_t frames);
    // Records a transition for pollAudioDiagnostics. Lock held, no allocation.
    // `holder` is the instance currently holding the speakers, for a Contended
    // event, and null otherwise.
    void noteAudioEventLocked(AudioEvent::Kind kind, const AudioInstance& a,
                              const AudioInstance* holder);

    // A plugin is third-party code: an absurd width/height must not make the
    // host try to allocate it. CASCADE_IMAGE_MAX_DIM bounds each side; this
    // bounds the product, which is what actually gets allocated.
    static constexpr std::size_t kMaxImagePixels = 64u * 1024u * 1024u;

    // DESTROYS EVERY INSTANCE WITH THE LOCK DROPPED, which is why it takes the
    // caller's lock rather than assuming one is held.
    //
    // A PLUGIN'S destroy() IS THIRD-PARTY CODE THAT MAY CALL THE HOST BACK.
    // Survey Engine 0.1.0 finishes the dwell in progress from destroy(), which
    // asks the host for the time and, when it is sweeping, asks it to retune;
    // the host's tune service ends in AppWindow::applyRetuneNow, which calls
    // PluginRunner::retune, which takes this same mutex_. Held across
    // destroy(), that is a non-recursive mutex re-locked on its own thread:
    // libc++ aborts (reported from Android on every exit of the app) and
    // MSVC's throws "resource deadlock would occur" out of the plugin's
    // destroy, unwinding through the plugin boundary into std::terminate.
    //
    // So the instances are MOVED OUT under the lock - after which the runner
    // holds nothing, and the DSP thread, should it take the lock meanwhile,
    // correctly finds nothing to feed - the lock is dropped, destroy() runs on
    // the moved-out copies, and the lock is retaken before returning, so a
    // caller sees exactly the state a function that never let go would leave.
    void destroyInstances(std::unique_lock<stall::TaggedMutex>& lock);
    // WHAT ONE PLUGIN'S BUILD PRODUCES, held OUTSIDE the runner until it is published (freeze diagnosis P1/P6, stage A). The create() calls are third-party code
    // of unbounded duration; they used to run with mutex_ held, which stopped the window (pollImages) and the sound (processIq) behind them. buildPlugin() fills
    // one of these without the lock - nobody else can see it, so nothing can call into a handle it holds - and publishLocked() appends it to the runner's vectors
    // under the lock, in one step. Status rows are indexed from 0 here and shifted by publishLocked().
    struct Stage;
    // Creates every instance ONE plugin declares into `s`, against the rates and centre `s` carries. NO LOCK HELD, none taken: it touches no member of the runner.
    static void buildPlugin(const LoadedPlugin& lp, Stage& s);
    // Lock held. Appends the stage to the runner: instances, status rows (shifted), speakers, transmit claims, processors; bumps statusGen_.
    void publishLocked(Stage& s);
    // Lock held. Tells the stage's I/Q instances the centre if it moved since the stage was built against `s.centreHz` (a retune() that arrived meanwhile).
    void retuneStageLocked(Stage& s);
    // NO LOCK HELD. Destroys a stage's instances that will never be published, with the plugin-call discipline destroyInstances uses.
    static void discardStage(Stage& s);
    // Lock held. Whether a stage built for `lp` may still be published: the same clear() as it was built under, not stopped, not dormant. (The rates are decided by the caller through buildEpoch_, and a plugin switched off meanwhile is the engine's pass to act on: neither is checked here.)
    bool stageStillWantedLocked(const LoadedPlugin& lp, const Stage& s) const;
    // Lock held. Removes the "starting" row of `key`, if any.
    void dropStartingRowLocked(const std::string& key);
    // Lock held. Marks `key` as starting: a row, and the key in starting_.
    void markStartingLocked(const LoadedPlugin& lp);
    // Lock held. Takes the starting mark (row and key) off every plugin in the list.
    void unmarkStartingLocked(const std::vector<const LoadedPlugin*>& plugins);
    // Lock held on entry and on return; DROPPED while the creates run. Every plugin in `wanted` has been marked starting. Builds each into a Stage with the lock
    // dropped, then publishes the ones still wanted (or builds again against the new rates when a rebuild() came meanwhile; discards when stopped, switched off or
    // cleared) and takes the marks off. The body rebuild() and startPlugin() share.
    void buildAndPublishLocked(std::vector<const LoadedPlugin*> wanted, std::unique_lock<stall::TaggedMutex>& lock);
    // The per-plugin counterpart of destroyInstances(): moves ONE plugin's
    // instances out (the rest stay, with their status rows re-indexed), drops
    // the lock, destroys them, retakes it.
    void removePluginLocked(const std::string& key, std::unique_lock<stall::TaggedMutex>& lock);
    void processAudioNow(const float* mono, std::size_t frames);
    template <class Inst>
    bool feedAudioLocked(Inst& i, const float* mono, std::size_t frames);
    void pollLocked();
    void pollIqLocked();
    // processIq's body (the whole of it, but for the tests' wait).
    void processIqNow(const float* interleaved, std::size_t frames, std::size_t backlogFrames, std::size_t ringFrames);
    // Lock held. Gives the stage's I/Q-fed instances their thread and queues, plugin by plugin (publishLocked).
    void startWorkersLocked(Stage& s);
    // Lock held. What the decoders' threads have to say: their text, and the ones that have failed.
    void collectWorkersLocked();
    // NO LOCK HELD. Ends the threads of instances that are about to be destroyed, waiting kIqStopWait (and kIqStopStarvedExtra while the PC starves them) for all of them together.
    // Returns the ones that did not end: their handles must not be destroyed.
    static std::vector<const DecodeWorker*> stopWorkers(const std::vector<Instance>& audio, const std::vector<IqInstance>& iq,
                                                        const std::vector<ImageInstance>& image);
    // One image instance's poll_image(), the guarded copy and release_image(), into `out`; `width`/`height` follow a picture taken.
    // false: the decoder has failed for good. The caller keeps the handle's other calls out (the lock, or the worker held).
    static bool takePicture(fault::Slot* slot, const CascadeImageDecoderApi* api, void* handle, HostImage& out, std::uint32_t& width,
                            std::uint32_t& height);
    // Lock held, DSP thread. Hands each conversion's finished samples to the live instances that read it; `block` marks this call, so a
    // conversion that several instances share is drained once. No more than `budget` converted samples per conversion per call.
    // `gate` is the block's shedding gate (processIq) or null when the ring is not backlogged. Returns the converted samples taken
    // from the conversions, which is how settleIqConversionsForTest knows there is nothing left in them.
    struct ShedGate;
    std::size_t deliverIqLocked(std::uint64_t block, std::size_t budget, ShedGate* gate = nullptr);
    // Lock held. The conversion already running at these rates, or null.
    std::shared_ptr<IqRateFeed> findFeedLocked(double inRateHz, double outRateHz) const;
    // Lock held. Calls fn(IqRateFeed&) once for each distinct conversion that an instance reads.
    template <class Fn>
    void forEachFeedLocked(Fn&& fn) const {
        std::vector<const IqRateFeed*> seen;
        const auto one = [&](const std::shared_ptr<IqRateFeed>& feed) {
            if (!feed) { return; }
            for (const IqRateFeed* f : seen) {
                if (f == feed.get()) { return; }
            }
            seen.push_back(feed.get());
            fn(*feed);
        };
        for (const IqInstance& i : iqInstances_) { one(i.feed); }
        for (const ImageInstance& i : imageInstances_) { one(i.feed); }
    }
    // What a conversion hands the decoders in one process() call, and the buffer it is copied into. Sized when a conversion is published:
    // the DSP thread never allocates for it.
    static constexpr std::size_t kIqDeliverChunk = 16384;
    std::vector<std::complex<float>> iqDeliverBuf_;
    std::uint64_t iqBlock_ = 0;
    // The log digest of samples conversions dropped (pollAudioDiagnostics; GUI thread).
    std::chrono::steady_clock::time_point iqDigestAt_{};
    // Where the next shedding block starts its rotation (an index across iqInstances_ then imageInstances_).
    std::size_t shedStart_ = 0;
    std::int64_t shedCreditNs_ = 0;   // the decoders' time credit while the ring is backlogged (ShedGate)
    // (public, tests and the log) frames not handed to decoders since the runner was made, summed over its instances.
public:
    std::uint64_t iqShedFrames() const;
    // WHAT EACH I/Q DECODER IS DOING, read-only, for whoever decides which decoders may stay awake (0.99.120, lane DT2). One row per I/Q or image
    // instance that is created and not failed. Nothing here is taken or reset (takeIqCostText() belongs to the log digest). Counters are totals since
    // the instance was created; a rate is two readings and a clock. Takes the runner's lock for a moment (as the publish reads do, within
    // kPublishWait): false = the DSP thread held it, nothing was written, ask again later. Safe from any thread but the DSP thread.
    struct IqWorkerState {
        std::string key;                  // the module file name (pluginKey), as hasInstances()/startPlugin() take it
        std::string name;                 // the plugin's display name
        bool ownThread = false;           // false: called inline on the DSP thread (no queue; costNs stays 0, then see shedFrames only)
        double queueFill = 0.0;           // 0.0 empty .. 1.0 full: how far behind the stream the decoder is (0 for an inline one)
        std::uint64_t shedFrames = 0;     // frames of the radio's stream the decoder was not handed (full queue or the DSP thread behind)
        std::uint64_t costNs = 0;         // wall time spent inside the decoder's process(), in all
    };
    bool iqWorkerStates(std::vector<IqWorkerState>& out) const;
private:
    // Status text from the image decoders fed by `inputKind`, into the same
    // line queue as everything else: an image decoder reports its progress and
    // its failures as text, and a second log for it would only hide them.
    void pollImageTextLocked(std::uint32_t inputKind);
    // Shared by both poll paths: appends `bytes` of decoder output to
    // `partial`, emits every complete line, keeps any tail. One
    // implementation, because two would eventually disagree about where a
    // line ends.
    void absorbLocked(const std::string& name, std::string& partial, const char* data,
                      std::size_t bytes);
    // Records that one instance has failed permanently: the status row it was
    // built with becomes PollFailed with a sentence the panel already knows how
    // to draw, and one line goes into the decoder log so the failure is written
    // where everything else the decoder said is written. Called once per
    // instance, on the transition, by whichever poll saw the negative return.
    void failLocked(std::size_t statusIndex, const std::string& name, const fault::Slot* slot = nullptr);

    // One in-chain processor. Created at rebuild on the control thread,
    // run by processAudioChain on the DSP thread, destroyed with the lock
    // dropped like every other instance.
    struct ProcessorInstance {
        const CascadeAudioProcessorApi* api = nullptr;
        void* handle = nullptr;
        // The containment's slot for this instance's plugin (core/plugin_fault.hpp): what the guarded calls are made through, and what the
        // hot loops ask, one atomic load, before they feed or pull an instance whose plugin has been switched off.
        fault::Slot* slot = nullptr;
        std::string name;
        std::string key;  // as Instance::key
        std::string title;
    };
    // See the declaration of buildPlugin. Defined here, after every instance type it holds.
    struct Stage {
        // The rates and centre this stage was built against: copied under the lock at the moment the build was claimed.
        double audioRateHz = 0.0;
        double iqRateHz = 0.0;
        double centreHz = 0.0;
        std::uint64_t epoch = 0;        // buildEpoch_ then: a rebuild() since makes the stage stale (built again against the new rates)
        std::uint64_t clearEpoch = 0;   // clearEpoch_ then: a clear() since discards it
        std::string key;           // the plugin's key (pluginKey)
        std::vector<Instance> instances;
        std::vector<IqInstance> iqInstances;
        std::vector<ImageInstance> imageInstances;
        std::vector<AudioInstance> audioInstances;
        std::vector<TxInstance> txInstances;
        std::vector<ProcessorInstance> processors;
        std::vector<DecoderStatus> status;   // indexed from 0; the instances' statusIndex points here until publishLocked() shifts both
        // Conversions publishLocked() found it did not need (the runner already had one at that rate): ending one joins its thread, so they
        // are released with the lock down.
        std::vector<std::shared_ptr<IqRateFeed>> retiredFeeds;
        std::size_t audioImageCount = 0;
        std::size_t iqImageCount = 0;
        bool empty() const {
            return instances.empty() && iqInstances.empty() && imageInstances.empty() && processors.empty();
        }
    };
    // Frames the interleaved scratch is sized for at rebuild; a larger block
    // grows it once (the pipeline's own buffers follow the same rule).
    static constexpr std::size_t kChainReserveFrames = 16384;

    std::atomic<std::uint32_t> radio_{1};
    mutable stall::TaggedMutex mutex_{"plugin-runner"};   // tagged: a freeze report names who holds it (core/stall_context.hpp)
    // mutex_ for a publish read: true when taken within kPublishWait.
    bool lockForPublish(std::unique_lock<stall::TaggedMutex>& lock) const;
    void noteSkippedPublish(std::int64_t nowNs, std::uint64_t skipped) const;
    void feedSnapshotLocked(std::size_t& active, std::vector<std::string>& feedingKeys) const;
    std::uint32_t txBitsLocked(const std::string& pluginKey) const;
    // WHAT THE PUBLISH READS ANSWERED LAST, under publishMutex_ - which is only ever held to copy these, never while waiting for mutex_. Taken after mutex_
    // where both are held. The strings keep their room, so a settled pass allocates nothing.
    struct PublishKept {
        std::size_t active = 0;
        std::vector<std::string> feeding;
        std::uint64_t gaps = 0;
        std::uint64_t gapFrames = 0;
        bool playing = false;
        std::string audioName;     // audioPathSnapshot's
        std::string playingName;   // playingPlugin's
        std::map<std::string, std::uint32_t> txBits;
        std::vector<DecoderStatus> status;
        std::uint64_t statusGen = 0;
        std::vector<IqShedRow> shed;   // publishIqShed's
        double shedRateHz = 0.0;
        bool shedRead = false;
    };
    mutable std::mutex publishMutex_;
    mutable PublishKept publishKept_;
    mutable std::atomic<std::uint64_t> publishSkipped_{0};   // reads answered without the lock (lockForPublish)
    mutable std::atomic<std::uint64_t> publishWaits_{0};     // reads that waited for it
    mutable std::atomic<std::int64_t> publishMissNs_{0};     // steady_clock ns at which a wait last ran out (0: the lock was free the last time it was asked for)
    mutable std::atomic<std::int64_t> publishLogNs_{0};      // ...and when the count of skipped reads was last written to the log
    mutable std::atomic<std::uint64_t> publishLogged_{0};    // ...and what it was then
    std::atomic<std::int64_t> publishLogEveryNs_{60LL * 1000LL * 1000LL * 1000LL};   // one line a minute (a test shortens it)
    // The keys whose create() is running right now, outside the lock (see Stage). Under mutex_. A key here is not started a second time and is not built by a
    // rebuild(); the thread that builds it publishes it, or builds it again when the rates changed meanwhile.
    std::vector<std::string> starting_;
    // Moves with every rebuild(): a stage built against an older one is stale. (clear() does not move it: it has clearEpoch_.)
    std::uint64_t buildEpoch_ = 0;
    // Moves with every clear() (the modules are about to be unloaded): a stage built before it is destroyed, never rebuilt.
    std::uint64_t clearEpoch_ = 0;
    // True from the instant rebuild() has destroyed the old instances to the instant it has published the new ones (its builds run outside the lock): the stream
    // clock is not advanced meanwhile, because nothing is being fed and an instance is promised that the count is what it has received.
    bool rebuilding_ = false;
    std::vector<ProcessorInstance> processors_;
    std::vector<float> chainBuf_;
    std::uint64_t processorNonFinite_ = 0;
    std::shared_ptr<StreamClock> clock_;
    // Read only inside rebuild(), under the same lock as everything else, so
    // a stop that arrives while the DSP thread is running cannot race the
    // instance vectors it decides the contents of.
    PluginStopSet stopped_;
    // The plugins put to sleep (AUTO and not wanted), applied by rebuild() the
    // way stopped_ is and under the same lock; see setDormant().
    PluginStopSet dormant_;
    std::vector<Instance> instances_;
    std::vector<IqInstance> iqInstances_;
    std::vector<ImageInstance> imageInstances_;
    // How many image instances take each stream. Kept so the real-time path can
    // decide whether it has anything to feed without walking the vector.
    std::size_t audioImageCount_ = 0;
    std::size_t iqImageCount_ = 0;
    std::vector<TxInstance> txInstances_;
    std::size_t txHolder_ = kNoTx;  // index into txInstances_
    std::vector<std::string> txGranted_;  // module file names holding the TRANSMIT grant
    std::vector<std::string> txAsked_;    // module file names that have asked, kept across rebuilds
    std::shared_ptr<TxAudioLink> txLink_;
    std::vector<float> txPullBuf_;  // reserved at build; pull() writes into it
    std::vector<AudioInstance> audioInstances_;
    // Index into audioInstances_ of the plugin holding the speakers, or
    // kNoAudio. FIRST WINS: the search runs in rebuild order and stops at the
    // first instance that says it is active, so two plugins asking at once is
    // decided by load order and not by which block the question was asked in.
    std::size_t playing_ = kNoAudio;
    std::array<AudioEvent, kMaxAudioEvents> audioEvents_{};
    std::size_t audioEventCount_ = 0;
    std::uint64_t audioGaps_ = 0;
    std::uint64_t audioGapFrames_ = 0;
    // What pollAudioDiagnostics last reported, so the once-a-minute digest
    // reports the minute rather than the session. GUI thread only.
    std::uint64_t audioGapsReported_ = 0;
    std::uint64_t audioGapFramesReported_ = 0;
    std::chrono::steady_clock::time_point audioDigestAt_{};
    std::vector<DecoderStatus> status_;
    // statusGeneration(): bumped under mutex_ wherever status_ is written.
    std::atomic<std::uint64_t> statusGen_{0};
    double audioRateHz_ = 0.0;
    double iqRateHz_ = 0.0;
    double centreHz_ = 0.0;
    // A retune() that found mutex_ busy. Value first, then the flag (release); the
    // DSP thread exchanges the flag under mutex_ and then reads the value, so it
    // sees the newest centre or a newer one, never an older one than it was told.
    // Cleared by every path that sets centreHz_ itself (a direct retune, rebuild).
    std::atomic<double> pendingCentreHz_{0.0};
    std::atomic<bool> pendingCentre_{false};
    // Lock held. Moves the centre and tells the I/Q instances. The body of retune().
    void retuneLocked(double centreHz);
    // Lock held. Applies a centre retune() left behind, if there is one.
    void applyPendingCentreLocked();
    std::size_t audioFed_ = 0;
    std::size_t iqFed_ = 0;

    // Bounded so a chatty decoder cannot grow this without limit when the GUI
    // is not draining (minimised, or a modal open). Oldest lines are dropped;
    // a decoder log is a tail, and stalling the DSP thread to preserve
    // history would be the wrong trade.
    static constexpr std::size_t kMaxPendingLines = 2000;
    std::deque<DecodedLine> pending_;

    // Scratch for poll_text, reused so the real-time path allocates nothing.
    std::vector<char> pollBuf_;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_PLUGIN_RUNNER_HPP
