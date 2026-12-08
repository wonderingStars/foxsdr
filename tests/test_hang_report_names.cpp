// test_hang_report_names.cpp - two freeze watchdogs in one process each keep their own report (lane SW1).
//
// A process has more than one HangWatchdog (the window's thread, the engine's control thread) and they share one reports folder. A report is named
// `hang-<pid>-<n>.txt`, and each watchdog counted its own <n>: both called their first report hang-<pid>-1.txt and the second one written TRUNCATED the
// first - the freeze that was recorded first was gone before it was ever sent. The numbering is the process's.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/hang_watchdog.hpp"
#include "test_check.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using cascade::core::HangWatchdog;

namespace {

// Start `dog` on THIS thread and hold the thread until the dog has written its report (a stall: no heartbeat).
bool stallUntilReported(HangWatchdog& dog, const std::string& dir) {
    dog.setSentinelHeartbeat(false);
    dog.start(dir, 300);
    dog.heartbeat();
    const auto began = std::chrono::steady_clock::now();
    while (dog.reportsWritten() == 0 && std::chrono::steady_clock::now() - began < std::chrono::seconds(30)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    dog.heartbeat(false);
    return dog.reportsWritten() == 1;
}

std::vector<std::string> reportsIn(const fs::path& dir) {
    std::vector<std::string> v;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("hang-", 0) != 0) { continue; }
        std::ifstream in(e.path(), std::ios::binary);
        v.emplace_back((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    return v;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_hang_report_names\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr-hang-names-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    HangWatchdog window;
    HangWatchdog control;
    window.setRole(HangWatchdog::Role::Window);
    control.setRole(HangWatchdog::Role::Control);

    CHECK(stallUntilReported(window, dir.string()));
    // the window's stays alive (and excused from here on: this thread goes on to wait for the other), the control's stalls its own thread
    window.pause();
    std::thread engine([&] { CHECK(stallUntilReported(control, dir.string())); });
    engine.join();
    window.resume();
    window.stop();
    control.stop();

    const std::vector<std::string> reports = reportsIn(dir);
    std::printf("  %zu report file(s)\n", reports.size());
    CHECK(reports.size() == 2u);
    int windows = 0, controls = 0;
    for (const auto& t : reports) {
        if (t.find("\nwatchdog: window") != std::string::npos) { ++windows; }
        if (t.find("\nwatchdog: control") != std::string::npos) { ++controls; }
    }
    CHECK(windows == 1);
    CHECK(controls == 1);
    CHECK(window.lastReportPath() != control.lastReportPath());

    fs::remove_all(dir, ec);
    return testSummary("test_hang_report_names");
}
