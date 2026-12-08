// test_engine_api_wake_freeze.cpp - the two ways a 0.99.118 FoxSDR stood still while plugins started (field reports of 7 December 2026).
//
// A. A MANUAL TUNE WOKE EVERY SLEEPING SOUND DECODER IN ONE ENGINE PASS, on a computer with two processors; the pass took seconds of
//    which the thread ran milliseconds. Two rules are held here:
//      1. a thread that asks for the plugin runner's lock is not passed over, again and again, by the signal thread that holds it for
//         most of the time and takes it back microseconds after giving it up (stall::TaggedMutex);
//      2. the wakes a tune asks for are made two a pass (core::kPluginPacedWakesPerPass), as the radar scope's and a map page's are.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "core/diag_log.hpp"
#include "core/plugin_run.hpp"
#include "core/plugin_ui.hpp"
#include "core/stall_context.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/plugin_ui_port.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace cascade::gui {
struct AppWindowTestAccess {
    static void setPluginDir(std::string (*dir)()) { cascade::engine::Engine::testHooks_.pluginDir = dir; }
    static void installWindow(cascade::engine::Engine& e, cascade::core::PluginUi& ui) {
        e.setPluginUiApplier([&ui](const cascade::core::PluginDirective& d) { ui.apply(d); });
    }
    static void removeWindow(cascade::engine::Engine& e) { e.setPluginUiApplier({}); }
};
}  // namespace cascade::gui

namespace {

using Access = cascade::gui::AppWindowTestAccess;
using testing::cmd;
using testing::kAllGrants;
using Clock = std::chrono::steady_clock;

constexpr const char* kHooks = "testHooks=1;token=s3cret";

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

#if defined(_WIN32)
// The process held to two of its processors for as long as the object lives: the computer of the report.
struct TwoProcessors {
    DWORD_PTR before = 0;
    bool held = false;
    TwoProcessors() {
        DWORD_PTR system = 0;
        if (!GetProcessAffinityMask(GetCurrentProcess(), &before, &system)) { return; }
        DWORD_PTR two = 0;
        int n = 0;
        for (DWORD_PTR bit = 1; bit != 0 && n < 2; bit <<= 1) {
            if ((before & bit) != 0) {
                two |= bit;
                ++n;
            }
        }
        held = n == 2 && SetProcessAffinityMask(GetCurrentProcess(), two) != 0;
    }
    ~TwoProcessors() {
        if (held) { SetProcessAffinityMask(GetCurrentProcess(), before); }
    }
};

void spinUs(int us) {
    const Clock::time_point end = Clock::now() + std::chrono::microseconds(us);
    while (Clock::now() < end) {}
}

// A1: the lock itself. A top-priority thread holds it for half a millisecond, gives it up for twelve microseconds, takes it again.
void testAWaiterIsNotPassedOver() {
    TwoProcessors two;
    cascade::core::stall::TaggedMutex m{"plugin-runner"};
    std::atomic<bool> stop{false};
    std::thread holder([&] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        while (!stop.load()) {
            {
                const std::lock_guard<cascade::core::stall::TaggedMutex> g(m);
                spinUs(500);
            }
            spinUs(12);
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    constexpr int kAsks = 200;
    std::vector<double> waits;
    const Clock::time_point start = Clock::now();
    while (static_cast<int>(waits.size()) < kAsks && msSince(start) < 15000.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const Clock::time_point t = Clock::now();
        m.lock();
        m.unlock();
        waits.push_back(msSince(t));
    }
    const double total = msSince(start);
    stop = true;
    holder.join();
    std::sort(waits.begin(), waits.end());
    const auto over = [&](double ms) { return static_cast<int>(waits.end() - std::upper_bound(waits.begin(), waits.end(), ms)); };
    std::printf("A1: %zu of %d acquisitions in %.0f ms; wait p50 %.2f ms, p99 %.1f ms, longest %.1f ms; over 5 ms: %d, over 20 ms: %d, over 100 ms: %d (two processors %s)\n",
                waits.size(), kAsks, total, waits.empty() ? 0.0 : waits[waits.size() / 2], waits.empty() ? 0.0 : waits[waits.size() * 99 / 100],
                waits.empty() ? 0.0 : waits.back(), over(5.0), over(20.0), over(100.0), two.held ? "held" : "NOT held");
    CHECK(waits.size() >= 20u);   // how many fit in the time is the scheduler's business; how long any one took is the point
    CHECK(!waits.empty() && waits.back() < 250.0);
}
#endif

// A plugin folder of the test's own, holding copies of the fixture under the names given.
struct World {
    static std::string hook;
    std::filesystem::path dir;
    explicit World(const std::vector<std::string>& names) {
        static int n = 0;
        dir = std::filesystem::temp_directory_path() /
              ("foxsdr_fz1_" + std::to_string(Clock::now().time_since_epoch().count()) + "_" + std::to_string(++n));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path src(FIXTURE_FZ1_PLUGIN);
        for (const std::string& name : names) {
            std::filesystem::copy_file(src, dir / (name + src.extension().string()), std::filesystem::copy_options::overwrite_existing, ec);
            CHECK(!ec);
        }
        hook = dir.string();
        Access::setPluginDir(&World::path);
    }
    ~World() {
        Access::setPluginDir(nullptr);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    static std::string path() { return hook; }
    static std::string file(const std::string& name) { return name + std::filesystem::path(FIXTURE_FZ1_PLUGIN).extension().string(); }
};
std::string World::hook;

struct Windowed {
    cascade::engine::Engine eng;
    cascade::core::PluginUi ui;
    Windowed() : ui(eng.pluginApiShared()) {
        eng.configureApi(kHooks);
        Access::installWindow(eng, ui);
        eng.initialise();
        eng.controlPass();
    }
    ~Windowed() { Access::removeWindow(eng); }
};

void passes(cascade::engine::Engine& e, int n) {
    for (int i = 0; i < n; ++i) { e.controlPass(); }
}

// A command submitted and exactly one pass run.
void submitThenOnePass(cascade::engine::Engine& e, testing::Session& s, const FoxCommand& c) {
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    CHECK_EQ(n, 1);
    CHECK_EQ(sr.status, FOXAPI_OK);
    e.controlPass();
}

std::size_t logged(const std::string& needle) {
    std::size_t n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

// The plugin table's word for a module: PLUGINS value[3] (bits 0-1 how it runs, bit 2 asleep). -1: no such entry.
int runWord(testing::Session& s, const std::string& name) {
    const int32_t count = api()->read_list(s.raw(), FOXAPI_LIST_PLUGINS, 0, nullptr);
    for (int32_t i = 0; i < count; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        api()->read_list(s.raw(), FOXAPI_LIST_PLUGINS, static_cast<uint32_t>(i), &item);
        if (name == item.name) { return static_cast<int>(item.value[3]); }
    }
    return -1;
}

int awake(testing::Session& s, const std::vector<std::string>& names) {
    int n = 0;
    for (const std::string& name : names) {
        if (runWord(s, name) == 0) { ++n; }
    }
    return n;
}

const std::vector<std::string> kFive = {"fz1-audio-1", "fz1-audio-2", "fz1-audio-3", "fz1-audio-4", "fz1-audio-5"};

// A2: five sound decoders asleep, one receiver running, one tune by hand.
void testAManualTuneWakesTwoAPass() {
    World world(kFive);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passes(w.eng, 3);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 1));
    passes(w.eng, 3);
    CHECK_EQ(awake(s, kFive), 0);  // a receiver that is running wakes nothing by itself
    const std::size_t before = logged(" woke - manual tune");

    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_SET_FREQUENCY, 101.1e6));
    std::vector<int> after;
    after.push_back(awake(s, kFive));
    for (int i = 0; i < 3; ++i) {
        w.eng.controlPass();
        after.push_back(awake(s, kFive));
    }
    std::printf("A2: awake after each pass from the tune: %d %d %d %d\n", after[0], after[1], after[2], after[3]);
    CHECK_EQ(after[0], 2);
    CHECK_EQ(after[1], 4);
    CHECK_EQ(after[2], 5);  // every decoder the tune asked for, by the third pass
    CHECK_EQ(after[3], 5);
    CHECK_EQ(logged(" woke - manual tune") - before, 5u);  // each said why, once
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 0));
}

