// A REAL plugin module with a PAGE of its own (a panel), a PRESET and a decoder, for src/slint/tests/drive_noretune_run.cpp
// (lane E18, testers' report on 0.99.117: looking at three plugin pages moved the radio three times).
//
// Built several times by tests/CMakeLists.txt, each with its own name, panel title and preset, so that three DIFFERENT presets are on
// offer and a retune by any of them is visible in the frequency, the mode and the passband. It includes only plugin_abi.h, as every
// third-party plugin must.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>

#include "plugin_abi.h"

#ifndef PAGE_PROBE_NAME
#define PAGE_PROBE_NAME "Page Probe A"
#define PAGE_PROBE_TITLE "Probe page A"
#define PAGE_PROBE_PRESET "Probe A 144.800"
#define PAGE_PROBE_HZ 144800000.0
#define PAGE_PROBE_DEMOD CASCADE_DEMOD_NFM
#define PAGE_PROBE_BW 12000.0
#endif

namespace {

struct Instance {
    int unused = 0;
};

void* decoderCreate(uint32_t) { return new (std::nothrow) Instance(); }
void decoderProcess(void*, const float*, size_t) {}
int32_t decoderPollText(void*, char*, size_t) { return 0; }
void decoderDestroy(void* handle) { delete static_cast<Instance*>(handle); }

const CascadeDecoderApi kDecoder = {
    static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 48000u, &decoderCreate, &decoderProcess, &decoderPollText, &decoderDestroy,
};

void* panelCreate() { return new (std::nothrow) Instance(); }
uint32_t panelColumns(void*, char headings[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) {
    std::strncpy(headings[0], "Probe", CASCADE_PANEL_CELL_CHARS - 1);
    return 1u;
}
int32_t panelRows(void*, CascadePanelRow* out, uint32_t cap) {
    if (out == nullptr || cap == 0u) { return 0; }
    std::memset(&out[0], 0, sizeof(out[0]));
    std::strncpy(out[0].cells[0], PAGE_PROBE_NAME " is here", CASCADE_PANEL_CELL_CHARS - 1);
    return 1;
}
void panelDestroy(void* handle) { delete static_cast<Instance*>(handle); }

const CascadePanelApi kPanel = {
    static_cast<uint32_t>(sizeof(CascadePanelApi)), PAGE_PROBE_TITLE, &panelCreate, &panelColumns, &panelRows, &panelDestroy,
};

uint32_t presetCount() { return 1u; }

int32_t presetGet(uint32_t index, CascadePreset* out) {
    if (index != 0u || out == nullptr) { return 0; }
    const uint32_t size = out->structSize;
    std::memset(out, 0, sizeof(*out));
    out->structSize = size;
    std::strncpy(out->label, PAGE_PROBE_PRESET, CASCADE_PRESET_LABEL_CHARS - 1);
    out->frequencyHz = PAGE_PROBE_HZ;
    out->demodMode = PAGE_PROBE_DEMOD;
    out->bandwidthHz = PAGE_PROBE_BW;
    // A preset with a sample rate of its own, for a test that asks for one (test_engine_api_retune_undo); no rate otherwise.
    if (const char* rate = std::getenv("FOXSDR_TEST_PROBE_RATE")) { out->sampleRateHz = std::atof(rate); }
    return 1;
}

const CascadePresetApi kPreset = {static_cast<uint32_t>(sizeof(CascadePresetApi)), &presetCount, &presetGet};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
    {CASCADE_CAP_PANEL, static_cast<uint32_t>(sizeof(CascadePanelApi)), &kPanel},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    PAGE_PROBE_NAME,
    "1.0.0",
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_DECODER | CASCADE_CAP_PANEL | CASCADE_CAP_PRESET,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
