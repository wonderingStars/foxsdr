// THE NATIVE SCAN LISTS THE USB BUS THROUGH A BOUND (Engine::scanNative, usb/bounded_enumeration.hpp, Engine::kScanUsbWait, Engine::pumpLateUsbWalk; 0.99.121, row 56).
//
// The 0.99.118 and 0.99.120 field reports: the engine's CONTROL thread 5.0 s and 5.2 s inside SetupAPI / CFGMGR32 (enumerateWinUsb, from scanNative: seven walks, inline). The stand-in
// here is the platform's walk replaced by a function that waits on a gate (usb::setEnumerationWalkForTest), which is what a PnP manager that stands for seconds looks like from
// the thread asking. What has to be true: scanNative returns inside the scan's bound (a shared deadline for the seven walks, not seven of them), says in the log that the listing was
// late, and when the walk lands the engine lists again (pumpLateUsbWalk) and says so. Windows only (the walks are SetupAPI's).
//
// Break-it: make boundedEnumeration run the walk inline (`if (scope == nullptr || true) return effective();`) -> the first scan returns only after the gate's wait: RED.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#endif

#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "test_check.hpp"
#include "usb/bounded_enumeration.hpp"

using cascade::engine::Engine;
using Clock = std::chrono::steady_clock;

namespace cascade::gui {
struct AppWindowTestAccess {
    static void scan(Engine& e) { e.scanNative(); }
    static void scanWait(Engine& e, int ms) { e.scanUsbWait_ = std::chrono::milliseconds(ms); }
    static void pumpLate(Engine& e) { e.pumpLateUsbWalk(); }
};
}  // namespace cascade::gui
using A = cascade::gui::AppWindowTestAccess;

namespace {

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

int linesWith(const char* needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::atomic<int> entered{0};
    void release() { { std::lock_guard<std::mutex> lk(m); open = true; } cv.notify_all(); }
    void wait() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, std::chrono::seconds(30), [this] { return open; });
    }
};

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_scan_usb_bound\n");
#if !defined(_WIN32)
    std::printf("  skipped: the walks bounded here are SetupAPI's (Windows)\n");
    return 0;
#else
    {   // a scratch profile: nothing of the owner's is read or written
        char buf[MAX_PATH];
        GetTempPathA(MAX_PATH, buf);
        const std::string tmp = std::string(buf) + "foxsdr_scan_usb_" + std::to_string(_getpid());
        for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME"}) { ::SetEnvironmentVariableA(v, tmp.c_str()); }
        ::SetEnvironmentVariableA("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    }
    auto gate = std::make_shared<Gate>();
    cascade::usb::setEnumerationWalkForTest([gate](const std::string&) {
        gate->entered.fetch_add(1);
        gate->wait();
        return std::vector<cascade::usb::UsbDeviceInfo>{};
    });
    {
        Engine e;
        e.initialise();
        A::scanWait(e, 300);
        const int late0 = linesWith("the USB listing did not answer in time");
        const auto t0 = Clock::now();
        A::scan(e);
        const double ms = msSince(t0);
        std::printf("1: a scan with every walk blocked, bound 300 ms: returned after %.0f ms; %d 'did not answer' line(s); walks started %d\n", ms,
                    linesWith("the USB listing did not answer in time") - late0, gate->entered.load());
        CHECK(ms < 4000.0);                                                       // the seven walks share ONE deadline: not seven
        CHECK(linesWith("the USB listing did not answer in time") == late0 + 1);   // and the log says the listing was late
        const int again0 = linesWith("the USB listing that was late has answered");
        A::pumpLate(e);
        CHECK(linesWith("the USB listing that was late has answered") == again0);   // nothing has landed yet: no second scan
        gate->release();
        // the walk lands: the next pump lists again, now from the answer
        bool landed = false;
        for (int i = 0; i < 300 && !landed; ++i) {
            if (cascade::usb::lateEnumerationsLanded() >= static_cast<std::uint64_t>(gate->entered.load())) { landed = true; } else { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(landed);
        A::pumpLate(e);
        std::printf("2: after the walks landed: %d 're-list' line(s)\n", linesWith("the USB listing that was late has answered") - again0);
        CHECK(linesWith("the USB listing that was late has answered") == again0 + 1);
        A::pumpLate(e);
        CHECK(linesWith("the USB listing that was late has answered") == again0 + 1);   // once for each landing
        e.shutdown();
    }
    cascade::usb::setEnumerationWalkForTest(nullptr);
    return testSummary("test_engine_scan_usb_bound");
#endif
}
