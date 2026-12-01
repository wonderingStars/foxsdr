// A REAL I/Q decoder module for tests/test_engine_api_patch_follow.cpp (0.99.118, lane E38): a patch's decoder component follows its plugin through an update.
//
// It decodes nothing. It counts: how many instances the host created, destroyed and fed, readable through exports of its own, so the test can say whether a patch's
// decoder component is RUNNING (an instance exists and is being fed) in the module it expects. Built twice from this source - the same plugin as a store update leaves it:
// the old file (version 1.0.0) and the new one (version 2.0.0), under one catalogue id and one declared name.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "plugin_abi.h"

#ifndef PATCH_FOLLOW_NAME
#define PATCH_FOLLOW_NAME "Patch Follow Fixture"
#endif
#ifndef PATCH_FOLLOW_VERSION
#define PATCH_FOLLOW_VERSION "1.0.0"
#endif

namespace {

std::atomic<int> g_creates{0};
std::atomic<int> g_destroys{0};
std::atomic<std::uint64_t> g_frames{0};

void* iqCreate(double, double) {
    g_creates.fetch_add(1);
    return new int(0);
}
void iqProcess(void*, const float*, size_t frames) { g_frames.fetch_add(frames); }
int32_t iqPoll(void*, char*, size_t) { return 0; }
void iqDestroy(void* h) {
    g_destroys.fetch_add(1);
    delete static_cast<int*>(h);
}

const CascadeIqDecoderApi kIq = {
    static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), 0.0, 0.0, &iqCreate, &iqProcess, nullptr, &iqPoll, &iqDestroy,
};

const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIq},
};

const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)),
    CASCADE_PLUGIN_ABI_VERSION,
    PATCH_FOLLOW_NAME,
    PATCH_FOLLOW_VERSION,
    "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0",
    CASCADE_CAP_IQ_DECODER,
    static_cast<uint32_t>(sizeof(kCapabilities) / sizeof(kCapabilities[0])),
    kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    return &kDesc;
}

extern "C" CASCADE_PLUGIN_EXPORT int32_t patch_follow_creates(void) { return g_creates.load(); }
extern "C" CASCADE_PLUGIN_EXPORT int32_t patch_follow_destroys(void) { return g_destroys.load(); }
extern "C" CASCADE_PLUGIN_EXPORT std::uint64_t patch_follow_frames(void) { return g_frames.load(); }
