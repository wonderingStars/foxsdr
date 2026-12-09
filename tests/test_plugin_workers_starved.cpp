// THE DECODERS' THREADS ON A PC WHOSE EVERY CORE IS BUSY (0.99.120 fix lane DT2; the fault the real-radio run of 0.99.119's first build found).
//
// The decoders' threads of the first 0.99.119 build ran below the ordinary priority. On a PC with every core busy at the ordinary priority they were
// not scheduled for seconds at a time, and two things went wrong that 0.99.118 (decoders inline on the DSP thread) never did. From 0.99.120 the
// threads run at the ordinary priority (a decoder that is the PC's last choice is also handed less of the stream than it needs: see
// tests/test_plugin_workers_dab_case.cpp), and a PC held by something ABOVE the ordinary priority is answered by the starvation canary:
//
//   A  the watchdog judged the thread by the clock: a plugin call that needed a few milliseconds of processor time took ten seconds of the clock,
//      and a FREEZE REPORT was filed against the plugin.
//   B  a quit asked the thread to end and waited three seconds: a thread that was not scheduled could not reach its stop flag, was left behind,
//      and its plugin was SWITCHED OFF for the session.
//
// Here the busy PC is made on purpose: one thread per usable logical processor, at the ordinary priority, spinning (bounded: each case ends them
// itself and they stop at once if the test does). A decoder stand-in does a fixed amount of PROCESSOR work per block (calibrated first, so "150 ms"
// is 150 ms of a core, not of the clock).
//
//   1  the poll's arithmetic with the starvation a test adds (deterministic): a starvable thread is excused the time the PC starved it, a thread that
//      is not starvable is not, and the credit is capped
//   2  a stuck decoder on a PC that is NOT starved is still reported (the canary is on time, nothing is excused)
//   3  A: every core busy, decoder at work: no freeze report, nothing switched off, and it carries on when the load ends
//   4  B: every core busy, the quit: every thread joined, none left behind, the plugin NOT switched off
//   5  the quit of a decoder that really is stuck is still bounded and still switches that plugin off (and does not spend the starved extra)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/iq_decode_worker.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_runner.hpp"
#include "core/thread_beats.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::DecodeWorker;
using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
namespace fault = cascade::core::fault;
namespace beats = cascade::core::beats;
using Clock = std::chrono::steady_clock;

constexpr double kRate = 2400000.0;
constexpr double kCentre = 100000000.0;
constexpr std::size_t kBlock = 1024;

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// ---- the busy PC --------------------------------------------------------------------------------------------------------------------------
// The logical processors this PROCESS may run on (a lane's CPU cap is an affinity mask, and a spinning thread on a processor it may not use
// starves nothing).
unsigned usableCpus() {
#if defined(_WIN32)
    DWORD_PTR proc = 0;
    DWORD_PTR sys = 0;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc, &sys) != 0 && proc != 0) {
        unsigned n = 0;
        for (DWORD_PTR m = proc; m != 0; m >>= 1) { n += static_cast<unsigned>(m & 1u); }
        if (n != 0) { return n; }
    }
#endif
    const unsigned n = std::thread::hardware_concurrency();
    return n != 0 ? n : 4u;
}

class Burners {
public:
    explicit Burners(unsigned n) {
        for (unsigned i = 0; i < n; ++i) { threads_.emplace_back([this] { spin(); }); }
    }
    ~Burners() { end(); }
    Burners(const Burners&) = delete;
    Burners& operator=(const Burners&) = delete;
    void end() {
        stop_.store(true, std::memory_order_release);
        for (std::thread& t : threads_) {
            if (t.joinable()) { t.join(); }
        }
        threads_.clear();
    }

private:
    void spin() {
        double x = 1.0;
        while (!stop_.load(std::memory_order_relaxed)) {
            for (int i = 0; i < 20000; ++i) { x = x * 1.0000001 + 1e-9; }
            sink_.store(x, std::memory_order_relaxed);
        }
    }
    std::atomic<bool> stop_{false};
    std::atomic<double> sink_{0.0};
    std::vector<std::thread> threads_;
};

