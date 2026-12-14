// CASCADE_CAP_TRACK_EXTRA (FoxSDR 0.99.121): what a track source says beyond its tracks - vertical rate, selected altitude and selected heading - on its
// way from the plugin to the map list's three new columns. In process: the real loader on two real modules, PluginUi's poll, the capability's validation
// and the rule for how fresh a value must be.
//
// WHAT HAS TO HOLD, and why each part is here:
//   A. THE OLDER PLUGIN IS UNTOUCHED. The module built against the FROZEN 0.99.117 header (no such capability in it) loads through the real loader, its
//      tracks arrive whole and correct, and every track's extra is "not known" (so its rows show empty cells).
//   B. THE NEW PLUGIN'S VALUES ARRIVE, matched to the track by id: the climbing one, the descending one, the level one (0 is a reading, not "unknown"),
//      the one with no entry (unknown), an entry for an id nobody published (ignored), and a target heard without a position (listed, with its values).
//   C. THE HOST'S FRESHNESS RULE (trackExtraView): a value older than CASCADE_TRACK_EXTRA_FRESH_MS, with no age, or not a number is not shown; heading is
//      folded into 0..360.
//   D. THE CAPABILITY IS ADDITIVE: it is a bit this host knows (CASCADE_CAP_ALL_KNOWN) and a plugin that declares it validates; a track source WITHOUT it
//      validates exactly as before and the table is never called; every way the table can be wrong is refused with its own reason, and a descriptor
//      that declares it without a track source is refused. The track-source table itself did not change (the old hosts require its exact size).
//   E. A SOURCE THAT MISBEHAVES: a poll_extras that fails, or claims more than it was given room for, costs the extras and nothing else.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "core/leak_on_purpose.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_host.hpp"
#include "core/plugin_ui.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::HostTrack;
using cascade::core::LoadedPlugin;
using cascade::core::PluginHost;
using cascade::core::PluginRejection;
using cascade::core::PluginUi;

const double kNan = std::numeric_limits<double>::quiet_NaN();

const LoadedPlugin* findLoaded(const PluginHost& host, const char* name) {
    for (const LoadedPlugin& p : host.plugins()) {
        std::printf("  %s loaded=%d err='%s'\n", p.path.c_str(), p.loaded ? 1 : 0, p.error.c_str());
        if (p.loaded && p.name == name) { return &p; }
    }
    return nullptr;
}

const HostTrack* byId(const std::vector<HostTrack>& v, const char* id) {
    for (const HostTrack& t : v) { if (std::strcmp(t.t.id, id) == 0) { return &t; } }
    return nullptr;
}

bool unknownExtra(const CascadeTrackExtra& x) {
    return std::isnan(x.verticalRateMps) && std::isnan(x.selectedAltM) && std::isnan(x.selectedHeadingDeg) &&
           x.verticalRateAgeMs == CASCADE_TRACK_EXTRA_AGE_UNKNOWN && x.selectedAltAgeMs == CASCADE_TRACK_EXTRA_AGE_UNKNOWN &&
           x.selectedHeadingAgeMs == CASCADE_TRACK_EXTRA_AGE_UNKNOWN;
}

// ---- A and B: the two real modules ------------------------------------------------------------------------------------------------------

void testFrozenModule(const char* dir) {
    std::printf("[A] the module built against the frozen 0.99.117 header, through the real loader\n");
    PluginHost host;
    host.scan(dir);
    const LoadedPlugin* rec = findLoaded(host, "Track Extra Fixture 0117");
    CHECK(rec != nullptr);
    if (rec == nullptr) { return; }
    CHECK(rec->trackSource != nullptr);
    CHECK(rec->trackExtra == nullptr);
    CHECK((rec->capabilities & CASCADE_CAP_TRACK_EXTRA) == 0u);
    PluginUi ui;
    ui.rebuild(host.plugins());
    ui.poll();
    // five placed aircraft; the sixth (heard without a position) only when the host says it lists such targets, which a bare PluginUi does not
    CHECK(ui.tracks().size() == 5u);
    const HostTrack* climb = byId(ui.tracks(), "CLIMB");
    CHECK(climb != nullptr);
    if (climb != nullptr) {
        // the track itself is whole: the frozen layout of CascadeTrack is the host's
        CHECK(std::string(climb->t.label) == "G-CLIMB");
        CHECK(climb->t.latDeg == 51.0 && climb->t.lonDeg == -1.0 && climb->t.altM == 3000.0);
        CHECK(climb->t.kind == CASCADE_TRACK_AIRCRAFT);
    }
    for (const HostTrack& t : ui.tracks()) {
        CHECK(unknownExtra(t.extra));
        const cascade::core::TrackExtraView v = cascade::core::trackExtraView(t.extra);
        CHECK(std::isnan(v.verticalRateMps) && std::isnan(v.selectedAltM) && std::isnan(v.selectedHeadingDeg));
    }
}

