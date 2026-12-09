// STARTING AND STOPPING THE I/Q DECODERS' THREADS WHILE THEY WORK (0.99.119 fix lane J1B, core/iq_decode_worker.hpp). The cases that
// race, so that this file can be looped on its own:
//
//   in flight   clear() while a process() is running: the handle is destroyed once, after the call, and never called again
//   reload      rebuild() over and over while the DSP thread keeps feeding: the same, for every handle of every generation
//   shutdown    a runner destroyed with a process() that never returns is destroyed within the bound
//   exit        and the program still ends when that thread is never let go (the last case: main returns with it inside)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_fault.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
namespace fault = cascade::core::fault;
using Clock = std::chrono::steady_clock;

constexpr double kRate = 2400000.0;
constexpr double kCentre = 100000000.0;
constexpr std::size_t kBlock = 1024;

// A HANDLE OF ITS OWN for every create(), never freed, so that a call into one that has been destroyed is seen and not merely undefined.
struct Handle {
    std::atomic<int> inside{0};
    std::atomic<bool> dead{false};
};

std::mutex g_handlesMutex;
std::vector<std::unique_ptr<Handle>> g_handles;
std::atomic<int> g_destroyed{0};
std::atomic<int> g_destroyedTwice{0};
std::atomic<int> g_destroyedWhileInside{0};
std::atomic<int> g_calledAfterDestroy{0};
std::atomic<int> g_overlaps{0};
std::atomic<std::uint64_t> g_blocks{0};
std::atomic<int> g_processUs{0};
std::atomic<int> g_stuckInside{0};

struct Call {
    Handle* h;
    explicit Call(void* handle) : h(static_cast<Handle*>(handle)) {
        if (h->dead.load()) { ++g_calledAfterDestroy; }
        if (h->inside.fetch_add(1) != 0) { ++g_overlaps; }
    }
    ~Call() {
        if (h->dead.load()) { ++g_calledAfterDestroy; }
        h->inside.fetch_sub(1);
    }
};

void* create(double, double) {
    std::lock_guard<std::mutex> lock(g_handlesMutex);
    g_handles.push_back(std::make_unique<Handle>());
    return g_handles.back().get();
}
void process(void* h, const float*, size_t) {
    const Call call(h);
    ++g_blocks;
    const int us = g_processUs.load();
    if (us > 0) { std::this_thread::sleep_for(std::chrono::microseconds(us)); }
}
void retune(void* h, double) { const Call call(h); }
int32_t pollText(void* h, char*, size_t) {
    const Call call(h);
    return 0;
}
void destroy(void* handle) {
    Handle* h = static_cast<Handle*>(handle);
    if (h->inside.load() != 0) { ++g_destroyedWhileInside; }
    if (h->dead.exchange(true)) { ++g_destroyedTwice; }
    ++g_destroyed;
}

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

std::size_t handles() {
    std::lock_guard<std::mutex> lock(g_handlesMutex);
    return g_handles.size();
}

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

void checkClean() {
    CHECK(g_calledAfterDestroy.load() == 0);
    CHECK(g_destroyedWhileInside.load() == 0);
    CHECK(g_destroyedTwice.load() == 0);
    CHECK(g_overlaps.load() == 0);
}

void testStopInFlight() {
    g_processUs = 300;
    const std::size_t from = handles();
    PluginRunner r;
    const std::vector<float> iq(kBlock * 2, 0.25f);
    for (int i = 0; i < 100; ++i) {
        r.rebuild({plugin("flight-a"), plugin("flight-b")}, 48000.0, kRate, kCentre);
        for (int k = 0; k < 1 + i % 7; ++k) { r.processIq(iq.data(), kBlock); }
        // Every other time let the threads get into a call before they are stopped; otherwise stop them as they start.
        if ((i & 1) != 0) { std::this_thread::sleep_for(std::chrono::microseconds(500 + 100 * (i % 50))); }
        if (i % 3 == 0) { r.retune(kCentre + 1000.0); }
        r.clear();
        CHECK(static_cast<std::size_t>(g_destroyed.load()) == handles());
    }
    CHECK(handles() - from == 200u);
    CHECK(g_blocks.load() > 0u);
    checkClean();
}

void testReloadWhileRunning() {
    g_processUs = 200;
    const std::uint64_t blocksBefore = g_blocks.load();
    PluginRunner r;
    std::atomic<bool> stop{false};
    std::thread dsp([&] {
        const std::vector<float> iq(kBlock * 2, 0.25f);
        std::vector<float> left(256), right(256);
        while (!stop) {
            r.processIq(iq.data(), kBlock);
            (void)r.pullPluginAudio(left.data(), right.data(), left.size());
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    });
    for (int i = 0; i < 120; ++i) {
        switch (i % 4) {
            case 0: r.rebuild({plugin("reload-a"), plugin("reload-b")}, 48000.0, kRate, kCentre); break;
            case 1: r.rebuild({plugin("reload-a")}, 48000.0, kRate, kCentre); break;
            case 2: r.rebuild({plugin("reload-b"), plugin("reload-c")}, 48000.0, 2.0 * kRate, kCentre); break;
            default: r.rebuild({}, 48000.0, kRate, kCentre); break;
        }
        r.retune(kCentre + 500.0 * static_cast<double>(i % 5));
        (void)r.drainText();
        std::this_thread::sleep_for(std::chrono::milliseconds(2 + i % 5));
    }
    stop = true;
    dsp.join();
    r.clear();
    CHECK(static_cast<std::size_t>(g_destroyed.load()) == handles());
    CHECK(g_blocks.load() > blocksBefore);
    checkClean();
}

// A runner destroyed with a decoder that never returns, beside one that does. The thread stays inside for the rest of the process.
void testShutdownWithAStuckWorker() {
    static CascadeIqDecoderApi stuckApi = kIq;
    stuckApi.process = [](void* h, const float*, size_t) {
        const Call call(h);
        ++g_stuckInside;
        for (;;) { std::this_thread::sleep_for(std::chrono::hours(1)); }
    };
    g_processUs = 0;
    PluginRunner::setIqStopWaitMsForTest(300);
    PluginRunner::setIqStopStarvedExtraMsForTest(0);   // (a wait that is not lengthened because the PC running this test is busy)
    LoadedPlugin p = plugin("never-returns");
    p.iqDecoder = &stuckApi;
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    const int destroyedBefore = g_destroyed.load();
    const std::vector<float> iq(kBlock * 2, 0.25f);
    Clock::time_point t0;
    {
        PluginRunner r;
        r.rebuild({p, plugin("healthy-neighbour")}, 48000.0, kRate, kCentre);
        r.processIq(iq.data(), kBlock);
        for (int i = 0; i < 500 && g_stuckInside.load() == 0; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        CHECK(g_stuckInside.load() == 1);
        t0 = Clock::now();
    }
    const double took = msSince(t0);
    std::printf("a runner destroyed with a process() that never returns: %.0f ms\n", took);
    CHECK(took >= 250.0);
    CHECK(took < 2000.0);
    CHECK(g_destroyed.load() == destroyedBefore + 1);   // the neighbour's; never the stuck one
    CHECK(fault::isQuarantined(slot));
    CHECK(g_destroyedWhileInside.load() == 0);
}

}  // namespace

int main() {
    testStopInFlight();
    testReloadWhileRunning();
    testShutdownWithAStuckWorker();   // last: main returns with that thread still inside the decoder, and the process must still end
    std::printf("handles made %zu, destroyed %d\n", handles(), g_destroyed.load());
    return testSummary("test_plugin_workers_threads");
}
