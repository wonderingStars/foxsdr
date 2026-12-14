// A REAL plugin module that is a TRACK SOURCE and fills the track source's EXTRA facts (CASCADE_CAP_TRACK_EXTRA, 0.99.121), for tests/test_track_extra.cpp,
// tests/test_track_extra_app.cpp and the new window's drive script map-list-extra-columns.txt.
//
// WHAT IT IS FOR. The map list's Vertical rate, Selected altitude and Selected heading columns show what a track source says beyond the track. This
// module says it, for known figures, so a run of either window can read the cells; and the SAME SOURCE built against the frozen 0.99.117 header
// (tests/fixtures/abi_0_99_117/plugin_abi.h, no CASCADE_CAP_TRACK_EXTRA in it: TRACK_EXTRA_FIXTURE_FROZEN_ABI) is the older plugin that must load as it
// always did and whose rows show empty cells.
//
// Every poll it publishes, all aircraft, all with a position unless said:
//   CLIMB    51.00 N 1.00 W, 3000 m   vertical rate +7.62 m/s (1500 ft/min, barometric), selected altitude 10668 m (35000 ft), selected heading 45
//   DESCEND  51.20 N 1.20 W, 2000 m   vertical rate -4.064 m/s (800 ft/min, geometric), selected altitude not known, selected heading 270
//   LEVEL    51.40 N 1.40 W, 9000 m   vertical rate 0 (level), the other two not known
//   NOEXTRA  51.60 N 1.60 W, 5000 m   no entry in the extras at all
//   STALE    51.80 N 1.80 W, 6000 m   vertical rate +5 m/s last heard 120 s ago (the host does not show it)
//   HEARD    heard without a position, 8000 m, vertical rate +3.048 m/s (600 ft/min) - ONLY if the host's state says it lists such targets
// plus, in the extras only, one entry for an id the source did not publish ("GHOST"), which the host must ignore.
//
// Built by tests/CMakeLists.txt as a MODULE and including ONLY plugin_abi.h, as every third-party plugin must.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "plugin_abi.h"

namespace {

#if defined(TRACK_EXTRA_FIXTURE_FROZEN_ABI)
#define FIXTURE_NAME "Track Extra Fixture 0117"
#else
#define FIXTURE_NAME "Track Extra Fixture"
#endif

const CascadeHostApi* g_host = nullptr;
void hostAttach(const CascadeHostApi* h) { g_host = h; }
const CascadeHostClientApi kHostClient = {static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &hostAttach};

bool hostListsUnplaced() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, get_state)) { return false; }
    CascadeReceiverState s;
    std::memset(&s, 0, sizeof s);
    s.structSize = static_cast<uint32_t>(sizeof s);
    if (g_host->get_state(g_host->ctx, &s) != CASCADE_API_OK) { return false; }
    return (s.flags & CASCADE_STATE_LISTS_UNPLACED_TRACKS) != 0u;
}

void put(CascadeTrack* out, uint32_t& n, uint32_t cap, const char* id, const char* label, double lat, double lon, double altM, uint32_t flags) {
    if (n >= cap) { return; }
    CascadeTrack t;
    std::memset(&t, 0, sizeof t);
    std::snprintf(t.id, CASCADE_TRACK_ID_CHARS, "%s", id);
    std::snprintf(t.label, CASCADE_TRACK_LABEL_CHARS, "%s", label);
    t.latDeg = lat;
    t.lonDeg = lon;
    t.altM = altM;
    t.courseDeg = std::nan("");
    t.speedMps = std::nan("");
    t.ageMs = 500ull;
    t.kind = CASCADE_TRACK_AIRCRAFT;
    t.flags = flags;
    out[n++] = t;
}

void* create() { return new (std::nothrow) int(0); }
void destroy(void* handle) { delete static_cast<int*>(handle); }

