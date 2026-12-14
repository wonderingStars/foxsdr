// THE DSP THREAD'S TIME WITH MANY I/Q DECODERS FITTED (0.99.118 fix lane A2; field groups 5A76C1 `ringdrop` and 25B7DE `audiolead`).
//
// Until 0.99.119 plugin I/Q decoders ran INLINE on the DSP thread (PluginRunner::processIq), so the thread's time per block was the sum of
// every awake decoder's process(). The field logs showed `plugin-iq` as the largest phase in 59 of 90 ringdrop bodies, with 32 plugins
// fitted. Each now runs on its own thread; a plugin that also takes audio or transmits stays inline, so PARTS 1 to 3 hold the inline path
// (workers switched off) and PART 4 measures the same loads with the workers on.
//
// PART 1 is the MEASUREMENT the fix was chosen from: N decoders fitted (0, 8, 16, 32), idle (dormant: no instance) and woken all at once, each
// decoder's process() costing a stated time per block, the runner's processIq timed against the block's budget (1024 frames at 2.4 MS/s =
// 426.7 us). The table is printed; the only assertions are the ones the design depends on: a dormant plugin costs the DSP thread nothing,
// and the cost of woken decoders is the sum of theirs.
//
// PART 2 is the fix: when the radio's ring is backlogged (the DSP thread is behind), the runner stops feeding the decoders past a share of the
// block's time, in rotation, and COUNTS what each did not get; with no backlog every decoder gets every block exactly as before.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "core/pipeline.hpp"
#include "core/plugin_api.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
using Clock = std::chrono::steady_clock;

constexpr double kRate = 2400000.0;
constexpr double kCentre = 100000000.0;
constexpr std::size_t kBlock = 1024;
constexpr double kBudgetUs = 1.0e6 * static_cast<double>(kBlock) / kRate;   // 426.7 us

// A decoder that costs `costUs` of the DSP thread's time per block, by spinning (what a real decoder does: arithmetic, not sleep).
struct Burn {
    double costUs = 0.0;
    std::size_t blocks = 0;
    std::size_t frames = 0;
    std::uint64_t hash = 1469598103934665603ull;   // FNV-1a over every sample the decoder was handed: "the decoder's input is what it always was"
};
Burn g_burn[64];
std::size_t g_next = 0;   // which g_burn slot the next created instance takes: reset with the slots, so slot i is the i-th decoder of the runner

void* burnCreate(double, double) {
    return &g_burn[g_next++ % 64];
}
void burnProcess(void* h, const float* iq, size_t frames) {
    Burn* b = static_cast<Burn*>(h);
    ++b->blocks;
    b->frames += frames;
    for (std::size_t k = 0; k < frames * 2; k += 97) {   // (every 97th float: enough to tell a shifted or missing block, cheap enough not to be the load)
        std::uint32_t bits;
        std::memcpy(&bits, &iq[k], sizeof(bits));
        b->hash = (b->hash ^ bits) * 1099511628211ull;
    }
    if (b->costUs <= 0.0) { return; }
    const auto until = Clock::now() + std::chrono::nanoseconds(static_cast<long long>(b->costUs * 1000.0));
    volatile double sink = 1.0;
    while (Clock::now() < until) { sink = sink * 1.0000001 + 1e-9; }
}
int32_t burnPoll(void*, char*, size_t) { return 0; }
void burnDestroy(void*) {}

CascadeIqDecoderApi makeApi() {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.requiredRateHz = 0.0;
    a.create = &burnCreate;
    a.process = &burnProcess;
    a.retune = nullptr;
    a.poll_text = &burnPoll;
    a.destroy = &burnDestroy;
    return a;
}

std::vector<LoadedPlugin> makePlugins(const CascadeIqDecoderApi* api, int n) {
    std::vector<LoadedPlugin> v;
    for (int i = 0; i < n; ++i) {
        LoadedPlugin p;
        p.loaded = true;
        p.name = "Fake " + std::to_string(i);
        p.version = "1.0.0";
        p.path = "C:/plugins/fake-" + std::to_string(i) + ".dll";
        p.iqDecoder = api;
        v.push_back(p);
    }
    return v;
}

