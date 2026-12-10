// plugin_pressure.hpp - WHEN THE COMPUTER IS SHORT OF PROCESSOR TIME, OFFER THE USER TO CLOSE THE PLUGINS NOBODY IS USING (lane TB1, 0.99.120).
//
// THE ORDER (owner, 9 Dec 2026): "if there isnt enough thread can you turn off plugins that are talking threads that are no longer being used",
// CHANGED the same afternoon to: "tell the user you want to close threads to save and offer them to close plugins leave it to the user's decision".
// So THE PROGRAM NEVER PAUSES, SLEEPS OR STOPS A PLUGIN BY ITSELF BECAUSE PROCESSORS ARE SHORT. When it is short it says so, lists the running
// plugin decoders that nothing is using (most costly first, with a plain measure of what each costs), pre-ticks them, lists the ones that ARE in use
// separately (not ticked), and waits. "Close these" is the plugin's existing STOP; "Keep everything running" is a no.
//
// WHO IS OFFERED (main session, under the owner's standing delegation): an AUTO plugin goes dormant by itself 30 s after nothing wants it, so one that nothing
// wants is NOT offered and the program does not bring that dormancy forward. The candidates that matter are the PINNED ones (ALWAYS) that nothing is reading,
// hearing, recording or showing; a pin never protects a plugin from being OFFERED, since the user decides. Listed as UNUSED (pre-ticked): a pin kept from an
// earlier run. Listed as IN USE (not ticked): everything with a signal, a pin made this run, and a plugin only the scope, the Decoder output page or a browser wants.
//
// This file is the PURE half: it knows no thread, no window and no plugin. It is fed the decoders' states and the load once per engine pass, with the
// clock passed in, and answers with the offer to show (or none). The engine owns the answers (Stop through the one door it already has) and the two
// windows draw the notice; none of that is here. Nothing here is written to settings and nothing is sent.
//
// IN USE is a fact the host already has: no signal is added to the plugin interface (classifyUse). SHORT is measured by loadSampleShort and confirmed over time.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PLUGIN_PRESSURE_HPP
#define CASCADE_CORE_PLUGIN_PRESSURE_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_run.hpp"

namespace cascade::core {

// --- IN USE ---------------------------------------------------------------------------------------------------------------------------

// Everything the host knows about one decoder plugin, once per engine pass. `id` is the run id (pluginRunId).
struct PressureDecoder {
    std::string id;
    std::string name;          // the display name the notice shows
    // It is running now: it has instances. A plugin the lifecycle has put to sleep (AUTO and unused for 30 s), one the user stopped, one still being created: false.
    bool awake = false;
    PluginRun mode = PluginRun::Auto;
    // ALWAYS set during THIS run of the program (a START or preset press, the keep-running tick), as opposed to read from the settings file at launch.
    bool pinnedThisSession = false;
    // The signals of core/plugin_run.hpp (window, map page, radar scope, patch node, speakers, Decoder output window, browser, text sink, standing duty).
    PluginUse use;
    // What the host knows beyond those, by plugin (false where it cannot tell; every unsure case is set by the engine to the side that keeps it listed as IN USE):
    bool recording = false;   // it is writing to a file the user started
    bool reader = false;      // another plugin, the patch page or the program interface (port 8074) is reading its output
    bool scheduled = false;   // a scan or timed entry the user set is driving it
    bool keyed = false;       // it holds a transmit key
    // What it costs: thousandths of ONE processor over the recent window (500 = half a processor). Larger is listed first. 0 = not measured.
    std::uint32_t cpuPermille = 0;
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
    Standing,        // a standing duty
    Pinned,          // the user pressed START on it or ticked keep running
    Recording,       // writing to a file
    Reader,          // read by another plugin, the patch page or the program interface
    Schedule,        // driven by a scan or timed entry
    Keyed,           // holds a transmit key
};
// The words the log line uses ("window open", ...). Never null; "" for None.
const char* useReasonWord(UseReason r);

struct PressureConfig {
    // The offer is shown at all (the one setting "Do not offer to close plugins when the computer is short", inverted). The engine passes it.
    bool enabled = true;
    // SHORT must hold this long before it is confirmed; a sample that is not short does not end a run until shortGapMs has passed.
    std::int64_t shortAfterMs = 4000;
    std::int64_t shortGapMs = 1000;
    // The shortage is over when no short reading has come for this long: the notice goes away by itself, and a LATER shortage may be offered again.
    std::int64_t endAfterMs = 15000;
};

// The one rule: unused <=> UseReason::None. It looks only at the signals; whether the plugin is awake is the caller's question.
// A pin counts as use only if the user made it DURING THIS RUN (START or a preset pressed, keep running ticked): his own act. A pin kept from an
// earlier run protects nothing: it is the very thing the offer is for. The broad signals (radar scope, Decoder output window, browser) count as use.
UseReason classifyUse(const PressureDecoder& d);
// A pin read from the settings file at launch (ALWAYS, not pressed this run): the notice says "set to keep running" against it.
bool pinnedEarlier(const PressureDecoder& d);

// --- SHORT ----------------------------------------------------------------------------------------------------------------------------

// One reading of the load, taken once per engine pass.
struct PressureLoad {
    // Cumulative count of stream the awake decoders were NOT given: the gate's shed frames on 0.99.119, plus a worker's full-queue drops with DT2's
    // threads. Any rise since the last reading is a short sample (a fall - a rebuilt runner, a closed plugin - is not).
    std::uint64_t droppedTotal = 0;
    // With DT2's workers: decoder threads busy now, and the processors they can have (logical processors minus the DSP thread's). More busy than
    // processors is a short sample. processorsForDecoders == 0 means "not known": that rule is then not applied.
    unsigned busyWorkers = 0;
    unsigned processorsForDecoders = 0;
};
bool loadSampleShort(const PressureLoad& now, std::uint64_t previousDropped);

// --- THE OFFER ------------------------------------------------------------------------------------------------------------------------

struct OfferItem {
    std::string id;
    std::string name;
    std::uint32_t cpuPermille = 0;
    UseReason reason = UseReason::None;   // None = unused (listed first, pre-ticked); otherwise why it counts as in use (listed after, not ticked)
    bool preTicked = false;               // == (reason == None)
    bool pinnedEarlier = false;           // set to keep running by an earlier run and not touched since: the notice says so
};

struct Offer {
    // Unused ones first, then in use; each group costliest first (ties by id).
    std::vector<OfferItem> items;
    std::size_t unusedCount() const;
};

enum class OfferEvent { None, Shown, Withdrawn };

class PluginPressureAdvisor {
public:
    explicit PluginPressureAdvisor(PressureConfig cfg = {});