int32_t pollTracks(void*, CascadeTrack* out, uint32_t cap) {
    const double nan = std::nan("");
    uint32_t n = 0;
    put(out, n, cap, "CLIMB", "G-CLIMB", 51.0, -1.0, 3000.0, 0u);
    put(out, n, cap, "DESCEND", "G-DOWN", 51.2, -1.2, 2000.0, 0u);
    put(out, n, cap, "LEVEL", "G-LEVEL", 51.4, -1.4, 9000.0, 0u);
    put(out, n, cap, "NOEXTRA", "G-NONE", 51.6, -1.6, 5000.0, 0u);
    put(out, n, cap, "STALE", "G-STALE", 51.8, -1.8, 6000.0, 0u);
    if (hostListsUnplaced()) { put(out, n, cap, "HEARD", "G-HEARD", nan, nan, 8000.0, CASCADE_TRACK_FLAG_NO_POSITION); }
    return static_cast<int32_t>(n);
}

const CascadeTrackSourceApi kTrackSource = {
    static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)),
    &create,
    &pollTracks,
    nullptr,  // no paths
    &destroy,
};

#if !defined(TRACK_EXTRA_FIXTURE_FROZEN_ABI)
void extra(CascadeTrackExtra* out, uint32_t& n, uint32_t cap, const char* id, double vrate, uint32_t vrateAge, double selAlt, uint32_t selAltAge,
           double selHdg, uint32_t selHdgAge, uint32_t flags) {
    if (n >= cap) { return; }
    CascadeTrackExtra x = out[n];   // the host filled it with "not known"
    std::snprintf(x.id, CASCADE_TRACK_ID_CHARS, "%s", id);
    x.verticalRateMps = vrate;
    x.verticalRateAgeMs = vrateAge;
    x.selectedAltM = selAlt;
    x.selectedAltAgeMs = selAltAge;
    x.selectedHeadingDeg = selHdg;
    x.selectedHeadingAgeMs = selHdgAge;
    x.flags = flags;
    out[n++] = x;
}

int32_t pollExtras(void*, CascadeTrackExtra* out, uint32_t cap) {
    const double nan = std::nan("");
    const uint32_t unknown = CASCADE_TRACK_EXTRA_AGE_UNKNOWN;
    uint32_t n = 0;
    extra(out, n, cap, "CLIMB", 7.62, 800u, 10668.0, 1200u, 45.0, 1200u, CASCADE_TRACK_EXTRA_RATE_BAROMETRIC);
    extra(out, n, cap, "DESCEND", -4.064, 900u, nan, unknown, 270.0, 2000u, CASCADE_TRACK_EXTRA_RATE_GEOMETRIC);
    extra(out, n, cap, "LEVEL", 0.0, 700u, nan, unknown, nan, unknown, CASCADE_TRACK_EXTRA_RATE_BAROMETRIC);
    extra(out, n, cap, "STALE", 5.0, 120000u, nan, unknown, nan, unknown, CASCADE_TRACK_EXTRA_RATE_BAROMETRIC);
    extra(out, n, cap, "GHOST", 9.0, 100u, 1000.0, 100u, 90.0, 100u, 0u);   // not a published track: ignored
    if (hostListsUnplaced()) { extra(out, n, cap, "HEARD", 3.048, 600u, nan, unknown, nan, unknown, CASCADE_TRACK_EXTRA_RATE_BAROMETRIC); }
    return static_cast<int32_t>(n);
}

const CascadeTrackExtraApi kTrackExtra = {static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)), &pollExtras};
#endif

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_TRACK_SOURCE, static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &kTrackSource},
    {CASCADE_CAP_HOST_CLIENT, static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient},
#if !defined(TRACK_EXTRA_FIXTURE_FROZEN_ABI)
    {CASCADE_CAP_TRACK_EXTRA, static_cast<uint32_t>(sizeof(CascadeTrackExtraApi)), &kTrackExtra},
#endif
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    FIXTURE_NAME,
    "1.0.0",
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_HOST_CLIENT
#if !defined(TRACK_EXTRA_FIXTURE_FROZEN_ABI)
        | CASCADE_CAP_TRACK_EXTRA
#endif
    ,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
