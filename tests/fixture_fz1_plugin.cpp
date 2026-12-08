// fixture_fz1_plugin.cpp - one module that is several plugins, by the NAME OF THE FILE it was loaded from (the 0.99.118 freeze fixes,
// tests/test_engine_api_wake_freeze.cpp). A test copies it into a plugin folder under as many names as it wants plugins; each copy is a
// module of its own, with its own name in the list.
//
//   fz1-audio-<x>   an audio TEXT decoder with a sound output that never says it is playing: what a digital-voice or digital-radio
//                   decoder is to the host until it locks (a manual tune is what wakes one).
//   fz1-iq-<x>      an I/Q decoder whose process() spins for FZ1_IQ_DUTY_PC per cent of the time the block it was handed lasts: the
//                   signal thread holding the plugin runner's lock, as a heavy decoder on a slow computer makes it.
//   fz1-load-<x>    as fz1-audio, and takes FZ1_LOAD_MS to describe itself: a module that is slow to load
//                   (tests/test_engine_api_load_freeze.cpp).
//   fz1-fault-<x>   reads through a null pointer while describing itself: a module that faults as it loads.
//
// With FZ1_QUERY_LOG set, every load appends the module's file stem to that file, one a line.
//
// It decodes nothing. It is not a test (the tests/ glob builds only test_*.cpp as tests) and it ships nowhere.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_abi.h"

#include <chrono>
#include <cstdio>
#include <thread>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace {

// The file name this module was loaded from, without folder or extension.
std::string moduleStem() {
    std::string path;
#if defined(_WIN32)
    HMODULE self = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(&moduleStem), &self)) {
        char buf[1024];
        const DWORD n = GetModuleFileNameA(self, buf, sizeof(buf));
        path.assign(buf, n);
    }
#else
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&moduleStem), &info) != 0 && info.dli_fname != nullptr) { path = info.dli_fname; }
#endif
    const std::size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos) { path.erase(0, slash + 1); }
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) { path.erase(dot); }
    return path.empty() ? std::string("fz1") : path;
}

int envNumber(const char* name, int fallback) {
#if defined(_WIN32)
    char buf[32];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) { return fallback; }
    return std::atoi(buf);
#else
    const char* s = std::getenv(name);
    return s != nullptr ? std::atoi(s) : fallback;
#endif
}

std::string envText(const char* name) {
#if defined(_WIN32)
    char buf[1024];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    return n == 0 || n >= sizeof(buf) ? std::string() : std::string(buf, n);
#else
    const char* s = std::getenv(name);
    return s != nullptr ? std::string(s) : std::string();
#endif
}

int g_instance = 0;

// --- the audio text decoder with a sound output ------------------------------------------------
void* audioCreate(uint32_t) { return &g_instance; }
void audioProcess(void*, const float*, size_t) {}
int32_t audioPollText(void*, char*, size_t) { return 0; }
void audioDestroy(void*) {}
int32_t outPull(void*, float*, size_t) { return 0; }
int32_t outActive(void*) { return 0; }

const CascadeDecoderApi kAudioDecoder = {
    static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 48000u, &audioCreate, &audioProcess, &audioPollText, &audioDestroy,
};
const CascadeAudioOutApi kAudioOut = {
    static_cast<uint32_t>(sizeof(CascadeAudioOutApi)), 48000u, 1u, &outPull, &outActive,
};

// --- the slow I/Q decoder ----------------------------------------------------------------------
struct Iq {
    double rate;
    int dutyPc;
};

void* iqCreate(double rateHz, double) {
    static Iq iq;
    iq.rate = rateHz;
    iq.dutyPc = envNumber("FZ1_IQ_DUTY_PC", 0);
    return &iq;
}

void iqProcess(void* handle, const float*, size_t frames) {
    const Iq* iq = static_cast<const Iq*>(handle);
    if (iq == nullptr || iq->rate <= 0.0 || iq->dutyPc <= 0) { return; }
    const auto budget = std::chrono::duration<double>(static_cast<double>(frames) / iq->rate * iq->dutyPc / 100.0);
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(budget);
    while (std::chrono::steady_clock::now() < end) {}
}

int32_t iqPollText(void*, char*, size_t) { return 0; }
void iqDestroy(void*) {}

const CascadeIqDecoderApi kIqDecoder = {
    static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), 0.0, 0.0, &iqCreate, &iqProcess, nullptr, &iqPollText, &iqDestroy,
};

// --- the descriptor -----------------------------------------------------------------------------
const CascadeCapabilityEntry kAudioCaps[] = {
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kAudioDecoder},
    {CASCADE_CAP_AUDIO_OUT, static_cast<uint32_t>(sizeof(CascadeAudioOutApi)), &kAudioOut},
};
const CascadeCapabilityEntry kIqCaps[] = {
    {CASCADE_CAP_IQ_DECODER, static_cast<uint32_t>(sizeof(CascadeIqDecoderApi)), &kIqDecoder},
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    static char name[96];
    static CascadePluginDesc desc;
    const std::string stem = moduleStem();
    const std::string log = envText("FZ1_QUERY_LOG");
    if (!log.empty()) {
        if (std::FILE* f = std::fopen(log.c_str(), "ab")) {
            std::fprintf(f, "%s\n", stem.c_str());
            std::fclose(f);
        }
    }
    if (stem.rfind("fz1-load-", 0) == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(envNumber("FZ1_LOAD_MS", 0))); }
    if (stem.rfind("fz1-fault-", 0) == 0) {
        volatile int* nowhere = nullptr;
        *nowhere = 1;
    }
    std::strncpy(name, stem.c_str(), sizeof(name) - 1);
    const bool iq = stem.rfind("fz1-iq-", 0) == 0;
    desc = {static_cast<uint32_t>(sizeof(CascadePluginDesc)),
            CASCADE_PLUGIN_ABI_VERSION,
            name,
            "1.0.0",
            "FoxSDR tests",
            "MIT",
            iq ? CASCADE_CAP_IQ_DECODER : (CASCADE_CAP_DECODER | CASCADE_CAP_AUDIO_OUT),
            iq ? 1u : 2u,
            iq ? kIqCaps : kAudioCaps};
    return &desc;
}
