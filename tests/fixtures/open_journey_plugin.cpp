// REAL plugin modules for the "Open this plugin" journeys (lane E34, 0.99.118): tests/CMakeLists.txt builds this ONE source four times, and src/slint/tests/drive/open-journey-*.txt
// fits them to the new window and walks from a running patch to what a decoder hears. Against plugin_abi.h and nothing else, as every third-party plugin must.
//
//   OPEN_PROBE_PAGER   "Pager Probe"   an AUDIO decoder with a table page AND a map output, shaped like the pager plugin: it decodes lines all the time and gives the map NO position until its own
//                                      switch is pressed. The switch is a registered command ("Show pager positions") and also a key row at the foot of its table. It registers a ROW-ONLY command too
//                                      (CASCADE_COMMAND_FLAG_ROW_ONLY), which no plate of keys may draw, and one PRESET at 153.35 MHz NFM: a window that retunes the radio when it opens the plugin
//                                      moves the tuned frequency, which is what the journeys read to prove it does not.
//   OPEN_PROBE_PLANE   "Plane Probe"   an I/Q decoder with a map output that places one aircraft as soon as it has been fed: the aircraft decoder to a Map. No page of its own but the map.
//   OPEN_PROBE_NOMAP   "Nomap Probe"   an audio decoder with a table page and NO map output: wired into a Map it can give it nothing.
//   OPEN_PROBE_TEXT    "Text Probe"    an audio decoder that gives text lines and nothing else: no page of its own at all.
//
// Every decoder says one line for each tenth of a second it is fed ("page 1", "plane 1", "note 1", "text 1"), so a patch node's line count moves while it runs.
//
// WHAT IT WRITES: when the environment variable OPEN_PROBE_LOG names a file, one line "press <id>" for every command taken from poll_command - so a test reads what the plugin was actually handed.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "plugin_abi.h"

namespace {

#if defined(OPEN_PROBE_PAGER)
constexpr const char* kName = "Pager Probe";
constexpr const char* kLineWord = "page";
#elif defined(OPEN_PROBE_PLANE)
constexpr const char* kName = "Plane Probe";
constexpr const char* kLineWord = "plane";
#elif defined(OPEN_PROBE_NOMAP)
constexpr const char* kName = "Nomap Probe";
constexpr const char* kLineWord = "note";
#elif defined(OPEN_PROBE_TEXT)
constexpr const char* kName = "Text Probe";
constexpr const char* kLineWord = "text";
#else
#error "build with one of OPEN_PROBE_PAGER, OPEN_PROBE_PLANE, OPEN_PROBE_NOMAP, OPEN_PROBE_TEXT"
#endif

struct Instance {
    double rate = 48000.0;
    std::atomic<std::uint64_t> samples{0};
    std::uint64_t said = 0;
};

// One line for every tenth of a second fed, so a patch node's count is seen to move.
int32_t pollText(void* handle, char* buf, std::size_t cap) {
    Instance* in = static_cast<Instance*>(handle);
    if (in == nullptr || cap < 64u) { return 0; }
    const std::uint64_t every = static_cast<std::uint64_t>(in->rate > 10.0 ? in->rate / 10.0 : 4800.0);
    const std::uint64_t due = in->samples.load() / (every > 0u ? every : 1u);
    if (in->said >= due) { return 0; }
    ++in->said;
    const int n = std::snprintf(buf, cap, "%s %llu\n", kLineWord, static_cast<unsigned long long>(in->said));
    return n > 0 ? n : 0;
}

void destroy(void* handle) { delete static_cast<Instance*>(handle); }

#if defined(OPEN_PROBE_PLANE)
void* createIq(double rateHz, double) {
    Instance* in = new (std::nothrow) Instance();
    if (in != nullptr) { in->rate = rateHz; }
    return in;
}
std::atomic<bool> g_heard{false};
void processIq(void* handle, const float*, std::size_t frames) {
    if (Instance* in = static_cast<Instance*>(handle)) { in->samples.fetch_add(frames); }
    if (frames > 0u) { g_heard.store(true); }
}
const CascadeIqDecoderApi kIqDecoder = {static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), 0.0, 0.0, &createIq, &processIq, nullptr, &pollText, &destroy};
#else
void* createAudio(std::uint32_t rateHz) {
    Instance* in = new (std::nothrow) Instance();
    if (in != nullptr) { in->rate = static_cast<double>(rateHz); }
    return in;
}
void processAudio(void* handle, const float*, std::size_t count) {
    if (Instance* in = static_cast<Instance*>(handle)) { in->samples.fetch_add(count); }
}
const CascadeDecoderApi kDecoder = {static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 0u, &createAudio, &processAudio, &pollText, &destroy};
#endif

