// kit_logic.hpp - THE PLUGIN KIT'S PURE LOGIC (docs/engine-stage4.md 6.37): what the DECODE bank, the plugin pages and the
// Fitted modules page show is computed from the C API table's lists and facts by these functions, and the rules the ImGui
// window applies to them (the fitted state's precedence, the chip words, the plugin-use table, the preset-lit test, the
// settings form's pending/ticket/hold machine, the map pages' book-keeping) are stated here once, as plain functions over
// plain data. No Slint type and no engine header appears here - foxsdr_api.h, the plugin ABI and the two core data headers
// the plugin-UI port hands out (plugin_ui_data.hpp, host_image.hpp) - so the file is tested without a window or an engine
// (tests/test_slint_host_kit.cpp reads a stub table).
//
// WHERE THE RULES COME FROM (the ImGui window, read for behaviour, never for drawing): the list reader is
// AppWindow::pluginLists (app_window.cpp), the fitted facts AppWindow::fittedLists (app_window_fitted.cpp), the states and
// sentences plugins_view.cpp:57-170, the plugin-use table app_window_plugin_use.cpp, the chips app_window.cpp:15217-15560 and
// instrument_face.cpp:139, the preset test core/plugin_ui.cpp onPreset, the form machine gui/plugin_settings_form.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "foxsdr_api.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <functional>
#include <string>
#include <vector>

#include "core/host_image.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_ui_data.hpp"

