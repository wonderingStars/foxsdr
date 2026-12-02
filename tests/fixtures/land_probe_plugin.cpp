// A REAL plugin module for lane E35's drive scripts ("a preset or START lands the person on the plugin's own page, with its latest lines beside it"):
// ONE source, five modules, chosen by the compile definition LAND_VARIANT. Each is the smallest plugin of its KIND, so that the way the window opens,
// fronts and fills a plugin's page can be driven for every kind the catalogue has, against the plugin ABI and nothing else.
//
//   1 Land Text       a text decoder fed audio (CASCADE_CAP_DECODER) with one preset and NO window of its own: its lines go to Decoder output.
//   2 Land IQ         a RAW-SIGNAL decoder (CASCADE_CAP_IQ_DECODER) with one preset and no window of its own: no audio-decoder bit, so before this lane
//                     its preset opened nothing and its lines went nowhere visible.
//   3 Land Map        a text decoder that is also a TRACK SOURCE (a map page of its own), one preset that ASKS for the text page too
//                     (CASCADE_PRESET_SHOW_TEXT_OUTPUT): the M17 / FT8 shape. It publishes no track, so it is merely idle on the map.
//   4 Land NoPreset   a text decoder with no preset and no window: START is the only way in.
//   5 Land NoStart    a PANEL only (no decoder, no preset): nothing to start, only a page to open.
//
// Every decoder says one line when it is created ("<name>: listening") and then one line for about every sixty polls ("<name>: heard <n>"), so a run
// has lines to look for without a signal. Nothing is written to disk, nothing is read from the environment, nothing is fetched.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "plugin_abi.h"

#ifndef LAND_VARIANT
#define LAND_VARIANT 1
#endif

namespace {

#if LAND_VARIANT == 1
constexpr const char* kName = "Land Text";
#elif LAND_VARIANT == 2
constexpr const char* kName = "Land IQ";
#elif LAND_VARIANT == 3
constexpr const char* kName = "Land Map";
#elif LAND_VARIANT == 4
constexpr const char* kName = "Land NoPreset";
#else
constexpr const char* kName = "Land NoStart";
#endif

struct Instance {
    unsigned polls = 0;
    unsigned said = 0;
    bool first = true;
    char line[96] = {};
    std::size_t len = 0;
    std::size_t read = 0;
};

int32_t drain(Instance* s, char* buf, std::size_t cap) {
    if (s == nullptr || buf == nullptr || cap == 0u) { return 0; }
    if (s->read == s->len) {
        s->len = 0;
        s->read = 0;
        ++s->polls;
        if (s->first) {
            s->first = false;
            const int n = std::snprintf(s->line, sizeof(s->line), "%s: listening\n", kName);
            s->len = n > 0 ? static_cast<std::size_t>(n) : 0u;
        } else if (s->polls % 60u == 0u) {
            const int n = std::snprintf(s->line, sizeof(s->line), "%s: heard %u\n", kName, ++s->said);
            s->len = n > 0 ? static_cast<std::size_t>(n) : 0u;
        }
        if (s->len >= sizeof(s->line)) { s->len = sizeof(s->line) - 1u; }
    }
    std::size_t avail = s->len - s->read;
    if (avail == 0u) { return 0; }
    if (avail > cap) { avail = cap; }
    std::memcpy(buf, s->line + s->read, avail);
    s->read += avail;
    return static_cast<int32_t>(avail);
}

#if LAND_VARIANT != 5

void* createAudio(uint32_t) { return new (std::nothrow) Instance(); }
void processAudio(void*, const float*, std::size_t) {}
int32_t pollAudioText(void* handle, char* buf, std::size_t cap) { return drain(static_cast<Instance*>(handle), buf, cap); }
void destroyAudio(void* handle) { delete static_cast<Instance*>(handle); }

const CascadeDecoderApi kDecoder = {
    static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 0u, &createAudio, &processAudio, &pollAudioText, &destroyAudio,
};

#if LAND_VARIANT == 2
void* createIq(double, double) { return new (std::nothrow) Instance(); }
void processIq(void*, const float*, std::size_t) {}
void retuneIq(void*, double) {}
const CascadeIqDecoderApi kIq = {
    static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), 0.0, 0.0, &createIq, &processIq, &retuneIq, &pollAudioText, &destroyAudio,
};
#endif

