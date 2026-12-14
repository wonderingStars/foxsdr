// PluginUi: the GUI-side half of the plugin system - map targets, plugin
// windows, and the host services a plugin may call.
//
// No DLL: LoadedPlugin holds plain table pointers, so a fake plugin is a
// static table plus counters. That lets every case assert what the host DID
// rather than inferring it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <set>
#include "core/health_events.hpp"
#include "core/plugin_ui.hpp"
#include "core/telemetry.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::HostServices;
using cascade::core::LoadedPlugin;
using cascade::core::PluginUi;

// --- fake track source ----------------------------------------------------

struct FakeTrack {
    int created = 0;
    int destroyed = 0;
    std::vector<CascadeTrack> emit;
    std::vector<CascadePathPoint> pathPts;
    bool emitPath = false;
    uint32_t manyPaths = 0;   // E39: this many trails, "T<n>", each over pathPts (a busy airport's aircraft)
    std::string trailId;      // 0.99.121: ONE aircraft trail with this id over pathPts, published whether or not the track of that id is (the shipped decoder never evicts)
    uint32_t trailFlags = 0;
};
FakeTrack g_tr;

void* trCreate() { ++g_tr.created; return &g_tr; }
void trDestroy(void*) { ++g_tr.destroyed; }

int32_t trPoll(void*, CascadeTrack* out, uint32_t cap) {
    const uint32_t n = static_cast<uint32_t>(g_tr.emit.size()) < cap
                           ? static_cast<uint32_t>(g_tr.emit.size())
                           : cap;
    for (uint32_t i = 0; i < n; ++i) { out[i] = g_tr.emit[i]; }
    return static_cast<int32_t>(n);
}

int32_t trPollPaths(void*, CascadePath* out, uint32_t cap) {
    if (g_tr.manyPaths > 0 && cap > 0) {
        const uint32_t n = g_tr.manyPaths < cap ? g_tr.manyPaths : cap;
        for (uint32_t i = 0; i < n; ++i) {
            std::snprintf(out[i].id, CASCADE_TRACK_ID_CHARS, "T%u", i);
            out[i].kind = CASCADE_TRACK_AIRCRAFT;
            out[i].flags = 0;
            out[i].points = g_tr.pathPts.data();
            out[i].count = static_cast<uint32_t>(g_tr.pathPts.size());
        }
        return static_cast<int32_t>(n);
    }
    if (!g_tr.trailId.empty() && cap > 0) {
        std::snprintf(out[0].id, CASCADE_TRACK_ID_CHARS, "%s", g_tr.trailId.c_str());
        out[0].kind = CASCADE_TRACK_AIRCRAFT;
        out[0].flags = g_tr.trailFlags;
        out[0].points = g_tr.pathPts.data();
        out[0].count = static_cast<uint32_t>(g_tr.pathPts.size());
        return 1;
    }
    if (!g_tr.emitPath || cap == 0) { return 0; }
    std::snprintf(out[0].id, CASCADE_TRACK_ID_CHARS, "orbit");
    out[0].kind = CASCADE_TRACK_SATELLITE;
    out[0].flags = 0;
    out[0].points = g_tr.pathPts.data();
    out[0].count = static_cast<uint32_t>(g_tr.pathPts.size());
    return 1;
}

CascadeTrackSourceApi makeTrackApi(bool withPaths) {
    CascadeTrackSourceApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeTrackSourceApi));
    a.create = &trCreate;
    a.poll_tracks = &trPoll;
    a.poll_paths = withPaths ? &trPollPaths : nullptr;
    a.destroy = &trDestroy;
    return a;
}

CascadeTrack track(const char* id, double lat, double lon) {
    CascadeTrack t{};
    std::snprintf(t.id, CASCADE_TRACK_ID_CHARS, "%s", id);
    std::snprintf(t.label, CASCADE_TRACK_LABEL_CHARS, "L-%s", id);
    t.latDeg = lat;
    t.lonDeg = lon;
    t.altM = std::nan("");
    t.courseDeg = std::nan("");
    t.speedMps = std::nan("");
    t.kind = CASCADE_TRACK_AIRCRAFT;
    return t;
}

// The same, with an altitude actually reported. The helper above deliberately
// reports none (NaN, the ABI's "not reported"), and the altitude observation
// store's entire input is a position with an altitude beside it.
CascadeTrack trackAlt(const char* id, double lat, double lon, double altM) {
    CascadeTrack t = track(id, lat, lon);
    t.altM = altM;
    return t;
}

// --- a SECOND fake track source -------------------------------------------
//
// Needed for one case only: two plugins publishing the SAME track id. The
// source above ignores its handle and answers out of one global, so two
// instances of it would report identical positions and identical altitudes -
// which is exactly the collision the case has to be able to see.

struct FakeTrack2 {
    std::vector<CascadeTrack> emit;
};
FakeTrack2 g_tr2;

void* tr2Create() { return &g_tr2; }
void tr2Destroy(void*) {}

int32_t tr2Poll(void*, CascadeTrack* out, uint32_t cap) {
    const uint32_t n = static_cast<uint32_t>(g_tr2.emit.size()) < cap
                           ? static_cast<uint32_t>(g_tr2.emit.size())
                           : cap;
    for (uint32_t i = 0; i < n; ++i) { out[i] = g_tr2.emit[i]; }
    return static_cast<int32_t>(n);
}

CascadeTrackSourceApi makeTrackApi2() {
    CascadeTrackSourceApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeTrackSourceApi));
    a.create = &tr2Create;
    a.poll_tracks = &tr2Poll;
    a.poll_paths = nullptr;
    a.destroy = &tr2Destroy;
    return a;
}

// --- fake panel -----------------------------------------------------------

struct FakePanel {
    int created = 0, destroyed = 0, columnCalls = 0;
    std::vector<CascadePanelRow> rows;
};
FakePanel g_pn;

void* pnCreate() { ++g_pn.created; return &g_pn; }
void pnDestroy(void*) { ++g_pn.destroyed; }

uint32_t pnColumns(void*, char h[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    ++g_pn.columnCalls;
    std::snprintf(h[0], CASCADE_PANEL_CELL_CHARS, "Satellite");
    std::snprintf(h[1], CASCADE_PANEL_CELL_CHARS, "AOS");
    return 2u;
}

int32_t pnRows(void*, CascadePanelRow* out, uint32_t cap) {
    const uint32_t n =
        static_cast<uint32_t>(g_pn.rows.size()) < cap ? static_cast<uint32_t>(g_pn.rows.size())
                                                      : cap;
    for (uint32_t i = 0; i < n; ++i) { out[i] = g_pn.rows[i]; }
    return static_cast<int32_t>(n);
}

// --- fake instrument ------------------------------------------------------

struct FakeInstrument {
    int created = 0, destroyed = 0, stateCalls = 0;
    int32_t answer = 0;  // what poll_state returns
    uint32_t seq = 0;
    const char* message = "";
};
FakeInstrument g_in;

void* inCreate() { ++g_in.created; return &g_in; }
void inDestroy(void*) { ++g_in.destroyed; }
int32_t inState(void*, CascadeInstrumentState* out) {
    ++g_in.stateCalls;
    if (g_in.answer <= 0) { return g_in.answer; }
    out->seq = g_in.seq;
    out->flags = CASCADE_INSTRUMENT_FLAG_ALERT;
    out->values[0] = 3.0;
    // Deliberately fill the slot to the brim with no terminator: the host
    // must cap it rather than trust the plugin.
    std::memset(out->text[0], 'M', CASCADE_INSTRUMENT_TEXT_CHARS);
    std::snprintf(out->text[1], CASCADE_INSTRUMENT_TEXT_CHARS, "%s", g_in.message);
    return 1;
}

CascadeInstrumentApi makeInstrumentApi(bool withMemory) {
    CascadeInstrumentApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeInstrumentApi));
    a.title = "Pager";
    a.kind = CASCADE_INSTRUMENT_PAGER;
    a.create = &inCreate;
    a.poll_state = &inState;
    a.columns = withMemory ? &pnColumns : nullptr;
    a.poll_rows = withMemory ? &pnRows : nullptr;
    a.destroy = &inDestroy;
    return a;
}

CascadePanelApi makePanelApi() {
    CascadePanelApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadePanelApi));
    a.title = "Satellite passes";
    a.create = &pnCreate;
    a.columns = &pnColumns;
    a.poll_rows = &pnRows;
    a.destroy = &pnDestroy;
    return a;
}

// --- fake host client -----------------------------------------------------

struct FakeHostClient {
    int attaches = 0;
    const CascadeHostApi* api = nullptr;
    int attachOrderMarker = 0;  // value of a global counter when attach ran
};
FakeHostClient g_hc;
int g_orderCounter = 0;
// Every bridge handed out, in rebuild order. One plugin overwrites g_hc.api,
// so a case with two plugins needs each one's own handle.
std::vector<const CascadeHostApi*> g_attached;

void hcAttach(const CascadeHostApi* h) {
    ++g_hc.attaches;
    g_hc.api = h;
    g_hc.attachOrderMarker = ++g_orderCounter;
    g_attached.push_back(h);
}

// Bounds-safe: a CHECK on the size records and continues, so indexing behind
// one would read past the end in exactly the run that has something to report.
int32_t requestTuneFrom(std::size_t i, double hz) {
    if (i >= g_attached.size() || g_attached[i] == nullptr) { return CASCADE_TUNE_FAILED; }
    return g_attached[i]->request_tune(g_attached[i]->ctx, hz);
}

std::string requesterAt(const std::vector<std::string>& v, std::size_t i) {
    return i < v.size() ? v[i] : std::string();
}

CascadeHostClientApi makeHostClientApi() {
    CascadeHostClientApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeHostClientApi));
    a.attach = &hcAttach;
    return a;
}

LoadedPlugin plug(const char* name) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    // The host finds every plugin as a FILE, and that file is what a tune
    // grant is keyed on, so a fake plugin without one could never be granted
    // anything. The display name above is deliberately not the key.
    p.path = std::string("C:/plugins/") + name + ".dll";
    return p;
}

// The same, with the module file the host found it in. A tune grant is keyed
// on that file, never on the display name above, so a case about permissions
// has to say which file each plugin came from.
LoadedPlugin plugAt(const char* name, const char* path) {
    LoadedPlugin p = plug(name);
    p.path = path;
    return p;
}

void resetAll() {
    g_tr = FakeTrack{};
    g_tr2 = FakeTrack2{};
    g_pn = FakePanel{};
    g_hc = FakeHostClient{};
    g_orderCounter = 0;
    g_attached.clear();
}

HostServices workingServices(int* tuneCalls, double* lastTuned) {
    HostServices s;
    s.centreHz = [] { return 1090000000.0; };
    s.sampleRateHz = [] { return 2400000.0; };
    s.unixTimeMs = [] { return static_cast<int64_t>(1700000000000LL); };
    s.tune = [tuneCalls, lastTuned](double hz) {
        ++(*tuneCalls);
        *lastTuned = hz;
        return static_cast<int32_t>(CASCADE_TUNE_OK);
    };
    return s;
}

}  // namespace

