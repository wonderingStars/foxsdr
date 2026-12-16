// test_plugin_publish_wait.cpp - THE ENGINE'S PUBLISH READS NEVER WAIT ON A PLUGIN'S OWN SLOW CALL, AND SAY SO WHEN THEY GO WITHOUT THE LOCK (lane RT1).
//
// Two freeze groups sit in the control pass's publish step (0.99.117: the RTTY decoder plugin and "publish"; 0.99.118: PluginRunner::lockForPublish).
// The runner's lock is held on the DSP thread across every module's process(), so a read that waits for it waits for a plugin. Lane E28 (0.99.118)
// bounded each publish read to kPublishWait; the 0.99.118 report still shows the control thread inside that bounded wait for seconds, with no CPU of its own
// ("the publish step took 1155 ms, of which it ran 0 ms", six times in an hour), because the wait YIELDED the thread and a yielded thread on a loaded two-processor
// PC is not run again until every other ready thread has had its turn. And each pass made five or six reads, each starting a wait of its own.
//
// What is held here, with a stand-in decoder whose process() is slow in exactly the call the DSP thread is in:
//   A  A STUCK PLUGIN, ONE PASS OF READS (feed, audio path, playing plugin, tx bits, cost text; the status rows too when they have moved): every read answers, from the last state, in
//      well under the plugin's own time; the pass waits for the lock ONCE and the other reads of that pass go without waiting; every read that went without
//      the lock is counted (publishSkipped), every read that waited is counted (publishWaits).
//   B  THE LOCK COMES BACK: the next read takes it, is fresh, and is not counted as skipped; a later stuck plugin is waited for once again.
//   C  A SATURATED DSP THREAD (process() takes 250 us, one block after another): every answer is whole and correct, and a pass of reads stays short.
//   D  A LOADED PC: with more busy threads than processors, a pass of reads against a stuck plugin does not wait for them (the yield did).
//   F  THE SKIPPED READS ARE WRITTEN TO THE LOG, with who held the lock.
//   E  WITH THE LOCK FREE THE ANSWERS ARE THE PLAIN READERS' AND NOTHING IS COUNTED.
//
// No window, no sound, no radio, no real plugin.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "core/plugin_host_data.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
using Clock = std::chrono::steady_clock;

std::atomic<bool> g_stuck{false};      // process() does not return while this is set
std::atomic<int> g_inside{0};          // process() calls that have begun
std::atomic<int> g_busyUs{0};          // process() computes for this long, when it is not stuck

void* create(std::uint32_t) {
    static int instance = 0;
    return &instance;
}
void process(void*, const float*, std::size_t) {
    g_inside.fetch_add(1);
    while (g_stuck.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    const int us = g_busyUs.load();
    if (us > 0) {
        const auto until = Clock::now() + std::chrono::microseconds(us);
        while (Clock::now() < until) {}
    }
}
std::int32_t poll(void*, char*, std::size_t) { return 0; }
void destroy(void*) {}
const CascadeDecoderApi kApi = {static_cast<std::uint32_t>(sizeof(CascadeDecoderApi)), 0u, &create, &process, &poll, &destroy};

LoadedPlugin plugin() {
    LoadedPlugin p;
    p.loaded = true;
    p.name = "Stand-in decoder";
    p.path = "stand-in-decoder-1.0.0-abi3-win-x64.dll";   // (the key a path-less record has is empty, and a read of an empty key takes no lock)
    p.version = "1.0.0";
    p.decoder = &kApi;
    return p;
}

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// ONE PASS OF THE ENGINE'S PUBLISH READS, in the order and number the control pass makes them (engine.cpp fillPublishedState, publishReceiverState, the list
// fingerprint, the dsp minute's cost text). Returns what they answered.
struct Answers {
    std::size_t active = 0;
    std::vector<std::string> feeding;
    std::uint64_t gaps = 0, gapFrames = 0;
    char playing[64] = {};
    bool playingFlag = false;
    std::string playingPlugin;
    std::uint32_t txBits = 0;
    std::uint64_t statusGen = 0;
    std::size_t rows = 0;
};
Answers onePass(PluginRunner& r, const std::string& key) {
    Answers a;
    r.publishFeedSnapshot(a.active, a.feeding);
    a.playingFlag = r.publishAudioPathSnapshot(a.gaps, a.gapFrames, a.playing, sizeof(a.playing));
    a.playingPlugin = r.publishPlayingPlugin();
    a.txBits = r.publishTxBits(key);
    a.statusGen = r.publishStatusGeneration();
    a.rows = r.publishStatus().size();
    (void)r.takeIqCostText(4);
    return a;
}
// The reads of a pass that take the lock: publishFeedSnapshot, publishAudioPathSnapshot, publishPlayingPlugin, publishTxBits and takeIqCostText. (publishStatusGeneration
// and publishStatus read it only when the rows have moved, which a settled pass has not.)
constexpr int kReadsPerPass = 5;

// The DSP thread, as a thread of its own: it takes the runner's lock for each block it feeds.
struct Dsp {
    PluginRunner& runner;
    std::atomic<bool> stop{false};
    std::thread t;
    explicit Dsp(PluginRunner& r, bool oneBlock) : runner(r) {
        t = std::thread([this, oneBlock] {
            std::vector<float> audio(256, 0.0f);
            do { runner.processAudio(audio.data(), audio.size()); } while (!oneBlock && !stop.load());
        });
    }
    ~Dsp() {
        stop.store(true);
        if (t.joinable()) { t.join(); }
    }
};

bool waitInside(int atLeast, int ms) {
    const auto until = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < until) {
        if (g_inside.load() >= atLeast) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return g_inside.load() >= atLeast;
}

}  // namespace

