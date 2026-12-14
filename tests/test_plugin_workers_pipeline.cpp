// A SLOW I/Q DECODER MUST NOT COST THE RADIO ITS SAMPLES (0.99.119 fix lane J1B).
//
// A real Pipeline (its real source thread, ring and DSP thread; the built-in generator at 2.4 MS/s, blocks of 1024 = 426.7 us) with one
// decoder whose process() sleeps 20 ms a block, 47 times the time there is, and one decoder that returns at once.
//
// Run inline on the DSP thread (every build before this one) the ring overflows and the RADIO's samples are lost. With each plugin on
// its own thread the DSP thread only copies the block: the ring drops nothing, the slow decoder is the one that goes short, what it was
// not handed is counted (iqShedFrames, the `iq-shed` log line) and the fast decoder is not affected.
//
// The shedding of 0.99.118 is switched off here so that what holds the ring is the worker thread and nothing else. This file uses only
// what existed before the change, so it builds against the unfixed code and fails there for the stated reason.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "core/pipeline.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::Pipeline;
using cascade::core::PluginRunner;

constexpr double kRate = 2400000.0;
constexpr double kCentre = 100000000.0;
constexpr std::size_t kBlock = 1024;

struct Decoder {
    int sleepMs = 0;
    std::atomic<std::uint64_t> frames{0};
};
Decoder g_slow;
Decoder g_fast;

void* slowCreate(double, double) { return &g_slow; }
void* fastCreate(double, double) { return &g_fast; }
void process(void* h, const float*, size_t frames) {
    Decoder* d = static_cast<Decoder*>(h);
    d->frames.fetch_add(frames, std::memory_order_relaxed);
    if (d->sleepMs > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(d->sleepMs)); }
}
int32_t pollText(void*, char*, size_t) { return 0; }
void destroy(void*) {}

CascadeIqDecoderApi makeApi(void* (*create)(double, double)) {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.create = create;
    a.process = &process;
    a.poll_text = &pollText;
    a.destroy = &destroy;
    return a;
}

LoadedPlugin makePlugin(const char* name, const char* file, const CascadeIqDecoderApi* api) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.path = std::string("C:/plugins/") + file;
    p.iqDecoder = api;
    return p;
}

}  // namespace

int main() {
    PluginRunner::setShedEnabledForTest(false);
    const CascadeIqDecoderApi slow = makeApi(&slowCreate);
    const CascadeIqDecoderApi fast = makeApi(&fastCreate);
    g_slow.sleepMs = 20;

    Pipeline::Config cfg;
    cfg.sampleRateHz = kRate;
    cfg.fftSize = static_cast<int>(kBlock);
    cfg.audioEnabled = false;
    Pipeline p(cfg);
    PluginRunner r;
    r.rebuild({makePlugin("Slow", "workers-slow.dll", &slow), makePlugin("Fast", "workers-fast.dll", &fast)}, Pipeline::kAudioRateHz, kRate, kCentre);
    p.setPluginRunner(&r);
    p.start();
    std::this_thread::sleep_for(std::chrono::seconds(1));   // (start-up)
    const std::uint64_t drop0 = p.ringDroppedSamples();
    const std::uint64_t read0 = p.sourceSamplesRead();
    const std::uint64_t shed0 = r.iqShedFrames();
    const std::uint64_t slow0 = g_slow.frames.load();
    const std::uint64_t fast0 = g_fast.frames.load();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const std::uint64_t dropped = p.ringDroppedSamples() - drop0;
    const std::uint64_t read = p.sourceSamplesRead() - read0;
    const std::uint64_t shed = r.iqShedFrames() - shed0;
    const std::uint64_t slowGot = g_slow.frames.load() - slow0;
    const std::uint64_t fastGot = g_fast.frames.load() - fast0;
    r.pollAudioDiagnostics();
    p.setPluginRunner(nullptr);
    p.stop();
    r.clear();

    std::printf("source %llu, ring dropped %llu, slow decoder got %llu and missed %llu, fast decoder got %llu\n",
                static_cast<unsigned long long>(read), static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(slowGot),
                static_cast<unsigned long long>(shed), static_cast<unsigned long long>(fastGot));
    CHECK(read > 0u);
    CHECK(dropped == 0u);                       // THE FAULT: the radio's samples were lost to a slow decoder
    CHECK(shed > 0u);                           // the slow decoder is the one that went short, and it is counted
    CHECK(fastGot * 100u >= read * 90u);        // the fast decoder kept the stream (90%: the two counts are read at different instants)
    bool slowNamed = false;
    bool fastNamed = false;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find("iq-shed: Slow ") != std::string::npos) { slowNamed = true; }
        if (line.find("iq-shed: Fast ") != std::string::npos) { fastNamed = true; }
    }
    CHECK(slowNamed);
    CHECK(!fastNamed);

    return testSummary("test_plugin_workers_pipeline");
}