// ---------------------------------------------------------------------------------------------------------------------------------
#if defined(OPEN_PROBE_PAGER)
constexpr std::uint32_t kCmdSwitch = 1u;    // "Show pager positions" / "Hide pager positions"
constexpr std::uint32_t kCmdRowOnly = 2u;   // a key that belongs to a row: no plate of keys may draw it
const CascadeHostApi* g_host = nullptr;
std::atomic<bool> g_on{false};
std::atomic<int> g_labelFor{-1};
bool g_rowOnlyIn = false;

const char* switchLabel() { return g_on.load() ? "Hide pager positions" : "Show pager positions"; }

void registerCommands() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, add_command)) { return; }
    const int want = g_on.load() ? 1 : 0;
    if (g_labelFor.load() != want && g_host->add_command(g_host->ctx, kCmdSwitch, switchLabel()) == CASCADE_API_OK) { g_labelFor.store(want); }
    if (!g_rowOnlyIn && CASCADE_HOST_HAS(g_host, set_command_flags) && g_host->add_command(g_host->ctx, kCmdRowOnly, "Row only probe") == CASCADE_API_OK) {
        g_rowOnlyIn = g_host->set_command_flags(g_host->ctx, kCmdRowOnly, CASCADE_COMMAND_FLAG_ROW_ONLY) == CASCADE_API_OK;
    }
}

void takePresses() {
    if (g_host == nullptr || !CASCADE_HOST_HAS(g_host, poll_command)) { return; }
    std::uint32_t id = 0;
    while (g_host->poll_command(g_host->ctx, &id) == 1) {
        if (const char* path = std::getenv("OPEN_PROBE_LOG"); path != nullptr && path[0] != '\0') {
            if (std::FILE* f = std::fopen(path, "ab")) {
                std::fprintf(f, "press %u\n", id);
                std::fclose(f);
            }
        }
        if (id == kCmdSwitch) { g_on.store(!g_on.load()); }
    }
    registerCommands();
}

void* tracksCreate() { return new (std::nothrow) int(0); }
int32_t pollTracks(void*, CascadeTrack* out, std::uint32_t cap) {
    takePresses();
    if (!g_on.load() || cap == 0u) { return 0; }   // off until its own switch is pressed: nothing is placed
    CascadeTrack t;
    std::memset(&t, 0, sizeof t);
    std::snprintf(t.id, CASCADE_TRACK_ID_CHARS, "%s", "PGR1");
    std::snprintf(t.label, CASCADE_TRACK_LABEL_CHARS, "%s", "Pager 1");
    t.latDeg = 51.5;
    t.lonDeg = -0.1;
    t.altM = std::nan("");
    t.courseDeg = std::nan("");
    t.speedMps = std::nan("");
    t.ageMs = 500u;
    t.kind = CASCADE_TRACK_STATION;
    out[0] = t;
    return 1;
}
void tracksDestroy(void* handle) { delete static_cast<int*>(handle); }
const CascadeTrackSourceApi kTracks = {static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &tracksCreate, &pollTracks, nullptr, &tracksDestroy};

uint32_t presetCount() { return 1u; }
int32_t presetGet(std::uint32_t index, CascadePreset* out) {
    if (index != 0u || out == nullptr) { return 0; }
    std::memset(out, 0, sizeof(*out));
    out->structSize = static_cast<uint32_t>(sizeof(CascadePreset));
    std::snprintf(out->label, CASCADE_PRESET_LABEL_CHARS, "%s", "Pager 153.350 MHz");
    out->frequencyHz = 153.35e6;
    out->demodMode = CASCADE_DEMOD_NFM;
    out->bandwidthHz = 12500.0;
    return 1;
}
const CascadePresetApi kPreset = {static_cast<uint32_t>(sizeof(CascadePresetApi)), &presetCount, &presetGet};
#endif