// A PC whose every processor is busy with other programs (the fault of the real-radio run): one spinning thread per usable processor at the
// ordinary priority, for as long as this object lives. The decoders' threads, at the ordinary priority too, get their share of the processors; the
// first 0.99.119 build's threads, below the ordinary priority, got none (that is what these cases were written to see).
class StarvedPc {
public:
    StarvedPc() : cpus_(usableCpus()), burners_(cpus_) {}
    StarvedPc(const StarvedPc&) = delete;
    StarvedPc& operator=(const StarvedPc&) = delete;
    unsigned processors() const { return cpus_; }
    void keep() {}   // (kept for the cases' loops)

private:
    unsigned cpus_;
    Burners burners_;
};

// ---- the decoder stand-in: so much PROCESSOR work per block ---------------------------------------------------------------------------------
struct Probe {
    std::atomic<std::uint64_t> workPerBlock{0};   // iterations of the spin; 0: none
    std::atomic<int> sleepMs{0};                  // process() takes this long of the CLOCK whatever the PC does (no processor work)
    std::atomic<bool> stuck{false};               // process() spins until this is cleared
    std::atomic<bool> inStuck{false};
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<int> destroyed{0};
    void reset() {
        workPerBlock = 0;
        sleepMs = 0;
        stuck = false;
        inStuck = false;
        blocks = 0;
        destroyed = 0;
    }
};
Probe g;
std::atomic<double> g_sink{0.0};

void spinWork(std::uint64_t iterations) {
    double x = 1.0;
    for (std::uint64_t i = 0; i < iterations; ++i) { x = x * 1.0000001 + 1e-9; }
    g_sink.store(x, std::memory_order_relaxed);
}

void* create(double, double) { return &g; }
void process(void*, const float*, size_t) {
    if (g.stuck.load(std::memory_order_acquire)) {
        g.inStuck = true;
        double x = 1.0;
        while (g.stuck.load(std::memory_order_acquire)) {
            for (int i = 0; i < 10000; ++i) { x = x * 1.0000001 + 1e-9; }
            g_sink.store(x, std::memory_order_relaxed);
        }
        g.inStuck = false;
    }
    spinWork(g.workPerBlock.load(std::memory_order_relaxed));
    if (g.sleepMs.load() > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(g.sleepMs.load())); }
    ++g.blocks;
}
void retune(void*, double) {}
int32_t pollText(void*, char*, size_t) { return 0; }
void destroy(void*) { ++g.destroyed; }

const CascadeIqDecoderApi kIq = [] {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.create = &create;
    a.process = &process;
    a.retune = &retune;
    a.poll_text = &pollText;
    a.destroy = &destroy;
    return a;
}();

LoadedPlugin plugin(const char* file) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = file;
    p.version = "1.0.0";
    p.path = std::string("C:/plugins/") + file + ".dll";
    p.iqDecoder = &kIq;
    return p;
}

std::vector<float> block() { return std::vector<float>(kBlock * 2, 0.25f); }
void feedOne(PluginRunner& r) {
    const std::vector<float> iq = block();
    r.processIq(iq.data(), kBlock);
}

// Iterations of spinWork() that take `ms` of one core when the PC is quiet.
std::uint64_t iterationsFor(double ms) {
    spinWork(200000);   // (warm)
    const auto t0 = Clock::now();
    spinWork(4000000);
    const double took = std::max(msSince(t0), 0.1);
    return static_cast<std::uint64_t>(4000000.0 * ms / took);
}

