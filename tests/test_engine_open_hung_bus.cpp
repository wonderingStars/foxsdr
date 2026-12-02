// test_engine_open_hung_bus.cpp - THE WRITES THE ENGINE MAKES WHEN AN RTL-SDR OPENS MUST NOT ADD UP TO A FREEZE (review of 0.99.118, drivers finding 1).
//
// The change that moved RTL-SDR settings onto the radio's lane covers the commands a person sends. The writes the ENGINE makes itself when an open lands called
// the driver directly on the control thread: the automatic-gain probe, each remembered gain stage, the remembered automatic gain, and (after a recovery) the gains put
// back. Each takes the device lock and, on a dongle that stopped answering just after it opened, costs a USB time-out; four of them in one pass reach the 5 s freeze
// threshold. The crystal correction (setFrequencyCorrectionPpm) is the same call made directly, at install and when the person changes it.
//
// This drives the real Engine with the shipping RTL-SDR driver on a fake wire whose bus hangs the moment the dongle has opened (FakeUsbDevice::controlHoldMs), with a
// remembered manual gain, a remembered automatic gain and a remembered correction for the radio. It holds that
//   A  the open lands, and no single pass of the control thread holds it as long as the write sequence would (the first write that does not answer ends the
//      optional writes: they are not tried again on a bus that has just not answered);
//   B  a correction the person changes reaches the radio on its lane, not on the control thread, and the command returns inside the lane's inline budget
//      (the setting itself is not stored as applied before the radio took it).
// Nothing here opens a radio of the desk (testHooks_.makeDevice, nativeScan); the config folders point at a scratch directory. Run it on the hidden desktop.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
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
#include "core/bias_tee.hpp"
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
namespace cmd = cascade::core::cmd;
using cascade::usb::FakeUsbDevice;
using Ms = std::chrono::milliseconds;

namespace {

const std::string kArgs = "serial=00000001";

std::mutex g_mu;
std::deque<std::unique_ptr<FakeUsbDevice>> g_fakes;
std::atomic<long long> g_samples{0};
std::atomic<FakeUsbDevice*> g_live{nullptr};
std::atomic<std::thread::id> g_ppmThread{};   // the thread the driver's setFrequencyCorrectionPpm last ran on
std::atomic<std::thread::id> g_controlThread{};
std::atomic<bool> g_hangAfterOpen{false};   // the bus stops answering the moment the dongle has opened

// THE SHIPPING DRIVER on a fake wire, wrapped as the engine's device.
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
        std::unique_ptr<FakeUsbDevice> f;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_fakes.empty()) { return false; }
            f = std::move(g_fakes.front());
            g_fakes.pop_front();
        }
        FakeUsbDevice* raw = f.get();
        if (!inner_.openWithTransport(std::move(f), "fake R820T dongle")) { return false; }
        g_live = raw;
        if (g_hangAfterOpen.load()) { raw->controlHoldMs = 500; }   // a dongle that stops answering just after it opens
        return true;
    }
    void closeDevice() override { inner_.closeDevice(); }
    bool isOpen() const override { return inner_.isOpen(); }
    std::vector<cascade::source::GainInfo> gains() const override { return inner_.gains(); }
    bool setGainDb(const std::string& n, double db) override {
                return inner_.setGainDb(n, db);
    }
    double gainDb(const std::string& n) const override { return inner_.gainDb(n); }
    bool autoGainSupported() const override { return inner_.autoGainSupported(); }
    bool setAutoGain(bool on) override { return inner_.setAutoGain(on); }
    bool autoGain() const override { return inner_.autoGain(); }
    std::vector<std::string> antennas() const override { return inner_.antennas(); }
    bool setAntenna(const std::string& n) override { return inner_.setAntenna(n); }
    std::string antenna() const override { return inner_.antenna(); }
    std::vector<double> supportedSampleRatesHz() const override { return inner_.supportedSampleRatesHz(); }
    bool frequencyRangeHz(double& lo, double& hi) const override { return inner_.frequencyRangeHz(lo, hi); }
    bool frequencyGapHz(double& lo, double& hi) const override { return inner_.frequencyGapHz(lo, hi); }
    bool lastCallDidNotAnswer() const override { return inner_.lastCallDidNotAnswer(); }
    bool hasFrequencyCorrection() const override { return inner_.hasFrequencyCorrection(); }
    bool setFrequencyCorrectionPpm(double ppm) override {
        g_ppmThread = std::this_thread::get_id();
        return inner_.setFrequencyCorrectionPpm(ppm);
    }
    bool deviceDead() const override { return inner_.deviceDead(); }
    std::string faultedWhile() const override { return inner_.faultedWhile(); }

private:
    cascade::source::RtlSdrSource inner_;
};

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    if (kind != "rtlsdr") { return nullptr; }
    return std::make_unique<Adapter>();
}

std::vector<cascade::source::NativeDeviceInfo> fakeScan() { return {{"rtlsdr", "Generic RTL2832U", kArgs}}; }
std::vector<cascade::source::SoapyDeviceInfo> fakeSoapy() { return {}; }


std::unique_ptr<FakeUsbDevice> dongle() {
    auto f = std::make_unique<FakeUsbDevice>();
    f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xA4});   // an R820T answers its chip id
    f->answerIn(0, 0x00a0, 0x0600, {0x00});
    f->bulkEndless = true;   // a streaming dongle: samples never run out
    return f;
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const auto dir = fs::temp_directory_path() / ("foxsdr_e4000_gap_" + std::to_string(pid));
    fs::create_directories(dir);
    const std::string s = dir.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

