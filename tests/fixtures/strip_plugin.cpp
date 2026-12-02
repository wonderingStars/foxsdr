// FIXTURE PLUGINS FOR THE PLUGIN STATUS STRIP (lane E36; src/slint/tests/drive/strip-*.txt): ONE source, built once for each variant (STRIP_VARIANT) into a module of its own, so
// the drive scripts can put the program in each of the states the strip describes without a real radio and without a published plugin:
//   1 RATE   an I/Q decoder that REQUIRES 3.2 MS/s: with the receiver at any other rate the runner does not feed it and says so ("needs 3200000 Hz ...")
//   2 QUIET  an audio decoder that takes everything and says nothing: fed and silent
//   3 TALK   an audio decoder that says one line for every half second of audio it is given: fed and decoding
//   4 TUNE   a QUIET decoder that also asks the host to retune (CASCADE_CAP_HOST_CLIENT, request_tune): refused until the person allows it
//   5 PANEL  a plugin that only has a panel (an empty one-column table): asleep while nothing shows its page
// It includes ONLY plugin_abi.h, as every third-party plugin must. Built by tests/CMakeLists.txt as MODULEs into tests/wg3_plugins (the drive scripts' `pluginsdir=fixture` folder)
// under the file names stripfix-<variant>-1.0.0-abi3-<os>-<arch>; it ships nowhere.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstring>
#include <new>

#include "plugin_abi.h"

#ifndef STRIP_VARIANT
#error "STRIP_VARIANT must be 1 (RATE), 2 (QUIET), 3 (TALK), 4 (TUNE) or 5 (PANEL)"
#endif

namespace {

const CascadeHostApi* g_host = nullptr;
void hostAttach(const CascadeHostApi* h) { g_host = h; }
const CascadeHostClientApi kHostClient = {static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &hostAttach};

struct Instance {
    uint64_t samples = 0;     // audio frames given so far
    uint64_t lastLine = 0;    // the count at the last line said
    uint64_t lastAsk = 0;     // the count at the last retune request
    uint64_t lines = 0;
    char pending[96] = {};
    size_t pendingLen = 0;
};

void* audioCreate(uint32_t) { return new (std::nothrow) Instance(); }

void audioProcess(void* handle, const float*, size_t frames) {
    Instance* s = static_cast<Instance*>(handle);
    if (s == nullptr) { return; }
    s->samples += frames;
#if STRIP_VARIANT == 3
    if (s->pendingLen == 0u && s->samples - s->lastLine >= 24000u) {
        s->lastLine = s->samples;
        const int n = std::snprintf(s->pending, sizeof(s->pending), "STRIPFIX heard %llu\n", static_cast<unsigned long long>(++s->lines));
        s->pendingLen = n > 0 ? static_cast<size_t>(n) : 0u;
    }
#endif
#if STRIP_VARIANT == 4
    // ask the host to move the receiver once a second of audio: refused (and recorded as refused) until the person allows it
    if (s->samples - s->lastAsk >= 48000u && g_host != nullptr && CASCADE_HOST_HAS(g_host, request_tune)) {
        s->lastAsk = s->samples;
        (void)g_host->request_tune(g_host->ctx, 99.5e6);
    }
#endif
}

int32_t audioPollText(void* handle, char* buf, size_t cap) {
    Instance* s = static_cast<Instance*>(handle);
    if (s == nullptr || buf == nullptr || s->pendingLen == 0u) { return 0; }
    size_t n = s->pendingLen < cap ? s->pendingLen : cap;
    std::memcpy(buf, s->pending, n);
    s->pendingLen = 0;
    return static_cast<int32_t>(n);
}

void audioDestroy(void* handle) { delete static_cast<Instance*>(handle); }

const CascadeDecoderApi kAudio = {static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 48000u, &audioCreate, &audioProcess, &audioPollText, &audioDestroy};

// the RATE variant's I/Q decoder: 3.2 MS/s exactly
void* iqCreate(double, double) { return new (std::nothrow) Instance(); }
void iqProcess(void*, const float*, size_t) {}
int32_t iqPollText(void*, char*, size_t) { return 0; }
void iqDestroy(void* handle) { delete static_cast<Instance*>(handle); }
const CascadeIqDecoderApi kIq = {static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), 3200000.0, 0.0, &iqCreate, &iqProcess, nullptr, &iqPollText, &iqDestroy};   // (retune: none)

int g_panelHandle = 0;
void* panelCreate(void) { return &g_panelHandle; }
uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::snprintf(headings[0], CASCADE_PANEL_CELL_CHARS, "%s", "Status");
    return 1u;
}
int32_t panelPollRows(void*, CascadePanelRow*, uint32_t) { return 0; }
void panelDestroy(void*) {}
const CascadePanelApi kPanel = {static_cast<uint32_t>(sizeof(CascadePanelApi)), "StripPanel", &panelCreate, &panelColumns, &panelPollRows, &panelDestroy};

#if STRIP_VARIANT == 1
const char* const kName = "Strip Rate Fixture";
const CascadeCapabilityEntry kCapabilities[] = {{CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIq}};
constexpr uint32_t kCaps = CASCADE_CAP_IQ_DECODER;
#elif STRIP_VARIANT == 2
const char* const kName = "Strip Quiet Fixture";
const CascadeCapabilityEntry kCapabilities[] = {{CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kAudio}};
constexpr uint32_t kCaps = CASCADE_CAP_DECODER;
#elif STRIP_VARIANT == 3
const char* const kName = "Strip Talk Fixture";
const CascadeCapabilityEntry kCapabilities[] = {{CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kAudio}};
constexpr uint32_t kCaps = CASCADE_CAP_DECODER;
#elif STRIP_VARIANT == 4
const char* const kName = "Strip Tune Fixture";
const CascadeCapabilityEntry kCapabilities[] = {{CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kAudio},
                                                {CASCADE_CAP_HOST_CLIENT, static_cast<uint32_t>(sizeof(CascadeHostClientApi)), &kHostClient}};
constexpr uint32_t kCaps = CASCADE_CAP_DECODER | CASCADE_CAP_HOST_CLIENT;
#else
const char* const kName = "StripPanel";   // one word: a drive script names the page it opens in its header, which cannot hold a space
const CascadeCapabilityEntry kCapabilities[] = {{CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel}};
constexpr uint32_t kCaps = CASCADE_CAP_PANEL;
#endif

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)), CASCADE_PLUGIN_ABI_VERSION, kName, "1.0.0", "FoxSDR tests", "PolyForm-Noncommercial-1.0.0",
    kCaps, static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])), kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