    // ONE CALL PER ENGINE PASS with the clock (ms, any steady origin). Nothing is ever done to a plugin: the answer is only what the windows should show.
    //  - Shown: SHORT has been confirmed, `enabled`, there is at least one awake unused decoder, no offer has been made in this shortage, and the set of
    //    unused ones is not a subset of a set the user already answered "Keep everything running" to this session. offer() is now non-null.
    //  - Withdrawn: the notice goes away by itself: no short reading for endAfterMs, or nothing unused is running any more (the user closed them himself).
    //  While an offer is shown its items follow the plugins each pass (a plugin that stopped is dropped, one that became in use moves down and is unticked).
    OfferEvent step(std::int64_t nowMs, const PressureLoad& load, const std::vector<PressureDecoder>& decoders);

    // The one setting, "Do not offer to close plugins when the computer is short" (inverted): turning the offer off takes down one on show.
    void setEnabled(bool on);

    // The offer on screen, or null.
    const Offer* offer() const { return shown_ ? &offer_ : nullptr; }

    // The user pressed "Keep everything running": the notice goes, and this set of unused plugins is not offered again this session.
    void keepEverything();
    // The user pressed "Close these" (the engine has stopped the ticked ones): the notice goes; no new offer in this shortage.
    void closedThese();

    // SHORT is confirmed and still going on.
    bool shortNow() const { return shortConfirmed_; }
    // The last step found SHORT confirmed and no unused decoder to offer: the existing notice (lane MU1) is what tells the user then.
    bool onlyInUseLeft() const { return onlyInUseLeft_; }

private:
    void hide();
    PressureConfig cfg_;
    Offer offer_;
    bool shown_ = false;
    std::uint64_t lastDropped_ = 0;
    bool haveDropped_ = false;
    bool shortConfirmed_ = false;
    bool onlyInUseLeft_ = false;
    bool offeredThisShortage_ = false;
    std::int64_t shortSinceMs_ = -1;
    std::int64_t lastShortMs_ = -1;
    std::vector<std::vector<std::string>> declined_;   // sorted id sets answered "Keep everything running"
};


// --- THE WIRE (engine -> windows) ------------------------------------------------------------------------------------------------------

// The offer as the engine publishes it (fact.pluginPressure): line 1 the serial (moves whenever the offer's content changes, so a window that kept the
// user's ticks starts over from the pre-ticks only when it is a different offer), then one line a plugin:
//   <id> TAB <name> TAB <preTicked 0|1> TAB <cpuPermille> TAB <UseReason as a number> TAB <pinnedEarlier 0|1>
// No text here is for a person: each window words it in its own language (plugin_pressure_text.hpp). Nothing is sent anywhere: this is the engine's own fact.
struct WireOffer {
    std::uint64_t serial = 0;
    std::vector<OfferItem> items;
};
std::string encodeOffer(std::uint64_t serial, const Offer& offer);
// False for an empty or damaged text (no offer); true with `out` filled otherwise. A damaged row is skipped, never an error.
bool decodeOffer(const std::string& text, WireOffer& out);

// --- THE WORDS (English keys: both windows take them from here; translated by the tree's rules, machine-made) -------------------------------

// "about 12 % of one processor"; "less than 1 % of one processor"; "cost not measured" for 0.
std::string costWords(std::uint32_t cpuPermille);
const char* offerTitle();       // "This computer is short of processor time."
const char* offerBody();        // what it means, that nothing changes until a key is pressed, that closed plugins start again from the plugin list
const char* offerUnusedHead();  // heading over the group nothing is using
const char* offerInUseHead();   // heading over the group in use
const char* offerCloseKey();    // "Close these"
const char* offerKeepKey();     // "Keep everything running"
// The line after a plugin's name: its cost, and for an in-use one why, or for a pin of an earlier run "set to keep running".
std::string offerItemNote(const OfferItem& it);

}  // namespace cascade::core

#endif  // CASCADE_CORE_PLUGIN_PRESSURE_HPP