long long msSince(std::chrono::steady_clock::time_point t0) { return std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count(); }

bool waitFor(const std::function<bool()>& pred, int ms) {
    const auto until = std::chrono::steady_clock::now() + Ms(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(Ms(5));
    }
    return pred();
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHooks() {
        Engine::testHooks_.makeDevice = &makeFake;
        Engine::testHooks_.nativeScan = &fakeScan;
        Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    static Engine& eng(AppWindow& a) { return th::engine(a); }
    static void poll(AppWindow& a) {
        passseam::custom(eng(a), [&] {
            eng(a).pollSourceAsync();
            eng(a).pollRadioOps();
        });
    }
    static bool opening(AppWindow& a) { return passseam::read<bool>(eng(a), [&] { return eng(a).rx().deviceOpenPending_; }); }
    static bool open(AppWindow& a) {
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            eng(a).selectSource(AppWindow::kNativeRowBase);
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (opening(a)) {
            poll(a);
            if (msSince(t0) > 20000) { return false; }
            std::this_thread::sleep_for(Ms(2));
        }
        return passseam::read<bool>(eng(a), [&] { return eng(a).rx().device_ != nullptr; });
    }
    static void startReceiver(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).startReceiver(); }); }
    static void stopReceiver(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).stopReceiver("a test"); }); }
    static std::string gainName(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().deviceGainNames_.empty() ? std::string() : eng(a).rx().deviceGainNames_.front(); });
    }
    static void remember(AppWindow& a, const std::string& stage) {
        passseam::on(eng(a), [&] {
            const std::string key = cascade::core::biasTeeRadioKey("rtlsdr", kArgs);
            eng(a).manualGainMemory_[key] = {{stage, 25.0}};
            eng(a).autoGainMemory_[key] = true;
        });
    }
    // THE LONGEST A SINGLE PASS OF THE CONTROL THREAD HELD IT while the next radio was being opened and adopted (milliseconds).
    static long long reopenMaxPassMs(AppWindow& a) {
        long long worst = 0;
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            eng(a).selectSource(AppWindow::kNativeRowBase);
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (opening(a) && msSince(t0) < 20000) {
            long long took = 0;
            passseam::custom(eng(a), [&] {
                const auto p0 = std::chrono::steady_clock::now();
                eng(a).pollSourceAsync();
                eng(a).pollRadioOps();
                took = msSince(p0);
            });
            if (took > worst) { worst = took; }
            std::this_thread::sleep_for(Ms(2));
        }
        return worst;
    }
    static std::string note(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().sourceError_; }); }
    static long long command(AppWindow& a, const FoxCommand& c, FoxCommandResult& out) {
        long long took = 0;
        passseam::on(eng(a), [&] {
            g_controlThread = std::this_thread::get_id();
            const auto p0 = std::chrono::steady_clock::now();
            out = eng(a).applyCommand(c, std::string());
            took = msSince(p0);
        });
        return took;
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

int main() {
    std::printf("test_engine_open_hung_bus\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
#if defined(_WIN32)
    const unsigned long ownPid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long ownPid = static_cast<unsigned long>(getpid());
#endif
    setEnv("FOXSDR_INSTANCE_SCOPE", "ohb" + std::to_string(ownPid));
    isolate();
    Access::installHooks();
    cascade::core::DiagLog::instance().resetForTest();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
    }
    th::TestWindow app;
    // A: the radio is remembered with a manual gain ("TUNER", the one stage an R820T lists) and an automatic gain; its open finds the bus dead the moment the dongle
    // has opened.
    Access::remember(app, "TUNER");
    g_hangAfterOpen = true;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
    }
    const long long worst = Access::reopenMaxPassMs(app);
    std::printf("  open on a bus that stopped answering: the longest control-thread pass was %lld ms\n", worst);
    {
        FakeUsbDevice* const w = g_live.load();
        std::printf("  (diag) wire timeouts %d, control calls %d, source error: %s\n", w != nullptr ? w->controlTimeouts.load() : -1, w != nullptr ? w->controlCalls : -1, Access::note(app).c_str());
    }
    CHECK(worst < 800);   // the writes of the adoption were two time-outs (about 1.1 s) on this thread before; now at most the first one

    // B: the person changes the crystal correction while the bus is still not answering: the command returns inside the lane's inline budget, because the
    // driver call is on the radio's lane (key "ppm"), not on this thread.
    FakeUsbDevice* const wire = g_live.load();
    CHECK(wire != nullptr);
    {
        FoxCommand q = cmd::makeInt(FOXAPP_OP_SET_PPM, 1);
        q.num[0] = 5.0;
        FoxCommandResult res{};
        const long long took = Access::command(app, q, res);
        std::printf("  crystal correction on a bus that is not answering: the command held the control thread %lld ms\n", took);
        CHECK(took < 400);   // a direct driver call is one time-out (500 ms) at least
        CHECK(waitFor([] { return g_ppmThread.load() != std::thread::id{}; }, 4000));   // it did reach the driver...
        CHECK(g_ppmThread.load() != g_controlThread.load());                              // ...and not on the control thread
    }

    if (wire != nullptr) { wire->controlHoldMs = 0; }
    g_hangAfterOpen = false;
    Access::stopReceiver(app);
    return testSummary("test_engine_open_hung_bus");
}
