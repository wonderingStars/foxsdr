// A STEP OF THE CONTROL PASS THAT TOOK TOO LONG IS NAMED IN THE LOG, AND SO IS THE RADIO REQUEST IT WAITED ON (lane E6, CF2, report B560FFA20BB40B16).
//
// THE FIELD CASE. A freeze report on a 0.99.117 PC with an RX888 open could not say what had taken the control thread 5 s: its stalled stack was unreadable, its pass
// step was read after the thread had moved on, and nothing in its log named the step. A stall that is OVER by the time its report is taken leaves no stack at all that
// shows it, so the pass has to say it itself.
//
//   A  A SLOW RADIO CALL INSIDE THE `workers` STEP: the real RX888 driver over the stand-in firmware (tests/rx888_fake_usb.hpp), whose VHF tuner takes 1300 ms to
//      tune. The radio is chosen through the engine; its open finishes in the pass's `workers` step, which carries the receiver's frequency (100 MHz, above the HF
//      port's 32 MHz) across to the new radio - an HF to VHF switch, on the pass. The log must name the worker step, the pass step and the radio operation with the
//      time of each USB request in it.
//   B  THE WAIT BETWEEN PASSES THAT DID NOT END: the control thread is held (SuspendThread) for 1500 ms while it waits for its next pass; the log must say the wait
//      itself took that long - which no step's timing can.
//   C  CONTROL: a healthy radio's open and a healthy free-running second write none of these lines.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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

#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "engine/engine_host.hpp"
#include "rx888_fake_usb.hpp"
#include "source/rx888_source.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using cascade::engine::ControlThreadOptions;
using cascade::engine::Engine;
using cascade::test::FakeRx888Bus;
using cascade::test::FakeRx888Usb;

namespace {

// The bus the engine's "rx888" radio is opened on, and how slow its VHF tuner is. Set by each case before the radio is chosen.
std::shared_ptr<FakeRx888Bus> g_bus;

std::unique_ptr<cascade::source::DeviceSource> makeRx888(const std::string& kind) {
    if (kind != "rx888") { return nullptr; }
    auto radio = std::make_unique<cascade::source::Rx888Source>();
    std::shared_ptr<FakeRx888Bus> bus = g_bus;
    radio->setTransportForTest([bus] { return bus->list(); }, [bus](const std::string& p, std::string& e) { return bus->open(p, e); });
    // The driver times its own requests on the firmware's clock, so "TESTFX3 1300 ms" is exact.
    std::shared_ptr<FakeRx888Usb> dev = bus->deviceFor(FakeRx888Bus::kPidStreamer);
    radio->setClockForTest([dev] { return dev->nowMs(); });
    return radio;
}

std::vector<cascade::source::NativeDeviceInfo> oneRx888() { return {{"rx888", "RX888mk2 (serial 0001)", "serial=0001"}}; }
std::vector<cascade::source::SoapyDeviceInfo> noSoapy() { return {}; }

void setEnv(const char* n, const std::string& v) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(n, v.c_str());
    _putenv_s(n, v.c_str());
#else
    ::setenv(n, v.c_str(), 1);
#endif
}

fs::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_pass_slow_step_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch / "plugins");
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, g_scratch.string());
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

// The lines of the log ring that hold `needle`.
std::vector<std::string> logLines(const std::string& needle) {
    std::vector<std::string> out;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { out.push_back(line); }
    }
    return out;
}

void printLog(const char* what) {
    std::printf("  log (%s):\n", what);
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find("took") != std::string::npos || line.find("source:") != std::string::npos) { std::printf("    %s\n", line.c_str()); }
    }
}

// The number after `before` in the first line holding it, or -1.
long long numberAfter(const std::vector<std::string>& lines, const std::string& before) {
    for (const std::string& line : lines) {
        const std::size_t at = line.find(before);
        if (at != std::string::npos) { return std::strtoll(line.c_str() + at + before.size(), nullptr, 10); }
    }
    return -1;
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void installHooks() {
        Engine::testHooks_.makeDevice = &makeRx888;
        Engine::testHooks_.nativeScan = &oneRx888;
        Engine::testHooks_.soapyScan = &noSoapy;
    }
    static void run(Engine& e) { e.startReceiver(); }
    static void chooseRx888(Engine& e) {
        e.scanNative();
        e.selectSource(Engine::kNativeRowBase);
    }
    static bool radioOpen(Engine& e) { return e.rx().device_ != nullptr && !e.rx().deviceOpenPending_; }
    static double centreHz(Engine& e) { return e.rx().pipeline_.activeSource().centerFrequencyHz(); }
};
}  // namespace cascade::gui
using A = cascade::gui::AppWindowTestAccess;