namespace foxsdr::slintkit {

// ---- the table, as the kit reads it (the live one is the C API; a test's is a stub) ----
class TableReader {
public:
    virtual ~TableReader() = default;
    // read_list's contract: the count (>= 0) and `out` filled when index < count; negative = refused.
    virtual std::int32_t readList(std::uint32_t list, std::uint32_t index, FoxListItem* out) = 0;
    // get_setting of a "fact.*" key: false when the engine does not hold it (out empty).
    virtual bool fact(const std::string& key, std::string& out) = 0;
};

// ---- one plugin as the window reads it: PLUGINS, merged with DECODERS, PRESETS, USER_PRESETS and the per-file facts ----
struct Preset {
    double hz = 0.0;
    double bwHz = 0.0;          // 0 = the preset declares none
    bool deviceCentre = false;  // CASCADE_PRESET_DEVICE_CENTRE: compared against the device centre, not the VFO
    bool mine = false;          // the operator's own (USER_PRESETS): index is 1000 + its ordinal
    std::uint32_t index = 0;    // the RAW index FOXAPI_OP_PLUGIN_PRESET takes (a plugin's), or 1000 + ordinal (mine)
    std::string label;
};

// THE DECODER OUTPUT'S FILTER, BORROWED by Simple's text page and given back as it was found (lane SV2): a person who had that page open in Standard finds it as they left it
struct FilterLoan {
    bool held = false;
    std::string found;
    std::string take(const std::string& current, const std::string& mine) {      // asked again while held: what was found stays
        if (!held) { found = current; held = true; }
        return mine;
    }
    std::string giveBack(const std::string& current) {                           // nothing held: nothing touched
        if (!held) { return current; }
        held = false;
        return found;
    }
};

struct PluginRow {
    std::string name;      // the display name (PLUGINS name)
    std::string file;      // the module file, the key every op takes (PLUGINS detail)
    std::string runId;     // the file without its version
    std::uint32_t caps = 0;
    bool loaded = false, stopped = false, asleep = false, switchedOff = false;
    bool tuneAllowed = false, settingsAllowed = false, matched = false, askedSettings = false;
    int runMode = 0;       // 0 AUTO 1 ALWAYS 2 STOPPED
    std::uint64_t fileBytes = 0;
    std::uint32_t noticeLevel = 0;
    // a DECODERS entry (every loaded decoder has one)
    bool decoder = false, fed = false, mutes = false;
    int radio = 1;         // the radio a decoder plugin runs on (fact.plugin.<file>.radio, 1..8; 1 until the engine says otherwise) - screen stage S6, the Runs-on picker
    std::string idle;      // DECODERS detail: why it is idle, "" running
    // THE STATUS STRIP (lane E36): the runner's reason as a number (core::DecoderIdleReason: 0 running, 1 rate mismatch, 2 create failed, 3 no audio table, 4 poll failed, 5 starting) and, for a rate
    // mismatch, the rate the decoder needs (DECODERS value[2] and value[1]); 0 from an engine that does not send them.
    int idleKind = 0;
    double wantRateHz = 0.0;
    // two facts of a loaded module: the catalogue category and the titles of its own windows
    std::string category, panelTitle, instrumentTitle;
    std::vector<Preset> presets;   // the plugin's own first, then the operator's
    std::size_t ownPresets = 0;
    // THE FITTED PAGE'S FACTS (read only while that page shows: ReadOptions::fittedFacts)
    std::string path, version, author, licence, error, idleDetail, fault, notice, integrity, originWord, originSite;
    bool hasRecord = false;
    std::string catalogueKey;
    std::uint32_t abiVersion = 0;
    std::int64_t fittedAtUnix = 0;
    std::uint32_t txBits = 0;
    std::vector<cascade::core::HostCommand> commands;
};

struct MuteCause { std::string name, key; };
struct StaleGrant { std::string file; bool refused = false; };
struct SettingSpec {
    std::uint64_t id = 0;        // the PLUGIN_SETTINGS entry's number: fact.plugin.setting.<id>
    std::string key, label, placeholder, value;
    std::uint32_t kind = 0;      // CASCADE_SETTING_* (0 TEXT 1 NUMBER 2 BOOL 3 PATH; 4 would be PASSWORD when the core serves it)
    std::size_t maxLength = 0;
    std::string choices;         // screen lane M (row 18): fact.plugin.setting.<id>.choices, "value US label" pairs joined by RS (0x1E); "" = the plain box
};
// The options of a field with named choices, in order: (value, label). A pair with no US takes its value as its label; an empty value is skipped.
std::vector<std::pair<std::string, std::string>> parseChoices(const std::string& choices);
struct SettingsSet { std::string file; std::vector<SettingSpec> fields; };
struct BlockedRow { std::string file, why, id, message; };

struct KitLists {
    std::vector<PluginRow> rows;
    std::vector<MuteCause> muteCauses;
    std::vector<StaleGrant> staleGrants;
    std::vector<SettingsSet> settings;
    std::vector<BlockedRow> blocked;
    std::vector<double> sampleRatesHz;   // FOXAPI_LIST_SAMPLE_RATES: the rates the open radio offers (the status strip's Set key is offered only for one of them)
    std::string lastDenied, muteSubject, pluginDir, catalogueUrl, enforceError, installReport, installError;
    bool muteKeptRunning = false;
    bool txArmed = false;
};
struct ReadOptions {
    bool fittedFacts = false;   // the Fitted page's eleven facts and PLUGIN_COMMANDS per module
    bool settings = false;      // PLUGIN_SETTINGS and the spec/value facts (a form is showing)
    bool blocked = false;       // STORE_BLOCKED and its two facts (the DECODE bank shows)
};
void readKitLists(TableReader& table, KitLists& out, const ReadOptions& options);
// ---- THE RUNS-ON PICKER (screen stage S6; design 3.7) ----
// One key per OPEN radio, the plugin's own radio lit. Shown only when more than one radio is open and the plugin is a decoder that can move (a plugin that transmits stays on radio 1: the engine
// answers UNSUPPORTED to PLUGIN_RADIO for it, so no key is offered).
struct RunsOnKey { int radio = 0; bool on = false; };
struct RunsOnModel { std::vector<RunsOnKey> keys; int current = 1; bool shown() const { return !keys.empty(); } };
RunsOnModel runsOnFor(const PluginRow& row, std::uint32_t openMask);   // openMask: bit n-1 = radio n is open
// ---- THE RUNNING PLUGINS (lane E18; testers on 0.99.117: a plugin started by one preset press kept starting in every later session with little to show it) ----
// What the strip over the status bar names on every page: each loaded plugin with something to start that is running now - not stopped, not switched off by the
// guard, not asleep - in the table's order. `startsNextTime` is the saved run state "always" (PLUGINS' run mode 1, AppConfig::pluginRun): FoxSDR starts it again
// at the next start whether or not anything is looking at it.
struct RunningPlugin {
    std::string name, file;
    bool startsNextTime = false;
};
std::vector<RunningPlugin> runningPlugins(const std::vector<PluginRow>& rows);
// Whether the strip is there at all: a plugin that can be started is fitted. It then stays when nothing runs (and says so), so the page does not jump as plugins
// start and stop.
bool anyPluginCanRun(const std::vector<PluginRow>& rows);
const PluginRow* rowByName(const std::vector<PluginRow>& rows, const std::string& displayName);   // the LOADED row of that name
const PluginRow* rowByFile(const std::vector<PluginRow>& rows, const std::string& file);
std::string fileForName(const std::vector<PluginRow>& rows, const std::string& displayName);     // "" when none is loaded
const SettingsSet* settingsFor(const std::vector<SettingsSet>& sets, const std::string& file);

// ---- the decoder output: the ring's tail, read when decoderLinesTotal moved ----
struct DecoderLine {
    std::uint64_t id = 0;
    std::string plugin, text;
    int tone = 0;   // 0 normal, 1 WARN, 2 ERROR (the log API's levels ride the line's first word)
};
int lineTone(const std::string& text);
// Appends every line whose id is above `lastId` (oldest first) and trims the ring to `cap`; returns how many came.
std::size_t readDecoderLinesTail(TableReader& table, std::uint64_t& lastId, std::deque<DecoderLine>& ring, std::size_t cap = 500);

// ---- the fitted state (plugins_view.cpp:57-170, the same precedence) ----
enum class FittedState { Fed, NotFed, NoSignal, Stopped, Refused, Idle };
FittedState fittedState(const PluginRow& r, bool receiverRunning);
const char* fittedStateWord(FittedState s);                         // FED, NOT DECODING, TAKES NO SIGNAL, STOPPED, REFUSED, IDLE
std::string fittedStateSentence(const PluginRow& r, bool receiverRunning);
bool fittedOffersStart(const PluginRow& r);                         // stopped or asleep: the key says START
int fittedStateIndex(FittedState s);                                // the chip order: FED, IDLE, NOT DECODING, TAKES NO SIGNAL, STOPPED, REFUSED
std::string fittedVerdictLine(bool receiverRunning, const std::string& directory);
std::string abiText(std::uint32_t abiVersion, std::uint32_t thisBuild);
// The module page's PLUGIN ABI line: the install record's number, or - for a module that is loaded and has no record - the build's own (the host refuses any other version).
std::string moduleAbiText(std::uint32_t recorded, bool loaded, std::uint32_t thisBuild);
std::string fittedDateText(std::int64_t unixSeconds);                // "fitted 2026-11-03", "" none
struct ReachRow { std::string key, detail; bool outward = false; };
std::vector<ReachRow> reachRows(std::uint32_t caps);                // one row per declared capability, in the ABI's order
bool capsOfferKeepRunning(std::uint32_t caps);                       // a lifecycle and no standing duty
std::string txPlateSentence(std::uint32_t txBits, bool armed);       // "", or the plate's sentence (transmit_page.hpp)

// ---- THE ONE "OPEN" (lane E34): the same action wherever a FITTED plugin is shown (its store page, its Fitted modules row, a patch decoder node and that node's side panel, a Map that
// is empty, a plugin's map page). It brings the plugin's own page to the front and does nothing else: no retune, no start, no notice accepted. Which page: the table page first (it is
// where a pager plugin's switch is), then the instrument, then the picture, then the map. A module with none of those, a module that is stopped or refused (Open starts nothing: START
// is on its page), and a press that came from an empty map of a plugin whose only page IS that map, all open the module's own page instead.
enum class OpenTarget { Panel, Instrument, Image, Map, Module };
OpenTarget openTargetOf(const PluginRow& r, bool notTheMap);

// What a person can DO with a fitted plugin, as the head of its store page says it (before the description): its state and the one key that changes it. Not shown for a plugin that is
// not fitted (`row` null).
struct PluginActions {
    bool shown = false;
    std::string state;            // "Fitted, started" / "Fitted, stopped" / "Fitted, but the program refused this file"
    bool can_run = false;         // a loaded module can be started and stopped
    bool offers_start = false;    // stopped or idle: the key says START, else STOP
};
PluginActions pluginActionsOf(const PluginRow* row);

// A plugin's map page with no marker: why, in one line (lane E34). `decoder`: the plugin also decodes, so the count of lines it has decoded is worth saying.
inline std::string mapPageWhy(const std::string& plugin, bool decoder, std::size_t lines) {   // inline: the Patch page's Map says the same sentence and links no kit_logic.cpp
    if (!decoder) { return cascade::core::formatText(cascade::i18n::tr("%s has given no position."), plugin.c_str()); }
    return cascade::core::formatText(lines == 1 ? cascade::i18n::tr("%s has a map output but has given no position (%zu line decoded).")
                                                 : cascade::i18n::tr("%s has a map output but has given no position (%zu lines decoded)."),
                                     plugin.c_str(), lines);
}

// ---- the chip words of the DECODE bank's rows ----
std::string imageChip(const cascade::core::HostImage* img, bool asleep);           // IDLE / WAIT / RX / IMG
std::string panelChip(const cascade::core::HostPanel* panel);                      // IDLE / "7 ROW"
std::string instrumentChip(const cascade::core::HostInstrument* in, bool unread);  // instrument_face.cpp:139
std::string fittedChipWord(std::size_t fed, std::size_t decoders);                 // "3/28"
std::string decodersChipWord(std::size_t fed);                                     // "2 FED"
std::string targetsChipWord(std::size_t visible);                                  // "14 TGT"

// ---- what the window shows of each plugin, told to the engine (FOXAPP_OP_PLUGIN_USE) ----
struct OpenWindows {
    std::set<std::string> windows;    // windowKey(...) of every shown picture / panel / instrument page
    std::set<std::string> mapPages;   // the display names of the open map pages
    bool decoderOutput = false;
    bool radarScope = false;          // the radar scope shows (the SCOPE tab): every track source is in use (docs 6.57; FOXAPP_PLUGIN_USE_RADAR_SCOPE)
};
std::string windowKey(const char* kind, const std::string& plugin, const std::string& title = std::string());  // "image:<name>", "panel:<name>", "instrument:<name>|<title>"
bool windowBelongsTo(const std::string& key, const std::string& plugin);
std::string pluginUseText(const std::vector<PluginRow>& rows, const OpenWindows& open);   // "" when nothing is shown

// ---- presets ----
bool presetLit(const Preset& p, double deviceCentreHz, double tunedHz);   // core/plugin_ui.cpp onPreset's rule
std::string presetTooltip(const PluginRow& r, const Preset& p, bool lit);
std::string presetSaveLabel(double tunedHz);                              // "+ Save 145.5000 MHz as a preset"

// ---- the settings form's machine: an edit sent, its ticket, the answer, the hold (gui/plugin_settings_form.hpp) ----
enum class Verdict { Accepted, TooLong, NotANumber, BadText, StoreFull, StoreError, Refused };
Verdict verdictFromAnswer(int status, double applied0);
const char* verdictSentence(Verdict v);   // "Not saved: ...", "" for Accepted
constexpr int kSettingHoldTicks = 30;
class SettingsEdits {
public:
    // An edit was sent: the box keeps `expect` until the answer comes.
    void sent(const std::string& file, const std::string& key, std::uint64_t ticket, const std::string& expect);
    // A send that could not be made: the box says the store refused it.
    void refusedAtOnce(const std::string& file, const std::string& key);
    // The engine's answer by ticket. False when no box waits for it.
    bool deliver(std::uint64_t ticket, Verdict verdict);
    // Once a tick: the hold of an accepted edit runs down.
    void tick();
    // What the box shows now: the pending or held text, else the store's value.
    std::string shown(const std::string& file, const std::string& key, const std::string& storeValue) const;
    bool pending(const std::string& file, const std::string& key) const;
    std::string error(const std::string& file, const std::string& key) const;   // the refusal sentence, "" none
    std::size_t size() const { return edits_.size(); }

private:
    struct Edit { bool pending = false; std::uint64_t ticket = 0; std::string expect; int hold = 0; Verdict last = Verdict::Accepted; };
    static std::string keyOf(const std::string& file, const std::string& key) { return file + '\x1F' + key; }
    std::map<std::string, Edit> edits_;
};

// ---- the map pages: one per track source the plugin UI instantiates, kept across polls ----
struct MapPage {
    std::string plugin;       // the display name (what HostTrack::plugin carries)
    std::string file;
    bool open = false;
    bool satellite = false;   // sticky: every track seen was a satellite
    std::size_t visibleCount = 0, unplacedCount = 0;
    double centreLat = 20.0, centreLon = 0.0, spanDeg = 180.0;   // the view; fitted to the tracks on the first ones
    bool viewFitted = false;
    std::string followedId, selectedId;
    bool followAsk = false;   // a drag was tried while following: the page asks "Stop following?" (window gaps lane 4)
    bool held = false;        // a HeldMapView is keeping this page's view (a page made anew has it false)
};
// THE VIEW OF A MAP ACROSS STOP AND START (0.99.122): the Simple view frames a plugin's map once per opening; stopping the plugin removes the page and starting it makes a new one on the whole
// world. holdMapView takes the page into keeping when it is framed; keepMapView, asked on every later tick, remembers the view of a held page and puts it back on a page of the same plugin
// that was made anew. false: this page is not the held plugin's.
struct HeldMapView { std::string plugin; double centreLat = 20.0, centreLon = 0.0, spanDeg = 180.0; };
void holdMapView(HeldMapView& held, MapPage& pg);
bool keepMapView(HeldMapView& held, MapPage& pg);
// THE SIMPLE VIEW'S FRAMING IN ONE OPENING (0.99.122), ticked while the face shows a plugin's map. `frame` sets the page's view round the receiver or what is heard and says false while
// there is neither. The view is remembered from the first tick, so Stop and Start put it back. A map is framed once; one the person moved or zoomed while there was nothing to frame it
// round is theirs and is left. Leaving the page: a new FaceMapView.
struct FaceMapView {
    std::string settled;        // the plugin whose view this opening has settled: framed, or the person's own
    HeldMapView held, opened;   // the view as it is, and as this opening first saw it
};
void tickFaceMapView(FaceMapView& face, MapPage& pg, const std::function<bool(MapPage&)>& frame);
void syncMapPages(std::vector<MapPage>& pages, const std::vector<std::string>& trackPluginNames, const std::vector<PluginRow>& rows);
MapPage* findMapPage(std::vector<MapPage>& pages, const std::string& plugin);
// A drag on the map (window gaps lane 4, rows 372, 1719 to 1721): true when it moves the map; false when a target is followed - the map stays on it and the page asks "Stop following?" (the classic's rule).
bool mapDragPans(MapPage& pg);
// The question is on screen: asked, and the target is still followed.
bool mapFollowAskShown(const MapPage& pg);
// The answer: Stop following (stop = true) lets go of the target, Keep following leaves it; either way the question is gone.
void mapFollowAnswer(MapPage& pg, bool stop);
// The view that holds every placed track (the Fit key): false when none has a position.
bool fitView(const std::vector<cascade::core::HostTrack>& tracks, double& centreLat, double& centreLon, double& spanDeg, double aspect);

// ---- which ground a map page draws (field fixes B, fault 1) ----
// The basemap plugin's tiles are Web Mercator; a satellites page is equirectangular on purpose (the poles are on screen and a ground track
// reads as the sinusoid it is), so it NEVER draws tiles and keeps the compiled-in Natural Earth coastline - the classic window's rule
// (MapProjection::Equirectangular) kept. Every other map page draws the tiles while a basemap plugin is installed and running.
bool mapDrawsTiles(bool basemapActive, bool satellitePage);
// A map imagery plugin is running but this page does not use it (a satellites page): the page says so instead of leaving the user to wonder.
bool mapImageryUnused(bool basemapActive, bool satellitePage);

// ---- the map when its pictures cannot be fetched (user bug B) ----
// The basemap plugin says why a fetch failed in its text stream ("<reason> fetching <url>", "a tile did not decode as a 256px image", ...). What the host keeps and shows is the CATEGORY only: never
// the address, the host name or a path (a line on the map, or in the diagnostics log that is uploaded, must carry none of them), and never the text AFTER " fetching " (the address) when it decides.
// NotAPicture: the server answered, but not with a map picture (a captive portal's or a proxy's page, an empty body, a body that does not decode, one over the size limit).
enum class BasemapFault { None, Unreachable, TimedOut, Refused, NotAPicture, Other };
struct BasemapFailure {
    BasemapFault kind = BasemapFault::None;
    int httpCode = 0;          // Refused: the server's answer
    std::int64_t atMs = 0;     // when the line was seen (the steady clock, milliseconds): a category older than the last painted tile is forgotten (TilesNoteWatch)
    bool operator==(const BasemapFailure& o) const { return kind == o.kind && httpCode == o.httpCode; }
};
// What a text line of the basemap plugin says about a failed fetch; kind None for a line that is not a failure (its "showing", "serving tiles from ..." and "map sources" lines, or any line that is not the plugin's).
// EVERY failure line of the plugin lands in a category: the ones it can emit are each matched by name (HTTP codes, "timed out", "transfer took longer than the budget", "request failed", "connect failed",
// "read failed", "WinHttpOpen failed", "response ended early", "response larger than the limit", "empty response", "did not decode", "is not a ...px image", and the three URL errors), and a line of the
// plugin ("basemap: ...") that matches none of them is Other, never ignored.
BasemapFailure classifyBasemapLine(const std::string& line);
// The category in plain words for the diagnostics log: "no connection", "timed out", "HTTP 403", "not a picture", "no reason given".
std::string basemapFailureLogWords(const BasemapFailure& f);
// The sentence over the map for one category: "Map pictures could not be loaded: <reason>. The built-in coastline is shown instead." Kind None is worded as Other.
std::string mapTilesNoteText(const BasemapFailure& why);
// WHEN THE NOTE SHOWS (user bug B, review B1 + B2). For the CURRENT view: when no tile has painted for kDelayMs and at least one tile is pending or missing, the note shows, with the most recent failure
// category seen since the last painted tile (the plugin reports only three failures per instance, so a later outage has no fresh line: then the generic category); it goes the moment a tile paints.
// The delay starts again after every view change (a zoom step or a pan: `viewKey`), so a view whose tiles arrive normally never shows the note; a category older than the last painted tile is forgotten.
class TilesNoteWatch {
public:
    static constexpr std::int64_t kDelayMs = 3000;
    // `drawn`, `missing`, `pending`: the compositor's tile report for this view; `seen`: the plugin's last failure (atMs on the same clock as `nowMs`); "" for no note.
    std::string update(bool tilesOn, std::uint64_t viewKey, int drawn, int missing, int pending, const BasemapFailure& seen, std::int64_t nowMs);
    void reset();
private:
    bool haveView_ = false;
    std::uint64_t viewKey_ = 0;
    std::int64_t quietSinceMs_ = 0;      // the last view change or painted tile
    std::int64_t lastPaintMs_ = INT64_MIN;
};
// The view's identity for TilesNoteWatch: the zoom (to an eighth of a doubling) and the centre's cell (an eighth of the span), with the picture's size; a followed aircraft's creep stays inside a cell.
std::uint64_t mapViewKey(double centreLat, double centreLon, double spanDeg, int w, int h);
// At most one log line per `minGapMs`: allow(now) is true the first time and then again once the gap has passed.
class LogGate {
public:
    explicit LogGate(std::int64_t minGapMs) : gap_(minGapMs) {}
    bool allow(std::int64_t nowMs) { if (seen_ && nowMs - last_ < gap_) { return false; } seen_ = true; last_ = nowMs; return true; }
private:
    std::int64_t gap_;
    std::int64_t last_ = 0;
    bool seen_ = false;
};

// ---- the page titles and the rows' tooltips ----
std::string imageTitle(const std::string& plugin);          // "<plugin> image"
std::string mapTitle(const std::string& plugin);            // "<plugin> map"
std::string countText(std::size_t shown, std::size_t total, std::size_t unplaced);   // "14 targets, 2 heard without a position"

// ---- an instrument page's NEW lamp and the teleprinter's paper (window gaps 3; the old window's kInstrumentNewHoldSec and printedLine) ----
// The NEW lamp lights when the page first sees a new event and holds for four seconds, then goes out; a later event lights it again. `have` false (no reading) never lights it.
struct NewHold {
    std::int64_t seq = -1;
    std::int64_t atMs = 0;
    static constexpr std::int64_t kHoldMs = 4000;
    bool step(bool have, std::int64_t eventSeq, std::int64_t nowMs);
};
// The cell of a memory row the teleprinter prints: the LAST column the plugin named (headings.size(), at most `maxColumns`; none named = the last column there is).
std::size_t paperColumn(std::size_t headings, std::size_t maxColumns);

}  // namespace foxsdr::slintkit