void testNewModule(const char* dir) {
    std::printf("[B] the module that fills the extras, through the real loader\n");
    PluginHost host;
    host.scan(dir);
    const LoadedPlugin* rec = findLoaded(host, "Track Extra Fixture");
    CHECK(rec != nullptr);
    if (rec == nullptr) { return; }
    CHECK((rec->capabilities & CASCADE_CAP_TRACK_EXTRA) != 0u);
    CHECK(rec->trackExtra != nullptr && rec->trackSource != nullptr);
    PluginUi ui;
    ui.rebuild(host.plugins());
    ui.poll();
    CHECK(ui.tracks().size() == 5u);   // GHOST is not a track

    const HostTrack* climb = byId(ui.tracks(), "CLIMB");
    const HostTrack* desc = byId(ui.tracks(), "DESCEND");
    const HostTrack* level = byId(ui.tracks(), "LEVEL");
    const HostTrack* none = byId(ui.tracks(), "NOEXTRA");
    const HostTrack* stale = byId(ui.tracks(), "STALE");
    CHECK(climb != nullptr && desc != nullptr && level != nullptr && none != nullptr && stale != nullptr);
    if (climb == nullptr || desc == nullptr || level == nullptr || none == nullptr || stale == nullptr) { return; }
    CHECK(byId(ui.tracks(), "GHOST") == nullptr);

    CHECK(climb->extra.verticalRateMps == 7.62);
    CHECK(climb->extra.verticalRateAgeMs == 800u);
    CHECK((climb->extra.flags & CASCADE_TRACK_EXTRA_RATE_BAROMETRIC) != 0u);   // the source bit travels
    CHECK((climb->extra.flags & CASCADE_TRACK_EXTRA_RATE_GEOMETRIC) == 0u);
    CHECK(climb->extra.selectedAltM == 10668.0 && climb->extra.selectedHeadingDeg == 45.0);
    CHECK(desc->extra.verticalRateMps == -4.064);
    CHECK((desc->extra.flags & CASCADE_TRACK_EXTRA_RATE_GEOMETRIC) != 0u);
    CHECK(std::isnan(desc->extra.selectedAltM) && desc->extra.selectedAltAgeMs == CASCADE_TRACK_EXTRA_AGE_UNKNOWN);
    CHECK(desc->extra.selectedHeadingDeg == 270.0);
    // level flight is a reading of 0, not "not known"
    CHECK(level->extra.verticalRateMps == 0.0);
    CHECK(cascade::core::trackExtraView(level->extra).verticalRateMps == 0.0);
    // no entry at all: every value not known
    CHECK(unknownExtra(none->extra));
    // what the host puts on screen: freshness applied
    const cascade::core::TrackExtraView vc = cascade::core::trackExtraView(climb->extra);
    CHECK(vc.verticalRateMps == 7.62 && vc.selectedAltM == 10668.0 && vc.selectedHeadingDeg == 45.0);
    const cascade::core::TrackExtraView vs = cascade::core::trackExtraView(stale->extra);
    CHECK(std::isnan(vs.verticalRateMps));   // last heard 120 s ago
    // the id the plugin used to match is not carried on into the host's copy
    CHECK(climb->extra.id[0] == '\0');
    // a second poll gives the same (no state kept between polls)
    ui.poll();
    CHECK(byId(ui.tracks(), "CLIMB") != nullptr && byId(ui.tracks(), "CLIMB")->extra.verticalRateMps == 7.62);
    CHECK(unknownExtra(byId(ui.tracks(), "NOEXTRA")->extra));
}

