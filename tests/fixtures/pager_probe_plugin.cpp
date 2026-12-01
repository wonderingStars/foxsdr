// A REAL plugin module for tests/test_engine_api_patch_table.cpp (lane E32): an audio decoder that says a line every tenth of a second of audio it is fed, whatever the audio holds.
//
// It is built TWICE from this source:
//   PRIVATE (PAGER_PROBE_PRIVATE defined): it sets CASCADE_FLAG_PRIVATE_DATA and writes pages in the POCSAG plugin's own line form, each carrying the word SECRET, so that any
//   place its text reaches can be found by that word;
//   OPEN: no private flag; its lines carry the word OPENLINE, and every third one is longer than a list row of the engine API holds, so that it crosses as several rows.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "plugin_abi.h"

namespace {

struct Probe {
    std::size_t perLine = 4800;
    std::size_t since = 0;
    unsigned made = 0;      // lines due
    unsigned said = 0;      // lines handed over
};

void* probeCreate(uint32_t rateHz) {
    Probe* p = new (std::nothrow) Probe();
    if (p != nullptr && rateHz >= 10u) { p->perLine = rateHz / 10u; }
    return p;
}

void probeProcess(void* handle, const float*, std::size_t count) {
    Probe& p = *static_cast<Probe*>(handle);
    p.since += count;
    while (p.since >= p.perLine) {
        p.since -= p.perLine;
        if (p.made - p.said < 4u) { ++p.made; }   // a reader that stalls is not owed a flood
    }
}

int32_t probePollText(void* handle, char* buf, std::size_t cap) {
    Probe& p = *static_cast<Probe*>(handle);
    if (p.said >= p.made) { return 0; }
    char line[640];
#if defined(PAGER_PROBE_PRIVATE)
    const int n = std::snprintf(line, sizeof(line), "POCSAG 1200 addr=1234567 func=3 alpha: SECRET page %u\n", p.said);
#else
    int n = std::snprintf(line, sizeof(line), "OPENLINE %u", p.said);
    if (p.said % 3u == 2u) {
        for (int w = 0; w < 40 && n > 0 && static_cast<std::size_t>(n) < sizeof(line) - 16; ++w) { n += std::snprintf(line + n, sizeof(line) - static_cast<std::size_t>(n), " word%02d", w); }
        n += std::snprintf(line + n, sizeof(line) - static_cast<std::size_t>(n), " TAIL");
    }
    line[n++] = '\n';
#endif
    if (n <= 0 || static_cast<std::size_t>(n) > cap) { return 0; }   // the host's buffer is smaller than the line: wait for one that holds it
    std::memcpy(buf, line, static_cast<std::size_t>(n));
    ++p.said;
    return n;
}

void probeDestroy(void* handle) { delete static_cast<Probe*>(handle); }

const CascadeDecoderApi kDecoder = {
    static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 0u, &probeCreate, &probeProcess, &probePollText, &probeDestroy,
};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
#if defined(PAGER_PROBE_PRIVATE)
    "Private Pager Probe",
#else
    "Open Line Probe",
#endif
    "1.0.0",
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
#if defined(PAGER_PROBE_PRIVATE)
    CASCADE_CAP_DECODER | CASCADE_FLAG_PRIVATE_DATA,
#else
    CASCADE_CAP_DECODER,
#endif
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}
