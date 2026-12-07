// test_rtlsdr_rate_thread.cpp - AN RTL-SDR RATE CHANGE MADE ON A THREAD THAT THEN ENDS MUST NOT LOSE THE STREAM (0.99.119).
//
// Since 0.99.118 the engine sends an RTL-SDR's settings through the radio's lane (core/radio_op_lane.cpp), one thread per call, ended when the call returns. A rate
// change stops the bulk stream and starts it again, so the new ring's reads were queued by that thread - and Windows cancels a thread's pending I/O when the thread
// ends. The reader then got "a bulk read failed (Windows error 995)", restarted the stream and filed a problem report (recovered.streamback): after every rate
// change by hand, and at every first start once first sound ran.
//
//   0  the rule itself, on a real overlapped read (Windows): a read queued by a thread that ends is cancelled with 995; one queued by a thread that lives is not.
//   1  the shipping driver on a stand-in dongle that keeps that rule: a rate change from a short-lived thread loses nothing and reports nothing, again and again.
//   2  a read that really fails after a rate change is reported exactly as before - error 31, and also a 995 that no ending thread explains.
//   3  a stream that will not start again after a rate change is still a fault, and the change says so.
//   4  a stop that arrives during a rate change: both come back, and the radio starts again.
//   5  the engine's own command, through the radio's lane.
//
// No radio is opened. Silent (silent_audio.hpp). SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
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
#include "pass_seam.hpp"
#include "source/device_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"
#include "usb/usb_fake.hpp"

namespace fs = std::filesystem;
using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;

namespace {

bool waitFor(const std::function<bool()>& pred, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

int logLines(const char* needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

std::unique_ptr<FakeUsbDevice> dongle() {
    auto f = std::make_unique<FakeUsbDevice>();
    f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xA4});   // an R820T
    f->answerIn(0, 0x00a0, 0x0600, {0x00});
    f->bulkEndless = true;
    f->cancelsReadsOfAnEndedThread = true;
    return f;
}

std::size_t drain(RtlSdrSource& src, std::size_t want, int ms) {
    std::vector<std::complex<float>> buf(want);
    std::size_t total = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (total < want && std::chrono::steady_clock::now() < until) { total += src.read(buf.data(), want - total); }
    return total;
}

// What the radio's lane does with a setting: a thread of its own, which ends when the call returns.
bool rateFromAShortLivedThread(RtlSdrSource& src, double hz) {
    bool ok = false;
    std::thread([&] { ok = src.setSampleRateHz(hz); }).join();
    return ok;
}

// Time enough for the reader to meet a cancelled read and say so.
void settle(RtlSdrSource& src) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    while (std::chrono::steady_clock::now() < until) { (void)drain(src, 4096, 100); }
}