// ---- the watchdog's reader: what a hang watchdog's poll would file ---------------------------------------------------------------------------
class Poller {
public:
    Poller() : thread_([this] { run(); }) {}
    ~Poller() {
        stop_.store(true);
        thread_.join();
    }
    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;
    int decoderWedges() const { return wedges_.load(); }
    int decoderRecoveries() const { return recovered_.load(); }

private:
    void run() {
#if defined(_WIN32)
        (void)::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);   // above the busy PC's spinners: the watcher must be able to watch
#endif
        while (!stop_.load()) {
            const beats::PollResult p = beats::Registry::instance().poll();
            for (const beats::Finding& f : p.wedged) {
                if (f.name == "decoder") { ++wedges_; }
            }
            for (const beats::Finding& f : p.recovered) {
                if (f.name == "decoder") { ++recovered_; }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    std::atomic<bool> stop_{false};
    std::atomic<int> wedges_{0};
    std::atomic<int> recovered_{0};
    std::thread thread_;
};

struct FrozenClock {
    FrozenClock() { beats::Registry::instance().freezeClockForTest(true); }
    ~FrozenClock() { beats::Registry::instance().freezeClockForTest(false); }
    FrozenClock(const FrozenClock&) = delete;
    FrozenClock& operator=(const FrozenClock&) = delete;
};

// ---- 1. the poll's arithmetic ---------------------------------------------------------------------------------------------------------------
std::size_t wedgedNamed(beats::PollResult& p, const char* name) {
    std::size_t n = 0;
    for (const beats::Finding& f : p.wedged) { n += f.name == name ? 1u : 0u; }
    return n;
}

void testArithmetic() {
    auto& reg = beats::Registry::instance();
    beats::setStarvationDisabledForTest(true);   // (the canary's own reading is the PC's; the test adds what it means)
    const unsigned budget = beats::budgetMs(beats::Kind::Dsp);
    CHECK(beats::kThreadDecoder.starvable);
    CHECK(!beats::kThreadDsp.starvable);   // the DSP thread's own budget is the clock's: nothing is excused

    // a decoder that is silent for the budget on a PC that did not starve it is reported, to the millisecond
    {
        const FrozenClock frozen;
        beats::Registration r(beats::kThreadDecoder);
        r.beat("decode");
        reg.advanceClockForTest(budget - 1);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 0);
        reg.advanceClockForTest(1);
        p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 1);
    }
    // the same silence, of which the PC starved it for the whole of the budget and a little more: not reported; the part it was NOT starved for
    // counts, so the time it stays silent after the load ends is judged as ever
    {
        const FrozenClock frozen;
        beats::Registration r(beats::kThreadDecoder);
        r.beat("decode");
        beats::addStarvedForTest(budget + 3000);   // (the starvation began after the beat)
        reg.advanceClockForTest(budget + 3000);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 0);
        reg.advanceClockForTest(budget - 1);       // silent for a whole budget more, with the PC no longer starving it, less one
        p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 0);
        reg.advanceClockForTest(1);
        p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 1);
    }
    // a starvation that came BEFORE the beat is not this stall's
    {
        const FrozenClock frozen;
        beats::addStarvedForTest(60000);
        beats::Registration r(beats::kThreadDecoder);
        r.beat("decode");
        reg.advanceClockForTest(budget);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 1);
    }
    // a thread that is not marked starvable is excused nothing: the DSP thread's, the source's
    {
        const FrozenClock frozen;
        beats::Registration r(beats::kThreadDsp);
        r.beat("dsp");
        beats::addStarvedForTest(budget * 4);
        reg.advanceClockForTest(budget);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "dsp") == 1);
    }
    // the credit has a cap: a thread stuck while the PC is saturated for minutes is still reported, late
    {
        const FrozenClock frozen;
        beats::Registration r(beats::kThreadDecoder);
        r.beat("decode");
        beats::addStarvedForTest(10LL * 60 * 1000);
        reg.advanceClockForTest(10LL * 60 * 1000);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 1);
    }
    // a declared wait is not touched by any of it
    {
        const FrozenClock frozen;
        beats::Registration r(beats::kThreadDecoder);
        r.beat("decode");
        r.wait(beats::kWaitJob);
        beats::addStarvedForTest(5000);
        reg.advanceClockForTest(3600LL * 1000);
        beats::PollResult p = reg.poll();
        CHECK(wedgedNamed(p, "decoder") == 0);
    }
    beats::setStarvationDisabledForTest(false);
    CHECK(reg.size() == 0);
}