// ---- C: the freshness rule ----------------------------------------------------------------------------------------------------------------

void testFreshness() {
    std::printf("[C] the host's freshness rule\n");
    using cascade::core::extraIfFresh;
    using cascade::core::trackExtraView;
    using cascade::core::unknownTrackExtra;
    const std::uint32_t fresh = CASCADE_TRACK_EXTRA_FRESH_MS;
    CHECK(extraIfFresh(5.0, 0u) == 5.0);
    CHECK(extraIfFresh(5.0, fresh) == 5.0);                       // exactly at the limit is still shown
    CHECK(std::isnan(extraIfFresh(5.0, fresh + 1u)));              // one millisecond later it is not
    CHECK(std::isnan(extraIfFresh(5.0, CASCADE_TRACK_EXTRA_AGE_UNKNOWN)));   // no age: a figure of unknown standing is not shown
    CHECK(std::isnan(extraIfFresh(kNan, 0u)));
    CHECK(std::isnan(extraIfFresh(std::numeric_limits<double>::infinity(), 0u)));
    CHECK(extraIfFresh(0.0, 0u) == 0.0);                           // zero is a reading
    // the whole entry, value by value
    CascadeTrackExtra x = unknownTrackExtra();
    CHECK(unknownExtra(x));
    x.verticalRateMps = 2.0; x.verticalRateAgeMs = 100u;
    x.selectedAltM = 5000.0; x.selectedAltAgeMs = fresh + 5u;     // stale on its own
    x.selectedHeadingDeg = 90.0; x.selectedHeadingAgeMs = 0u;
    cascade::core::TrackExtraView v = trackExtraView(x);
    CHECK(v.verticalRateMps == 2.0 && std::isnan(v.selectedAltM) && v.selectedHeadingDeg == 90.0);
    // heading is folded into 0..360
    x.selectedHeadingDeg = 360.0; v = trackExtraView(x); CHECK(v.selectedHeadingDeg == 0.0);
    x.selectedHeadingDeg = -90.0; v = trackExtraView(x); CHECK(v.selectedHeadingDeg == 270.0);
    x.selectedHeadingDeg = 725.0; v = trackExtraView(x); CHECK(v.selectedHeadingDeg == 5.0);
}

// ---- D: validation --------------------------------------------------------------------------------------------------------------------------

int32_t okCountDummy(void*, CascadeTrackExtra*, uint32_t) { return 0; }
void* srcCreate() { return nullptr; }
int32_t srcPoll(void*, CascadeTrack*, uint32_t) { return 0; }
void srcDestroy(void*) {}

CascadePluginDesc descWith(uint32_t caps, const CascadeCapabilityEntry* entries, uint32_t count) {
    auto* owned = cascade::core::leakOnPurpose(new CascadeCapabilityEntry[count > 0 ? count : 1]{});
    for (uint32_t i = 0; i < count; ++i) { owned[i] = entries[i]; }
    CascadePluginDesc p{};
    p.structSize = static_cast<uint32_t>(sizeof(CascadePluginDesc));
    p.abiVersion = static_cast<uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
    p.name = "ExtraFixture";
    p.version = "1.0.0";
    p.author = "tests";
    p.licence = "MIT";
    p.capabilities = caps;
    p.capabilityCount = count > 0 ? count : 1u;
    p.capabilityTables = owned;
    return p;
}