struct Opened {
    RtlSdrSource src;
    FakeUsbDevice* live = nullptr;
    Opened() {
        auto f = dongle();
        live = f.get();
        CHECK(src.openWithTransport(std::move(f), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(drain(src, 65536, 3000) == 65536);
        cascade::core::DiagLog::instance().resetForTest();
    }
};

#if defined(_WIN32)
void theRuleItself() {
    std::printf("0  Windows: whose read is cancelled when a thread ends\n");
    const std::string name = "\\\\.\\pipe\\foxsdr-rate-thread-" + std::to_string(_getpid());
    const HANDLE server = CreateNamedPipeA(name.c_str(), PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    CHECK(server != INVALID_HANDLE_VALUE);
    const HANDLE client = CreateFileA(name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    CHECK(client != INVALID_HANDLE_VALUE);

    static char buf[64];
    OVERLAPPED ov{};
    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    DWORD issued = 0;
    std::thread([&] { issued = ReadFile(server, buf, sizeof(buf), nullptr, &ov) != FALSE ? 0 : GetLastError(); }).join();
    CHECK(issued == ERROR_IO_PENDING);
    CHECK(WaitForSingleObject(ov.hEvent, 3000) == WAIT_OBJECT_0);   // it completes although nothing was written
    DWORD moved = 0;
    const BOOL ok = GetOverlappedResult(server, &ov, &moved, FALSE);
    const DWORD err = ok != FALSE ? 0 : GetLastError();
    std::printf("      queued by a thread that ended: error %lu\n", static_cast<unsigned long>(err));
    CHECK(err == ERROR_OPERATION_ABORTED);   // 995

    ResetEvent(ov.hEvent);
    CHECK(ReadFile(server, buf, sizeof(buf), nullptr, &ov) == FALSE);
    CHECK(GetLastError() == ERROR_IO_PENDING);
    CHECK(WaitForSingleObject(ov.hEvent, 300) == WAIT_TIMEOUT);   // queued by a living thread: still waiting
    CancelIo(server);
    (void)GetOverlappedResult(server, &ov, &moved, TRUE);
    CloseHandle(ov.hEvent);
    CloseHandle(client);
    CloseHandle(server);
}
#endif

void aRateChangeLosesNothing() {
    std::printf("1  a rate change from a thread that ends\n");
    Opened o;
    const double rates[] = {1024000.0, 2048000.0, 2400000.0};
    for (const double hz : rates) {
        const int startsBefore = o.live->streamStarts;
        CHECK(rateFromAShortLivedThread(o.src, hz));
        settle(o.src);
        std::printf("      %.0f S/s: stream starts %d -> %d, stopped lines %d, restart lines %d\n", hz, startsBefore, o.live->streamStarts,
                    logLines("stream stopped"), logLines("back after a restart"));
        CHECK(logLines("the RTL-SDR stream stopped") == 0);
        CHECK(logLines("back after a restart") == 0);      // (the line that goes with recovered.streamback)
        CHECK(o.live->streamStarts == startsBefore + 1);   // the rate change's own start and no other
        CHECK(o.src.sampleRateHz() == hz);
        CHECK(!o.src.faulted());
        CHECK(drain(o.src, 65536, 3000) == 65536);
    }
    o.src.stop();
}

void aRealFailureIsStillReported() {
    std::printf("2  a read that really fails after a rate change\n");
    for (const char* text : {"a bulk read failed (Windows error 31)", "a bulk read failed (Windows error 995)"}) {
        Opened o;
        std::atomic<bool> arm{true};
        // Set while the reader is shut out of the device: one read, well after the ring has gone round, fails.
        o.live->onBeginBulk = [&](FakeUsbDevice& d) {
            if (!arm.exchange(false)) { return; }
            d.failBulkText = text;
            d.failBulkReadsAt = {d.bulkReads + 40};
        };
        CHECK(rateFromAShortLivedThread(o.src, 1024000.0));
        CHECK(waitFor([&] { (void)drain(o.src, 4096, 50); return logLines("back after a restart") == 1; }, 5000));
        std::printf("      %s: stopped lines %d, restart lines %d\n", text, logLines("stream stopped - "), logLines("back after a restart"));
        CHECK(logLines("the RTL-SDR stream stopped - read: ") == 1);
        CHECK(logLines(text) >= 1);
        CHECK(!o.src.faulted());
        o.src.stop();
    }
}

void aStreamThatWillNotComeBackIsAFault() {
    std::printf("3  the stream will not start again\n");
    Opened o;
    o.live->failBeginBulkAfter = o.live->beginBulkCalls;
    CHECK(!rateFromAShortLivedThread(o.src, 1024000.0));
    std::printf("      faulted %d: %s\n", o.src.faulted() ? 1 : 0, o.src.lastError());
    CHECK(o.src.faulted());
    o.src.stop();
}

void aStopDuringARateChange() {
    std::printf("4  stop during a rate change\n");
    for (int i = 0; i < 6; ++i) {
        Opened o;
        o.live->controlHoldMs = 40;   // the change takes a moment, so that the stop can land in it
        o.live->controlHoldTransfers = 1;
        const auto t0 = std::chrono::steady_clock::now();
        std::thread change([&] { (void)o.src.setSampleRateHz(1024000.0); });
        std::this_thread::sleep_for(std::chrono::milliseconds(i * 10));
        o.src.stop();
        change.join();
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ms < 3000);
        CHECK(!o.src.running());
        o.live->controlHoldMs = 0;
        CHECK(!o.src.faulted());
        CHECK(o.src.start());
        CHECK(drain(o.src, 65536, 3000) == 65536);
        o.src.stop();
    }
}

// ---- 5: the engine ----------------------------------------------------------------------------------------------------------------------------------------------
std::atomic<long long> g_samples{0};
std::atomic<FakeUsbDevice*> g_live{nullptr};

class Adapter final : public cascade::source::DeviceSource {
public:
    bool start() override { return inner_.start(); }
    void stop() override { inner_.stop(); }
    bool running() const override { return inner_.running(); }
    bool selfPaced() const override { return inner_.selfPaced(); }
    double sampleRateHz() const override { return inner_.sampleRateHz(); }
    bool setSampleRateHz(double hz) override { return inner_.setSampleRateHz(hz); }
    double centerFrequencyHz() const override { return inner_.centerFrequencyHz(); }
    bool setCenterFrequencyHz(double hz) override { return inner_.setCenterFrequencyHz(hz); }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        const std::size_t got = inner_.read(dst, n);
        g_samples.fetch_add(static_cast<long long>(got));
        return got;
    }
    const char* name() const override { return inner_.name(); }
    const char* lastError() const override { return inner_.lastError(); }
    bool faulted() const override { return inner_.faulted(); }
    const char* driverKey() const override { return "rtlsdr"; }
    bool open(const std::string&) override {
        auto f = dongle();
        FakeUsbDevice* raw = f.get();
        if (!inner_.openWithTransport(std::move(f), "fake R820T dongle")) { return false; }
        g_live = raw;
        return true;
    }
    void closeDevice() override { inner_.closeDevice(); }
    bool isOpen() const override { return inner_.isOpen(); }
    std::vector<cascade::source::GainInfo> gains() const override { return inner_.gains(); }
    bool setGainDb(const std::string& n, double db) override { return inner_.setGainDb(n, db); }
    double gainDb(const std::string& n) const override { return inner_.gainDb(n); }
    bool autoGainSupported() const override { return inner_.autoGainSupported(); }
    bool setAutoGain(bool on) override { return inner_.setAutoGain(on); }
    bool autoGain() const override { return inner_.autoGain(); }
    std::vector<std::string> antennas() const override { return inner_.antennas(); }
    bool setAntenna(const std::string& n) override { return inner_.setAntenna(n); }
    std::string antenna() const override { return inner_.antenna(); }
    std::vector<double> supportedSampleRatesHz() const override { return inner_.supportedSampleRatesHz(); }
    bool frequencyRangeHz(double& lo, double& hi) const override { return inner_.frequencyRangeHz(lo, hi); }
    bool deviceDead() const override { return inner_.deviceDead(); }
    std::string faultedWhile() const override { return inner_.faultedWhile(); }

private:
    RtlSdrSource inner_;
};

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    if (kind != "rtlsdr") { return nullptr; }
    return std::make_unique<Adapter>();
}
std::vector<cascade::source::NativeDeviceInfo> fakeScan() { return {{"rtlsdr", "Generic RTL2832U", "serial=00000001"}}; }
std::vector<cascade::source::SoapyDeviceInfo> fakeSoapy() { return {}; }

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static void scanNative(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); }); }
    static void selectNative(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase + i); }); }
    static void startReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startReceiver(); }); }
    static void stopReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("a test"); }); }
    static void setRate(AppWindow& a, double hz) {
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(cascade::core::cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, hz)); });
    }
    static void pass(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).pollRadioOps(); }); }
    static double rate(AppWindow& a) { return passseam::read<double>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.activeSource().sampleRateHz(); }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