#if defined(OPEN_PROBE_PLANE)
void* tracksCreate() { return new (std::nothrow) int(0); }
int32_t pollTracks(void*, CascadeTrack* out, std::uint32_t cap) {
    if (!g_heard.load() || cap == 0u) { return 0; }
    CascadeTrack t;
    std::memset(&t, 0, sizeof t);
    std::snprintf(t.id, CASCADE_TRACK_ID_CHARS, "%s", "4D2025");
    std::snprintf(t.label, CASCADE_TRACK_LABEL_CHARS, "%s", "PROBE1");
    t.latDeg = 51.5;
    t.lonDeg = -0.1;
    t.altM = 3000.0;
    t.courseDeg = 90.0;
    t.speedMps = 100.0;
    t.ageMs = 500u;
    t.kind = CASCADE_TRACK_AIRCRAFT;
    out[0] = t;
    return 1;
}
void tracksDestroy(void* handle) { delete static_cast<int*>(handle); }
const CascadeTrackSourceApi kTracks = {static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &tracksCreate, &pollTracks, nullptr, &tracksDestroy};
#endif

#if defined(OPEN_PROBE_PAGER) || defined(OPEN_PROBE_NOMAP)
int g_panelHandle = 0;
void* panelCreate(void) { return &g_panelHandle; }
std::uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Message");
    return 1u;
}
void putRow(CascadePanelRow* out, std::uint32_t& n, std::uint32_t cap, std::uint32_t kind, std::uint32_t flags, const char* a) {
    if (n >= cap) { return; }
    CascadePanelRow r;
    std::memset(&r, 0, sizeof r);
    r.kind = kind;
    r.flags = flags;
    std::snprintf(r.cells[0], CASCADE_PANEL_CELL_CHARS, "%s", a);
    out[n++] = r;
}
int32_t panelRows(void*, CascadePanelRow* out, std::uint32_t cap) {
    std::uint32_t n = 0;
#if defined(OPEN_PROBE_PAGER)
    takePresses();
    putRow(out, n, cap, CASCADE_ROW_HEADING, 0u, g_on.load() ? "Positions on" : "Positions are off");
    putRow(out, n, cap, CASCADE_ROW_CELLS, CASCADE_ROW_KEY_FLAGS(kCmdSwitch), switchLabel());
#else
    putRow(out, n, cap, CASCADE_ROW_HEADING, 0u, "Notes");
#endif
    return static_cast<int32_t>(n);
}
void panelDestroy(void*) {}
const CascadePanelApi kPanel = {static_cast<uint32_t>(sizeof(CascadePanelApi)),
#if defined(OPEN_PROBE_PAGER)
                                "Pager Probe settings",   // as the real pager plugin titles its table page: the program shows what the plugin says
#else
                                "Nomap Probe table",
#endif
                                &panelCreate, &panelColumns, &panelRows, &panelDestroy};
#endif

#if defined(OPEN_PROBE_PAGER)
void hostAttach(const CascadeHostApi* h) {
    g_host = h;
    registerCommands();
}
const CascadeHostClientApi kHostClient = {static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &hostAttach};
#endif

const CascadeCapabilityEntry kCapabilities[] = {
#if defined(OPEN_PROBE_PLANE)
    {CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIqDecoder},
    {CASCADE_CAP_TRACK_SOURCE, static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &kTracks},
#else
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
#endif
#if defined(OPEN_PROBE_PAGER)
    {CASCADE_CAP_TRACK_SOURCE, static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &kTracks},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
    {CASCADE_CAP_HOST_CLIENT, static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient},
#endif
#if defined(OPEN_PROBE_PAGER) || defined(OPEN_PROBE_NOMAP)
    {CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel},
#endif
};

constexpr std::uint32_t capsOf() {
    std::uint32_t c = 0u;
#if defined(OPEN_PROBE_PLANE)
    c = CASCADE_CAP_IQ_DECODER | CASCADE_CAP_TRACK_SOURCE;
#elif defined(OPEN_PROBE_PAGER)
    c = CASCADE_CAP_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PRESET | CASCADE_CAP_HOST_CLIENT | CASCADE_CAP_PANEL;
#elif defined(OPEN_PROBE_NOMAP)
    c = CASCADE_CAP_DECODER | CASCADE_CAP_PANEL;
#else
    c = CASCADE_CAP_DECODER;
#endif
    return c;
}

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    kName,
    "1.0.0",
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    capsOf(),
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
