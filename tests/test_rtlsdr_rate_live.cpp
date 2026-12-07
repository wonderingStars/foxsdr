// test_rtlsdr_rate_live.cpp - test_rtlsdr_rate_thread's two claims on a REAL RTL-SDR (0.99.119). Receive only, silent. Skips unless
// FOXSDR_ALLOW_REAL_HARDWARE_TESTS=1 (hardware_guard.hpp).
//
//   1  the engine's rate command, through the radio's lane, on the real dongle: change after change, no "stream stopped" line, no restart (so no problem report).
//   2  a stream that really fails is still reported: the open handle is made to answer Windows error 6 (UsbDevice::invalidateForTest), the driver says the stream
//      stopped, opens the radio again and says it is back.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "hardware_guard.hpp"
#include "pass_seam.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"
#include "usb/usb_device.hpp"

namespace fs = std::filesystem;
using cascade::source::RtlSdrSource;

namespace {

int logLines(const char* needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

void printLines() {
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find("source:") != std::string::npos) { std::printf("        | %s\n", line.c_str()); }
    }
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

std::vector<cascade::source::SoapyDeviceInfo> noSoapy() { return {}; }

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void noSoapyScan() { cascade::engine::Engine::testHooks_.soapyScan = &noSoapy; }
    static int rtlRow(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); });
        return passseam::read<int>(th::engine(a), [&] {
            const auto& rows = th::engine(a).nativeDevices_;
            for (std::size_t i = 0; i < rows.size(); ++i) {
                if (rows[i].driver == "rtlsdr") { return static_cast<int>(i); }
            }
            return -1;
        });
    }
    static void selectNative(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase + i); }); }
    static bool opening(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; }); }
    static void pollOpen(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); }); }
    static void pass(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).pollRadioOps(); }); }
    static void start(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startReceiver(); }); }
    static void stop(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("a test"); }); }
    static void setRate(AppWindow& a, double hz) {
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(cascade::core::cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, hz)); });
    }
    static double rate(AppWindow& a) { return passseam::read<double>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.activeSource().sampleRateHz(); }); }
    static bool faulted(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.activeSource().faulted(); }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

// Passes of the engine for `ms`, so that the radio's lane is collected as it would be by a window.
void run(th::TestWindow& app, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        Access::pass(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

void theEnginesCommandOnTheRadio() {
    std::printf("1  the engine's rate command on the real RTL-SDR\n");
    Access::noSoapyScan();
    cascade::core::DiagLog::instance().resetForTest();
    th::TestWindow app;
    const int row = Access::rtlRow(app);
    CHECK(row >= 0);
    if (row < 0) { return; }
    Access::selectNative(app, row);
    const auto t0 = std::chrono::steady_clock::now();
    while (Access::opening(app) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
        Access::pollOpen(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(!Access::opening(app));
    Access::start(app);
    run(app, 1500);
    for (const double hz : {1024000.0, 2048000.0, 2400000.0, 1024000.0, 2048000.0, 2400000.0}) {
        Access::setRate(app, hz);
        run(app, 4000);   // longer than the 3000 ms of silence that restarts a stream
        std::printf("      %.0f S/s: rate now %.0f, stopped lines %d, restart lines %d, faulted %d\n", hz, Access::rate(app), logLines("the RTL-SDR stream stopped"),
                    logLines("back after a restart"), Access::faulted(app) ? 1 : 0);
        CHECK(Access::rate(app) == hz);
        CHECK(!Access::faulted(app));
    }
    CHECK(logLines("the RTL-SDR stream stopped") == 0);
    CHECK(logLines("back after a restart") == 0);
    CHECK(logLines("back after being reopened") == 0);
    printLines();
    Access::stop(app);
}

void aRealFaultOnTheRadio() {
    std::printf("2  a stream that really fails on the real RTL-SDR\n");
    const std::vector<cascade::usb::UsbId> ids = {{0x0bda, 0x2838}, {0x0bda, 0x2832}};
    const auto found = cascade::usb::enumerateWinUsb(ids);
    CHECK(!found.empty());
    if (found.empty()) { return; }
    const std::string path = found.front().path;
    std::string error;
    std::unique_ptr<cascade::usb::UsbDevice> dev = cascade::usb::openWinUsb(path, error);
    CHECK(dev != nullptr);
    if (dev == nullptr) {
        std::printf("      did not open: %s\n", error.c_str());
        return;
    }
    cascade::usb::UsbDevice* raw = dev.get();
    cascade::core::DiagLog::instance().resetForTest();
    RtlSdrSource src;
    CHECK(src.openWithTransport(std::move(dev), "the RTL-SDR"));
    src.setReopenForTest(
        [path](std::string& why, bool& present) {
            present = true;
            return cascade::usb::openWinUsb(path, why);
        },
        [] { return 1; });
    CHECK(src.start());
    std::vector<std::complex<float>> buf(65536);
    auto pull = [&](int ms) {
        long long total = 0;
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until) { total += static_cast<long long>(src.read(buf.data(), buf.size())); }
        return total;
    };
    // Changes first, each from a thread that then ends (as the radio's lane does it): samples keep coming at the new rate in the second after each one.
    for (const double hz : {2048000.0, 2400000.0, 1024000.0, 2048000.0, 2400000.0, 1024000.0}) {
        std::thread([&] { CHECK(src.setSampleRateHz(hz)); }).join();
        long long got = 0;
        long long longestGapMs = 0;
        const auto begin = std::chrono::steady_clock::now();
        auto last = begin;
        while (std::chrono::steady_clock::now() - begin < std::chrono::seconds(1)) {
            const long long n = static_cast<long long>(src.read(buf.data(), buf.size()));
            const auto now = std::chrono::steady_clock::now();
            const long long gap = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
            if (gap > longestGapMs) { longestGapMs = gap; }
            if (n > 0) { last = now; }
            got += n;
        }
        std::printf("      %.0f S/s: %lld samples in the second after the change, longest gap %lld ms\n", hz, got, longestGapMs);
        CHECK(got > static_cast<long long>(hz * 0.85));
        CHECK(longestGapMs < 500);
    }
    CHECK(logLines("the RTL-SDR stream stopped") == 0);
    CHECK(raw->invalidateForTest());
    const long long after = pull(8000);
    std::printf("      stopped lines %d, back-after-reopen lines %d, samples after %lld, faulted %d\n", logLines("the RTL-SDR stream stopped - "),
                logLines("back after being reopened"), after, src.faulted() ? 1 : 0);
    printLines();
    CHECK(logLines("the RTL-SDR stream stopped - ") >= 1);
    CHECK(logLines("back after being reopened") == 1);
    CHECK(!src.faulted());
    CHECK(pull(1000) > 100000);
    src.stop();
}

}  // namespace

int main() {
    if (cascade::testguard::skipUnlessRealHardwareAllowed("test_rtlsdr_rate_live", "opens a real RTL-SDR")) { return 0; }
    std::printf("test_rtlsdr_rate_live\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_rtlsdr_rate_live_" + std::to_string(pid));
    fs::create_directories(dir);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, dir.string());
    }
    setEnv("CASCADE_CONFIG_TEST", "1");
    setEnv("FOXSDR_INSTANCE_SCOPE", "rrl" + std::to_string(pid));
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");

    theEnginesCommandOnTheRadio();
    aRealFaultOnTheRadio();

    return testSummary("test_rtlsdr_rate_live");
}
