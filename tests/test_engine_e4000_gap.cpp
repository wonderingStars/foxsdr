// test_engine_e4000_gap.cpp - A TUNE INTO THE E4000 GAP SAYS WHY ON SCREEN (review of 0.99.118, drivers finding 3, the engine half).
//
// The E4000 cannot tune 975 to 1300 MHz, inside the 64 to 1700 MHz range it publishes. Engine::noteTuneRefused answered a refusal inside the published range with
// nothing (a busy driver), so a tune to 1090 MHz left the dial where it was and no sentence, log line or note said why. This drives the real Engine with the shipping
// RTL-SDR driver on a fake E4000 wire (no radio is opened; NO REAL E4000 HAS BEEN TRIED), retunes into the gap, and holds that the note a person sees says the radio
// cannot tune there and names the gap, that the dial stays, and that a tune just outside the gap lands and leaves no such note. Run it on the hidden desktop.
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
#include "core/diag_log.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "pass_seam.hpp"
#include "source/device_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"
#include "rtlsdr_fake_tuners.hpp"
#include "usb/usb_fake.hpp"

namespace fs = std::filesystem;
namespace cmd = cascade::core::cmd;
using cascade::usb::FakeUsbDevice;
using Ms = std::chrono::milliseconds;
using faketuners::E4000Chip;

namespace {

const std::string kArgs = "serial=00000001";

std::mutex g_mu;
std::deque<std::unique_ptr<FakeUsbDevice>> g_fakes;
std::atomic<long long> g_samples{0};
std::atomic<FakeUsbDevice*> g_live{nullptr};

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
        if (!inner_.openWithTransport(std::move(f), "fake E4000 dongle")) { return false; }
        g_live = raw;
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

std::shared_ptr<E4000Chip> g_chip;

std::unique_ptr<FakeUsbDevice> dongle() {
    auto f = faketuners::e4000Dongle(g_chip);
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
    static void retune(AppWindow& a, double hz) { passseam::on(eng(a), [&] { eng(a).applyRetuneNow(hz); }); }
    static std::string note(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().tuneMismatchNote_; }); }
    static double centre(AppWindow& a) { return passseam::read<double>(eng(a), [&] { return eng(a).rx().device_->centerFrequencyHz(); }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

int main() {
    std::printf("test_engine_e4000_gap\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
#if defined(_WIN32)
    const unsigned long ownPid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long ownPid = static_cast<unsigned long>(getpid());
#endif
    setEnv("FOXSDR_INSTANCE_SCOPE", "e4g" + std::to_string(ownPid));
    isolate();
    Access::installHooks();
    cascade::core::DiagLog::instance().resetForTest();
    g_chip = std::make_shared<E4000Chip>();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
    }
    th::TestWindow app;
    CHECK(Access::open(app));
    Access::startReceiver(app);
    CHECK(waitFor([] { return g_samples.load() > 20000; }, 8000));

    Access::retune(app, 200000000.0);
    CHECK(std::fabs(Access::centre(app) - 200000000.0) < 1.0);

    // INTO THE GAP: the dial stays, and the note says why.
    Access::retune(app, 1090000000.0);
    const std::string said = Access::note(app);
    std::printf("  tune to 1090 MHz: centre %.0f Hz, note: %s\n", Access::centre(app), said.c_str());
    CHECK(std::fabs(Access::centre(app) - 200000000.0) < 1.0);
    CHECK(said.find("cannot tune") != std::string::npos);
    CHECK(said.find("gap") != std::string::npos);

    // JUST OUTSIDE THE GAP it lands, and the gap sentence is gone.
    Access::retune(app, 1300000000.0);
    CHECK(std::fabs(Access::centre(app) - 1300000000.0) < 1.0);
    CHECK(Access::note(app).find("gap") == std::string::npos);

    Access::stopReceiver(app);
    return testSummary("test_engine_e4000_gap");
}