int main() {
    // These checks need a decoder called inline, on the thread that holds the runner's lock: since 0.99.122 audio decoders have threads of their
    // own, so those are switched off here. A plug-in that transmits, or is also in the audio chain, is still called this way.
    cascade::core::PluginRunner::setIqWorkersEnabledForTest(false);
    const LoadedPlugin p = plugin();
    const std::string key = cascade::core::pluginKey(p);

    // -----------------------------------------------------------------------------------------------------------------
    // E: the lock free: the plain answers, nothing counted.
    {
        PluginRunner r;
        r.rebuild(std::vector<LoadedPlugin>{p}, 48000.0, 2.4e6, 100.0e6);
        CHECK(r.activeCount() == 1u);
        const Answers a = onePass(r, key);
        std::size_t plainActive = 0;
        std::vector<std::string> plainKeys;
        r.feedSnapshot(plainActive, plainKeys);
        std::printf("E: lock free: fed %zu (plain %zu), rows %zu, skipped %llu, waits %llu\n", a.active, plainActive, a.rows,
                    static_cast<unsigned long long>(r.publishSkipped()), static_cast<unsigned long long>(r.publishWaits()));
        CHECK(a.active == plainActive && a.feeding == plainKeys);
        CHECK(r.publishSkipped() == 0u && r.publishWaits() == 0u);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // A and B: the DSP thread is inside a plugin that does not return.
    {
        PluginRunner r;
        r.rebuild(std::vector<LoadedPlugin>{p}, 48000.0, 2.4e6, 100.0e6);
        const Answers before = onePass(r, key);   // what the last good read left
        CHECK(before.active == 1u);
        g_inside.store(0);
        g_busyUs.store(0);
        g_stuck.store(true);
        {
            Dsp dsp(r, /*oneBlock=*/true);
            CHECK(waitInside(1, 5000));
            const std::uint64_t skip0 = r.publishSkipped();
            const std::uint64_t wait0 = r.publishWaits();
            const auto t0 = Clock::now();
            const Answers during = onePass(r, key);
            const double passMs = msSince(t0);
            const std::uint64_t skipped = r.publishSkipped() - skip0;
            const std::uint64_t waits = r.publishWaits() - wait0;
            std::printf("A: stuck plugin, one pass of %d reads: %.2f ms, %llu skipped, %llu waited\n", kReadsPerPass, passMs,
                        static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(waits));
            CHECK(passMs < 100.0);
            CHECK(during.active == before.active && during.feeding == before.feeding && during.rows == before.rows);   // the last good state
            CHECK(skipped == static_cast<std::uint64_t>(kReadsPerPass));   // every read went without the lock, and each is counted
            CHECK(waits == 1u);                                           // ...and only the first of them waited for it

            // A second pass, still stuck: no wait at all (the lock was found held a moment ago), every read still counted.
            const std::uint64_t skip1 = r.publishSkipped();
            const std::uint64_t wait1 = r.publishWaits();
            const auto t1 = Clock::now();
            (void)onePass(r, key);
            const double pass2Ms = msSince(t1);
            std::printf("A: second pass: %.2f ms, %llu skipped, %llu waited\n", pass2Ms, static_cast<unsigned long long>(r.publishSkipped() - skip1),
                        static_cast<unsigned long long>(r.publishWaits() - wait1));
            CHECK(r.publishSkipped() - skip1 == static_cast<std::uint64_t>(kReadsPerPass));
            CHECK(r.publishWaits() - wait1 == 0u);
            CHECK(pass2Ms < 100.0);

            // B: the plugin returns (the stand-in leaves its block, the DSP thread ends, the lock is free).
            g_stuck.store(false);
        }
        // (the DSP thread has finished its one block: the lock is free)
        const std::uint64_t skipAfter = r.publishSkipped();
        const std::uint64_t waitAfter = r.publishWaits();
        const Answers fresh = onePass(r, key);
        std::printf("B: lock back: fed %zu, skipped %llu more, waited %llu more\n", fresh.active,
                    static_cast<unsigned long long>(r.publishSkipped() - skipAfter), static_cast<unsigned long long>(r.publishWaits() - waitAfter));
        CHECK(fresh.active == 1u);
        CHECK(r.publishSkipped() == skipAfter && r.publishWaits() == waitAfter);

        // ...and a plugin that sticks again is waited for once again (the memory of the old miss does not outlive the lock coming back).
        g_inside.store(0);
        g_stuck.store(true);
        {
            Dsp dsp(r, /*oneBlock=*/true);
            CHECK(waitInside(1, 5000));
            const std::uint64_t wait2 = r.publishWaits();
            (void)onePass(r, key);
            std::printf("B: stuck again: %llu waited\n", static_cast<unsigned long long>(r.publishWaits() - wait2));
            CHECK(r.publishWaits() - wait2 == 1u);
            g_stuck.store(false);
        }
    }

    // -----------------------------------------------------------------------------------------------------------------
    // C: a saturated DSP thread: block after block, each 250 us inside the plugin.
    {
        PluginRunner r;
        r.rebuild(std::vector<LoadedPlugin>{p}, 48000.0, 2.4e6, 100.0e6);
        g_stuck.store(false);
        g_busyUs.store(250);
        (void)onePass(r, key);   // the first good read, before the DSP thread starts: what a read that cannot get the lock answers with
        double worstMs = 0.0;
        bool whole = true;
        {
            Dsp dsp(r, /*oneBlock=*/false);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            for (int i = 0; i < 150; ++i) {
                const auto t0 = Clock::now();
                const Answers a = onePass(r, key);
                worstMs = std::max(worstMs, msSince(t0));
                whole = whole && a.active == 1u && a.feeding.size() == 1u && a.rows == 1u;
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
        g_busyUs.store(0);
        std::printf("C: saturated DSP, 150 passes: worst pass %.2f ms, %llu reads without the lock, %llu waited\n", worstMs,
                    static_cast<unsigned long long>(r.publishSkipped()), static_cast<unsigned long long>(r.publishWaits()));
        CHECK(whole);
        CHECK(worstMs < 250.0);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // D: a loaded PC: more busy threads than processors, and a plugin that does not return.
    {
        PluginRunner r;
        r.rebuild(std::vector<LoadedPlugin>{p}, 48000.0, 2.4e6, 100.0e6);
        unsigned hogs = std::thread::hardware_concurrency();
        if (hogs == 0) { hogs = 4; }
        hogs = std::min(std::max(hogs, 2u) + 2u, 24u);
        std::atomic<bool> hogStop{false};
        std::vector<std::thread> hog;
        for (unsigned i = 0; i < hogs; ++i) {
            hog.emplace_back([&hogStop] {
                volatile std::uint64_t x = 0;
                while (!hogStop.load(std::memory_order_relaxed)) { x = x + 1; }
            });
        }
        g_inside.store(0);
        g_stuck.store(true);
        std::vector<double> passes;
        {
            Dsp dsp(r, /*oneBlock=*/true);
            CHECK(waitInside(1, 10000));
            for (int i = 0; i < 40; ++i) {
                const auto t0 = Clock::now();
                (void)onePass(r, key);
                passes.push_back(msSince(t0));
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            g_stuck.store(false);
        }
        hogStop.store(true);
        for (std::thread& t : hog) { t.join(); }
        std::sort(passes.begin(), passes.end());
        std::printf("D: %u busy threads, plugin stuck, 40 passes: median %.2f ms, worst %.2f ms, %llu reads without the lock, %llu waited\n", hogs,
                    passes[passes.size() / 2], passes.back(), static_cast<unsigned long long>(r.publishSkipped()),
                    static_cast<unsigned long long>(r.publishWaits()));
        CHECK(passes[passes.size() / 2] < 20.0);
    }

    // -----------------------------------------------------------------------------------------------------------------
    // F: THE SKIPPED READS ARE WRITTEN TO THE LOG - a count, who held the lock (the role of its thread and the site, which are fixed words) and for how long.
    {
        PluginRunner r;
        r.rebuild(std::vector<LoadedPlugin>{p}, 48000.0, 2.4e6, 100.0e6);
        r.setPublishLogEveryForTest(std::chrono::milliseconds(10));
        g_inside.store(0);
        g_stuck.store(true);
        {
            Dsp dsp(r, /*oneBlock=*/true);
            CHECK(waitInside(1, 5000));
            (void)onePass(r, key);   // the first miss starts the interval
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            (void)onePass(r, key);   // a later one ends it and writes the line
            g_stuck.store(false);
        }
        std::string line;
        for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (l.find("publish read(s) of the plugin runner went without its lock") != std::string::npos) { line = l; }
        }
        std::printf("F: log line: %s\n", line.c_str());
        CHECK(!line.empty());
        CHECK(line.find("process-audio") != std::string::npos);   // the site the DSP thread took the lock at
        CHECK(line.find(" ms)") != std::string::npos);
    }

    return testSummary("test_plugin_publish_wait");
}
