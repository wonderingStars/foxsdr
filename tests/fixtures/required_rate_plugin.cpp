// A REAL plugin module that NEEDS one I/Q rate, for tests/test_engine_preset_rate.cpp: the shape of the GSM, LTE, DAB and AIS decoders, whose
// requiredRateHz equals their preset's rate. Preset 0 asks the required rate (1 083 333.33, which an RTL-SDR does not have); preset 1 asks a
// rate the radio does have, above it. create() appends "create <rate>" to the file REQUIRED_RATE_LOG names. Includes ONLY plugin_abi.h.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "plugin_abi.h"

namespace {

// Built twice. FIXTURE_AS_ADSB: the name of a published decoder that declares NO required rate and does not work below 2.4 MS/s; its preset 0 asks 2.1,
// whose nearest rate on an RTL-SDR (2.048) is below that.
#if defined(FIXTURE_AS_ADSB)
constexpr const char* kName = "ADS-B";
constexpr double kNeedHz = 0.0;
constexpr double kFirstHz = 2.1e6;
#else
constexpr const char* kName = "Required Rate";
constexpr double kNeedHz = 13.0e6 / 12.0;
constexpr double kFirstHz = kNeedHz;
#endif
int g_instance = 0;

void* create(double rateHz, double) {
    const char* path = std::getenv("REQUIRED_RATE_LOG");
    if (path != nullptr && *path != '\0') {
        std::FILE* f = std::fopen(path, "a");
        if (f != nullptr) {
            std::fprintf(f, "create %.0f\n", rateHz);
            std::fclose(f);
        }
    }
    return &g_instance;
}
void process(void*, const float*, std::size_t) {}
void retune(void*, double) {}
int32_t pollText(void*, char*, std::size_t) { return 0; }
void destroy(void*) {}

const CascadeIqDecoderApi kIq = {static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), kNeedHz, kNeedHz, &create, &process, &retune, &pollText, &destroy};

uint32_t presetCount() { return 2u; }

int32_t presetGet(uint32_t index, CascadePreset* out) {
    if (index > 1u || out == nullptr) { return 0; }
    std::memset(out, 0, sizeof(*out));
    out->structSize = static_cast<uint32_t>(sizeof(CascadePreset));
    std::strncpy(out->label, index == 0u ? "Needs 1.083" : "Asks 2.4", CASCADE_PRESET_LABEL_CHARS - 1);
    out->frequencyHz = 925.2e6;
    out->demodMode = CASCADE_DEMOD_UNCHANGED;
    out->sampleRateHz = index == 0u ? kFirstHz : 2.4e6;
    out->flags = CASCADE_PRESET_DEVICE_CENTRE;
    return 1;
}

const CascadePresetApi kPreset = {static_cast<uint32_t>(sizeof(CascadePresetApi)), &presetCount, &presetGet};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIq},
    {CASCADE_CAP_PRESET, static_cast<uint32_t>(sizeof(CascadePresetApi)), &kPreset},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)), CASCADE_PLUGIN_ABI_VERSION, kName, "1.0.0", "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0", CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])), kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    return hostAbiVersion == CASCADE_PLUGIN_ABI_VERSION ? &kDesc : nullptr;
}