struct Timing {
    double meanUs = 0.0, p99Us = 0.0, maxUs = 0.0;
};

// Times `blocks` calls of processIq, one block each, and returns the mean, the 99th percentile and the longest.
Timing timeBlocks(PluginRunner& r, int blocks, std::size_t backlog = 0, std::size_t ringCapacity = 0) {
    std::vector<float> iq(kBlock * 2, 0.1f);
    std::vector<double> us;
    int serial = 0;
    us.reserve(static_cast<std::size_t>(blocks));
    for (int i = 0; i < blocks; ++i) {
        iq[0] = static_cast<float>(++serial);   // (each block differs, so a missing or repeated block changes what a decoder was handed)
        const auto t0 = Clock::now();
        r.processIq(iq.data(), kBlock, backlog, ringCapacity);
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    }
    std::sort(us.begin(), us.end());
    Timing t;
    for (double v : us) { t.meanUs += v; }
    t.meanUs /= static_cast<double>(us.size());
    t.p99Us = us[us.size() * 99 / 100];
    t.maxUs = us.back();
    return t;
}

// The hash a decoder that was handed blocks 1..blocks of timeBlocks's stream, whole and in order, ends with.
std::uint64_t expectedHash(int blocks) {
    std::vector<float> iq(kBlock * 2, 0.1f);
    std::uint64_t h = Burn{}.hash;
    for (int s = 1; s <= blocks; ++s) {
        iq[0] = static_cast<float>(s);
        for (std::size_t k = 0; k < kBlock * 2; k += 97) {
            std::uint32_t bits;
            std::memcpy(&bits, &iq[k], sizeof(bits));
            h = (h ^ bits) * 1099511628211ull;
        }
    }
    return h;
}

std::vector<std::string> dormantKeys(int n) {
    std::vector<std::string> k;
    for (int i = 0; i < n; ++i) { k.push_back("fake-" + std::to_string(i)); }
    return k;
}

}  // namespace