#endif

#if LAND_VARIANT <= 3

uint32_t presetCount() { return 1u; }
int32_t presetGet(uint32_t index, CascadePreset* out) {
    if (index != 0u || out == nullptr) { return 0; }
    std::memset(out, 0, sizeof(*out));
    out->structSize = static_cast<uint32_t>(sizeof(CascadePreset));
    std::snprintf(out->label, CASCADE_PRESET_LABEL_CHARS, "%s 100.5 MHz", kName);
    out->frequencyHz = 100.5e6;
    out->demodMode = CASCADE_DEMOD_UNCHANGED;
    out->bandwidthHz = 0.0;
    out->sampleRateHz = 0.0;
#if LAND_VARIANT == 3
    out->flags = CASCADE_PRESET_SHOW_TEXT_OUTPUT;
#else
    out->flags = 0u;
#endif
    return 1;
}
const CascadePresetApi kPreset = {static_cast<uint32_t>(sizeof(CascadePresetApi)), &presetCount, &presetGet};

#endif

#if LAND_VARIANT == 3

struct Source { int unused = 0; };
void* trackCreate() { return new (std::nothrow) Source(); }
int32_t trackPoll(void*, CascadeTrack*, uint32_t) { return 0; }   // publishes nothing: idle
void trackDestroy(void* h) { delete static_cast<Source*>(h); }
const CascadeTrackSourceApi kTrack = {static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &trackCreate, &trackPoll, nullptr, &trackDestroy};

#endif

#if LAND_VARIANT == 5

int g_panelHandle = 0;
void* panelCreate(void) { return &g_panelHandle; }
uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Item");
    std::snprintf(headings[1], CASCADE_PANEL_CELL_CHARS, "%s", "Value");
    return 2u;
}
int32_t panelPollRows(void*, CascadePanelRow* rows, uint32_t cap) {
    if (rows == nullptr || cap == 0u) { return 0; }
    std::memset(&rows[0], 0, sizeof(rows[0]));
    rows[0].kind = CASCADE_ROW_CELLS;
    std::snprintf(rows[0].cells[0], CASCADE_PANEL_CELL_CHARS, "%s", "Land NoStart row");
    std::snprintf(rows[0].cells[1], CASCADE_PANEL_CELL_CHARS, "%s", "one");
    return 1;
}
void panelDestroy(void*) {}
const CascadePanelApi kPanel = {
    static_cast<uint32_t>(sizeof(CascadePanelApi)), "Land NoStart Panel", &panelCreate, &panelColumns, &panelPollRows, &panelDestroy,
};

#endif

const CascadeCapabilityEntry kCapabilities[] = {
#if LAND_VARIANT == 1
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
#elif LAND_VARIANT == 2
    {CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIq},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
#elif LAND_VARIANT == 3
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
    {CASCADE_CAP_TRACK_SOURCE, static_cast<uint32_t>(sizeof(CascadeTrackSourceApi)), &kTrack},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
#elif LAND_VARIANT == 4
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
#else
    {CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel},
#endif
};

#if LAND_VARIANT == 1
constexpr uint32_t kCaps = CASCADE_CAP_DECODER | CASCADE_CAP_PRESET;
#elif LAND_VARIANT == 2
constexpr uint32_t kCaps = CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET;
#elif LAND_VARIANT == 3
constexpr uint32_t kCaps = CASCADE_CAP_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PRESET;
#elif LAND_VARIANT == 4
constexpr uint32_t kCaps = CASCADE_CAP_DECODER;
#else
constexpr uint32_t kCaps = CASCADE_CAP_PANEL;
#endif

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    kName,
    "1.0.0",
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    kCaps,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