// ---- 2. a stuck decoder on a PC that is not starved is still reported ----------------------------------------------------------------------
void testStuckIsReported() {
    g.reset();
    auto& reg = beats::Registry::instance();
    reg.setBudgetOverrideForTest(beats::Kind::Dsp, 1500);
    const LoadedPlugin p = plugin("stuck_reported");
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    PluginRunner::setIqStopWaitMsForTest(400);
    PluginRunner::setIqStopStarvedExtraMsForTest(0);
    int wedges = 0;
    {
        Poller poller;
        PluginRunner r;
        r.rebuild({p}, 48000.0, kRate, kCentre);
        g.stuck = true;
        feedOne(r);
        for (int i = 0; i < 400 && !g.inStuck.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(g.inStuck.load());
        // the decoder burns a core inside process() and does not beat: on a PC that schedules it, that is a hang (seconds allowed for a loaded PC)
        for (int i = 0; i < 400 && poller.decoderWedges() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        wedges = poller.decoderWedges();
        g.stuck = false;
        for (int i = 0; i < 400 && g.inStuck.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        r.clear();
    }
    std::printf("stuck decoder on a PC the canary calls running: %d report(s); canary total %lld ms\n", wedges,
                static_cast<long long>(beats::starvedMs()));
    CHECK(wedges >= 1);
    CHECK(!fault::isQuarantined(slot));   // it came back by itself: nothing is switched off for a slow call
    CHECK(g.destroyed.load() == 1);
    CHECK(DecodeWorker::threadsRunning() == 0u);
    reg.clearOverridesForTest();
    PluginRunner::setIqStopWaitMsForTest(3000);
    PluginRunner::setIqStopStarvedExtraMsForTest(2000);
}

// ---- 3. A: every core busy, the decoder at work: no freeze report -----------------------------------------------------------------------------
void testBusyPcNoFreezeReport() {
    g.reset();
    auto& reg = beats::Registry::instance();
    reg.setBudgetOverrideForTest(beats::Kind::Dsp, 2500);
    const std::uint64_t perBlock = iterationsFor(150.0);   // 150 ms of one core per block: more than one scheduling grant of a starved thread
    g.workPerBlock = perBlock;
    const LoadedPlugin p = plugin("busy_pc_decoder");
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    unsigned cpus = 0;
    const std::int64_t starved0 = beats::starvedMs();
    int wedges = 0;
    std::uint64_t blocksUnderLoad = 0;
    std::uint64_t blocksAfter = 0;
    double dspMaxMs = 0.0;
    {
        Poller poller;
        PluginRunner r;
        r.rebuild({p}, 48000.0, kRate, kCentre);
        for (int i = 0; i < 5; ++i) { feedOne(r); }
        for (int i = 0; i < 400 && g.blocks.load() < 3; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(g.blocks.load() >= 3u);   // it works when the PC is quiet
        const std::uint64_t before = g.blocks.load();
        {
            StarvedPc starvedPc;
            cpus = starvedPc.processors();
            const auto end = Clock::now() + std::chrono::seconds(14);
            while (Clock::now() < end) {
                starvedPc.keep();
                const auto t0 = Clock::now();
                feedOne(r);   // the DSP thread's call: never held by the decoder
                dspMaxMs = std::max(dspMaxMs, msSince(t0));
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            blocksUnderLoad = g.blocks.load() - before;
        }
        // the load is over: the decoder carries on by itself
        const std::uint64_t mark = g.blocks.load();
        for (int i = 0; i < 100; ++i) {
            feedOne(r);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        for (int i = 0; i < 600 && g.blocks.load() < mark + 3; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        blocksAfter = g.blocks.load() - mark;
        wedges = poller.decoderWedges();
        r.clear();
    }
    std::printf("busy PC (%u busy threads, 14 s): decoder blocks under load %llu, after %llu, freeze reports %d, starved by the canary %lld ms, DSP call worst %.1f ms\n",
                cpus, static_cast<unsigned long long>(blocksUnderLoad), static_cast<unsigned long long>(blocksAfter), wedges,
                static_cast<long long>(beats::starvedMs() - starved0), dspMaxMs);
    CHECK(wedges == 0);                      // THE FAULT: a decoder the PC would not run was reported as frozen
    CHECK(blocksUnderLoad >= 10u);           // and it is scheduled like any other program on that PC: it is not the one the PC leaves out (the DAB case)
    CHECK(!fault::isQuarantined(slot));
    CHECK(blocksAfter >= 3u);                // and it went on working when the load ended
    CHECK(dspMaxMs < 1000.0);                // the radio's thread never waits for it
    CHECK(g.destroyed.load() == 1);
    CHECK(DecodeWorker::threadsRunning() == 0u);
    reg.clearOverridesForTest();
}

// ---- 4. B: every core busy, the quit ----------------------------------------------------------------------------------------------------
void testBusyPcQuit() {
    g.reset();
    g.workPerBlock = iterationsFor(150.0);
    const LoadedPlugin p = plugin("busy_pc_quit");
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    PluginRunner::setIqStopWaitMsForTest(static_cast<unsigned>(PluginRunner::kIqStopWait.count()));
    PluginRunner::setIqStopStarvedExtraMsForTest(static_cast<unsigned>(PluginRunner::kIqStopStarvedExtra.count()));
    unsigned cpus = 0;
    double tookMs = 0.0;
    std::size_t left = 0;
    {
        PluginRunner r;
        r.rebuild({p}, 48000.0, kRate, kCentre);
        for (int i = 0; i < 40; ++i) { feedOne(r); }
        for (int i = 0; i < 400 && g.blocks.load() < 2; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        StarvedPc starvedPc;
        cpus = starvedPc.processors();
        // the decoder is in the middle of a block when the quit comes: keep the queue full and give the burners a moment to have taken the cores
        for (int i = 0; i < 40; ++i) {
            starvedPc.keep();
            feedOne(r);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        const auto t0 = Clock::now();
        r.clear();
        tookMs = msSince(t0);
        left = DecodeWorker::threadsRunning();
    }
    std::printf("quit with every core busy (%u busy threads): clear() %.0f ms, decoder threads left %zu, destroyed %d\n", cpus, tookMs, left,
                g.destroyed.load());
    CHECK(left == 0u);                        // none left behind
    CHECK(!fault::isQuarantined(slot));       // the plugin was not switched off for it
    CHECK(g.destroyed.load() == 1);           // and its handle was destroyed, once
    CHECK(tookMs < static_cast<double>(PluginRunner::kIqStopWait.count() + PluginRunner::kIqStopStarvedExtra.count()) + 1500.0);
}

// ---- 4b. the quit of a decoder in a long call, while the PC keeps threads of its priority from running (staged: the canary's total is added to) ------
// The thread is not stuck, it is not being run: the wait that follows the stop is given back that time, and the thread ends and is joined. The same
// call on a PC that is NOT starving it is abandoned at the end of the wait and the plugin is switched off (as a stuck one is).
void testStarvedQuitExtends() {
    for (const bool starving : {true, false}) {
        g.reset();
        g.sleepMs = 1200;   // one call that returns after 1.2 s of the clock, whatever the cores of the PC are doing
        const LoadedPlugin p = plugin(starving ? "starved_quit_extends" : "unstarved_quit_abandons");
        fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
        PluginRunner::setIqStopWaitMsForTest(300);
        PluginRunner::setIqStopStarvedExtraMsForTest(4000);
        beats::setStarvationDisabledForTest(true);   // (only what this case adds is starvation, whatever the PC the test runs on is doing)
        double tookMs = 0.0;
        std::size_t left = 0;
        {
            PluginRunner r;
            r.rebuild({p}, 48000.0, kRate, kCentre);
            feedOne(r);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));   // the decoder has taken the block and is in the call
            std::atomic<bool> done{false};
            std::thread starver([&] {
                // (what the canary does on a starved PC: the total grows by the time that passed, whatever the timer's granularity)
                auto last = Clock::now();
                while (!done.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    const auto now = Clock::now();
                    if (starving) { beats::addStarvedForTest(std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count()); }
                    last = now;
                }
            });
            const auto t0 = Clock::now();
            r.clear();
            tookMs = msSince(t0);
            left = DecodeWorker::threadsRunning();
            done = true;
            starver.join();
        }
        for (int i = 0; i < 600 && DecodeWorker::threadsRunning() != 0u; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        std::printf("quit in a 1.2 s call, PC %s: clear() %.0f ms, decoder threads left at return %zu, destroyed %d, switched off %d\n",
                    starving ? "starving the thread" : "not starving it", tookMs, left, g.destroyed.load(), fault::isQuarantined(slot) ? 1 : 0);
        if (starving) {
            CHECK(left == 0u);
            CHECK(!fault::isQuarantined(slot));
            CHECK(g.destroyed.load() == 1);
            CHECK(tookMs >= 300.0);
            CHECK(tookMs < 300.0 + 4000.0 + 1500.0);
        } else {
            CHECK(left == 1u);                    // abandoned at the end of the wait
            CHECK(fault::isQuarantined(slot));    // and, being inside a call, its plugin was switched off
            CHECK(tookMs < 300.0 + 1200.0);       // without the starved extra
        }
        beats::setStarvationDisabledForTest(false);
        PluginRunner::setIqStopWaitMsForTest(3000);
        PluginRunner::setIqStopStarvedExtraMsForTest(2000);
    }
}

// ---- 5. the quit of a decoder that really is stuck: bounded, and that plugin is switched off --------------------------------------------------
void testStuckQuit() {
    g.reset();
    const LoadedPlugin p = plugin("stuck_quit");
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    PluginRunner::setIqStopWaitMsForTest(600);
    PluginRunner::setIqStopStarvedExtraMsForTest(2000);
    beats::setStarvationDisabledForTest(true);   // (a quiet PC, whatever the PC the test runs on is doing: nothing is excused)
    double tookMs = 0.0;
    {
        PluginRunner r;
        r.rebuild({p}, 48000.0, kRate, kCentre);
        g.stuck = true;
        feedOne(r);
        for (int i = 0; i < 400 && !g.inStuck.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(g.inStuck.load());
        const auto t0 = Clock::now();
        r.clear();
        tookMs = msSince(t0);
        CHECK(fault::isQuarantined(slot));
        CHECK(g.destroyed.load() == 0);   // a handle still in a call is never destroyed
        g.stuck = false;
    }
    for (int i = 0; i < 400 && DecodeWorker::threadsRunning() != 0u; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    std::printf("quit with a decoder that does not return: clear() %.0f ms\n", tookMs);
    CHECK(tookMs >= 500.0);
    CHECK(tookMs < 600.0 + 1200.0);   // the wait of the window, and not the starved extra: the PC was not starving it
    beats::setStarvationDisabledForTest(false);
    PluginRunner::setIqStopWaitMsForTest(3000);
    PluginRunner::setIqStopStarvedExtraMsForTest(2000);
}

}  // namespace

int main() {
    testArithmetic();
    testStuckIsReported();
    testBusyPcNoFreezeReport();
    testBusyPcQuit();
    testStarvedQuitExtends();
    testStuckQuit();
    return testSummary("test_plugin_workers_starved");
}
