// plugin_pressure.hpp - WHEN THE COMPUTER IS SHORT OF PROCESSOR TIME, PUT TO SLEEP THE PLUGIN DECODERS NOBODY IS USING (lane TB1, 0.99.120).
//
// THE ORDER (owner, 9 Dec 2026): "if there isnt enough thread can you turn off plugins that are talking threads that are no longer being
// used". The released 0.99.119 runs every awake wide-signal decoder on the radio's one DSP thread; lane DT2 gives each its own thread. Either
// way a computer with more awake decoders than it can run must not starve the one the user is using. This is the PURE policy that decides
// WHO sleeps and WHO wakes and WHEN. It knows no thread, no window and no plugin: it is fed the decoders' states and the load, with the clock
// passed in, and it answers with actions. The engine does the sleeping and waking (the same dormant path the 30-second idle rule uses) and the
// two windows say so; none of that is here. Nothing it does is written to settings: a sleeping plugin is not a STOPPED one, the next start of
// the program begins as the user left it.
//
// IN USE (never slept by this) is a fact the host already has; no signal is added to the plugin interface. See classifyUse().
// SHORT is measured by loadSampleShort() and confirmed over time. See PressureConfig.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PLUGIN_PRESSURE_HPP
#define CASCADE_CORE_PLUGIN_PRESSURE_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_run.hpp"

namespace cascade::core {

// --- IN USE ---------------------------------------------------------------------------------------------------------------------------

// Everything the host knows about one decoder plugin, once per engine pass. `id` is the run id (pluginRunId).
struct PressureDecoder {
    std::string id;
    // Fed by the engine's own lifecycle right now (it has instances), NOT counting a pause this policy made. A plugin the lifecycle has put to
    // sleep (AUTO and unused for 30 s) or the user stopped is awake=false and not this policy's business; one the policy paused is passed with
    // awake=false too - the policy remembers its own pauses.
    bool awake = false;
    PluginRun mode = PluginRun::Auto;
    // ALWAYS set during THIS run of the program (a START or preset press, the keep-running tick), as opposed to read from the settings file at
    // launch. Only meaningful with mode == Always.
    bool pinnedThisSession = false;
    // The signals of core/plugin_run.hpp (window, map page, radar scope, patch node, speakers, Decoder output window, browser, text sink,
    // standing duty): computed by the engine's pluginUseOfKeyed.
    PluginUse use;
    // What the host knows beyond those, by plugin (false where it cannot tell: see "UNSURE" in the report, which all keep the plugin awake):
    bool recording = false;   // it is writing to a file (a recording or a log the user started)
    bool reader = false;      // another plugin, the patch page or the program interface (port 8074) is reading its output
    bool scheduled = false;   // a scan or timed entry the user set is driving it
    bool keyed = false;       // it holds a transmit key (putting it down would unkey)
    // What it costs, in one unit across plugins (the engine's per-plugin measure of recent processing time): larger sleeps first. 0 = unknown.
    std::uint64_t costNs = 0;
};

// Why a decoder counts as IN USE; None = unused.
enum class UseReason {
    None = 0,
    OwnWindow,       // one of its windows or panels is shown
    MapPage,         // its map page is open
    RadarScope,      // the radar scope shows (every track source)
    PatchNode,       // a running patch node names it
    Speakers,        // it holds the speakers
    DecoderOutput,   // the Decoder output window is open and it is a text decoder
    Browser,         // a browser session is watching it
    TextSink,        // its output is wired to a Text sink
    Standing,        // a standing duty (an in-chain audio processor, a host client with nothing else to wake it)
    Pinned,          // the user pressed START on it or ticked keep running
    Recording,       // writing to a file
    Reader,          // read by another plugin, the patch page or the program interface
    Schedule,        // driven by a scan or timed entry
    Keyed,           // holds a transmit key
};
// The words the log line uses ("window open", ...). Never null; "" for None.
const char* useReasonWord(UseReason r);

struct PressureConfig {
    // Does a plugin set to ALWAYS (keep running, or START) count as in use whatever the signals say? true = the owner's brief taken literally:
    // a pin is the user saying "run this", so it is never slept. false = a pin counts only if it was made during this run of the program; one
    // read from the settings file at launch, with no window, sound or reader, is unused. THE ONE DECISION THIS LANE ASKS OF THE OWNER (report).
    bool pinnedAlwaysCounts = true;
    // Does a plugin that only the BROAD signals want - the radar scope (every track source), the Decoder output window (every text decoder), a
    // browser connecting (every track and picture source) - count as in use? true = yes, it keeps running (the side that never starves what the
    // person may be looking at). false = it is unused, and sleeps after the plugins nothing wants at all; its own window or map page still protects it.
    bool herdSignalsCount = true;
    // SHORT must hold this long before the first plugin is slept; a sample that is not short does not end it until this long has passed.
    std::int64_t shortAfterMs = 4000;
    std::int64_t shortGapMs = 1000;
    // One plugin per step: the pause to see the effect of the last one, before the next sleep or the next wake.
    std::int64_t settleMs = 5000;
    // ROOM: no short sample for this long before a slept plugin is woken again (hysteresis: much longer than shortAfterMs so it does not flap).
    std::int64_t roomAfterMs = 60000;
    // A room wake followed by a sleep within this long doubles roomAfterMs for the next one (at most 8 times the base); a room wake that
    // survives calmAfterMs without a sleep puts it back.
    std::int64_t flapWindowMs = 120000;
    std::int64_t calmAfterMs = 300000;
    int maxBackoffShift = 3;
};

// The one rule: unused <=> UseReason::None. It looks only at the signals; whether the plugin is awake is the policy's own question.
UseReason classifyUse(const PressureDecoder& d, const PressureConfig& cfg);

// --- SHORT ----------------------------------------------------------------------------------------------------------------------------

// One reading of the load, taken once per engine pass.
struct PressureLoad {
    // Cumulative count of stream the awake decoders were NOT given: the gate's shed frames on 0.99.119, plus a worker's full-queue drops with
    // DT2's threads. Any rise since the last reading is a short sample.
    std::uint64_t droppedTotal = 0;
    // With DT2's workers: decoder threads that are busy now, and the processors they can have (logical processors minus the DSP thread's).
    // More busy than processors is a short sample. processorsForDecoders == 0 means "not known": that rule is then not applied.
    unsigned busyWorkers = 0;
    unsigned processorsForDecoders = 0;
};
// A single reading is short when droppedTotal rose past `previousDropped`, or busyWorkers exceeds a known processorsForDecoders.
bool loadSampleShort(const PressureLoad& now, std::uint64_t previousDropped);

// --- THE POLICY -----------------------------------------------------------------------------------------------------------------------

enum class PressureStep { Sleep, Wake };
enum class PressureWhy { Short, NowInUse, Room };
struct PressureAction {
    PressureStep step = PressureStep::Sleep;
    PressureWhy why = PressureWhy::Short;
    std::string id;
    bool operator==(const PressureAction& o) const { return step == o.step && why == o.why && id == o.id; }
};

class PluginPressurePolicy {
public:
    explicit PluginPressurePolicy(PressureConfig cfg = {});