// A2b: the same with a second receiver, two of the decoders on it: the allowance is the pass's, not each receiver's.
void testTwoReceivers() {
    World world(kFive);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passes(w.eng, 3);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RADIO_ADD, 0, 2, "generator"));
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_PLUGIN_RADIO, 0, 2, World::file("fz1-audio-4").c_str()));
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_PLUGIN_RADIO, 0, 2, World::file("fz1-audio-5").c_str()));
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 1));
    passes(w.eng, 3);
    CHECK_EQ(awake(s, kFive), 0);

    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_SET_FREQUENCY, 101.1e6));
    std::vector<int> after;
    after.push_back(awake(s, kFive));
    for (int i = 0; i < 2; ++i) {
        w.eng.controlPass();
        after.push_back(awake(s, kFive));
    }
    std::printf("A2b: two receivers, awake after each pass: %d %d %d\n", after[0], after[1], after[2]);
    CHECK_EQ(after[0], 2);
    CHECK_EQ(after[1], 4);
    CHECK_EQ(after[2], 5);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 0));
}

// A2c: a decoder still queued that the user stops does not start, and its place in the queue is not kept for later.
void testAStoppedDecoderLeavesTheQueue() {
    World world(kFive);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passes(w.eng, 3);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 1));
    passes(w.eng, 2);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_SET_FREQUENCY, 101.1e6));
    const std::string last = "plugin: fz1-audio-5 woke";
    const std::size_t before = logged(last);
    submitThenOnePass(w.eng, s, cmd(FOXAPP_OP_PLUGIN_RUN_MODE, 0, 2, World::file("fz1-audio-5").c_str()));  // 2: STOPPED
    passes(w.eng, 3);
    CHECK_EQ(logged(last) - before, 0u);
    submitThenOnePass(w.eng, s, cmd(FOXAPP_OP_PLUGIN_RUN_MODE, 0, 0, World::file("fz1-audio-5").c_str()));  // 0: AUTO again
    passes(w.eng, 3);
    CHECK_EQ(logged(last) - before, 0u);   // the tune is long past: nothing is owed
    CHECK_EQ(runWord(s, "fz1-audio-5"), 4);
    submitThenOnePass(w.eng, s, cmd(FOXAPI_OP_RUN, 0, 0));
}

}  // namespace

int main() {
    engine_api_test::hermetic("wake_freeze");
#if defined(_WIN32)
    testAWaiterIsNotPassedOver();
#endif
    testAManualTuneWakesTwoAPass();
    testTwoReceivers();
    testAStoppedDecoderLeavesTheQueue();
    return check::finish("test_engine_api_wake_freeze");
}