void testValidation() {
    std::printf("[D] the capability is additive, and every way it can be wrong is refused for its own reason\n");
    CascadeTrackSourceApi src{};
    src.structSize = static_cast<uint32_t>(sizeof(CascadeTrackSourceApi));
    src.create = &srcCreate;
    src.poll_tracks = &srcPoll;
    src.destroy = &srcDestroy;
    CascadeTrackExtraApi extra{};
    extra.structSize = static_cast<uint32_t>(sizeof(CascadeTrackExtraApi));
    extra.poll_extras = &okCountDummy;
    const CascadeCapabilityEntry entries[] = {
        {CASCADE_CAP_TRACK_SOURCE, static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &src},
        {CASCADE_CAP_TRACK_EXTRA, static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)), &extra},
    };

    // THE HOST KNOWS THE BIT: it is in CASCADE_CAP_ALL_KNOWN, so a plugin may see it in knownCapabilities and the census asks for its table
    CHECK((CASCADE_CAP_ALL_KNOWN & CASCADE_CAP_TRACK_EXTRA) != 0u);
    CHECK(CASCADE_CAP_TRACK_EXTRA == 0x00080000u);   // the bit is in published plugins' files from now on: never move it
    CHECK(CASCADE_PLUGIN_ABI_VERSION == 3);          // and the ABI version did not move

    // A track source WITHOUT it validates as it always did
    CascadePluginDesc d = descWith(CASCADE_CAP_TRACK_SOURCE, entries, 1);
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::None);
    // with it
    d = descWith(CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_TRACK_EXTRA, entries, 2);
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::None);
    // a table supplied but the bit not declared is ignored, not used
    d = descWith(CASCADE_CAP_TRACK_SOURCE, entries, 2);
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::None);

    // declared, no table
    d = descWith(CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_TRACK_EXTRA, entries, 1);
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::MissingTrackExtraApi);
    // wrong size, short or long
    CascadeTrackExtraApi bad = extra;
    const CascadeCapabilityEntry badEntries[] = {entries[0], {CASCADE_CAP_TRACK_EXTRA, static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)), &bad}};
    d = descWith(CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_TRACK_EXTRA, badEntries, 2);
    bad.structSize = static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)) + 8u;
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::TrackExtraStructSizeMismatch);
    bad.structSize = 0u;
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::TrackExtraStructSizeMismatch);
    // no function
    bad = extra;
    bad.poll_extras = nullptr;
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::MissingTrackExtraFunction);
    // extras with no track source to ride on (another capability keeps the descriptor usable)
    CascadeTrackExtraApi good = extra;
    const CascadeCapabilityEntry noSrc[] = {{CASCADE_CAP_TRACK_EXTRA, static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)), &good}};
    d = descWith(CASCADE_CAP_TRACK_EXTRA, noSrc, 1);
    CHECK(cascade::core::validatePluginDesc(&d) == PluginRejection::TrackExtraNeedsTrackSource);

    // every reason has words for a support conversation
    for (PluginRejection r : {PluginRejection::MissingTrackExtraApi, PluginRejection::TrackExtraStructSizeMismatch, PluginRejection::MissingTrackExtraFunction,
                              PluginRejection::TrackExtraNeedsTrackSource}) {
        const std::string m = cascade::core::pluginRejectionMessage(r);
        CHECK(!m.empty() && m.find("unknown") == std::string::npos && (m.find("xtra") != std::string::npos || m.find("XTRA") != std::string::npos));
    }

    // THE TRACK-SOURCE TABLE DID NOT CHANGE: hosts up to 0.99.120 refuse any other size of it (TrackSourceStructSizeMismatch), so a plugin built
    // against this header must still carry the old one. (Five members, the size word padded to a pointer.)
    CHECK(sizeof(CascadeTrackSourceApi) == 2 * sizeof(void*) + 3 * sizeof(void*));
    CHECK(offsetof(CascadeTrackSourceApi, destroy) == 4 * sizeof(void*));
    CHECK(sizeof(CascadeTrackExtraApi) == 2 * sizeof(void*));
}

// ---- E: a misbehaving source ----------------------------------------------------------------------------------------------------------------

struct Fake {
    int extrasCalls = 0;
    int mode = 0;   // 0 fine, 1 returns -1, 2 claims far more than it was given, 3 id not terminated
};
Fake g_fake;
std::vector<CascadeTrack> g_emit;