    // ONE CALL PER ENGINE PASS with the clock (ms, any steady origin). Returns what the engine must do now, usually nothing:
    //  - a plugin this policy paused that is now IN USE wakes AT ONCE, whatever the load and the settle pause;
    //  - while SHORT is confirmed, ONE awake unused decoder sleeps, the most costly first (ties by id), then settleMs pass before the next;
    //  - after roomAfterMs without a short sample, ONE paused decoder wakes, the cheapest first, settleMs apart.
    // Decoders absent from the list, or no longer eligible (STOPPED), are forgotten: no action, no longer reported paused.
    std::vector<PressureAction> step(std::int64_t nowMs, const PressureLoad& load, const std::vector<PressureDecoder>& decoders);

    bool paused(const std::string& id) const;
    std::vector<std::string> pausedIds() const;   // in the order they were paused
    // SHORT has been confirmed and is still going on (a short sample within shortGapMs).
    bool shortNow() const { return shortConfirmed_; }
    // The last step found SHORT confirmed and nothing left to sleep: every awake decoder is in use. The existing notice (lane MU1) is what tells
    // the user then; the policy only says it is so.
    bool onlyInUseLeft() const { return onlyInUseLeft_; }
    // How long a room wake waits now (the base roomAfterMs shifted by the flap back-off).
    std::int64_t roomAfterNowMs() const;

private:
    struct Paused {
        std::string id;
        std::uint64_t costNs = 0;
    };
    PressureConfig cfg_;
    std::vector<Paused> paused_;
    std::uint64_t lastDropped_ = 0;
    bool haveDropped_ = false;
    bool shortConfirmed_ = false;
    bool onlyInUseLeft_ = false;
    std::int64_t shortSinceMs_ = -1;      // start of the current run of short samples, -1 none
    std::int64_t lastShortMs_ = -1;       // the latest short sample
    std::int64_t lastActionMs_ = -1;      // the latest sleep or wake made for load
    std::int64_t lastRoomWakeMs_ = -1;
    int backoffShift_ = 0;
};

// The sentence both windows show where the plugin list shows a plugin's state. English key; translated by the tree's rules (machine-made).
std::string pausedPluginSentence(const std::string& pluginName);

}  // namespace cascade::core

#endif  // CASCADE_CORE_PLUGIN_PRESSURE_HPP