int main() {
    // --- tracks are polled, copied and tagged ----------------------------
    {
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        g_tr.emit = {track("406135", 53.98, -2.27), track("4CAE5A", 53.75, -2.03)};
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        CHECK(g_tr.created == 1);
        ui.poll();
        CHECK(ui.tracks().size() == 2u);
        CHECK(std::string(ui.tracks()[0].t.id) == "406135");
        // Tagged, so a map showing aircraft and ships can tell them apart.
        CHECK(ui.tracks()[0].plugin == "ADS-B");
        // NaN unknowns survive the copy rather than becoming 0.
        CHECK(std::isnan(ui.tracks()[0].t.altM));
    }

    // --- a track with no valid position is not PLOTTED --------------------
    {
        // (0,0) is a real place in the Atlantic. A plugin that emits an
        // out-of-range position must not put a phantom target there. A NaN one
        // is not plotted either, and since 0.99.75 it is no longer thrown away:
        // it is the "heard without a position" list's business (the block
        // below). Finite coordinates outside the globe are still a bad report,
        // and still dropped.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        g_tr.emit = {track("good", 51.5, -0.12), track("bad", 91.0, 0.0),
                     track("nan", std::nan(""), 0.0), track("lon", 0.0, 999.0)};
        LoadedPlugin p = plug("Src");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(std::string(ui.tracks()[0].t.id) == "good");
        CHECK(ui.unplacedTracks().size() == 1u);
        CHECK(ui.unplacedTracks().size() == 1u &&
              std::string(ui.unplacedTracks()[0].t.id) == "nan");
    }

    // --- heard but not yet placed (CASCADE_TRACK_FLAG_NO_POSITION, 0.99.75) --
    // The ADS-B plugin 1.9.0 publishes an aircraft it has heard and cannot place
    // yet, when the host says it understands them. The host LISTS such a target
    // and never DRAWS it, and the way that is guaranteed is that it never enters
    // the vector the map, the coverage map, the scope, the web snapshot and the
    // auto-fit are all fed from: it is kept apart, in unplacedTracks().
    {
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        const double kNaN = std::nan("");
        // The contract: the flag, and NaN coordinates.
        CascadeTrack flagged = track("FLG001", kNaN, kNaN);
        flagged.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        flagged.altM = 10668.0;
        // A buggy plugin that sets the flag and leaves real-looking numbers in:
        // the flag wins, the host must not plot them.
        CascadeTrack flaggedNumbers = track("FLG002", 51.5, -0.12);
        flaggedNumbers.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        // An old or buggy plugin that publishes NaN and no flag, and an infinity.
        const CascadeTrack nanNoFlag = track("NAN003", kNaN, 1.0);
        const CascadeTrack infNoFlag =
            track("INF004", 51.0, std::numeric_limits<double>::infinity());
        g_tr.emit = {track("PLACED", 53.98, -2.27), flagged, flaggedNumbers, nanNoFlag,
                     infNoFlag, track("bad", 91.0, 0.0)};
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();

        // The placed list holds the placed target and nothing else.
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.tracks().size() == 1u && std::string(ui.tracks()[0].t.id) == "PLACED");
        CHECK(ui.tracks().size() == 1u && cascade::core::trackHasPosition(ui.tracks()[0].t));

        // The heard list holds the four, in the order sent, tagged with their
        // plugin, every one reading back as unplaced: flag set, NaN coordinates.
        const auto& heard = ui.unplacedTracks();
        CHECK(heard.size() == 4u);
        const char* const want[] = {"FLG001", "FLG002", "NAN003", "INF004"};
        for (std::size_t i = 0; i < heard.size() && i < 4u; ++i) {
            CHECK(std::string(heard[i].t.id) == want[i]);
            CHECK(heard[i].plugin == "ADS-B");
            CHECK(!cascade::core::trackHasPosition(heard[i].t));
            CHECK((heard[i].t.flags & CASCADE_TRACK_FLAG_NO_POSITION) != 0u);
            CHECK(std::isnan(heard[i].t.latDeg));
            CHECK(std::isnan(heard[i].t.lonDeg));
        }
        // What it does know survives: the altitude, the label.
        CHECK(heard.size() >= 1u && heard[0].t.altM == 10668.0);
        CHECK(heard.size() >= 1u && std::string(heard[0].t.label) == "L-FLG001");

        // The counts: placed ones count as targets on the map, heard ones are
        // counted separately and never as placed - over either vector alone, and
        // over the two joined (a caller that mixes them must still get this).
        CHECK(cascade::core::visibleTrackCount(ui.tracks()) == 1u);
        CHECK(cascade::core::visibleUnplacedTrackCount(heard) == 4u);
        std::vector<cascade::core::HostTrack> mixed = ui.tracks();
        mixed.insert(mixed.end(), heard.begin(), heard.end());
        CHECK(cascade::core::visibleTrackCount(mixed) == 1u);
        CHECK(cascade::core::visibleUnplacedTrackCount(mixed) == 4u);

        // Nothing for the map to draw is nothing to open the map for.
        CHECK(cascade::core::anyVisibleTarget(ui.tracks(), {}));
        CHECK(!cascade::core::anyVisibleTarget(heard, {}));
        CHECK(cascade::core::anyVisibleTarget(mixed, {}));

        // A second poll does not accumulate: the lists are rebuilt each frame.
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.unplacedTracks().size() == 4u);
        // ...and a plugin that stops publishing them empties the list.
        g_tr.emit = {track("PLACED", 53.98, -2.27)};
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.unplacedTracks().empty());
    }

    // --- ...and it fades and drops on the rule for its KIND, like a placed one --
    {
        const double kNaN = std::nan("");
        const auto heardTrack = [kNaN](const char* id, std::uint32_t kind, std::uint64_t ageMs) {
            cascade::core::HostTrack ht;
            std::snprintf(ht.t.id, CASCADE_TRACK_ID_CHARS, "%s", id);
            ht.t.latDeg = kNaN;
            ht.t.lonDeg = kNaN;
            ht.t.altM = kNaN;
            ht.t.kind = kind;
            ht.t.ageMs = ageMs;
            ht.t.flags = CASCADE_TRACK_FLAG_NO_POSITION;
            ht.plugin = "ADS-B";
            return ht;
        };
        std::vector<cascade::core::HostTrack> v;
        v.push_back(heardTrack("A0", CASCADE_TRACK_AIRCRAFT, 0ull));        // fresh
        v.push_back(heardTrack("A45", CASCADE_TRACK_AIRCRAFT, 45000ull));   // faded, kept
        v.push_back(heardTrack("A59", CASCADE_TRACK_AIRCRAFT, 59999ull));   // last ms kept
        v.push_back(heardTrack("A60", CASCADE_TRACK_AIRCRAFT, 60000ull));   // dropped
        v.push_back(heardTrack("V90", CASCADE_TRACK_VESSEL, 90000ull));     // a ship at 90 s is fine
        CHECK(cascade::core::visibleUnplacedTrackCount(v) == 4u);
        CHECK(cascade::core::visibleTrackCount(v) == 0u);
        using cascade::core::trackPresentation;
        CHECK_NEAR(trackPresentation(v[0].t).alpha, 1.0f, 1e-6);
        CHECK_NEAR(trackPresentation(v[1].t).alpha, 0.65f, 1e-3);
        CHECK(!trackPresentation(v[3].t).visible);
        // Re-acquired: the plugin hears it again and the same row is back.
        v[3].t.ageMs = 250ull;
        CHECK(cascade::core::visibleUnplacedTrackCount(v) == 5u);

        // Through the real poll: the host holds what the plugin publishes and the
        // rule, not the store, decides what is shown.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        CascadeTrack stale = track("STALE1", kNaN, kNaN);
        stale.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        stale.ageMs = 61000ull;
        CascadeTrack fresh = track("FRESH1", kNaN, kNaN);
        fresh.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        fresh.ageMs = 500ull;
        g_tr.emit = {stale, fresh};
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.unplacedTracks().size() == 2u);
        CHECK(cascade::core::visibleUnplacedTrackCount(ui.unplacedTracks()) == 1u);
    }

    // --- ...and stopping its plugin takes it off the list AT ONCE -------------
    {
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        CascadeTrack flagged = track("FLG001", std::nan(""), std::nan(""));
        flagged.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        g_tr.emit = {flagged, track("PLACED", 53.98, -2.27)};
        LoadedPlugin p = plugAt("ADS-B", "C:/plugins/adsb-1.9.0-abi3-win-x64.dll");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.unplacedTracks().size() == 1u);
        ui.stopPlugin("adsb-1.9.0-abi3-win-x64.dll");
        // Not on the next poll: now. Nothing of a sleeping plugin stays listed.
        CHECK(ui.tracks().empty());
        CHECK(ui.unplacedTracks().empty());
    }

    // --- ...and it never gets a trail ----------------------------------------
    {
        resetAll();
        const double kNaN = std::nan("");
        const CascadeTrackSourceApi api = makeTrackApi(true);
        g_tr.emitPath = true;  // the fake publishes one path, owned by "orbit"
        g_tr.pathPts = {{10.0, 20.0}, {11.0, 21.0}, {12.0, 22.0}};
        CascadeTrack owner = trackAlt("orbit", kNaN, kNaN, 8000.0);
        owner.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        g_tr.emit = {owner};
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.unplacedTracks().size() == 1u);
        // The owner is heard without a position: its trail is not kept.
        CHECK(ui.paths().empty());

        // The same id, now placed (it got a fix): the trail is kept, and the
        // altitude store answers at the position as it always has. (That the
        // earlier no-position report recorded no observation is not asserted:
        // a NaN observation does not change this answer, so no check here could
        // tell, and none is claimed.)
        g_tr.emit = {trackAlt("orbit", 51.0, 0.0, 9000.0)};
        ui.poll();
        CHECK(ui.unplacedTracks().empty());
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.paths().size() == 1u);
        double altM = 0.0;
        CHECK(ui.altitudeNear("ADS-B", "orbit", 51.0, 0.0, altM));
        CHECK_NEAR(altM, 9000.0, 1e-9);

        // A path with no owning track at all (a footprint) is kept, as before.
        g_tr.emit = {};
        ui.poll();
        CHECK(ui.paths().size() == 1u);

        // The pure rule too: an owner without a position hides its trail.
        std::vector<cascade::core::HostTrack> tr(1);
        std::snprintf(tr[0].t.id, CASCADE_TRACK_ID_CHARS, "A01");
        tr[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        tr[0].t.latDeg = kNaN;
        tr[0].t.lonDeg = kNaN;
        tr[0].t.flags = CASCADE_TRACK_FLAG_NO_POSITION;
        tr[0].plugin = "probe";
        cascade::core::HostPath trail;
        trail.id = "A01";
        trail.plugin = "probe";
        CHECK(!cascade::core::pathPresentation(trail, tr).visible);
        tr[0].t.latDeg = 51.0;
        tr[0].t.lonDeg = 0.0;
        tr[0].t.flags = 0u;
        CHECK(cascade::core::pathPresentation(trail, tr).visible);
    }

    // --- paths are COPIED out of the plugin's buffer ---------------------
    {
        // The ABI only guarantees a path's vertices until the next poll, and
        // the host draws on its own schedule. If this were a borrow, mutating
        // the plugin's buffer afterwards would change what is on screen.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(true);
        g_tr.emitPath = true;
        g_tr.pathPts = {{10.0, 20.0}, {11.0, 21.0}, {12.0, 22.0}};
        LoadedPlugin p = plug("Sat");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.paths().size() == 1u);
        CHECK(ui.paths()[0].points.size() == 3u);
        CHECK(ui.paths()[0].points[1].latDeg == 11.0);
        // Scribble over the plugin's storage; the host's copy must not move.
        g_tr.pathPts[1] = {99.0, 99.0};
        CHECK(ui.paths()[0].points[1].latDeg == 11.0);
    }

    // --- E39: every aircraft with a trail gets one (a tester at a large airport saw ~100 aircraft and some with none) ---
    {
        // RED WHEN: the host reads only the first 64 of a plugin's paths (kMaxPathsPerPlugin was 64), so aircraft 65 and up had no trail
        // however many fixes they had. 120 is the generated fleet of the window run, 500 the brief's ceiling.
        for (const uint32_t n : {120u, 500u}) {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            g_tr.manyPaths = n;
            g_tr.pathPts = {{10.0, 20.0}, {10.1, 20.1}, {10.2, 20.2}};
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            ui.poll();
            CHECK(ui.paths().size() == n);
            std::set<std::string> ids;
            for (const auto& hp : ui.paths()) { ids.insert(hp.id); }
            CHECK(ids.size() == n);   // all different aircraft, none missing
        }
        // A plugin that asks for more than the cap is cut at the cap, which is above 500 and is a named constant
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(true);
        g_tr.manyPaths = cascade::core::kMaxPathsPerPlugin + 50u;
        g_tr.pathPts = {{10.0, 20.0}, {10.1, 20.1}};
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.paths().size() == cascade::core::kMaxPathsPerPlugin);
        CHECK(cascade::core::kMaxPathsPerPlugin >= 500u);
    }

    // --- review R3 (core-2 5): the points a plugin may put on screen in one poll have a TOTAL bound, not only a per-path one ---
    {
        // RED WHEN: kMaxPathsPerPlugin paths of kMaxPathPoints points each are all copied (4096 x 20000 points, over a gigabyte in one poll).
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(true);
        g_tr.manyPaths = 200;
        g_tr.pathPts.assign(20000, CascadePathPoint{10.0, 20.0});
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        std::size_t total = 0;
        for (const auto& hp : ui.paths()) { total += hp.points.size(); }
        CHECK(total <= cascade::core::kMaxPathPointsPerPlugin);
        CHECK(total > 0u);                    // some trails are still drawn
        CHECK(ui.paths().size() < 200u);      // and the plugin's later paths are the ones cut, not a part of every one
    }

    // --- E39: what the altitude ribbon asks of the host: one altitudeNear per trail vertex, 500 aircraft x 48 vertices (the figure goes to the log) ---
    {
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        constexpr int kAc = 500, kVert = 48;
        for (int v = 0; v < kVert; ++v) {
            g_tr.emit.clear();
            for (int a = 0; a < kAc; ++a) {
                char id[16];
                std::snprintf(id, sizeof(id), "A%03d", a);
                g_tr.emit.push_back(trackAlt(id, 40.0 + 0.002 * a + 0.0012 * v, 10.0 + 0.0015 * a, 500.0 + 200.0 * v));
            }
            ui.poll();
        }
        int answered = 0;
        const auto t0 = std::chrono::steady_clock::now();
        for (int a = 0; a < kAc; ++a) {
            char id[16];
            std::snprintf(id, sizeof(id), "A%03d", a);
            for (int v = 0; v < kVert; ++v) {
                double alt = 0.0;
                if (ui.altitudeNear("ADS-B", id, 40.0 + 0.002 * a + 0.0012 * v, 10.0 + 0.0015 * a, alt)) { ++answered; }
            }
        }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        CHECK(answered > kAc * kVert / 2);   // the vertices the host observed answer
        std::printf("E39 altitudeNear: %d lookups (500 aircraft x 48 vertices), %d answered, %.2f ms in all\n", kAc * kVert, answered, ms);
    }

    // --- a source with no poll_paths is fine -----------------------------
    {
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);  // poll_paths NULL
        g_tr.emit = {track("a", 1.0, 2.0)};
        LoadedPlugin p = plug("NoPaths");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.paths().empty());
    }

    // --- observed altitudes: the nearest observation answers -------------
    {
        // The store exists so a trail can be coloured ALONG its length
        // without inventing anything: a CascadePathPoint carries a latitude
        // and a longitude only, but poll() sees the altitude beside the
        // position on every frame, so the host can be asked what it saw.
        //
        // RED WHEN: nothing is recorded in poll(), or the tolerance is
        // widened past the 200 m minimum spacing of a trail vertex (the 200 m
        // query below would start answering).
        //
        // NOT red when the lookup returns the first observation within
        // tolerance rather than the nearest: with these three observations,
        // spaced 1.1 km, only one is ever inside the tolerance at a time, so
        // the two rules give the same answer. The claim that this covered
        // nearest-wins was wrong and is replaced by the N1 pair further down,
        // which places a query inside the tolerance of TWO observations.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});

        // Three positions about 1.1 km apart, climbing. One poll each, which
        // is how the real thing sees them.
        g_tr.emit = {trackAlt("A1", 51.50, -0.10, 300.0)};
        ui.poll();
        g_tr.emit = {trackAlt("A1", 51.51, -0.10, 900.0)};
        ui.poll();
        g_tr.emit = {trackAlt("A1", 51.52, -0.10, 2400.0)};
        ui.poll();

        double alt = -1.0;
        CHECK(ui.altitudeNear("ADS-B", "A1", 51.50, -0.10, alt));
        CHECK(alt == 300.0);
        CHECK(ui.altitudeNear("ADS-B", "A1", 51.51, -0.10, alt));
        CHECK(alt == 900.0);
        CHECK(ui.altitudeNear("ADS-B", "A1", 51.52, -0.10, alt));
        CHECK(alt == 2400.0);

        // 55 m from the first observation and a kilometre from the second:
        // inside the tolerance, and the NEAREST is the one that answers.
        CHECK(ui.altitudeNear("ADS-B", "A1", 51.5005, -0.10, alt));
        CHECK(alt == 300.0);

        // NEAREST-WINS, PROVED WHERE IT CAN ACTUALLY FAIL. Every query above
        // has only ONE observation inside the tolerance, so first-found and
        // nearest give the same answer and neither rule can be told from the
        // other - a comment here once claimed otherwise, which is how a rule
        // ends up with a test that cannot fail for it.
        //
        // These two are 100 m apart, so a query between them is inside the
        // 80 m tolerance of BOTH and the two rules disagree: scan order would
        // answer with N1 every time.
        //
        // RED WHEN: the loop takes the first observation within tolerance
        // instead of keeping the closest.
        g_tr.emit = {trackAlt("N1", 51.60, -0.10, 500.0)};
        ui.poll();
        g_tr.emit = {trackAlt("N1", 51.600898, -0.10, 1500.0)};  // ~100 m north
        ui.poll();

        // 40 m north of the first: nearer to it than to the second (60 m).
        CHECK(ui.altitudeNear("ADS-B", "N1", 51.600359, -0.10, alt));
        CHECK(alt == 500.0);
        // 60 m north of the first, so 40 m from the second - the answer must
        // move with the query, not stay on whichever was recorded first.
        CHECK(ui.altitudeNear("ADS-B", "N1", 51.600539, -0.10, alt));
        CHECK(alt == 1500.0);

        // A NON-FINITE QUERY IS REFUSED, never answered with the last thing in
        // the ring. A path vertex is third-party data: a plugin may publish a
        // NaN or an infinity, and metresSqBetween then returns NaN for the
        // distance. Written as `d2 >= bestSq ? skip : take` the comparison is
        // FALSE for NaN, so every observation in turn became "the new best"
        // and the function returned the last one as though it had been
        // measured - a reviewer compiled this file and got a confident answer
        // 2.4 km from the query. Both the guard and the positive distance test
        // exist for this.
        //
        // RED WHEN: the isfinite guard at the top of altitudeNear goes.
        const double nan = std::numeric_limits<double>::quiet_NaN();
        const double inf = std::numeric_limits<double>::infinity();
        // AGAINST N1, WHICH IS STILL LIVE, and that detail is the test. Asked
        // about "A1" here it would answer false because poll() has since
        // evicted A1 - eviction working correctly - and the check would pass
        // without the NaN path ever running. Verified by mutation: with both
        // guards removed the A1 version stayed green and this one goes red.
        alt = -1.0;
        CHECK(!ui.altitudeNear("ADS-B", "N1", nan, -0.10, alt));
        CHECK(!ui.altitudeNear("ADS-B", "N1", 51.60, nan, alt));
        CHECK(!ui.altitudeNear("ADS-B", "N1", inf, -0.10, alt));
        CHECK(!ui.altitudeNear("ADS-B", "N1", 51.60, -inf, alt));
        // and it did not scribble on the caller's variable on the way out
        CHECK(alt == -1.0);

        // 200 m out is past the tolerance, and 200 m is the minimum spacing
        // between trail vertices - so a vertex can never be handed its
        // neighbour's altitude, which for a climbing aircraft would draw a
        // band boundary in the wrong place.
        alt = 12345.0;
        CHECK(!ui.altitudeNear("ADS-B", "A1", 51.5218, -0.10, alt));
        // 9 km away: nothing here, and nothing invented.
        CHECK(!ui.altitudeNear("ADS-B", "A1", 51.60, -0.10, alt));
        // A false answer leaves the caller's value alone rather than
        // scribbling a zero into it - "no altitude here" is not "sea level".
        CHECK(alt == 12345.0);
        // An id this host has never seen, and a plugin it has never seen.
        CHECK(!ui.altitudeNear("ADS-B", "NOPE", 51.50, -0.10, alt));
        CHECK(!ui.altitudeNear("Nobody", "A1", 51.50, -0.10, alt));

        // NEAREST, NOT FIRST INSIDE THE TOLERANCE, and this is the case that
        // can tell the two apart: three observations 67 m apart - which the
        // 50 m movement guard allows, and a source that reports positions
        // that close will produce - put THREE of them within 100 m of one
        // query. The query sits 6 m from the middle one and 72 m from the
        // first, so returning the first found would answer 100 where the
        // aircraft was at 200. RED WHEN the scan stops at the first match
        // instead of keeping the closest.
        g_tr.emit = {trackAlt("A2", 51.5000, -0.10, 100.0)};
        ui.poll();
        g_tr.emit = {trackAlt("A2", 51.5006, -0.10, 200.0)};
        ui.poll();
        g_tr.emit = {trackAlt("A2", 51.5012, -0.10, 300.0)};
        ui.poll();
        CHECK(ui.altitudeNear("ADS-B", "A2", 51.50065, -0.10, alt));
        CHECK(alt == 200.0);
    }

    // --- a NaN altitude is never recorded as one -------------------------
    {
        // NaN means "not reported" per the ABI. Recording it - or recording
        // the position with a zero in place of it - would be inventing the
        // one number the store exists to avoid inventing.
        //
        // RED WHEN: the isfinite guard goes, in which case the first lookup
        // finds an observation (NaN or 0.0) where there was never a reading;
        // or the guard is moved ABOVE the seen-this-frame mark, in which case
        // the NaN frame evicts the history the second half checks for.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});

        g_tr.emit = {trackAlt("N1", 51.50, -0.10, std::nan(""))};
        ui.poll();
        double alt = 7.0;
        CHECK(!ui.altitudeNear("ADS-B", "N1", 51.50, -0.10, alt));
        CHECK(alt == 7.0);

        // A track WITH history that reports one frame without an altitude
        // keeps everything behind it: it is still a live aircraft, and its
        // trail is still on screen.
        g_tr.emit = {trackAlt("N2", 51.50, -0.10, 500.0)};
        ui.poll();
        g_tr.emit = {trackAlt("N2", 51.51, -0.10, std::nan(""))};
        ui.poll();
        CHECK(ui.altitudeNear("ADS-B", "N2", 51.50, -0.10, alt));
        CHECK(alt == 500.0);
        CHECK(!ui.altitudeNear("ADS-B", "N2", 51.51, -0.10, alt));
    }

    // --- the ring is bounded --------------------------------------------
    {
        // 600 moves into a 256-entry ring. The newest 256 survive and
        // everything older is gone, which is what makes a target heard all
        // day cost a fixed 6 KB instead of growing without limit.
        //
        // RED WHEN: the cap is removed or raised - the 257th-from-newest
        // check below starts answering. Written as a pair (the 256th answers,
        // the 257th does not) so the bound is pinned exactly rather than
        // merely "some things were dropped".
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});

        const int kMoves = 600;
        for (int i = 0; i < kMoves; ++i) {
            // 0.01 deg of latitude is about 1.1 km, so every step is a real
            // move and no two observations can be confused for each other.
            g_tr.emit = {trackAlt("R1", 51.0 + 0.01 * static_cast<double>(i), -0.10,
                                  100.0 + static_cast<double>(i))};
            ui.poll();
        }
        const auto latAt = [](int i) { return 51.0 + 0.01 * static_cast<double>(i); };
        double alt = -1.0;
        // Newest.
        CHECK(ui.altitudeNear("ADS-B", "R1", latAt(kMoves - 1), -0.10, alt));
        CHECK(alt == 100.0 + static_cast<double>(kMoves - 1));
        // 256th from the newest: the oldest entry the ring may still hold.
        CHECK(ui.altitudeNear("ADS-B", "R1", latAt(kMoves - 256), -0.10, alt));
        CHECK(alt == 100.0 + static_cast<double>(kMoves - 256));
        // 257th: one too many, and gone.
        CHECK(!ui.altitudeNear("ADS-B", "R1", latAt(kMoves - 257), -0.10, alt));
        // ...and so is the very first.
        CHECK(!ui.altitudeNear("ADS-B", "R1", latAt(0), -0.10, alt));
    }

    // --- a parked track cannot churn the ring ----------------------------
    {
        // The movement guard. Without it a stationary or slowly-updating
        // aircraft pushes an identical observation every frame and flushes
        // every real position out of a 256-entry ring in a few seconds - so a
        // trail with genuine history would answer "no altitude here" along
        // all of it.
        //
        // RED WHEN: the 50 m guard goes. The 400 parked polls then fill the
        // ring and the first position stops answering; and the 22 m nudge
        // below starts answering with the altitude that came with it.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});

        g_tr.emit = {trackAlt("P1", 51.50, -0.10, 100.0)};
        ui.poll();
        g_tr.emit = {trackAlt("P1", 51.51, -0.10, 200.0)};
        ui.poll();
        g_tr.emit = {trackAlt("P1", 51.52, -0.10, 300.0)};
        ui.poll();
        for (int i = 0; i < 400; ++i) {
            g_tr.emit = {trackAlt("P1", 51.52, -0.10, 300.0)};
            ui.poll();
        }
        double alt = -1.0;
        CHECK(ui.altitudeNear("ADS-B", "P1", 51.50, -0.10, alt));
        CHECK(alt == 100.0);

        // A 22 m nudge AT THE SAME ALTITUDE is below the guard, so nothing is
        // recorded and the position still answers with what WAS observed near
        // it. This is the churn case the guard exists for: a source
        // re-reporting a parked aircraft must not flush the ring.
        g_tr.emit = {trackAlt("P1", 51.5202, -0.10, 300.0)};
        ui.poll();
        CHECK(ui.altitudeNear("ADS-B", "P1", 51.5202, -0.10, alt));
        CHECK(alt == 300.0);

        // BUT THE SAME NUDGE WITH A REAL CLIMB IS RECORDED, and this half was
        // missing: judging movement horizontally alone froze a helicopter
        // climbing over a pad, or an aircraft holding while it descended, at
        // one altitude for the entire session - the store would answer with a
        // stale altitude for every vertex of a trail that was genuinely
        // changing height. A reviewer found it; kAltObservationMinClimbM is
        // the fix and this is what pins it.
        //
        // RED WHEN: the climb term goes from noteAltitude's guard - the answer
        // stays at 300 for ever.
        g_tr.emit = {trackAlt("P1", 51.5204, -0.10, 999.0)};
        ui.poll();
        CHECK(ui.altitudeNear("ADS-B", "P1", 51.5204, -0.10, alt));
        CHECK(alt == 999.0);
    }

    // --- a track that disappears is evicted ------------------------------
    {
        // Memory is bounded by LIVE tracks, not by everything ever heard. A
        // trail whose owner has stopped reporting is not drawn at all (see
        // pathPresentation), so its observations can never be asked for
        // again.
        //
        // RED WHEN: the seen-this-poll sweep goes - the lookup after the
        // track stops being reported keeps answering - OR the sweep clears a
        // vanished track's ring but leaves its entry standing, which leaks a
        // little memory for every track ever heard and which a lookup test
        // alone cannot see. altitudeTrackCount() is what distinguishes them,
        // and a reviewer proved the lookup-only version passes that mutant.
        resetAll();
        const CascadeTrackSourceApi api = makeTrackApi(false);
        LoadedPlugin p = plug("ADS-B");
        p.trackSource = &api;
        PluginUi ui;
        ui.rebuild({p});

        g_tr.emit = {trackAlt("G1", 51.50, -0.10, 400.0),
                     trackAlt("G2", 52.50, -0.10, 800.0)};
        ui.poll();
        double alt = -1.0;
        CHECK(ui.altitudeNear("ADS-B", "G1", 51.50, -0.10, alt));
        CHECK(ui.altitudeNear("ADS-B", "G2", 52.50, -0.10, alt));

        // G1 goes quiet; G2 is still being reported and must be untouched.
        g_tr.emit = {trackAlt("G2", 52.50, -0.10, 800.0)};
        ui.poll();
        CHECK(!ui.altitudeNear("ADS-B", "G1", 51.50, -0.10, alt));
        CHECK(ui.altitudeNear("ADS-B", "G2", 52.50, -0.10, alt));
        CHECK(alt == 800.0);
        // THE ENTRY IS GONE, not merely emptied: two tracks were stored, one
        // stopped being reported, so exactly one ring may remain.
        CHECK(ui.altitudeTrackCount() == 1u);

        // And a rebuild takes the whole store with the instances that
        // produced it: the keys name a plugin and an id that, after this,
        // belong to different instances - possibly a different version of the
        // module. RED WHEN destroyInstances() stops clearing it.
        ui.rebuild({p});
        CHECK(!ui.altitudeNear("ADS-B", "G2", 52.50, -0.10, alt));
        CHECK(ui.altitudeTrackCount() == 0u);
    }

    // --- two plugins publishing the SAME id do not collide ---------------
    {
        // The store is keyed on (plugin, track id) for the reason
        // pathPresentation is: two sources may key on the same ICAO address
        // or MMSI, and one of them must not answer for the other. Both are
        // put at the SAME position with different altitudes, which is the
        // sharpest form of the collision - an id-only key would hand both of
        // them whichever was recorded first.
        //
        // RED WHEN: the plugin half of the key is dropped.
        resetAll();
        const CascadeTrackSourceApi api1 = makeTrackApi(false);
        const CascadeTrackSourceApi api2 = makeTrackApi2();
        LoadedPlugin p1 = plug("ADS-B");
        p1.trackSource = &api1;
        LoadedPlugin p2 = plug("Other");
        p2.trackSource = &api2;
        PluginUi ui;
        ui.rebuild({p1, p2});

        g_tr.emit = {trackAlt("SAME", 51.50, -0.10, 500.0)};
        g_tr2.emit = {trackAlt("SAME", 51.50, -0.10, 9000.0)};
        ui.poll();

        double alt = -1.0;
        CHECK(ui.altitudeNear("ADS-B", "SAME", 51.50, -0.10, alt));
        CHECK(alt == 500.0);
        CHECK(ui.altitudeNear("Other", "SAME", 51.50, -0.10, alt));
        CHECK(alt == 9000.0);

        // One of them going quiet evicts only its own entry.
        g_tr.emit.clear();
        ui.poll();
        CHECK(!ui.altitudeNear("ADS-B", "SAME", 51.50, -0.10, alt));
        CHECK(ui.altitudeNear("Other", "SAME", 51.50, -0.10, alt));
        CHECK(alt == 9000.0);
    }

    // =====================================================================
    // 0.99.121: A TRAIL SEGMENT'S COLOUR IS DECIDED WHEN IT IS FLOWN AND NEVER CHANGES AFTERWARDS (a tester on 0.99.120: "I saw ribbons changing color after the plane had
    // passed"). The altitude behind a trail vertex used to be looked up again at every frame from a ring of the newest 256 observations of the track, so anything that
    // changed the ring changed a colour that was already on the map. Each test below flies an aircraft, publishes its trail the way the shipped decoder does (the newest
    // vertices, one every few observations), and asks at the end what every vertex on the trail answers: it must be what it answered when the aircraft was there.
    // =====================================================================
    {
        // The aircraft climbs 10 m a poll along a meridian, 67 m a poll; the trail has a vertex every `every` polls and holds the newest 48.
        struct Flight {
            PluginUi* ui;
            const char* id;
            std::vector<CascadePathPoint> all;   // every vertex ever published, oldest first
            std::vector<double> altAt;           // the altitude the aircraft had at it
            int poll = 0;
            std::vector<double> firstAnswer;     // what altitudeNear said for each vertex the poll it was published (NaN: nothing)
            void step(int every, double lon, bool report, double altOverride = std::numeric_limits<double>::quiet_NaN(), uint32_t trackFlags = 0u) {
                const double lat = 51.0 + 0.0006 * static_cast<double>(poll);
                const double alt = std::isnan(altOverride) ? 100.0 + 10.0 * static_cast<double>(poll) : altOverride;
                CascadeTrack tr = trackAlt(id, lat, lon, alt);
                tr.flags = trackFlags;
                g_tr.emit.clear();
                if (report) { g_tr.emit.push_back(tr); }
                const bool vertex = (poll % every) == 0;
                if (vertex) { all.push_back({lat, lon}); altAt.push_back(alt); }
                const std::size_t from = all.size() > 48u ? all.size() - 48u : 0u;
                g_tr.pathPts.assign(all.begin() + static_cast<std::ptrdiff_t>(from), all.end());
                g_tr.trailId = id;
                ui->poll();
                if (vertex) {
                    double a = 0.0;
                    firstAnswer.push_back(ui->altitudeNear("ADS-B", id, lat, lon, a) ? a : std::numeric_limits<double>::quiet_NaN());
                }
                ++poll;
            }
            // how many of the vertices now on the trail answer something other than what they answered when published
            int changed() const {
                int n = 0;
                const std::size_t from = all.size() > 48u ? all.size() - 48u : 0u;
                for (std::size_t k = from; k < all.size(); ++k) {
                    double a = 0.0;
                    const bool ok = ui->altitudeNear("ADS-B", id, all[k].latDeg, all[k].lonDeg, a);
                    const double was = firstAnswer[k];
                    if (std::isnan(was) ? ok : (!ok || a != was)) { ++n; }
                }
                return n;
            }
        };

        // --- a slow aircraft outruns the ring ------------------------------
        // The trail holds 48 vertices a vertex every 8 observations: 384 observations, and the ring holds 256. The older part of the trail used to lose its altitude as the
        // aircraft flew on (and so turned to the plain kind colour behind it).
        // RED WHEN: a vertex is looked up in the ring each frame instead of being decided once - the older vertices answer "nothing".
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            Flight f{&ui, "S1"};
            for (int i = 0; i < 700; ++i) { f.step(8, -0.10, true); }
            const int c = f.changed();
            std::printf("  trail colours: a slow aircraft outruns the ring: %d of 48 vertices changed\n", c);
            CHECK(c == 0);
            // and what was decided is what the aircraft really had there (the first answer at the vertex, the altitude of the poll)
            double a = 0.0;
            const std::size_t last = f.all.size() - 1;
            CHECK(ui.altitudeNear("ADS-B", "S1", f.all[last].latDeg, f.all[last].lonDeg, a) && a == f.altAt[last]);
            const std::size_t oldest = f.all.size() - 48u;
            CHECK(ui.altitudeNear("ADS-B", "S1", f.all[oldest].latDeg, f.all[oldest].lonDeg, a) && a == f.altAt[oldest]);
        }

        // --- the track is missing from ONE poll and comes back ---------------
        // The store of a track that was not reported in a poll was erased at once, and a trail that the plugin still published lost every altitude.
        // RED WHEN: the decided vertices go with the observations of a track that missed a poll.
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            Flight f{&ui, "S2"};
            for (int i = 0; i < 150; ++i) { f.step(3, -0.10, true); }
            CHECK(f.changed() == 0);
            f.step(3, -0.10, false);   // not reported this poll; its trail still is
            const int gap = f.changed();
            for (int i = 0; i < 40; ++i) { f.step(3, -0.10, true); }
            const int back = f.changed();
            std::printf("  trail colours: the track missed one poll: %d vertices changed in the gap, %d after it came back\n", gap, back);
            CHECK(gap == 0);
            CHECK(back == 0);
        }

        // --- the track never comes back, its trail stays (the shipped decoder never evicts) ---
        // RED WHEN: the decided vertices are dropped with the track while the trail is still published.
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            Flight f{&ui, "S2B"};
            for (int i = 0; i < 150; ++i) { f.step(3, -0.10, true); }
            for (int i = 0; i < 100; ++i) { f.step(3, -0.10, false); }
            const int c = f.changed();
            std::printf("  trail colours: the track is gone and its trail stays: %d of 48 vertices changed\n", c);
            CHECK(c == 0);
        }

        // --- a trail that crosses itself -------------------------------------
        // The aircraft flies north 60 polls (climbing to 700 m), turns and flies back south over the same ground at 3000 m. The plugin's vertices sit 27 m east of the
        // outbound observations (a plugin that resamples) and the return pass is flown ON them. A vertex of the outbound leg used to be looked up again each frame, and once the
        // return pass was nearer to it than the outbound one it answered the return pass's 3000 m: the leg already flown changed colour. And a vertex born on the return leg,
        // placed on top of the outbound observations, answered the outbound altitude (the nearest one) instead of the altitude the aircraft has now.
        // RED WHEN: a decided vertex is looked up again, or a new vertex takes the nearest observation instead of the newest one within reach.
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            const double kEast = 0.00039;   // about 27 m of longitude at 51 N
            const auto stepAt = [&](double lat, double lon, double alt, bool vertex, double vlat, double vlon) {
                g_tr.emit = {trackAlt("X1", lat, lon, alt)};
                static std::vector<CascadePathPoint> trail;
                if (vertex) { trail.push_back({vlat, vlon}); }
                g_tr.pathPts = trail;
                g_tr.trailId = "X1";
                ui.poll();
            };
            std::vector<CascadePathPoint> outbound;
            std::vector<double> outAlt;
            for (int i = 0; i < 60; ++i) {
                const double lat = 51.0 + 0.0006 * static_cast<double>(i), alt = 100.0 + 10.0 * static_cast<double>(i);
                const bool v = (i % 3) == 0;
                stepAt(lat, -0.10, alt, v, lat, -0.10 + kEast);
                if (v) { outbound.push_back({lat, -0.10 + kEast}); outAlt.push_back(alt); }
            }
            double a = 0.0;
            int before = 0;
            for (std::size_t k = 0; k < outbound.size(); ++k) { if (ui.altitudeNear("ADS-B", "X1", outbound[k].latDeg, outbound[k].lonDeg, a) && a == outAlt[k]) { ++before; } }
            CHECK(before == static_cast<int>(outbound.size()));
            // back south over the same ground at 3000 m, exactly over the vertices' longitude (nearer to them than the outbound pass was)
            for (int i = 59; i >= 0; --i) {
                const double lat = 51.0 + 0.0006 * static_cast<double>(i);
                stepAt(lat, -0.10 + kEast, 3000.0, false, 0.0, 0.0);
            }
            int moved = 0;
            for (std::size_t k = 0; k < outbound.size(); ++k) {
                if (!(ui.altitudeNear("ADS-B", "X1", outbound[k].latDeg, outbound[k].lonDeg, a) && a == outAlt[k])) { ++moved; }
            }
            std::printf("  trail colours: the trail crosses itself: %d of %zu outbound vertices changed\n", moved, outbound.size());
            CHECK(moved == 0);
            // a vertex born now, on top of an outbound observation, is the aircraft's altitude now
            stepAt(51.0 + 0.0006 * 30.0, -0.10 + kEast, 3000.0, true, 51.0 + 0.0006 * 30.0, -0.10);
            CHECK(ui.altitudeNear("ADS-B", "X1", 51.0 + 0.0006 * 30.0, -0.10, a));
            CHECK(a == 3000.0);
        }

        // --- an emergency's vertices stay plain, and the ones before it stay as they were ---
        // RED WHEN: a vertex flown during an emergency is given the altitude the ribbon would band (the emergency colour must never be mistaken for a band).
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            Flight f{&ui, "E1"};
            for (int i = 0; i < 30; ++i) { f.step(3, -0.10, true); }
            for (int i = 0; i < 30; ++i) { f.step(3, -0.10, true, std::numeric_limits<double>::quiet_NaN(), CASCADE_TRACK_FLAG_EMERGENCY); }
            double a = 0.0;
            // vertex 0..9 were flown before the squawk, vertex 10..19 during it
            CHECK(ui.altitudeNear("ADS-B", "E1", f.all[2].latDeg, f.all[2].lonDeg, a) && a == f.altAt[2]);
            CHECK(!ui.altitudeNear("ADS-B", "E1", f.all[15].latDeg, f.all[15].lonDeg, a));
            // and it stays so when the emergency ends
            for (int i = 0; i < 12; ++i) { f.step(3, -0.10, true); }
            CHECK(!ui.altitudeNear("ADS-B", "E1", f.all[15].latDeg, f.all[15].lonDeg, a));
            CHECK(ui.altitudeNear("ADS-B", "E1", f.all[2].latDeg, f.all[2].lonDeg, a) && a == f.altAt[2]);
        }

        // --- the memory it takes is bounded ----------------------------------
        // RED WHEN: the per-trail cap or the grace goes.
        {
            resetAll();
            const CascadeTrackSourceApi api = makeTrackApi(true);
            LoadedPlugin p = plug("ADS-B");
            p.trackSource = &api;
            PluginUi ui;
            ui.rebuild({p});
            // one trail of 300 vertices: only the newest cascade::core::kAltMemoVertices are kept
            g_tr.trailId = "B1";
            g_tr.emit = {trackAlt("B1", 52.0, 0.0, 500.0)};
            for (int i = 0; i < 300; ++i) { g_tr.pathPts.push_back({52.0 - 0.003 * static_cast<double>(300 - i), 0.0}); }
            ui.poll();
            CHECK(ui.altitudeMemoCount() == 1u);
            CHECK(ui.altitudeMemoVertexCount() == cascade::core::kAltMemoVertices);
            for (int i = 0; i < 20; ++i) { ui.poll(); }
            CHECK(ui.altitudeMemoVertexCount() == cascade::core::kAltMemoVertices);   // polling again adds nothing
            // thousands of trails: no more than the cap of trails, and the trails of the most recent polls are the ones kept
            g_tr.trailId.clear();
            g_tr.emit.clear();
            g_tr.pathPts.assign({{10.0, 20.0}, {10.1, 20.0}});
            g_tr.manyPaths = 4000;
            ui.poll();
            std::printf("  trail colours: 4000 trails published, %zu kept, %zu paths read\n", ui.altitudeMemoCount(), ui.paths().size());
            CHECK(ui.altitudeMemoCount() <= cascade::core::kAltMemoTracks);
            CHECK(ui.altitudeMemoCount() == 4000u + 1u);   // the 4000 trails, and the one of the poll before, which is still inside its grace
            // the trails stop being published: they stay for the grace (a trail that flickers keeps its colours), then go
            g_tr.manyPaths = 0;
            for (unsigned i = 0; i < cascade::core::kAltMemoGracePolls; ++i) { ui.poll(); }
            CHECK(ui.altitudeMemoCount() > 0u);
            for (int i = 0; i < 5; ++i) { ui.poll(); }
            CHECK(ui.altitudeMemoCount() == 0u);
            CHECK(ui.altitudeMemoVertexCount() == 0u);
            // a rebuild takes the whole store with the instances
            g_tr.trailId = "B2";
            g_tr.pathPts.assign({{10.0, 20.0}, {10.1, 20.0}});
            ui.poll();
            CHECK(ui.altitudeMemoCount() == 1u);
            ui.rebuild({p});
            CHECK(ui.altitudeMemoCount() == 0u);
        }
    }

    // --- panel: columns read once, rows refreshed every poll -------------
    {
        resetAll();
        const CascadePanelApi api = makePanelApi();
        LoadedPlugin p = plug("Tracker");
        p.panel = &api;
        PluginUi ui;
        ui.rebuild({p});
        CHECK(ui.panels().size() == 1u);
        CHECK(ui.panels()[0].title == "Satellite passes");
        CHECK(ui.panels()[0].headings.size() == 2u);
        CHECK(ui.panels()[0].headings[1] == "AOS");
        CHECK(g_pn.columnCalls == 1);

        CascadePanelRow r{};
        r.kind = CASCADE_ROW_CELLS;
        std::snprintf(r.cells[0], CASCADE_PANEL_CELL_CHARS, "NOAA 19");
        g_pn.rows = {r};
        ui.poll();
        CHECK(ui.panels()[0].rows.size() == 1u);
        // A panel's shape is fixed for its lifetime, so polling must not
        // re-ask for columns every frame.
        ui.poll();
        CHECK(g_pn.columnCalls == 1);
        // Rows REPLACE rather than accumulate.
        CHECK(ui.panels()[0].rows.size() == 1u);
        g_pn.rows.clear();
        ui.poll();
        CHECK(ui.panels()[0].rows.empty());
    }

    // --- panel: a pressable row (0.99.77) reaches the host with its flags whole ------------------
    // The command id rides in the row's flags (bits 8..15) because CascadePanelRow has no
    // structSize, so the host's copy of the row must keep every bit the plugin wrote: the key flag,
    // the id and the emphasis. An instrument's memory rows are the same feed and the same copy.
    {
        resetAll();
        g_in = FakeInstrument{};
        const CascadePanelApi api = makePanelApi();
        const CascadeInstrumentApi iapi = makeInstrumentApi(true);
        LoadedPlugin p = plug("Tracker");
        p.panel = &api;
        LoadedPlugin q = plug("FLEX");
        q.instrument = &iapi;
        PluginUi ui;
        ui.rebuild({p, q});
        CascadePanelRow keyed{};
        keyed.kind = CASCADE_ROW_CELLS;
        keyed.flags = CASCADE_ROW_KEY_FLAGS(12u) | CASCADE_ROW_FLAG_GOOD;
        std::snprintf(keyed.cells[0], CASCADE_PANEL_CELL_CHARS, "HD2");
        CascadePanelRow plain{};
        plain.kind = CASCADE_ROW_CELLS;
        plain.flags = CASCADE_ROW_FLAG_MUTED;
        std::snprintf(plain.cells[0], CASCADE_PANEL_CELL_CHARS, "HD3");
        g_pn.rows = {keyed, plain};
        g_in.answer = 1;
        ui.poll();
        CHECK(ui.panels().size() == 1u);
        CHECK(ui.instruments().size() == 1u);
        if (ui.panels().size() == 1u && ui.panels()[0].rows.size() == 2u) {
            const std::vector<CascadePanelRow>& got = ui.panels()[0].rows;
            CHECK(got[0].flags == (CASCADE_ROW_KEY_FLAGS(12u) | CASCADE_ROW_FLAG_GOOD));
            CHECK(cascade::core::panelRowKeyId(got[0]) == 12u);
            CHECK(std::string(got[0].cells[0]) == "HD2");
            CHECK(got[1].flags == CASCADE_ROW_FLAG_MUTED);
            CHECK(cascade::core::panelRowKeyId(got[1]) == 0u);
        } else {
            CHECK(false);
        }
        if (ui.instruments().size() == 1u && ui.instruments()[0].rows.size() == 2u) {
            CHECK(cascade::core::panelRowKeyId(ui.instruments()[0].rows[0]) == 12u);
            CHECK(cascade::core::panelRowKeyId(ui.instruments()[0].rows[1]) == 0u);
        } else {
            CHECK(false);
        }
    }

    // --- instrument: state polled each frame, memory rows like a panel ----
    {
        resetAll();
        g_in = FakeInstrument{};
        const CascadeInstrumentApi api = makeInstrumentApi(true);
        LoadedPlugin p = plug("FLEX");
        p.instrument = &api;
        PluginUi ui;
        ui.rebuild({p});
        CHECK(ui.instruments().size() == 1u);
        CHECK(g_in.created == 1);
        CHECK(ui.instruments()[0].title == "Pager");
        CHECK(ui.instruments()[0].kind == CASCADE_INSTRUMENT_PAGER);
        CHECK(ui.instruments()[0].headings.size() == 2u);
        CHECK(g_pn.columnCalls == 1);

        // Nothing yet: `have` stays false and no figures are invented.
        g_in.answer = 0;
        ui.poll();
        CHECK(!ui.instruments()[0].have);
        CHECK(ui.instruments()[0].state.values[0] == 0.0);

        // A reading arrives.
        g_in.answer = 1;
        g_in.seq = 7u;
        g_in.message = "1234567 CALL HOME";
        ui.poll();
        CHECK(ui.instruments()[0].have);
        CHECK(ui.instruments()[0].state.seq == 7u);
        CHECK(ui.instruments()[0].state.values[0] == 3.0);
        CHECK((ui.instruments()[0].state.flags & CASCADE_INSTRUMENT_FLAG_ALERT) != 0u);
        CHECK(std::string(ui.instruments()[0].state.text[1]) == "1234567 CALL HOME");
        // The brim-filled slot was capped, so reading it as a string stops
        // inside the slot.
        CHECK(std::strlen(ui.instruments()[0].state.text[0]) ==
              CASCADE_INSTRUMENT_TEXT_CHARS - 1u);
        CHECK(g_pn.columnCalls == 1);

        // A frame with nothing new keeps the last reading: a real instrument
        // does not blank between updates.
        g_in.answer = 0;
        ui.poll();
        CHECK(ui.instruments()[0].have);
        CHECK(ui.instruments()[0].state.seq == 7u);

        // Memory rows follow the panel contract, replacing each poll.
        CascadePanelRow r{};
        r.kind = CASCADE_ROW_CELLS;
        std::snprintf(r.cells[0], CASCADE_PANEL_CELL_CHARS, "CALL HOME");
        g_pn.rows = {r};
        ui.poll();
        CHECK(ui.instruments()[0].rows.size() == 1u);
        g_pn.rows.clear();
        ui.poll();
        CHECK(ui.instruments()[0].rows.empty());

        ui.rebuild({});
        CHECK(g_in.destroyed == 1);
        CHECK(ui.instruments().empty());
    }
    {
        // No memory feed: no headings, no rows, and poll_rows is never asked.
        resetAll();
        g_in = FakeInstrument{};
        const CascadeInstrumentApi api = makeInstrumentApi(false);
        LoadedPlugin p = plug("VOR");
        p.instrument = &api;
        PluginUi ui;
        ui.rebuild({p});
        CHECK(ui.instruments().size() == 1u);
        CHECK(ui.instruments()[0].headings.empty());
        CHECK(g_pn.columnCalls == 0);
        ui.poll();
        CHECK(ui.instruments()[0].rows.empty());
    }
    {
        // Demonstration instruments: named kinds, tolerant of case and
        // spacing, unknown names ignored, titles say DEMO, and they sit
        // AFTER every real instrument so no instance index moves.
        resetAll();
        g_in = FakeInstrument{};
        g_in.answer = 1;
        g_in.seq = 3u;
        const CascadeInstrumentApi api = makeInstrumentApi(false);
        LoadedPlugin p = plug("VOR");
        p.instrument = &api;
        PluginUi ui;
        ui.rebuild({p});
        ui.addDemoInstruments("Pager, BEARING ,bogus,");
        CHECK(ui.instruments().size() == 3u);
        CHECK(ui.instruments()[0].plugin == "VOR");
        CHECK(ui.instruments()[1].kind == CASCADE_INSTRUMENT_PAGER);
        CHECK(ui.instruments()[2].kind == CASCADE_INSTRUMENT_NAV_BEARING);
        CHECK(ui.instruments()[1].have);
        CHECK(ui.instruments()[1].title.find("DEMO") != std::string::npos);
        CHECK(!ui.instruments()[1].rows.empty());
        CHECK(ui.instruments()[1].headings.size() == 3u);
        CHECK(ui.instruments()[2].rows.empty());
        // Polling feeds the real one and leaves the demos standing.
        ui.poll();
        CHECK(ui.instruments()[0].state.seq == 3u);
        CHECK(ui.instruments().size() == 3u);
        CHECK(ui.instruments()[1].state.values[0] == 3.0);
        CHECK(PluginUi::demoKindByName("weather") == CASCADE_INSTRUMENT_WEATHER_CONSOLE);
        CHECK(PluginUi::demoKindByName("nothing") == ~0u);
        // "all" is every kind this host draws, generic included.
        ui.addDemoInstruments("all");
        CHECK(ui.instruments().size() == 3u + 9u);
        // A rebuild clears them like everything else.
        ui.rebuild({});
        CHECK(ui.instruments().empty());
    }

    // --- host services: attach happens, and BEFORE create() --------------
    {
        resetAll();
        const CascadeTrackSourceApi tapi = makeTrackApi(false);
        const CascadeHostClientApi hapi = makeHostClientApi();
        LoadedPlugin p = plug("Tracker");
        p.trackSource = &tapi;
        p.hostClient = &hapi;
        int tuneCalls = 0;
        double lastTuned = 0.0;
        PluginUi ui;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        ui.rebuild({p});
        CHECK(g_hc.attaches == 1);
        CHECK(g_hc.api != nullptr);
        // The ABI promises attach() runs before any capability's create(), so
        // a tracker can read the receiver while building its initial state.
        CHECK(g_hc.attachOrderMarker == 1);
        // The receiver is readable through the table.
        CHECK(g_hc.api->centre_hz(g_hc.api->ctx) == 1090000000.0);
        CHECK(g_hc.api->sample_rate_hz(g_hc.api->ctx) == 2400000.0);
        CHECK(g_hc.api->unix_time_ms(g_hc.api->ctx) == 1700000000000LL);
    }

    // --- THE PERMISSION GATE ---------------------------------------------
    {
        resetAll();
        const CascadeHostClientApi hapi = makeHostClientApi();
        const CascadeTrackSourceApi tapi = makeTrackApi(false);
        LoadedPlugin p = plug("Tracker");
        p.hostClient = &hapi;
        p.trackSource = &tapi;
        int tuneCalls = 0;
        double lastTuned = 0.0;
        PluginUi ui;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        ui.rebuild({p});

        // DENIED BY DEFAULT. A freshly installed plugin must not be able to
        // move the user's receiver.
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, 137100000.0) == CASCADE_TUNE_DENIED);
        CHECK(tuneCalls == 0);
        // Reported by MODULE, which is what the permission is keyed on.
        CHECK(ui.lastDeniedPlugin() == "Tracker.dll");

        // ...but the attempt is RECORDED, so the GUI can offer the toggle for
        // exactly the plugins that want it. A denied tracker must be
        // discoverable, not invisible.
        CHECK(ui.tuneRequesters() == std::vector<std::string>{"Tracker.dll"});
        CHECK(!ui.tuneAllowed("Tracker.dll"));

        // Granted: the request reaches the receiver.
        ui.setTuneAllowed("Tracker.dll", true);
        CHECK(ui.tuneAllowed("Tracker.dll"));
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, 137100000.0) == CASCADE_TUNE_OK);
        CHECK(tuneCalls == 1);
        CHECK(lastTuned == 137100000.0);

        // Revoked again mid-session.
        ui.setTuneAllowed("Tracker.dll", false);
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, 137100000.0) == CASCADE_TUNE_DENIED);
        CHECK(tuneCalls == 1);

        // Nonsense frequencies are refused by the host, never handed to a
        // driver. Written as a positive range test because the negation would
        // let NaN straight through.
        ui.setTuneAllowed("Tracker.dll", true);
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, std::nan("")) == CASCADE_TUNE_OUT_OF_RANGE);
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, -1.0) == CASCADE_TUNE_OUT_OF_RANGE);
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, 0.0) == CASCADE_TUNE_OUT_OF_RANGE);
        CHECK(tuneCalls == 1);
    }

    // --- permission is PER PLUGIN ----------------------------------------
    {
        resetAll();
        const CascadeHostClientApi hapi = makeHostClientApi();
        const CascadeTrackSourceApi tapi = makeTrackApi(false);
        LoadedPlugin a = plug("Allowed");
        a.hostClient = &hapi;
        a.trackSource = &tapi;
        PluginUi ui;
        int tuneCalls = 0;
        double lastTuned = 0.0;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        ui.rebuild({a});
        ui.setTuneAllowed("Allowed.dll", true);
        CHECK(ui.tuneAllowed("Allowed.dll"));
        // A different module is NOT covered by that grant — nor is the display
        // name, which is not the key at all.
        CHECK(!ui.tuneAllowed("Other.dll"));
        CHECK(!ui.tuneAllowed("Allowed"));
    }

    // --- a grant belongs to the MODULE, not to the name it prints --------
    {
        // A plugin's display name comes out of its own descriptor, so a
        // hostile plugin can call itself whatever a granted one calls itself.
        // Keyed on that name, dropping such a file into the plugins directory
        // would inherit permission to move the user's receiver.
        resetAll();
        const CascadeHostClientApi hapi = makeHostClientApi();
        LoadedPlugin good = plugAt("Tracker", "C:/plugins/sattrack.dll");
        good.hostClient = &hapi;
        LoadedPlugin impostor = plugAt("Tracker", "C:/plugins/impostor.dll");
        impostor.hostClient = &hapi;

        int tuneCalls = 0;
        double lastTuned = 0.0;
        PluginUi ui;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        ui.rebuild({good, impostor});
        CHECK(g_attached.size() == 2u);

        // The real tracker asks and is refused, which is what puts it on the
        // settings row; the user then grants exactly the identity the host
        // recorded, as the checkbox does.
        CHECK(requestTuneFrom(0, 137100000.0) == CASCADE_TUNE_DENIED);
        CHECK(ui.tuneRequesters().size() == 1u);
        ui.setTuneAllowed(requesterAt(ui.tuneRequesters(), 0), true);

        // The granted module tunes...
        CHECK(requestTuneFrom(0, 137100000.0) == CASCADE_TUNE_OK);
        // ...and the one that merely shares its name does not.
        CHECK(requestTuneFrom(1, 145800000.0) == CASCADE_TUNE_DENIED);
        CHECK(tuneCalls == 1);
        CHECK(lastTuned == 137100000.0);

        // The key is the module file name, which the plugin cannot change by
        // renaming itself.
        CHECK(PluginUi::tuneKey(good) == "sattrack.dll");
        CHECK(PluginUi::tuneKey(impostor) == "impostor.dll");
        CHECK(ui.tuneAllowed("sattrack.dll"));
        CHECK(!ui.tuneAllowed("impostor.dll"));
    }

    // --- with no services installed, tuning fails cleanly ----------------
    {
        resetAll();
        const CascadeHostClientApi hapi = makeHostClientApi();
        const CascadeTrackSourceApi tapi = makeTrackApi(false);
        LoadedPlugin p = plug("Tracker");
        p.hostClient = &hapi;
        p.trackSource = &tapi;
        PluginUi ui;  // setServices never called
        ui.rebuild({p});
        ui.setTuneAllowed("Tracker.dll", true);
        CHECK(g_hc.api->request_tune(g_hc.api->ctx, 137100000.0) == CASCADE_TUNE_NO_DEVICE);
        CHECK(g_hc.api->centre_hz(g_hc.api->ctx) == 0.0);
    }

    // --- lifetime: everything destroyed exactly once ---------------------
    {
        resetAll();
        const CascadeTrackSourceApi tapi = makeTrackApi(false);
        const CascadePanelApi papi = makePanelApi();
        LoadedPlugin p = plug("Both");
        p.trackSource = &tapi;
        p.panel = &papi;
        {
            PluginUi ui;
            ui.rebuild({p});
            CHECK(g_tr.created == 1);
            CHECK(g_pn.created == 1);
            ui.rebuild({p});  // a rescan
            CHECK(g_tr.destroyed == 1);
            CHECK(g_pn.destroyed == 1);
            ui.clear();
            CHECK(g_tr.destroyed == 2);
            CHECK(g_pn.destroyed == 2);
            ui.clear();  // idempotent
            CHECK(g_tr.destroyed == 2);
        }
        CHECK(g_tr.created == g_tr.destroyed);
        CHECK(g_pn.created == g_pn.destroyed);
    }

    // --- polling with nothing loaded is safe -----------------------------
    {
        resetAll();
        PluginUi ui;
        ui.poll();
        CHECK(ui.tracks().empty());
        CHECK(ui.panels().empty());
    }

    // --- the staleness rule ----------------------------------------------
    // The ABI promises "the host fades and eventually drops stale targets".
    // Nothing did, so a plugin that never evicts - the shipped ADS-B decoder
    // never does - kept every aircraft it had ever heard on the map and in the
    // list forever. These cases pin the promise.
    using cascade::core::trackPresentation;
    using cascade::core::visibleTrackCount;

    // Fresh is fresh, for every kind the ABI names and for one it does not.
    {
        const std::uint32_t kinds[] = {CASCADE_TRACK_AIRCRAFT, CASCADE_TRACK_VESSEL,
                                       CASCADE_TRACK_STATION,  CASCADE_TRACK_SATELLITE,
                                       CASCADE_TRACK_UNKNOWN,  9999u};
        for (std::uint32_t k : kinds) {
            const auto p = trackPresentation(0ull, k);
            CHECK(p.visible);
            CHECK_NEAR(p.alpha, 1.0f, 1e-6);
        }
    }

    // AIRCRAFT: ADS-B positions arrive twice a second, so 30 s of silence is
    // already anomalous and 60 s is what dump1090 itself calls gone.
    {
        CHECK(trackPresentation(29999ull, CASCADE_TRACK_AIRCRAFT).visible);
        CHECK_NEAR(trackPresentation(29999ull, CASCADE_TRACK_AIRCRAFT).alpha, 1.0f, 1e-6);
        // Exactly at the fade threshold the ramp has not moved yet: the fade
        // BEGINS here, it does not jump.
        CHECK_NEAR(trackPresentation(30000ull, CASCADE_TRACK_AIRCRAFT).alpha, 1.0f, 1e-6);
        // Half way between fade and drop, half way down the ramp.
        CHECK_NEAR(trackPresentation(45000ull, CASCADE_TRACK_AIRCRAFT).alpha, 0.65f, 1e-3);
        CHECK(trackPresentation(59999ull, CASCADE_TRACK_AIRCRAFT).visible);
        CHECK_NEAR(trackPresentation(59999ull, CASCADE_TRACK_AIRCRAFT).alpha, 0.30f, 1e-3);
        // The boundary is inclusive: at the drop threshold it is gone.
        CHECK(!trackPresentation(60000ull, CASCADE_TRACK_AIRCRAFT).visible);
        CHECK(!trackPresentation(60001ull, CASCADE_TRACK_AIRCRAFT).visible);
        CHECK(!trackPresentation(3600000ull, CASCADE_TRACK_AIRCRAFT).visible);
    }

    // AN ESTIMATED AIRCRAFT POSITION (0.99.78, CASCADE_TRACK_FLAG_ESTIMATED): the
    // source carried its last fix forward, so the host keeps it for 180 s instead
    // of 60, fading from the same 30 s; the flag changes nothing for another kind,
    // and the track form of the rule reads it.
    {
        const std::uint32_t est = CASCADE_TRACK_FLAG_ESTIMATED;
        CHECK(trackPresentation(100000ull, CASCADE_TRACK_AIRCRAFT, est).visible);
        // 70 s into a 150 s ramp from 1.0 down to 0.30.
        CHECK_NEAR(trackPresentation(100000ull, CASCADE_TRACK_AIRCRAFT, est).alpha, 0.6733f, 1e-3);
        CHECK_NEAR(trackPresentation(30000ull, CASCADE_TRACK_AIRCRAFT, est).alpha, 1.0f, 1e-6);
        CHECK(trackPresentation(179999ull, CASCADE_TRACK_AIRCRAFT, est).visible);
        CHECK_NEAR(trackPresentation(179999ull, CASCADE_TRACK_AIRCRAFT, est).alpha, 0.30f, 1e-3);
        CHECK(!trackPresentation(180000ull, CASCADE_TRACK_AIRCRAFT, est).visible);
        CHECK(!trackPresentation(100000ull, CASCADE_TRACK_AIRCRAFT).visible);
        CHECK(!trackPresentation(100000ull, CASCADE_TRACK_AIRCRAFT, CASCADE_TRACK_FLAG_EMERGENCY).visible);
        CHECK(trackPresentation(599999ull, CASCADE_TRACK_VESSEL, est).visible);
        CHECK(!trackPresentation(600000ull, CASCADE_TRACK_VESSEL, est).visible);
        std::vector<cascade::core::HostTrack> v(1);
        std::snprintf(v[0].t.id, CASCADE_TRACK_ID_CHARS, "EST001");
        v[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        v[0].t.ageMs = 100000ull;
        v[0].t.flags = est;
        CHECK(trackPresentation(v[0].t).visible);
        CHECK(cascade::core::trackIsEstimated(v[0].t));
        CHECK(visibleTrackCount(v) == 1u);
        v[0].t.flags = 0u;
        CHECK(!trackPresentation(v[0].t).visible);
        CHECK(!cascade::core::trackIsEstimated(v[0].t));
        CHECK(visibleTrackCount(v) == 0u);
        // The flag on a track with no position is not an estimate of anything.
        v[0].t.flags = est | CASCADE_TRACK_FLAG_NO_POSITION;
        v[0].t.latDeg = std::numeric_limits<double>::quiet_NaN();
        v[0].t.lonDeg = std::numeric_limits<double>::quiet_NaN();
        CHECK(!cascade::core::trackIsEstimated(v[0].t));
        CHECK(visibleTrackCount(v) == 0u);
    }

    // VESSEL: AIS Class B may legitimately transmit only every 3 minutes, so
    // the aircraft rule applied to a ship would delete a ship behaving
    // normally. This case is what proves the thresholds really are per kind.
    {
        CHECK(trackPresentation(60000ull, CASCADE_TRACK_VESSEL).visible);
        CHECK_NEAR(trackPresentation(60000ull, CASCADE_TRACK_VESSEL).alpha, 1.0f, 1e-6);
        CHECK_NEAR(trackPresentation(299999ull, CASCADE_TRACK_VESSEL).alpha, 1.0f, 1e-6);
        CHECK(trackPresentation(599999ull, CASCADE_TRACK_VESSEL).visible);
        CHECK(!trackPresentation(600000ull, CASCADE_TRACK_VESSEL).visible);
    }

    // STATION: an APRS digipeater beacons every 10-30 minutes and has not
    // moved in between; being quiet is its normal condition.
    {
        CHECK_NEAR(trackPresentation(1799999ull, CASCADE_TRACK_STATION).alpha, 1.0f, 1e-6);
        CHECK(trackPresentation(3599999ull, CASCADE_TRACK_STATION).visible);
        CHECK(!trackPresentation(3600000ull, CASCADE_TRACK_STATION).visible);
    }

    // SATELLITE: propagated, not heard, so it should update every frame.
    {
        CHECK_NEAR(trackPresentation(119999ull, CASCADE_TRACK_SATELLITE).alpha, 1.0f, 1e-6);
        CHECK(trackPresentation(599999ull, CASCADE_TRACK_SATELLITE).visible);
        CHECK(!trackPresentation(600000ull, CASCADE_TRACK_SATELLITE).visible);
    }

    // AN UNKNOWN KIND GETS THE MOST FORGIVING RULE, never the strictest: the
    // host cannot know a future kind's cadence, and erasing a target that was
    // reporting perfectly is the worse of the two mistakes.
    {
        CHECK(trackPresentation(60000ull, CASCADE_TRACK_UNKNOWN).visible);
        CHECK_NEAR(trackPresentation(60000ull, CASCADE_TRACK_UNKNOWN).alpha, 1.0f, 1e-6);
        CHECK(trackPresentation(3599999ull, 9999u).visible);
        CHECK(!trackPresentation(3600000ull, 9999u).visible);
    }

    // ALPHA IS MONOTONIC NON-INCREASING and stays in range. A fade that
    // brightened again as a target went quieter would say the opposite of what
    // it means, and one that reached zero before the drop would make targets
    // vanish with no warning.
    {
        const std::uint32_t kinds[] = {CASCADE_TRACK_AIRCRAFT, CASCADE_TRACK_VESSEL,
                                       CASCADE_TRACK_STATION, CASCADE_TRACK_SATELLITE};
        for (std::uint32_t k : kinds) {
            float prev = 2.0f;
            int stepsVisible = 0;
            for (std::uint64_t ms = 0ull; ms <= 3600000ull; ms += 1000ull) {
                const auto p = trackPresentation(ms, k);
                if (!p.visible) { continue; }
                ++stepsVisible;
                CHECK(p.alpha <= prev + 1e-6f);
                CHECK(p.alpha >= 0.30f - 1e-6f);
                CHECK(p.alpha <= 1.0f + 1e-6f);
                prev = p.alpha;
            }
            CHECK(stepsVisible > 0);
        }
    }

    // RE-ACQUISITION IS AUTOMATIC. The rule is a pure function of the age the
    // plugin reports, so a target that was dropped reappears on the very frame
    // its plugin hears it again - the host keeps no "dropped" memory to undo.
    {
        std::vector<cascade::core::HostTrack> v(1);
        std::snprintf(v[0].t.id, CASCADE_TRACK_ID_CHARS, "ABC123");
        v[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        v[0].t.ageMs = 120000ull;  // two minutes silent: dropped
        CHECK(visibleTrackCount(v) == 0u);
        v[0].t.ageMs = 250ull;  // a new message arrives
        CHECK(visibleTrackCount(v) == 1u);
        CHECK(trackPresentation(v[0].t).visible);
        CHECK_NEAR(trackPresentation(v[0].t).alpha, 1.0f, 1e-6);
    }

    // The count the UI shows must be the count of what it draws.
    {
        std::vector<cascade::core::HostTrack> v(4);
        v[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        v[0].t.ageMs = 0ull;  // shown
        v[1].t.kind = CASCADE_TRACK_AIRCRAFT;
        v[1].t.ageMs = 45000ull;  // faded but shown
        v[2].t.kind = CASCADE_TRACK_AIRCRAFT;
        v[2].t.ageMs = 90000ull;  // dropped
        v[3].t.kind = CASCADE_TRACK_VESSEL;
        v[3].t.ageMs = 90000ull;  // a ship at the same age is fine
        CHECK(visibleTrackCount(v) == 3u);
        CHECK(visibleTrackCount({}) == 0u);
    }

    // --- the same rule, applied to a TRAIL --------------------------------
    // A path has no age of its own, so it inherits its owner's. Without this
    // the marker obeys the staleness rule and the line under it does not: the
    // dropped target's trail was still drawn, at full strength, starting where
    // the missing marker would have been. Reproduced on the running app with a
    // probe plugin publishing a four-point trail owned by an aircraft at
    // ageMs 61000.
    using cascade::core::HostPath;
    using cascade::core::pathPresentation;
    {
        std::vector<cascade::core::HostTrack> tr(2);
        std::snprintf(tr[0].t.id, CASCADE_TRACK_ID_CHARS, "A00");
        tr[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        tr[0].t.ageMs = 0ull;  // fresh
        tr[0].plugin = "probe";
        std::snprintf(tr[1].t.id, CASCADE_TRACK_ID_CHARS, "A61");
        tr[1].t.kind = CASCADE_TRACK_AIRCRAFT;
        tr[1].t.ageMs = 61000ull;  // dropped
        tr[1].plugin = "probe";

        // The owner is fresh: the trail is drawn exactly as before.
        HostPath fresh;
        fresh.id = "A00";
        fresh.plugin = "probe";
        fresh.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(pathPresentation(fresh, tr).visible);
        CHECK_NEAR(pathPresentation(fresh, tr).alpha, 1.0f, 1e-6);

        // The owner has been dropped: so has the trail.
        HostPath dropped;
        dropped.id = "A61";
        dropped.plugin = "probe";
        dropped.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(!pathPresentation(dropped, tr).visible);

        // NO OWNER AT ALL keeps today's behaviour. A source may plot a line
        // that is not a target - a footprint, a predicted track - and the host
        // has no age for it and no business hiding it.
        HostPath orphan;
        orphan.id = "NOSUCH";
        orphan.plugin = "probe";
        orphan.kind = CASCADE_TRACK_SATELLITE;
        CHECK(pathPresentation(orphan, tr).visible);
        CHECK_NEAR(pathPresentation(orphan, tr).alpha, 1.0f, 1e-6);

        // THE PLUGIN IS PART OF THE IDENTITY. Two sources may both use an
        // ICAO address or an MMSI as an id, and one plugin's silence must not
        // erase another plugin's trail.
        HostPath otherPlugin;
        otherPlugin.id = "A61";
        otherPlugin.plugin = "somebody-else";
        otherPlugin.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(pathPresentation(otherPlugin, tr).visible);

        // A merely QUIET owner fades its trail by the same fraction, so the
        // line and the marker dim together rather than the line staying bright
        // over a marker that is nearly gone.
        std::vector<cascade::core::HostTrack> quiet(1);
        std::snprintf(quiet[0].t.id, CASCADE_TRACK_ID_CHARS, "A45");
        quiet[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        quiet[0].t.ageMs = 45000ull;
        quiet[0].plugin = "probe";
        HostPath faded;
        faded.id = "A45";
        faded.plugin = "probe";
        faded.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(pathPresentation(faded, quiet).visible);
        CHECK_NEAR(pathPresentation(faded, quiet).alpha,
                   trackPresentation(45000ull, CASCADE_TRACK_AIRCRAFT).alpha, 1e-6);

        // THE OWNER'S KIND DECIDES, not the path's. A plugin that mislabels a
        // trail's kind must not thereby buy its owner a more forgiving rule:
        // a vessel quiet for 61 s is fine even where an aircraft would be
        // faded, and the trail follows the vessel.
        std::vector<cascade::core::HostTrack> ship(1);
        std::snprintf(ship[0].t.id, CASCADE_TRACK_ID_CHARS, "V61");
        ship[0].t.kind = CASCADE_TRACK_VESSEL;
        ship[0].t.ageMs = 61000ull;
        ship[0].plugin = "probe";
        HostPath shipTrail;
        shipTrail.id = "V61";
        shipTrail.plugin = "probe";
        shipTrail.kind = CASCADE_TRACK_AIRCRAFT;  // wrong on purpose
        CHECK(pathPresentation(shipTrail, ship).visible);
        CHECK_NEAR(pathPresentation(shipTrail, ship).alpha, 1.0f, 1e-6);

        // No tracks at all: nothing to inherit from, so nothing is hidden.
        CHECK(pathPresentation(dropped, {}).visible);
    }

    // --- what the map window may OPEN ITSELF for ---------------------------
    // The map opens on its own the first time a plugin has something to show.
    // Deciding that from the RAW track list rather than the visible one made
    // the window impossible to close: a source that never evicts (the shipped
    // ADS-B decoder does not) keeps reporting dropped targets, so the demand
    // was re-asserted on the very next frame after the user pressed the close
    // button. Reproduced on the running application with a probe reporting one
    // aircraft at ageMs 3600000: the map opened itself, read "0 targets", and
    // the close button - confirmed to highlight under the cursor - did nothing.
    using cascade::core::anyVisibleTarget;
    {
        std::vector<cascade::core::HostTrack> stale(2);
        std::snprintf(stale[0].t.id, CASCADE_TRACK_ID_CHARS, "A1");
        stale[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        stale[0].t.ageMs = 3600000ull;  // the probe's value
        stale[0].plugin = "probe";
        std::snprintf(stale[1].t.id, CASCADE_TRACK_ID_CHARS, "A2");
        stale[1].t.kind = CASCADE_TRACK_AIRCRAFT;
        stale[1].t.ageMs = 60000ull;  // exactly at the drop threshold
        stale[1].plugin = "probe";

        // Nothing at all: no demand, which is the state at start-up.
        CHECK(!anyVisibleTarget({}, {}));
        // THE DEFECT: reported targets that will not be drawn are not a
        // reason to open, or to re-open, the window.
        CHECK(!anyVisibleTarget(stale, {}));
        // One fresh target among them is.
        std::vector<cascade::core::HostTrack> mixed = stale;
        mixed.push_back(cascade::core::HostTrack{});
        std::snprintf(mixed[2].t.id, CASCADE_TRACK_ID_CHARS, "A3");
        mixed[2].t.kind = CASCADE_TRACK_AIRCRAFT;
        mixed[2].t.ageMs = 0ull;
        mixed[2].plugin = "probe";
        CHECK(anyVisibleTarget(mixed, {}));
        // And a merely faded one still counts: it is still drawn.
        std::vector<cascade::core::HostTrack> faded1(1);
        std::snprintf(faded1[0].t.id, CASCADE_TRACK_ID_CHARS, "A4");
        faded1[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        faded1[0].t.ageMs = 45000ull;
        faded1[0].plugin = "probe";
        CHECK(anyVisibleTarget(faded1, {}));

        // PATHS OBEY THE SAME RULE THEY ARE DRAWN BY. A trail whose owner has
        // been dropped is not drawn, so it is not a reason to open the window
        // either - otherwise the paths half of the test reintroduces exactly
        // the defect the tracks half just fixed.
        HostPath ownedByStale;
        ownedByStale.id = "A1";
        ownedByStale.plugin = "probe";
        ownedByStale.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(!anyVisibleTarget(stale, {ownedByStale}));

        // An ORPHAN path is drawn (pathPresentation says so), so it is a
        // reason to open: a footprint or a predicted ground track with no
        // owning target is still something on the map.
        HostPath orphanPath;
        orphanPath.id = "NOSUCH";
        orphanPath.plugin = "probe";
        orphanPath.kind = CASCADE_TRACK_SATELLITE;
        CHECK(anyVisibleTarget(stale, {orphanPath}));
        CHECK(anyVisibleTarget({}, {orphanPath}));

        // A path owned by a FRESH track opens the window through either half.
        HostPath ownedByFresh;
        ownedByFresh.id = "A3";
        ownedByFresh.plugin = "probe";
        ownedByFresh.kind = CASCADE_TRACK_AIRCRAFT;
        CHECK(anyVisibleTarget(mixed, {ownedByFresh}));
    }

    // --- WHEN the map may open itself: the transition, not the state ---------
    // Counting only what is drawn fixed the stale case and left the ORDINARY
    // one broken. A receiver that keeps hearing its targets - which is what an
    // ADS-B receiver does all day - reports something visible on every frame,
    // so a rule that asks "is anything visible" each frame re-opened the window
    // the frame after the close button cleared it. Reproduced on the running
    // application with a probe reporting one aircraft at ageMs 0: the close
    // button highlighted under the cursor (152 blue pixels), the click landed,
    // and the map was still on screen at +2 s and +10 s.
    // --- PluginWindows: nothing is shown until the user asks (0.79.1) -------
    //
    // The application starts on the main screen alone, and a plugin's window
    // - a decoded picture, a plugin's panel - reaches the screen only through
    // its row on the rail. This is the state behind that rule, and the rule
    // stated as checks: a fresh instance shows nothing whatever a plugin
    // publishes; show, hide and toggle do what they say and nothing more; the
    // identity is exact, so two plugins publishing the same title are two
    // windows; and a new instance - a new launch - shows nothing whatever the
    // old one had open.
    {
        cascade::core::PluginWindows w;
        CHECK(w.count() == 0u);
        CHECK(!w.shown("NOAA APT image###image_NOAA APT"));
        CHECK(!w.shown("Satellites###panel_Satellites"));
        w.show("NOAA APT image###image_NOAA APT");
        CHECK(w.shown("NOAA APT image###image_NOAA APT"));
        CHECK(!w.shown("Satellites###panel_Satellites"));
        CHECK(w.count() == 1u);
        w.show("NOAA APT image###image_NOAA APT");  // showing twice is once
        CHECK(w.count() == 1u);
        w.toggle("Satellites###panel_Satellites");
        CHECK(w.shown("Satellites###panel_Satellites"));
        w.toggle("Satellites###panel_Satellites");
        CHECK(!w.shown("Satellites###panel_Satellites"));
        w.hide("NOAA APT image###image_NOAA APT");
        CHECK(!w.shown("NOAA APT image###image_NOAA APT"));
        w.hide("never shown");  // hiding what was never shown is not an error
        CHECK(w.count() == 0u);
        w.show("Targets###panel_A");
        CHECK(w.shown("Targets###panel_A"));
        CHECK(!w.shown("Targets###panel_B"));
        cascade::core::PluginWindows fresh;
        CHECK(fresh.count() == 0u);
        CHECK(!fresh.shown("Targets###panel_A"));
    }

    using cascade::core::mapSelfOpens;
    {
        // Nothing, and still nothing: the start-up state, no demand.
        CHECK(!mapSelfOpens(false, false));
        // The first target of a session - the one moment the host is entitled
        // to put the window up on the user's behalf.
        CHECK(mapSelfOpens(false, true));
        // THE DEFECT: a target that was already visible last frame is not a
        // new reason to open anything.
        CHECK(!mapSelfOpens(true, true));
        // Everything going quiet does not open the window either - and it is
        // what re-arms the next open, so a map closed by the user comes back
        // when the air has genuinely fallen silent and something new arrives.
        CHECK(!mapSelfOpens(true, false));

        // THE RULE AS THE WINDOW USES IT, over a run of frames with the same
        // live target arriving on every one of them. This is the shape of the
        // live reproduction: open by itself, then a user close that has to
        // survive every later frame.
        std::vector<cascade::core::HostTrack> live(1);
        std::snprintf(live[0].t.id, CASCADE_TRACK_ID_CHARS, "LIVE1");
        live[0].t.kind = CASCADE_TRACK_AIRCRAFT;
        live[0].t.ageMs = 0ull;
        live[0].plugin = "probe";

        bool open = false;
        bool had = false;
        for (int frame = 0; frame < 3; ++frame) {
            const bool now = anyVisibleTarget(live, {});
            if (mapSelfOpens(had, now)) { open = true; }
            had = now;
        }
        CHECK(open);  // it opened itself on the frame the target appeared

        open = false;  // the user presses the close button
        for (int frame = 0; frame < 100; ++frame) {
            const bool now = anyVisibleTarget(live, {});
            if (mapSelfOpens(had, now)) { open = true; }
            had = now;
        }
        CHECK(!open);  // and it stays closed while that target keeps arriving

        // The air goes quiet for a frame and a NEW target arrives: that is a
        // fresh transition, and the map is allowed back.
        const bool quiet = anyVisibleTarget({}, {});
        CHECK(!mapSelfOpens(had, quiet));
        had = quiet;
        const bool again = anyVisibleTarget(live, {});
        CHECK(mapSelfOpens(had, again));
    }

    // --- STOP: a stopped plugin has no instances and puts nothing on screen -
    //
    // The GUI half of the same property the runner test asserts. A stopped
    // plugin's targets, trails and panel rows have to leave with the instances
    // that produced them: a marker that stays behind is a target the host is
    // still claiming to hear from a plugin it has switched off.
    {
        resetAll();
        const CascadeTrackSourceApi trApi = makeTrackApi(true);
        const CascadePanelApi pnApi = makePanelApi();
        g_tr.emit = {track("406135", 53.98, -2.27)};
        g_tr.emitPath = true;
        g_tr.pathPts = {{10.0, 20.0}, {11.0, 21.0}};
        g_pn.rows.resize(2);

        // The module file is the key, and it is deliberately not the display
        // name - a plugin picks its own name and must not inherit another's
        // state by claiming it.
        LoadedPlugin p = plugAt("ADS-B", "C:/plugins/adsb-decoder.dll");
        p.trackSource = &trApi;
        p.panel = &pnApi;

        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        CHECK(g_tr.created == 1);
        CHECK(g_pn.created == 1);
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.paths().size() == 1u);
        CHECK(ui.panels().size() == 1u);

        ui.setStopped({"adsb-decoder.dll"});
        CHECK(ui.isStopped("adsb-decoder.dll"));
        ui.rebuild({p});
        // Both handles were handed back to the plugin, and neither was
        // recreated.
        CHECK(g_tr.destroyed == 1);
        CHECK(g_pn.destroyed == 1);
        CHECK(g_tr.created == 1);
        CHECK(g_pn.created == 1);
        // ...and polling a stopped plugin yields nothing, even though the fake
        // is still offering a target, a trail and two rows.
        ui.poll();
        CHECK(ui.tracks().empty());
        CHECK(ui.paths().empty());
        CHECK(ui.panels().empty());
        CHECK(ui.trackCount() == 0u);

        // START: the same rebuild path recreates them and the target is back.
        ui.setStopped({});
        ui.rebuild({p});
        ui.poll();
        CHECK(g_tr.created == 2);
        CHECK(g_pn.created == 2);
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.panels().size() == 1u);
    }

    // --- THE USAGE RECORD (0.99.65): a host call that threw is a recovery ---
    //
    // `recovered.pluginapi`. The trampolines can be entered from a plugin's own thread, so they
    // do not count - they RAISE A FLAG (one relaxed OR), and the window's per-frame poll turns it
    // into the count (drainRecovered). The real trigger: a tune service that throws, behind the
    // real host table a plugin is handed. The plugin gets the ABI's own "failed", never the throw.
    {
        namespace health = cascade::core::health;
        auto g = health::globalLedger();
        g->reset();
        g->arm("", cascade::core::newInstallId(), false);
        health::drainRecovered();                        // nothing raised by an earlier case

        resetAll();
        const CascadeHostClientApi hcApi = makeHostClientApi();
        LoadedPlugin p = plugAt("Tracker", "C:/plugins/tracker.dll");
        p.hostClient = &hcApi;
        HostServices services;
        services.tune = [](double) -> std::int32_t { throw std::runtime_error("boom"); };
        PluginUi ui;
        ui.setServices(services);
        ui.setTuneAllowed("tracker.dll", true);
        ui.rebuild({p});
        CHECK(g_hc.attaches == 1);
        CHECK(requestTuneFrom(0, 137.1e6) == CASCADE_TUNE_FAILED);
        CHECK(g->counts().empty());                      // raised, not counted: nothing took a lock
        health::drainRecovered();
        CHECK(g->counts() == (health::Counts{{"recovered.pluginapi", 1}}));
        // Once a session however often the plugin asks.
        for (int i = 0; i < 20; ++i) { CHECK(requestTuneFrom(0, 137.1e6) == CASCADE_TUNE_FAILED); }
        health::drainRecovered();
        CHECK(g->counts() == (health::Counts{{"recovered.pluginapi", 1}}));
        g->reset();
    }

    // --- A STOPPED PLUGIN CANNOT MOVE THE RECEIVER -------------------------
    //
    // The half that is not obvious, and the one worth a test of its own. A
    // host bridge outlives the instance it was handed to - PluginUi frees the
    // bridges at clear(), not at rebuild(), and the ABI lets a plugin keep the
    // pointer - so a stopped plugin holding a stale bridge can still CALL
    // request_tune. With the grant ticked, that would move the radio on behalf
    // of a plugin the user switched off.
    {
        resetAll();
        const CascadeHostClientApi hcApi = makeHostClientApi();
        LoadedPlugin p = plugAt("Tracker", "C:/plugins/tracker.dll");
        p.hostClient = &hcApi;

        int tuneCalls = 0;
        double lastTuned = 0.0;
        PluginUi ui;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        // Granted, so nothing below can pass for the permission working.
        ui.setTuneAllowed("tracker.dll", true);
        ui.rebuild({p});
        CHECK(g_hc.attaches == 1);
        CHECK(requestTuneFrom(0, 137.1e6) == CASCADE_TUNE_OK);
        CHECK(tuneCalls == 1);

        // Stopped. The bridge the plugin was given at attach is still valid
        // memory, and the plugin is free to call through it.
        ui.setStopped({"tracker.dll"});
        ui.rebuild({p});
        // Not re-attached: a stopped plugin is not told about the host at all.
        CHECK(g_hc.attaches == 1);
        CHECK(requestTuneFrom(0, 145.8e6) == CASCADE_TUNE_DENIED);
        CHECK(tuneCalls == 1);          // the receiver did not move
        CHECK(lastTuned == 137.1e6);    // still where the allowed call left it
        // The grant itself is untouched, so starting the plugin restores the
        // permission the user gave rather than making them tick it again.
        CHECK(ui.tuneAllowed("tracker.dll"));

        ui.setStopped({});
        ui.rebuild({p});
        CHECK(g_hc.attaches == 2);
        CHECK(requestTuneFrom(1, 145.8e6) == CASCADE_TUNE_OK);
        CHECK(tuneCalls == 2);
        CHECK(lastTuned == 145.8e6);
    }

    // --- The stopped set survives a rescan ---------------------------------
    {
        // rescanPlugins() calls PluginUi::clear() before unloading the
        // modules. clear() drops the tune grants on purpose (they are
        // re-applied from the config afterwards), but a stop dropped there
        // would start the plugin for the whole rebuild that follows - and a
        // stop that does not survive a rescan does not survive a launch.
        resetAll();
        const CascadeTrackSourceApi trApi = makeTrackApi(false);
        g_tr.emit = {track("406135", 53.98, -2.27)};
        LoadedPlugin p = plugAt("ADS-B", "C:/plugins/adsb-decoder.dll");
        p.trackSource = &trApi;

        PluginUi ui;
        ui.setStopped({"adsb-decoder.dll"});
        ui.clear();
        ui.rebuild({p});
        ui.poll();
        CHECK(ui.isStopped("adsb-decoder.dll"));
        CHECK(g_tr.created == 0);
        CHECK(ui.tracks().empty());
    }

    // --- An empty stop entry stops nothing ---------------------------------
    {
        // Same rule as the tune grant's empty key: a record with no path
        // yields "", and if "" matched, one stray entry would stop every
        // path-less plugin at once.
        resetAll();
        const CascadeTrackSourceApi trApi = makeTrackApi(false);
        g_tr.emit = {track("406135", 53.98, -2.27)};
        LoadedPlugin p = plugAt("Pathless", "");
        p.trackSource = &trApi;

        PluginUi ui;
        ui.setStopped({""});
        CHECK(!ui.isStopped(""));
        ui.rebuild({p});
        ui.poll();
        CHECK(g_tr.created == 1);
        CHECK(ui.tracks().size() == 1u);
    }

    // --- Audio mute policy -------------------------------------------------
    //
    // Pure functions over snapshots: no plugin is loaded, no radio exists, and
    // that is the point - the rule that decides whether the speakers go quiet
    // has to be checkable without either.
    {
        using cascade::core::kPresetToleranceHz;
        using cascade::core::MuteDecision;
        using cascade::core::MutePlugin;
        using cascade::core::MutePreset;
        using cascade::core::anyStillRunning;
        using cascade::core::muteActive;
        using cascade::core::muteDefaultForCaps;
        using cascade::core::onPreset;
        using cascade::core::TunePoint;
        using cascade::core::tuneAwayEdge;

        // The default comes from what the plugin CONSUMES, nothing else.
        CHECK(muteDefaultForCaps(CASCADE_CAP_IQ_DECODER));
        CHECK(muteDefaultForCaps(CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET |
                                 CASCADE_CAP_TRACK_SOURCE));
        CHECK(!muteDefaultForCaps(CASCADE_CAP_DECODER));
        CHECK(!muteDefaultForCaps(CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_PRESET));
        CHECK(!muteDefaultForCaps(0u));

        // --- onPreset: the tolerance edges, both kinds of preset ------------
        MutePreset adsb;
        adsb.frequencyHz = 1090.0e6;
        adsb.deviceCentre = true;  // an I/Q decoder wants the BAND, not the VFO

        TunePoint t;
        t.deviceCentreHz = 1090.0e6;
        t.tunedHz = 1090.0e6;
        CHECK(onPreset(adsb, t));

        // Exactly on the tolerance is ON (<=, not <), and one hertz beyond it
        // is off. Asserted from both sides so a change to either the bound or
        // the comparison shows up here rather than as a mute that will not let
        // go.
        t.deviceCentreHz = 1090.0e6 + kPresetToleranceHz;
        CHECK(onPreset(adsb, t));
        t.deviceCentreHz = 1090.0e6 - kPresetToleranceHz;
        CHECK(onPreset(adsb, t));
        t.deviceCentreHz = 1090.0e6 + kPresetToleranceHz + 1.0;
        CHECK(!onPreset(adsb, t));
        t.deviceCentreHz = 1090.0e6 - kPresetToleranceHz - 1.0;
        CHECK(!onPreset(adsb, t));

        // A DEVICE-CENTRE preset ignores the VFO offset. This is the case that
        // would silently break the feature for anyone who had dragged the VFO:
        // pressing the preset lands the device exactly on it, and reading the
        // tuned frequency instead would answer "not on the preset" the instant
        // the button was pressed.
        t.deviceCentreHz = 1090.0e6;
        t.tunedHz = 1090.0e6 + 90000.0;  // 90 kHz of VFO offset
        CHECK(onPreset(adsb, t));

        // ...and a VFO preset is the mirror image: the offset is exactly what
        // it is about.
        MutePreset aprs;
        aprs.frequencyHz = 144.8e6;
        aprs.deviceCentre = false;
        t.deviceCentreHz = 144.7e6;
        t.tunedHz = 144.8e6;
        CHECK(onPreset(aprs, t));
        t.tunedHz = 144.7e6;
        CHECK(!onPreset(aprs, t));

        // A declared passband WIDENS the window; it never narrows it below the
        // floor, or a narrow-channel preset would be impossible to sit on.
        MutePreset wide;
        wide.frequencyHz = 137.5e6;
        wide.bandwidthHz = 40000.0;  // half-width 20 kHz > the 5 kHz floor
        t.deviceCentreHz = 137.5e6;
        t.tunedHz = 137.5e6 + 19000.0;
        CHECK(onPreset(wide, t));
        t.tunedHz = 137.5e6 + 21000.0;
        CHECK(!onPreset(wide, t));

        MutePreset narrow;
        narrow.frequencyHz = 137.5e6;
        narrow.bandwidthHz = 2000.0;  // half-width 1 kHz < the floor
        t.tunedHz = 137.5e6 + 3000.0;
        CHECK(onPreset(narrow, t));   // the FLOOR still applies

        // A preset with no frequency is not a place. Without this a plugin
        // that filled a CascadePreset badly would mute the radio wherever it
        // was pointed, which is the worst failure this feature can have.
        MutePreset empty;
        t.tunedHz = 0.0;
        t.deviceCentreHz = 0.0;
        CHECK(!onPreset(empty, t));

        // --- muteActive: running, setting, preset - all three required -----
        const auto plug = [](const char* key, const char* name, bool running,
                             bool mutes, double presetHz, bool devCentre) {
            MutePlugin m;
            m.key = key;
            m.name = name;
            m.running = running;
            m.mutes = mutes;
            MutePreset ps;
            ps.frequencyHz = presetHz;
            ps.deviceCentre = devCentre;
            m.presets.push_back(ps);
            return m;
        };

        TunePoint on1090;
        on1090.deviceCentreHz = 1090.0e6;
        on1090.tunedHz = 1090.0e6;
        TunePoint onFm;
        onFm.deviceCentreHz = 100.1e6;
        onFm.tunedHz = 100.1e6;

        {
            const std::vector<MutePlugin> ps = {
                plug("adsb.dll", "ADS-B decoder", true, true, 1090.0e6, true)};
            const MuteDecision d = muteActive(ps, on1090);
            CHECK(d.active);
            CHECK(d.names == std::vector<std::string>({"ADS-B decoder"}));
            CHECK(d.keys == std::vector<std::string>({"adsb.dll"}));

            // Tuned away: nothing is muting, but the plugin that WAS muting is
            // still running - which is the pair of facts the popup needs.
            const MuteDecision away = muteActive(ps, onFm);
            CHECK(!away.active);
            CHECK(away.names.empty());
            CHECK(anyStillRunning(ps, d.keys));
        }
        {
            // STOPPED: on its own preset and silent about it.
            const std::vector<MutePlugin> ps = {
                plug("adsb.dll", "ADS-B decoder", false, true, 1090.0e6, true)};
            const MuteDecision d = muteActive(ps, on1090);
            CHECK(!d.active);
            // ...and nothing to ask about: a stop is not a tune-away.
            CHECK(!anyStillRunning(ps, std::vector<std::string>({"adsb.dll"})));
        }
        {
            // OVERRIDDEN OFF: running on its preset and still audible.
            const std::vector<MutePlugin> ps = {
                plug("adsb.dll", "ADS-B decoder", true, false, 1090.0e6, true)};
            const MuteDecision d = muteActive(ps, on1090);
            CHECK(!d.active);
            CHECK(!anyStillRunning(ps, std::vector<std::string>({"adsb.dll"})));
        }
        {
            // A NON-I/Q plugin at its default (off) - SSTV on 14.230 MHz, the
            // case where the tones are the point.
            const std::vector<MutePlugin> ps = {
                plug("sstv.dll", "SSTV decoder", true,
                     muteDefaultForCaps(CASCADE_CAP_IMAGE_DECODER), 14.230e6, false)};
            TunePoint sstv;
            sstv.deviceCentreHz = 14.230e6;
            sstv.tunedHz = 14.230e6;
            CHECK(!muteActive(ps, sstv).active);
        }
        {
            // SEVERAL muting plugins: every one that is actually on a preset
            // is named, in list order, and one that is not does not creep in.
            std::vector<MutePlugin> ps = {
                plug("adsb.dll", "ADS-B decoder", true, true, 1090.0e6, true),
                plug("ais.dll", "AIS decoder", true, true, 1090.0e6, true),
                plug("pocsag.dll", "POCSAG decoder", true, true, 153.35e6, false)};
            const MuteDecision d = muteActive(ps, on1090);
            CHECK(d.active);
            CHECK(d.names == std::vector<std::string>({"ADS-B decoder", "AIS decoder"}));
            CHECK(d.keys == std::vector<std::string>({"adsb.dll", "ais.dll"}));
        }
        {
            // A plugin with SEVERAL presets is on preset if it is on any of
            // them - APRS is a different frequency in every region.
            MutePlugin m;
            m.key = "aprs.dll";
            m.name = "APRS decoder";
            m.running = true;
            m.mutes = true;
            MutePreset eu;
            eu.frequencyHz = 144.8e6;
            MutePreset na;
            na.frequencyHz = 144.39e6;
            m.presets = {eu, na};
            TunePoint na1;
            na1.deviceCentreHz = 144.39e6;
            na1.tunedHz = 144.39e6;
            CHECK(muteActive({m}, na1).active);
            TunePoint eu1;
            eu1.deviceCentreHz = 144.8e6;
            eu1.tunedHz = 144.8e6;
            CHECK(muteActive({m}, eu1).active);
            TunePoint neither;
            neither.deviceCentreHz = 145.5e6;
            neither.tunedHz = 145.5e6;
            CHECK(!muteActive({m}, neither).active);
        }
        {
            // A muting plugin with NO presets can never mute anything: there
            // is no frequency it is "on", so the audio is never taken away by
            // a plugin the user cannot tune to.
            MutePlugin m;
            m.key = "nopreset.dll";
            m.name = "Something";
            m.running = true;
            m.mutes = true;
            CHECK(!muteActive({m}, on1090).active);
        }
        // Nothing installed at all.
        CHECK(!muteActive({}, on1090).active);
        CHECK(muteActive({}, on1090).names.empty());

        // --- anyStillRunning: a tune-away is not a stop --------------------
        //
        // The case measured on the running application: two muting plugins,
        // one of them stopped from its own row while parked on its preset. The
        // OTHER one is running and mutes, so a question phrased as "is any
        // muting plugin running" answers yes and raises a dialog about the
        // plugin that has just been switched off.
        {
            const std::vector<MutePlugin> both = {
                plug("adsb.dll", "ADS-B decoder", false, true, 1090.0e6, true),
                plug("ais.dll", "AIS decoder", true, true, 162.0e6, true)};
            CHECK(!anyStillRunning(both, std::vector<std::string>({"adsb.dll"})));
            CHECK(anyStillRunning(both, std::vector<std::string>({"ais.dll"})));
            CHECK(anyStillRunning(both,
                                  std::vector<std::string>({"adsb.dll", "ais.dll"})));
        }
        // An empty list asks about nothing, and an empty KEY must match
        // nothing - the same rule the stop set applies to a path-less record.
        {
            const std::vector<MutePlugin> ps = {
                plug("", "Pathless", true, true, 1090.0e6, true)};
            CHECK(!anyStillRunning(ps, {}));
            CHECK(!anyStillRunning(ps, std::vector<std::string>({""})));
        }
        // A key that matches no installed plugin - the plugin was removed
        // while it was muting - is not "still running".
        CHECK(!anyStillRunning(
            std::vector<MutePlugin>({plug("ais.dll", "AIS decoder", true, true, 162.0e6,
                                          true)}),
            std::vector<std::string>({"gone.dll"})));

        // --- tuneAwayEdge --------------------------------------------------
        // Only the falling edge, which is what stops a modal being reopened on
        // every frame of a tune that stays off-preset.
        CHECK(tuneAwayEdge(true, false));
        CHECK(!tuneAwayEdge(false, false));
        CHECK(!tuneAwayEdge(true, true));
        CHECK(!tuneAwayEdge(false, true));
    }

    // --- The tune-away popup's SUBJECT is captured, not re-read ------------
    //
    // MEASURED ON THE RUNNING APPLICATION, which is why this is a test and not
    // a comment. With AIS and ADS-B both running, tuning off 162 MHz opened the
    // dialog saying "AIS is still running and is muting the audio"; tuning from
    // there to 1090 MHz left the SAME open dialog re-labelled "ADS-B is still
    // running..." while the receiver sat exactly on ADS-B's own preset -
    // nagging in the one place the design says it must never nag, and offering
    // to switch off the decoder the user had just tuned to. The desktop's
    // controls are behind the modal, but the web API, CAT, a plugin's
    // request_tune and the scanner all move the radio from outside it, and the
    // scanner does it unattended.
    {
        using cascade::core::advanceMutePopup;
        using cascade::core::MutePopupSubject;

        const std::vector<std::string> aisName = {"AIS"};
        const std::vector<std::string> aisKey = {"ais.dll"};
        const std::vector<std::string> adsbName = {"ADS-B"};
        const std::vector<std::string> adsbKey = {"adsb.dll"};

        // The edge opens it, naming what was muting.
        const MutePopupSubject opened =
            advanceMutePopup(MutePopupSubject{}, false, true, true, aisName, aisKey);
        CHECK(opened.open);
        CHECK(opened.names == aisName);
        CHECK(opened.keys == aisKey);

        // A LATER FRAME OFF-PRESET, with a different plugin now the live
        // answer, must not move the question onto it. This is the defect
        // itself.
        const MutePopupSubject still =
            advanceMutePopup(opened, false, false, true, adsbName, adsbKey);
        CHECK(still.open);
        CHECK(still.names == aisName);
        CHECK(still.keys == aisKey);

        // ...and ARRIVING ON A PRESET withdraws it outright, whatever is muting
        // there. On a preset the mute is explained by where the radio is
        // pointed and the Sinks panel says so; there is nothing left to ask.
        const MutePopupSubject onPresetNow =
            advanceMutePopup(opened, true, false, true, adsbName, adsbKey);
        CHECK(!onPresetNow.open);
        CHECK(onPresetNow.names.empty());
        CHECK(onPresetNow.keys.empty());

        // The plugin it named being stopped from somewhere else - its own row,
        // the browser - also withdraws it: a dialog offering to stop something
        // already stopped is a button that does nothing.
        const MutePopupSubject gone =
            advanceMutePopup(opened, false, false, false, aisName, aisKey);
        CHECK(!gone.open);
        CHECK(gone.names.empty());

        // An edge with nothing still running opens nothing - that is a STOP,
        // not a tune-away, and the two are what anyStillRunning tells apart.
        const MutePopupSubject notOpened =
            advanceMutePopup(MutePopupSubject{}, false, true, false, aisName, aisKey);
        CHECK(!notOpened.open);
        CHECK(notOpened.names.empty());

        // A closed popup stays closed on an ordinary off-preset frame: no edge,
        // no popup, however long the radio sits away from every preset.
        const MutePopupSubject closedStays =
            advanceMutePopup(MutePopupSubject{}, false, false, true, aisName, aisKey);
        CHECK(!closedStays.open);

        // RE-ARMING, end to end: withdrawn on the preset, and the next tune
        // away asks again - about whatever is muting THEN.
        const MutePopupSubject rearmed =
            advanceMutePopup(onPresetNow, false, true, true, adsbName, adsbKey);
        CHECK(rearmed.open);
        CHECK(rearmed.names == adsbName);
        CHECK(rearmed.keys == adsbKey);

        // Several plugins muting at once: all of them are captured, and the
        // capture is still frozen against a later frame that names one.
        const std::vector<std::string> bothNames = {"ADS-B", "AIS"};
        const std::vector<std::string> bothKeys = {"adsb.dll", "ais.dll"};
        const MutePopupSubject two =
            advanceMutePopup(MutePopupSubject{}, false, true, true, bothNames, bothKeys);
        CHECK(two.names == bothNames);
        CHECK(two.keys == bothKeys);
        CHECK(advanceMutePopup(two, false, false, true, aisName, aisKey).names ==
              bothNames);
    }

    // --- a host service that throws is contained at the trampoline ----------
    //
    // The plugin ABI makes plugins promise no exception crosses the boundary;
    // the host owes the same promise back. A plugin calls these from frames
    // its own compiler built - the standard library's thread entry among them,
    // which is noexcept - and an exception arriving there is std::terminate
    // in the plugin's own CRT: an abort() the crash handler never sees.
    // Satellites 1.0.1 died twenty-three times in two days that way. Every
    // trampoline must therefore answer a throwing service with the ABI's own
    // "nothing" rather than let it out.
    {
        resetAll();
        const CascadeHostClientApi hcApi = makeHostClientApi();
        LoadedPlugin p = plug("Satellites");
        p.hostClient = &hcApi;
        PluginUi ui;
        HostServices bad;
        bad.centreHz = []() -> double { throw std::runtime_error("centre"); };
        bad.sampleRateHz = []() -> double { throw std::runtime_error("rate"); };
        bad.unixTimeMs = []() -> std::int64_t { throw std::runtime_error("clock"); };
        bad.tune = [](double) -> std::int32_t { throw std::runtime_error("tune"); };
        ui.setServices(std::move(bad));
        // Granted, so the request reaches the throwing tune service rather
        // than being refused at the permission check in front of it.
        ui.setTuneAllowed(cascade::core::pluginKey(p), true);
        ui.rebuild({p});
        CHECK(g_attached.size() == 1u);
        if (!g_attached.empty() && g_attached[0] != nullptr) {
            const CascadeHostApi* h = g_attached[0];
            CHECK(h->unix_time_ms(h->ctx) == 0);
            CHECK(h->centre_hz(h->ctx) == 0.0);
            CHECK(h->sample_rate_hz(h->ctx) == 0.0);
            CHECK(h->request_tune(h->ctx, 145.8e6) == CASCADE_TUNE_FAILED);
        }
    }

    // --- the services can be replaced while a plugin thread is reading them --
    //
    // Satellites reads the host clock from its own background worker, and the
    // GUI thread replaces the whole service table on every rescan and source
    // change. Unsynchronised, that is a std::function torn mid-move under a
    // caller on another thread. This drives both sides as hard as a real
    // session never would and requires every answer to be one of the two
    // legitimate ones: the clock a service returned, or the zero that means
    // "no service right now" - never a crash, never garbage.
    {
        resetAll();
        const CascadeHostClientApi hcApi = makeHostClientApi();
        LoadedPlugin p = plug("Satellites");
        p.hostClient = &hcApi;
        PluginUi ui;
        int tuneCalls = 0;
        double lastTuned = 0.0;
        ui.setServices(workingServices(&tuneCalls, &lastTuned));
        ui.rebuild({p});
        CHECK(g_attached.size() == 1u);
        const CascadeHostApi* h = g_attached.empty() ? nullptr : g_attached[0];
        std::atomic<bool> stop{false};
        std::atomic<long long> reads{0};
        std::atomic<long long> odd{0};
        std::thread worker([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                if (h == nullptr) { break; }
                const std::int64_t t = h->unix_time_ms(h->ctx);
                const double c = h->centre_hz(h->ctx);
                ++reads;
                // 1700000000000 is what workingServices answers; a replacement
                // below answers 1800000000000; nothing else is legitimate.
                if (!(t == 0 || t == 1700000000000LL || t == 1800000000000LL)) { ++odd; }
                if (!(c == 0.0 || c == 1090000000.0 || c == 100000000.0)) { ++odd; }
            }
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        int swaps = 0;
        while (std::chrono::steady_clock::now() < until) {
            HostServices alt;
            alt.centreHz = [] { return 100000000.0; };
            alt.sampleRateHz = [] { return 2400000.0; };
            alt.unixTimeMs = [] { return static_cast<std::int64_t>(1800000000000LL); };
            alt.tune = [](double) { return static_cast<std::int32_t>(CASCADE_TUNE_OK); };
            ui.setServices(std::move(alt));
            ui.setServices(workingServices(&tuneCalls, &lastTuned));
            swaps += 2;
        }
        stop.store(true, std::memory_order_relaxed);
        worker.join();
        CHECK(h != nullptr);
        CHECK(reads.load() > 0);
        CHECK(swaps > 0);
        CHECK(odd.load() == 0);
    }

    // =========================================================================
    // PER-PLUGIN START AND STOP (0.99.73): a fitted plugin runs only while it is used.
    //
    // PluginUi::startPlugin attaches one plugin's host client and creates its track source, panel
    // and instrument; stopPlugin destroys exactly those and puts its level-1 client to sleep. What
    // is pinned is what neither may do: touch another plugin's instances, panels, instruments or
    // targets - and what both must do exactly once. The stop set is kept by plugin ID.
    // =========================================================================
    {
        resetAll();
        g_in = FakeInstrument{};
        const CascadeTrackSourceApi trApi = makeTrackApi(false);
        const CascadePanelApi pnApi = makePanelApi();
        const CascadeInstrumentApi inApi = makeInstrumentApi(false);
        const CascadeTrackSourceApi tr2Api = makeTrackApi2();
        const CascadeHostClientApi hcApi = makeHostClientApi();
        LoadedPlugin sat = plugAt("Sat", "C:/plugins/sat-tracker-1.0.0-abi3-win-x64.dll");
        sat.trackSource = &trApi;
        sat.panel = &pnApi;
        sat.instrument = &inApi;
        LoadedPlugin other = plugAt("Other", "C:/plugins/other-tracker-1.0.0-abi3-win-x64.dll");
        other.trackSource = &tr2Api;
        other.hostClient = &hcApi;
        const std::string satKey = "sat-tracker-1.0.0-abi3-win-x64.dll";
        const std::string otherKey = "other-tracker-1.0.0-abi3-win-x64.dll";
        g_tr.emit = {track("SAT1", 51.0, -1.0)};
        g_tr2.emit = {track("OTH1", 52.0, -2.0)};
        g_in.answer = 1;

        PluginUi ui;
        // BOTH ASLEEP at the wholesale rebuild: nothing is created, nothing attached, nothing on the
        // map or in the lists, and neither client is live.
        ui.setDormant({satKey, otherKey});
        ui.rebuild({sat, other});
        CHECK(g_tr.created == 0);
        CHECK(g_pn.created == 0);
        CHECK(g_in.created == 0);
        CHECK(g_hc.attaches == 0);
        CHECK(ui.trackPluginNames().empty());
        CHECK(ui.panels().empty());
        CHECK(ui.instruments().empty());
        CHECK(ui.isDormant(satKey));
        CHECK(!ui.hasInstances(satKey));
        ui.poll();
        CHECK(ui.tracks().empty());

        // START Sat: exactly its three instances, once.
        CHECK(ui.startPlugin(sat));
        CHECK(g_tr.created == 1);
        CHECK(g_pn.created == 1);
        CHECK(g_in.created == 1);
        CHECK(g_hc.attaches == 0);  // it declares no host client
        CHECK(ui.hasInstances(satKey));
        CHECK(!ui.hasInstances(otherKey));
        CHECK(!ui.isDormant(satKey));
        CHECK(ui.isDormant(otherKey));
        CHECK(ui.trackPluginNames().size() == 1u);
        CHECK(ui.panels().size() == 1u);
        CHECK(ui.instruments().size() == 1u);
        // a second start is a no-op, not a second set of instances
        CHECK(!ui.startPlugin(sat));
        CHECK(g_tr.created == 1);
        CHECK(g_pn.created == 1);
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.tracks()[0].plugin == "Sat");
        CHECK(g_in.stateCalls == 1);

        // START Other: its host client is attached, and Sat is not touched at all.
        CHECK(ui.startPlugin(other));
        CHECK(g_hc.attaches == 1);
        CHECK(g_tr.created == 1);
        CHECK(g_tr.destroyed == 0);
        CHECK(g_pn.destroyed == 0);
        CHECK(g_in.destroyed == 0);
        CHECK(ui.trackPluginNames().size() == 2u);
        CHECK(ui.api().client(otherKey, "Other").live.load());
        ui.poll();
        CHECK(ui.tracks().size() == 2u);

        // STOP Sat: its track source, panel and instrument are destroyed once, and its targets
        // leave the list AT ONCE (not on the next poll) - nothing of a sleeping plugin stays drawn.
        ui.stopPlugin(satKey);
        CHECK(g_tr.destroyed == 1);
        CHECK(g_pn.destroyed == 1);
        CHECK(g_in.destroyed == 1);
        CHECK(!ui.hasInstances(satKey));
        CHECK(ui.hasInstances(otherKey));
        CHECK(ui.isDormant(satKey));
        CHECK(ui.trackPluginNames().size() == 1u);
        CHECK(ui.trackPluginNames()[0] == "Other");
        CHECK(ui.panels().empty());
        CHECK(ui.instruments().empty());
        CHECK(ui.tracks().size() == 1u);
        CHECK(ui.tracks()[0].plugin == "Other");
        CHECK(g_hc.attaches == 1);  // Other was not re-attached
        // Other still works, and a second stop of Sat destroys nothing more.
        ui.stopPlugin(satKey);
        CHECK(g_tr.destroyed == 1);
        ui.poll();
        CHECK(ui.tracks().size() == 1u);
        CHECK(std::string(ui.tracks()[0].t.id) == "OTH1");

        // STOP Other: its level-1 client sleeps - a plugin that kept the bridge is answered DETACHED.
        ui.stopPlugin(otherKey);
        CHECK(!ui.api().client(otherKey, "Other").live.load());
        CHECK(ui.trackPluginNames().empty());

        // A WHOLESALE REBUILD KEEPS THE STATE THE PER-PLUGIN CALLS LEFT: both are asleep, neither is
        // created; start one, and the next rebuild builds it.
        ui.rebuild({sat, other});
        CHECK(g_tr.created == 1);
        CHECK(ui.trackPluginNames().empty());
        CHECK(ui.startPlugin(sat));
        CHECK(g_tr.created == 2);
        ui.rebuild({sat, other});
        CHECK(g_tr.created == 3);
        CHECK(ui.trackPluginNames().size() == 1u);

        // THE STOP SET IS KEPT BY ID: a stop kept against the 1.0.0 build is the plugin after it
        // updates to 1.2.0, and startPlugin refuses it.
        ui.setStopped({"sat-tracker-1.2.0-abi3-win-x64.dll"});
        CHECK(ui.isStopped("sat-tracker-1.0.0-abi3-win-x64.dll"));
        CHECK(ui.isStopped("sat-tracker-9.9.9-abi3-win-x64.dll"));
        CHECK(!ui.isStopped(otherKey));
        ui.rebuild({sat, other});
        CHECK(!ui.hasInstances(satKey));
        CHECK(!ui.startPlugin(sat));
        LoadedPlugin satUpdated = sat;
        satUpdated.path = "C:/plugins/sat-tracker-1.2.0-abi3-win-x64.dll";
        CHECK(!ui.startPlugin(satUpdated));
        ui.setStopped({});
        CHECK(ui.startPlugin(satUpdated));
        CHECK(ui.hasInstances("sat-tracker-1.2.0-abi3-win-x64.dll"));
    }

    // --- instruments and panels keep their index through a neighbour's removal ---------------
    {
        resetAll();
        g_in = FakeInstrument{};
        const CascadeInstrumentApi inApi = makeInstrumentApi(false);
        const CascadePanelApi pnApi = makePanelApi();
        LoadedPlugin p1 = plugAt("Pager One", "C:/plugins/pager-one-1.0.0.dll");
        p1.instrument = &inApi;
        p1.panel = &pnApi;
        LoadedPlugin p2 = plugAt("Pager Two", "C:/plugins/pager-two-1.0.0.dll");
        p2.instrument = &inApi;
        p2.panel = &pnApi;
        g_in.answer = 1;
        g_pn.rows = {CascadePanelRow{}};
        PluginUi ui;
        ui.rebuild({p1, p2});
        CHECK(ui.instruments().size() == 2u);
        CHECK(ui.panels().size() == 2u);
        // Remove the FIRST: the second's instance index and panel index move up by one, and
        // poll() must still write the second's own entries, not read past the end.
        ui.stopPlugin("pager-one-1.0.0.dll");
        CHECK(ui.instruments().size() == 1u);
        CHECK(ui.instruments()[0].plugin == "Pager Two");
        CHECK(ui.panels().size() == 1u);
        CHECK(ui.panels()[0].plugin == "Pager Two");
        const int callsBefore = g_in.stateCalls;
        g_in.seq = 41u;
        ui.poll();
        CHECK(g_in.stateCalls == callsBefore + 1);  // one instance, polled once
        CHECK(ui.instruments()[0].have);
        CHECK(ui.instruments()[0].state.seq == 41u);
        CHECK(ui.panels()[0].rows.size() == 1u);
        // Start the first again: it comes back and polls, and the second is undisturbed.
        CHECK(ui.startPlugin(p1));
        CHECK(ui.instruments().size() == 2u);
        CHECK(ui.panels().size() == 2u);
        g_in.seq = 42u;
        ui.poll();
        CHECK(ui.instruments()[0].state.seq == 42u);
        CHECK(ui.instruments()[1].state.seq == 42u);
    }

    // --- the demonstration faces stay at the end of the instrument list ------------------------
    {
        resetAll();
        g_in = FakeInstrument{};
        const CascadeInstrumentApi inApi = makeInstrumentApi(false);
        LoadedPlugin p1 = plugAt("Pager One", "C:/plugins/pager-one-1.0.0.dll");
        p1.instrument = &inApi;
        g_in.answer = 1;
        PluginUi ui;
        ui.setDormant({"pager-one-1.0.0.dll"});
        ui.rebuild({p1});
        ui.addDemoInstruments("pager");
        CHECK(ui.instruments().size() == 1u);
        CHECK(ui.instruments()[0].plugin == "Demonstration");
        // A plugin started AFTER the demonstrations were added goes in before them, so their place
        // at the tail (which stepDemos relies on) is kept and the real instance's index is valid.
        CHECK(ui.startPlugin(p1));
        CHECK(ui.instruments().size() == 2u);
        CHECK(ui.instruments()[0].plugin == "Pager One");
        CHECK(ui.instruments()[1].plugin == "Demonstration");
        ui.poll();
        CHECK(ui.instruments()[0].have);
        // Stopping it leaves the demonstration where it was.
        ui.stopPlugin("pager-one-1.0.0.dll");
        CHECK(ui.instruments().size() == 1u);
        CHECK(ui.instruments()[0].plugin == "Demonstration");
    }

    return testSummary("test_plugin_ui");
}