void* fkCreate() { return &g_fake; }
void fkDestroy(void*) {}
int32_t fkPoll(void*, CascadeTrack* out, uint32_t cap) {
    const uint32_t n = static_cast<uint32_t>(g_emit.size()) < cap ? static_cast<uint32_t>(g_emit.size()) : cap;
    for (uint32_t i = 0; i < n; ++i) { out[i] = g_emit[i]; }
    return static_cast<int32_t>(n);
}
int32_t fkExtras(void*, CascadeTrackExtra* out, uint32_t cap) {
    ++g_fake.extrasCalls;
    if (g_fake.mode == 1) { return -1; }
    std::snprintf(out[0].id, CASCADE_TRACK_ID_CHARS, "AAA");
    out[0].verticalRateMps = 1.0;
    out[0].verticalRateAgeMs = 10u;
    if (g_fake.mode == 3) { std::memset(out[1].id, 'Z', CASCADE_TRACK_ID_CHARS); out[1].verticalRateMps = 2.0; out[1].verticalRateAgeMs = 10u; return 2; }
    if (g_fake.mode == 2) { return static_cast<int32_t>(cap) + 1000; }
    return 1;
}

CascadeTrack plain(const char* id) {
    CascadeTrack t{};
    std::snprintf(t.id, CASCADE_TRACK_ID_CHARS, "%s", id);
    t.latDeg = 51.0;
    t.lonDeg = -1.0;
    t.altM = kNan; t.courseDeg = kNan; t.speedMps = kNan;
    t.kind = CASCADE_TRACK_AIRCRAFT;
    return t;
}

void testMisbehaving() {
    std::printf("[E] a source that fails or lies costs the extras, never the tracks\n");
    CascadeTrackSourceApi src{};
    src.structSize = static_cast<uint32_t>(sizeof(CascadeTrackSourceApi));
    src.create = &fkCreate;
    src.poll_tracks = &fkPoll;
    src.destroy = &fkDestroy;
    CascadeTrackExtraApi ex{};
    ex.structSize = static_cast<uint32_t>(sizeof(CascadeTrackExtraApi));
    ex.poll_extras = &fkExtras;
    g_emit = {plain("AAA"), plain("BBB")};

    const auto run = [&](int mode, bool withTable) {
        g_fake = Fake{};
        g_fake.mode = mode;
        LoadedPlugin p;
        p.loaded = true;
        p.name = "Fake";
        p.version = "1.0.0";
        p.path = "C:/plugins/fake.dll";
        p.trackSource = &src;
        p.trackExtra = withTable ? &ex : nullptr;
        PluginUi ui;
        ui.rebuild({p});
        ui.poll();
        return std::vector<HostTrack>(ui.tracks());
    };

    // fine
    std::vector<HostTrack> v = run(0, true);
    CHECK(v.size() == 2u && g_fake.extrasCalls == 1);
    CHECK(byId(v, "AAA") != nullptr && byId(v, "AAA")->extra.verticalRateMps == 1.0);
    CHECK(byId(v, "BBB") != nullptr && unknownExtra(byId(v, "BBB")->extra));
    // no table: never called, every extra not known, tracks as ever
    v = run(0, false);
    CHECK(v.size() == 2u && g_fake.extrasCalls == 0);
    CHECK(unknownExtra(byId(v, "AAA")->extra) && unknownExtra(byId(v, "BBB")->extra));
    // the call fails
    v = run(1, true);
    CHECK(v.size() == 2u && g_fake.extrasCalls == 1);
    CHECK(unknownExtra(byId(v, "AAA")->extra) && unknownExtra(byId(v, "BBB")->extra));
    // it claims more than it was given room for: clamped, no overrun, tracks as ever
    v = run(2, true);
    CHECK(v.size() == 2u);
    CHECK(byId(v, "AAA") != nullptr && byId(v, "AAA")->extra.verticalRateMps == 1.0);
    // an id that is not terminated is cut at the array's end and matches nothing
    v = run(3, true);
    CHECK(v.size() == 2u);
    CHECK(byId(v, "AAA")->extra.verticalRateMps == 1.0 && unknownExtra(byId(v, "BBB")->extra));
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_track_extra\n");
    if (argc < 3) {
        std::printf("usage: test_track_extra <folder of the module built with this header> <folder of the module built with the frozen 0.99.117 header>\n");
        return 2;
    }
    testNewModule(argv[1]);
    testFrozenModule(argv[2]);
    testFreshness();
    testValidation();
    testMisbehaving();
    return testSummary("test_track_extra");
}