void theEnginesCommand() {
    std::printf("5  the engine's rate command, through the radio's lane\n");
    Access::installHooks();
    cascade::core::DiagLog::instance().resetForTest();
    th::TestWindow app;
    Access::scanNative(app);
    Access::selectNative(app, 0);
    CHECK(Access::settle(app));
    Access::startReceiver(app);
    CHECK(waitFor([] { return g_samples.load() > 100000; }, 8000));
    FakeUsbDevice* live = g_live.load();
    CHECK(live != nullptr);
    if (live == nullptr) { return; }
    const int startsBefore = live->streamStarts;
    Access::setRate(app, 1024000.0);
    CHECK(waitFor([&] { Access::pass(app); return live->streamStarts > startsBefore; }, 5000));
    const long long at = g_samples.load();
    (void)waitFor([&] { Access::pass(app); return false; }, 800);
    std::printf("      rate %.0f, stream starts %d -> %d, stopped lines %d, restart lines %d, samples %lld more\n", Access::rate(app), startsBefore, live->streamStarts,
                logLines("stream stopped"), logLines("back after a restart"), g_samples.load() - at);
    CHECK(Access::rate(app) == 1024000.0);
    CHECK(logLines("the RTL-SDR stream stopped") == 0);
    CHECK(logLines("back after a restart") == 0);
    CHECK(live->streamStarts == startsBefore + 1);
    CHECK(g_samples.load() > at + 100000);
    Access::stopReceiver(app);
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_rate_thread\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_rtlsdr_rate_thread_" + std::to_string(pid));
    fs::create_directories(dir);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, dir.string());
    }
    setEnv("CASCADE_CONFIG_TEST", "1");
    setEnv("FOXSDR_INSTANCE_SCOPE", "rrt" + std::to_string(pid));
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");

#if defined(_WIN32)
    theRuleItself();
#endif
    aRateChangeLosesNothing();
    aRealFailureIsStillReported();
    aStreamThatWillNotComeBackIsAFault();
    aStopDuringARateChange();
    theEnginesCommand();

    return testSummary("test_rtlsdr_rate_thread");
}