namespace {

// Opens the stand-in RX888 through the engine, passes on this thread. `tuneWorkMs`: how long its VHF tuner takes to tune.
void openRx888(Engine& e, unsigned tuneWorkMs) {
    g_bus = std::make_shared<FakeRx888Bus>();
    g_bus->addStreamer("0001");
    g_bus->deviceFor(FakeRx888Bus::kPidStreamer)->tunerTuneWorkMs.store(tuneWorkMs);
    // (the stand-in's time passes for real, so the pass really takes it)
    g_bus->deviceFor(FakeRx888Bus::kPidStreamer)->realMsPerVirtualSecond.store(tuneWorkMs > 0 ? 1000u : 0u);
    for (int i = 0; i < 3; ++i) { e.controlPass(); }
    A::run(e);  // the field's receiver was running: the carry-across retune stops the stream, switches the front end and starts it again
    A::chooseRx888(e);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!A::radioOpen(e) && std::chrono::steady_clock::now() < end) {
        e.controlPass();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (int i = 0; i < 3; ++i) { e.controlPass(); }
}

void testHealthy() {
    std::printf("  C: a healthy radio's open writes no slow-step line\n");
    cascade::core::DiagLog::instance().resetForTest();
    Engine e;
    e.initialise();
    openRx888(e, 0);
    CHECK(A::radioOpen(e));
    CHECK(A::centreHz(e) > 32.0e6);  // (the carry-across went to VHF here too: the same path as A, only quick)
    CHECK(logLines("on the control thread").empty());
    CHECK(logLines("rx888: a retune took").empty());
    printLog("healthy");
}

void testSlowRadio() {
    std::printf("  A: a slow RX888 tuner, on the pass, in the workers step\n");
    cascade::core::DiagLog::instance().resetForTest();
    Engine e;
    e.initialise();
    openRx888(e, 1300);
    CHECK(A::radioOpen(e));
    CHECK(A::centreHz(e) > 32.0e6);
    printLog("slow tuner");
    // The worker step, by name, and the pass step it belongs to - each with at least the 1300 ms the tuner took.
    CHECK(numberAfter(logLines("engine pass: workers, source open or scan took "), "source open or scan took ") >= 1300);
    CHECK(numberAfter(logLines("engine pass: the workers step took "), "the workers step took ") >= 1300);
    // The radio operation, with the request that waited: the TESTFX3 sent after TUNERTUNE is the one the tuner's work is paid by.
    const std::vector<std::string> op = logLines("rx888: a retune took ");
    CHECK(op.size() == 1u);
    CHECK(numberAfter(op, "a retune took ") >= 1300);
    // Every request of the retune, in order (over as many log lines as they need: a line holds 191 characters, and an HF-to-VHF switch has eleven).
    std::string requests;
    for (const std::string& line : logLines("rx888: retune requests: ")) { requests += line.substr(line.find("rx888: retune requests: ") + 24) + ", "; }
    std::printf("      the retune's requests: %s\n", requests.c_str());
    CHECK(requests.find("STOPFX3 ") == 0);
    CHECK(requests.find("TUNERINIT ") != std::string::npos);
    CHECK(requests.find("TUNERTUNE 0 ms, TESTFX3 1300 ms") != std::string::npos);
    CHECK(requests.find("STARTFX3 ") != std::string::npos);
}

void testHeldWait() {
    std::printf("  B: the control thread held while it waits for its next pass\n");
#if defined(_WIN32)
    cascade::core::DiagLog::instance().resetForTest();
    Engine e;
    e.initialise();
    ControlThreadOptions o;
    o.period = std::chrono::milliseconds(16);
    o.floor = std::chrono::milliseconds(2);
    o.watchdogThresholdMs = 20000;
    e.startControlThread(o);
    DWORD tid = 0;
    CHECK(e.runOnPass([&] { tid = ::GetCurrentThreadId(); }));
    CHECK(tid != 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(1000));
    CHECK(logLines("on the control thread").empty());  // (a healthy free-running second says nothing)
    HANDLE h = ::OpenThread(THREAD_SUSPEND_RESUME, FALSE, tid);
    CHECK(h != nullptr);
    // Held between passes: tried until the hold lands in the wait (the pass itself is a fraction of the 16 ms period, so it all but always does).
    bool said = false;
    for (int attempt = 0; attempt < 5 && !said && h != nullptr; ++attempt) {
        CHECK(::SuspendThread(h) != static_cast<DWORD>(-1));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        CHECK(::ResumeThread(h) != static_cast<DWORD>(-1));
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        said = !logLines("engine pass: the wait between passes took ").empty();
    }
    if (h != nullptr) { ::CloseHandle(h); }
    CHECK(said);
    CHECK(numberAfter(logLines("engine pass: the wait between passes took "), "the wait between passes took ") >= 1400);
    printLog("held wait");
    e.stopControlThread();
#else
    std::printf("      (Windows only: the test holds the thread with SuspendThread)\n");
#endif
}

}  // namespace

int main() {
    isolate();
    A::installHooks();
    testHealthy();
    testSlowRadio();
    testHeldWait();
    std::error_code ec;
    if (g_checksFailed == 0) { fs::remove_all(g_scratch, ec); }
    return testSummary("test_pass_slow_step");
}
