// THE QUIT THAT DOES NOT WAIT FOR A CONTROL THREAD THAT WILL NOT COME BACK (EngineService::stop, Engine::stopControlThread; 0.99.121, rows 78 / 82 / 51).
//
// The 0.99.120 field report: the control thread stood 35 s inside the system's shell (ShellExecute) and the Quit stood 67 s in the join of that thread; the person ended the
// program from the task bar. The stand-in here is the engine's own stall seam (the control pass sleeps for the time given, the way a call that does not return would stand).
// What has to be true: stop() returns once the abandon wait has passed - not when the stall ends - the settings are on disk with the clean-exit marker, the process-ending step is
// reached (the test seam ServiceOptions::abandonedEnd stands in for ShutdownGuard::endProcess), and the Engine is not destroyed until the thread has come back.
//
// Break-it: make stopControlThread join after the abandon wait (delete the detach branch) -> stop() returns only after the whole stall and abandonedEnd is never called: RED.
//
// HERMETIC: this process's per-user folders are a scratch tree; the volume is seeded 0 (silent).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "engine/engine.hpp"
#include "engine/engine_service.hpp"
#include "engine_main_proc.hpp"
#include "test_check.hpp"

namespace emt = engine_main_test;
namespace fs = std::filesystem;
using json = nlohmann::json;
using cascade::engine::Engine;
using cascade::engine::EngineService;
using cascade::engine::ServiceOptions;

namespace cascade::gui {
struct AppWindowTestAccess {
    static void stall(Engine& e, int ms) { e.controlStallForTestMs_.store(ms); }
    static bool inStall(Engine& e) { return e.controlInStallForTest_.load(); }
    static void abandonWait(Engine& e, int ms) { e.controlAbandonWait_ = std::chrono::milliseconds(ms); }
    static bool exited(Engine& e) {
        std::lock_guard<std::mutex> lk(e.controlExitMutex_);
        return e.controlExited_;
    }
};
}  // namespace cascade::gui
using A = cascade::gui::AppWindowTestAccess;

namespace {
using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }
template <class F>
bool waitUntil(F f, int ms) {
    const auto t0 = Clock::now();
    while (msSince(t0) < ms) {
        if (f()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return f();
}
}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_service_abandon\n");
    const fs::path root = emt::scratch("engine-abandon");
    const fs::path home = root / "home";
    fs::create_directories(home / "tmp");
    emt::isolate(home);

    const fs::path cfg = home / "k" / "config.json";
    fs::create_directories(cfg.parent_path());
    {
        cascade::core::AppConfig seed;
        seed.volume = 0.0f;
        std::ofstream out(cfg, std::ios::binary);
        out << cascade::core::ConfigStore::serialize(seed);
    }

    std::atomic<int> endCalls{0};
    std::atomic<int> endCode{-1};
    ServiceOptions options;
    options.configPath = cfg.string();
    options.abandonedEnd = [&](int code) { endCode.store(code); endCalls.fetch_add(1); };
    {
        EngineService svc(options);
        std::string sentence;
        CHECK(svc.acquireConfig(sentence));
        (void)svc.restore();
        std::string why;
        CHECK(svc.start(why));

        const int joinMs = static_cast<int>(Engine::kControlJoinWait.count());
        const int stallMs = joinMs + 3500;
        A::abandonWait(svc.engine(), joinMs + 400);
        A::stall(svc.engine(), stallMs);
        CHECK(waitUntil([&] { return A::inStall(svc.engine()); }, 5000));   // (generous: a loaded machine starts a pass late)
        const auto t0 = Clock::now();
        svc.stop();
        const double tookMs = msSince(t0);
        std::printf("stop() during a %d ms stall, abandon wait %d ms: returned after %.0f ms, abandonedEnd calls %d (code %d), engine abandoned=%d\n", stallMs, joinMs + 400, tookMs,
                    endCalls.load(), endCode.load(), svc.engine().controlAbandoned() ? 1 : 0);
        CHECK(svc.engine().controlAbandoned());
        CHECK(tookMs < static_cast<double>(stallMs) - 800.0);   // it did not wait out the stall
        CHECK(endCalls.load() == 1 && endCode.load() == 0);     // the process-ending step was reached, once
        const std::string text = emt::readFile(cfg);
        const json after = json::parse(text, nullptr, false);
        CHECK(after.is_object() && after.value("telemetryCleanExit", false) == true);   // the settings are on disk, with the marker
        CHECK(!A::exited(svc.engine()));                         // the thread is still inside its call
        CHECK(waitUntil([&] { return A::exited(svc.engine()); }, 8000));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::error_code ec;
    if (g_checksFailed == 0) { fs::remove_all(root, ec); }
    return testSummary("test_engine_service_abandon");
}