int main() {
    const CascadeIqDecoderApi api = makeApi();
    PluginRunner::setIqWorkersEnabledForTest(false);   // parts 1 to 3: the inline path

    // ===== PART 1: THE MEASUREMENT ==========================================================================================
    std::printf("block budget %.1f us (%zu frames at %.1f MS/s)\n", kBudgetUs, kBlock, kRate / 1e6);
    std::printf("%-26s %4s %10s %10s %10s %10s\n", "case", "N", "mean us", "p99 us", "max us", "% budget");
    const double costs[] = {4.0, 25.0};   // per decoder per block: a light one (the 26-plugin field case averages about 4 us), a middling one
    for (int n : {0, 8, 16, 32}) {
        const std::vector<LoadedPlugin> plugins = makePlugins(&api, n);
        // IDLE: every plugin dormant (the AUTO state of a plugin nothing is using).
        {
            g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }   // (even if one were fed it would cost this much)
            PluginRunner r;
            r.setDormant(dormantKeys(n));
            r.rebuild(plugins, 48000.0, kRate, kCentre);
            const Timing t = timeBlocks(r, 2000);
            std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "idle (dormant)", n, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
            std::size_t fed = 0;
            for (const Burn& b : g_burn) { fed += b.blocks; }
            CHECK(fed == 0u);                  // a plugin that is not running is handed nothing...
            CHECK(t.meanUs < 20.0);            // ...and costs the DSP thread next to nothing per block, however many are fitted
        }
        for (double cost : costs) {
            g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = cost; }
            PluginRunner r;
            r.rebuild(plugins, 48000.0, kRate, kCentre);   // all woken at once
            const Timing t = timeBlocks(r, 2000);
            char label[48];
            std::snprintf(label, sizeof(label), "woken, %.0f us each", cost);
            std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", label, n, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
            if (n >= 8) { CHECK(t.meanUs >= 0.9 * cost * n); }   // the cost is the SUM of the decoders'
        }
    }
    // One heavy decoder (a DAB or IBOC class decoder: field `cost_us=3983` for five of them against a 427 us budget).
    {
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }
        PluginRunner r;
        r.rebuild(makePlugins(&api, 5), 48000.0, kRate, kCentre);
        const Timing t = timeBlocks(r, 300);
        std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "woken, 800 us each (heavy)", 5, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
    }

    // ===== PART 2: THE FIX ==================================================================================================
    const std::size_t kRing = 1u << 20;            // a ring the size the pipeline gives (capacity only matters as the ratio)
    const std::size_t kBehind = kRing * 6 / 10;    // backlogged past kShedBacklogPercent
    const int kBlocks = 2000;
    const auto sumFrames = [] {
        std::size_t f = 0;
        for (const Burn& b : g_burn) { f += b.frames; }
        return f;
    };
    std::printf("--- part 2: the ring backlogged to 60%% (shedding on) ---\n");

    // A. NO BACKLOG: every decoder is handed every block, exactly as before.
    {
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 25.0; }
        PluginRunner r;
        r.rebuild(makePlugins(&api, 16), 48000.0, kRate, kCentre);
        const Timing t = timeBlocks(r, kBlocks, /*backlog*/ kRing / 10, kRing);
        std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "16 x 25 us, ring 10%", 16, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
        CHECK(sumFrames() == 16u * kBlocks * kBlock);
        CHECK(r.iqShedFrames() == 0u);
        // EVERY DECODER WAS HANDED THE SAME STREAM, block for block: the hashes of what they received agree, and equal an independent replay of the stream.
        bool same = g_burn[0].hash == expectedHash(kBlocks);   // (the hash an independent replay of the stream gives)
        for (int i = 1; i < 16; ++i) { same = same && g_burn[i].hash == g_burn[0].hash; }
        CHECK(same);
    }

    // B. THE FAULT: five heavy decoders (800 us each, a block is 427 us) and a backlogged ring.
    {
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }
        PluginRunner r;
        r.rebuild(makePlugins(&api, 5), 48000.0, kRate, kCentre);
        const Timing t = timeBlocks(r, kBlocks, kBehind, kRing);
        std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "5 x 800 us, shedding", 5, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
        // The DSP thread's time per block is back inside its budget (the decoders spend a quarter of real time, not 940% of it)...
        CHECK(t.meanUs < 0.5 * kBudgetUs);
        // ...nothing was dropped silently: every frame a decoder was due is either handed to it or counted as shed...
        CHECK(r.iqShedFrames() > 0u);
        CHECK(sumFrames() + r.iqShedFrames() == 5u * kBlocks * kBlock);
        // ...and every decoder still ran (the rotation gives each its turn).
        std::size_t starved = 0;
        for (int i = 0; i < 5; ++i) { if (g_burn[i].blocks == 0) { ++starved; } }
        CHECK(starved == 0u);
        // THE LOG SAYS SO, by decoder name and milliseconds of stream.
        r.pollAudioDiagnostics();
        int lines = 0;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("iq-shed: Fake ") != std::string::npos && line.find(" ms of the stream") != std::string::npos) { ++lines; }
        }
        CHECK(lines >= 1);
    }

    // B2. THE BREAK-IT: the same, with the shedding switched off, is the fault - the block takes the sum of the decoders' time.
    {
        PluginRunner::setShedEnabledForTest(false);
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }
        PluginRunner r;
        r.rebuild(makePlugins(&api, 5), 48000.0, kRate, kCentre);
        const Timing t = timeBlocks(r, 200, kBehind, kRing);
        std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "5 x 800 us, shedding OFF", 5, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
        CHECK(t.meanUs > 4.0 * kBudgetUs);
        CHECK(r.iqShedFrames() == 0u);
        PluginRunner::setShedEnabledForTest(true);
    }

    // C. MANY LIGHT DECODERS (the 26-plugin field case, here 32 x 25 us = 800 us against a 427 us block).
    {
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 25.0; }
        PluginRunner r;
        r.rebuild(makePlugins(&api, 32), 48000.0, kRate, kCentre);
        const Timing t = timeBlocks(r, kBlocks, kBehind, kRing);
        std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%%\n", "32 x 25 us, shedding", 32, t.meanUs, t.p99Us, t.maxUs, 100.0 * t.meanUs / kBudgetUs);
        CHECK(t.meanUs < 0.5 * kBudgetUs);
        CHECK(sumFrames() + r.iqShedFrames() == 32u * kBlocks * kBlock);
        std::size_t starved = 0;
        for (int i = 0; i < 32; ++i) { if (g_burn[i].blocks == 0) { ++starved; } }
        CHECK(starved == 0u);
        // THE BACKLOG CLEARS: from then on every decoder is handed every block again.
        const std::size_t before = g_burn[0].blocks, beforeLast = g_burn[31].blocks;
        (void)timeBlocks(r, 50, /*backlog*/ 0, kRing);
        CHECK(g_burn[0].blocks == before + 50u);
        CHECK(g_burn[31].blocks == beforeLast + 50u);
    }

    // D. THE LOG LINE'S FIGURES: per plugin id, milliseconds, the largest first, three at most; empty once taken.
    {
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 20.0; }
        g_burn[3].costUs = 120.0;
        PluginRunner r;
        r.rebuild(makePlugins(&api, 6), 48000.0, kRate, kCentre);
        (void)timeBlocks(r, 400);
        const std::string text = r.takeIqCostText(3);
        std::printf("plugin_ms=%s\n", text.c_str());
        CHECK(text.rfind("fake-3:", 0) == 0);                          // the heaviest first, by plugin id (no version, no path)
        CHECK(std::count(text.begin(), text.end(), ',') == 2);         // three of the six
        CHECK(text.find("C:") == std::string::npos && text.find(".dll") == std::string::npos);
        CHECK(r.takeIqCostText(3).empty());                            // the totals start again
    }

    // ===== PART 3: THE REAL PIPELINE ========================================================================================
    // The fault end to end: a real Pipeline (its real source thread, ring and DSP thread; the built-in generator at 2.4 MS/s, blocks of 1024) with
    // five heavy decoders awake. Inline and unshed the DSP thread needs about ten times the real time it has, so the ring overflows and the RADIO's
    // samples are lost; shed, the decoders are the ones that go short and the ring does not overflow.
    {
        const auto run = [&](bool shed, double* lostShare, std::uint64_t* shedFrames) {
            PluginRunner::setShedEnabledForTest(shed);
            g_next = 0;
            for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }
            cascade::core::Pipeline::Config cfg;
            cfg.sampleRateHz = kRate;
            cfg.fftSize = static_cast<int>(kBlock);
            cfg.audioEnabled = false;
            cascade::core::Pipeline p(cfg);
            PluginRunner r;
            r.rebuild(makePlugins(&api, 5), cascade::core::Pipeline::kAudioRateHz, kRate, kCentre);
            p.setPluginRunner(&r);
            p.start();
            std::this_thread::sleep_for(std::chrono::seconds(1));   // (the first second is start-up: the ring fills before the DSP thread is steady)
            const std::uint64_t drop0 = p.ringDroppedSamples(), read0 = p.sourceSamplesRead();
            std::this_thread::sleep_for(std::chrono::seconds(4));
            const std::uint64_t dropped = p.ringDroppedSamples() - drop0, read = p.sourceSamplesRead() - read0;
            p.setPluginRunner(nullptr);
            p.stop();
            *lostShare = read == 0 ? 1.0 : static_cast<double>(dropped) / static_cast<double>(read);
            *shedFrames = r.iqShedFrames();
            r.clear();
            PluginRunner::setShedEnabledForTest(true);
        };
        double lostOn = 0.0, lostOff = 0.0;
        std::uint64_t shedOn = 0, shedOff = 0;
        run(true, &lostOn, &shedOn);
        run(false, &lostOff, &shedOff);
        std::printf("pipeline, 5 x 800 us decoders at 2.4 MS/s: radio samples lost %.2f%% with shedding, %.2f%% without (decoder frames shed: %llu / %llu)\n",
                    100.0 * lostOn, 100.0 * lostOff, static_cast<unsigned long long>(shedOn), static_cast<unsigned long long>(shedOff));
        CHECK(lostOff > 0.20);            // the fault: most of the radio's samples are lost
        CHECK(lostOn < 0.01);             // the fix: under 1%
        CHECK(shedOn > 0u);               // and it is the decoders that went short, counted
        CHECK(shedOff == 0u);
    }

    // ===== PART 4: THE SAME LOADS WITH THE DECODERS ON THEIR OWN THREADS (0.99.119) ==========================================
    // Blocks handed over at the radio's pace. The DSP thread's time per block is the cost of queueing them, not of decoding them.
    PluginRunner::setIqWorkersEnabledForTest(true);
    std::printf("--- part 4: decoders on their own threads ---\n");
    {
        struct Load { int n; double costUs; };
        const Load loads[] = {{8, 25.0}, {16, 25.0}, {32, 25.0}, {5, 800.0}};
        constexpr int kPaced = 2000;
        for (const Load& l : loads) {
            g_next = 0;
            for (Burn& b : g_burn) { b = Burn{}; b.costUs = l.costUs; }
            PluginRunner r;
            r.rebuild(makePlugins(&api, l.n), 48000.0, kRate, kCentre);
            std::vector<float> iq(kBlock * 2, 0.1f);
            std::vector<double> us;
            us.reserve(kPaced);
            const auto start = Clock::now();
            for (int i = 0; i < kPaced; ++i) {
                const auto due = start + std::chrono::nanoseconds(static_cast<long long>(1000.0 * kBudgetUs * i));
                while (Clock::now() < due) {}
                const auto t0 = Clock::now();
                r.processIq(iq.data(), kBlock, 0, 0);
                us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
            }
            CHECK(r.settleIqWorkersForTest(20000));
            const std::uint64_t shed = r.iqShedFrames();
            r.clear();   // (the threads are joined: what each decoder was handed can be read)
            std::sort(us.begin(), us.end());
            double mean = 0.0;
            for (double v : us) { mean += v; }
            mean /= static_cast<double>(us.size());
            const double median = us[us.size() / 2];
            char label[48];
            std::snprintf(label, sizeof(label), "%d x %.0f us, own threads", l.n, l.costUs);
            std::printf("%-26s %4d %10.2f %10.2f %10.2f %9.1f%% (median %.2f us)\n", label, l.n, mean, us[us.size() * 99 / 100], us.back(),
                        100.0 * mean / kBudgetUs, median);
            CHECK(median < 0.25 * kBudgetUs);   // inline these loads take 47%, 94%, 187% and 937% of the block's time
            std::size_t fed = 0;
            for (int i = 0; i < l.n; ++i) { fed += g_burn[i].frames; }
            CHECK(fed + shed == static_cast<std::size_t>(l.n) * kPaced * kBlock);   // handed over or counted, never lost unsaid
        }
    }
    // The real pipeline again, the backlog shedding off: the radio's samples are kept because the decoding is not on its thread.
    {
        PluginRunner::setShedEnabledForTest(false);
        g_next = 0;
        for (Burn& b : g_burn) { b = Burn{}; b.costUs = 800.0; }
        cascade::core::Pipeline::Config cfg;
        cfg.sampleRateHz = kRate;
        cfg.fftSize = static_cast<int>(kBlock);
        cfg.audioEnabled = false;
        cascade::core::Pipeline p(cfg);
        PluginRunner r;
        r.rebuild(makePlugins(&api, 5), cascade::core::Pipeline::kAudioRateHz, kRate, kCentre);
        p.setPluginRunner(&r);
        p.start();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        const std::uint64_t drop0 = p.ringDroppedSamples(), read0 = p.sourceSamplesRead();
        std::this_thread::sleep_for(std::chrono::seconds(4));
        const std::uint64_t dropped = p.ringDroppedSamples() - drop0, read = p.sourceSamplesRead() - read0;
        p.setPluginRunner(nullptr);
        p.stop();
        const std::uint64_t shed = r.iqShedFrames();
        r.clear();
        PluginRunner::setShedEnabledForTest(true);
        const double lost = read == 0 ? 1.0 : static_cast<double>(dropped) / static_cast<double>(read);
        std::printf("pipeline, 5 x 800 us decoders on their own threads, shedding off: radio samples lost %.2f%% (decoder frames left out: %llu)\n",
                    100.0 * lost, static_cast<unsigned long long>(shed));
        CHECK(lost < 0.01);
        CHECK(shed > 0u);
    }

    return testSummary("test_plugin_iq_load");
}
