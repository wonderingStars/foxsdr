// test_rtlsdr_gain_hang.cpp - A HUNG USB TRANSFER TO AN RTL-SDR MUST NOT FREEZE THE PROGRAM (lane E43, 0.99.118).
//
// THE FIELD FACT (2 Dec 2026, 0.99.117, an RTL-SDR Blog V4): the engine's control thread stalled 5.0 s (and was away 10.7 s) inside RtlSdrSource::setGainDb, called from
// Engine::applyCommand, down through chipGain, TunerR82xx::write and Rtl2832u::i2cWrite to WinUsbDevice::control. Every transfer was bounded (500 ms), but a gain
// change is about twenty of them, and each waited out its own timeout; and the setting ran on the control thread itself, where only an SDRplay's was kept off it.
//
// This drives the real Engine with the SHIPPING RTL-SDR driver on a fake USB wire whose control transfers can be held (FakeUsbDevice::controlHoldMs: a bus that has
// stopped answering, honouring the caller's timeout the way the WinUSB transport does). It holds, in order:
//   1. a healthy radio: a gain change lands at once and arrives on a thread that is not the control thread;
//   2. a HUNG bus: the gain command returns to the control thread within the lane's inline budget, not after the sum of the timeouts; the driver tries the bus once
//      (one timeout) for the whole operation, not once per register write; the window is told in plain words and the slider shows what the radio really has; the
//      samples keep flowing;
//   3. several gain commands while hung: the latest value wins when the bus answers again;
//   4. the bus answers again: the next change lands (the radio is usable, not condemned);
//   5. a retune and a rate change on a hung bus leave the control thread free too.
// Nothing here opens a radio of the desk (testHooks_.makeDevice, nativeScan); the config folders point at a scratch directory. Run it on the hidden desktop.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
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
std::atomic<std::thread::id> g_gainThread{};   // the thread the driver's setGainDb last ran on
std::atomic<std::thread::id> g_tuneThread{};   // ...and setCenterFrequencyHz

// THE SHIPPING DRIVER on a fake wire, wrapped as the engine's device; it says which thread each setter arrived on.
class Adapter final : public cascade::source::DeviceSource {
public:
    bool start() override { return inner_.start(); }
    void stop() override { inner_.stop(); }
    bool running() const override { return inner_.running(); }
    bool selfPaced() const override { return inner_.selfPaced(); }
    double sampleRateHz() const override { return inner_.sampleRateHz(); }
    bool setSampleRateHz(double hz) override { return inner_.setSampleRateHz(hz); }
    double centerFrequencyHz() const override { return inner_.centerFrequencyHz(); }
    bool setCenterFrequencyHz(double hz) override {
        g_tuneThread = std::this_thread::get_id();
        return inner_.setCenterFrequencyHz(hz);
    }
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
        return true;
    }
    void closeDevice() override { inner_.closeDevice(); }
    bool isOpen() const override { return inner_.isOpen(); }
    std::vector<cascade::source::GainInfo> gains() const override { return inner_.gains(); }
    bool setGainDb(const std::string& n, double db) override {
        g_gainThread = std::this_thread::get_id();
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
    const auto dir = fs::temp_directory_path() / ("foxsdr_rtlsdr_gain_hang_" + std::to_string(pid));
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

// What one command did to the control thread.
struct Seen {
    long long ms = 0;
    std::thread::id control;
    FoxCommandResult result{};
};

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
    static bool laneBusy(AppWindow& a) { return passseam::read<bool>(eng(a), [&] { return eng(a).rx().radioOps_.busy(); }); }
    static bool settle(AppWindow& a, long long within) {
        const auto t0 = std::chrono::steady_clock::now();
        while (msSince(t0) < within) {
            poll(a);
            if (!laneBusy(a)) { return true; }
            std::this_thread::sleep_for(Ms(10));
        }
        return false;
    }
    template <class Work>
    static Seen watch(AppWindow& a, Work work) {
        Seen s;
        passseam::on(eng(a), [&] {
            s.control = std::this_thread::get_id();
            const auto t0 = std::chrono::steady_clock::now();
            work(eng(a), s);
            s.ms = msSince(t0);
        });
        return s;
    }
    static Seen command(AppWindow& a, const FoxCommand& c, const std::string& longText = {}) {
        return watch(a, [&](Engine& e, Seen& s) { s.result = e.applyCommand(c, longText); });
    }
    static Seen command(AppWindow& a, const cmd::QueuedCommand& q) { return command(a, q.c, q.longText); }
    static Seen retune(AppWindow& a, double hz) {
        return watch(a, [&](Engine& e, Seen&) { e.applyRetuneNow(hz); });
    }
    static std::string gainName(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().deviceGainNames_.empty() ? std::string() : eng(a).rx().deviceGainNames_.front(); });
    }
    static double gainShown(AppWindow& a, const std::string& name) {
        return passseam::read<double>(eng(a), [&] {
            for (std::size_t i = 0; i < eng(a).rx().deviceGainNames_.size() && i < eng(a).rx().deviceGainsDb_.size(); ++i) {
                if (eng(a).rx().deviceGainNames_[i] == name) { return static_cast<double>(eng(a).rx().deviceGainsDb_[i]); }
            }
            return -999.0;
        });
    }
    static double gainReadback(AppWindow& a, const std::string& name) {
        return passseam::read<double>(eng(a), [&] { return eng(a).rx().device_->gainDb(name); });
    }
    static std::string sourceError(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().sourceError_; }); }
    static double rateNow(AppWindow& a) { return passseam::read<double>(eng(a), [&] { return eng(a).rx().pipeline_.activeSource().sampleRateHz(); }); }
    static double otherRate(AppWindow& a) {
        return passseam::read<double>(eng(a), [&] {
            const double now = eng(a).rx().pipeline_.activeSource().sampleRateHz();
            for (const double r : eng(a).rx().deviceRatesHz_) {
                if (r != now) { return r; }
            }
            return now;
        });
    }
    static bool bannerUp(AppWindow& a) {
        return passseam::read<bool>(eng(a), [&] {
            Engine::SlowRadio s;
            return eng(a).slowRadioOf(0, s);
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

namespace {

cmd::QueuedCommand gainCommand(const std::string& name, double db) { return cmd::makeText(FOXAPI_OP_SET_GAIN, name, 0, 0, db); }

}  // namespace

int main() {
    std::printf("test_rtlsdr_gain_hang\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
#if defined(_WIN32)
    const unsigned long ownPid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long ownPid = static_cast<unsigned long>(getpid());
#endif
    setEnv("FOXSDR_INSTANCE_SCOPE", "rgh" + std::to_string(ownPid));
    isolate();
    Access::installHooks();
    cascade::core::DiagLog::instance().resetForTest();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
    }
    th::TestWindow app;
    CHECK(Access::open(app));
    Access::startReceiver(app);
    CHECK(waitFor([] { return g_samples.load() > 20000; }, 8000));
    FakeUsbDevice* const wire = g_live.load();
    CHECK(wire != nullptr);
    if (wire == nullptr) { return testSummary("test_rtlsdr_gain_hang"); }
    const std::string name = Access::gainName(app);
    std::printf("  the first gain stage the radio lists: %s\n", name.c_str());
    CHECK(!name.empty());

    // 1. A HEALTHY RADIO: the gain lands, and not on the control thread.
    {
        const Seen s = Access::command(app, gainCommand(name, 30.0));
        std::printf("  healthy: gain command took %lld ms, status %d, driver thread %s the control thread\n", s.ms, static_cast<int>(s.result.status),
                    g_gainThread.load() == s.control ? "is" : "is not");
        CHECK(s.result.status == FOXAPI_OK);
        CHECK(g_gainThread.load() != std::thread::id{});
        CHECK(g_gainThread.load() != s.control);   // no dongle write runs on the control thread
        CHECK(Access::settle(app, 3000));
        CHECK(Access::gainReadback(app, name) > 25.0);
    }

    // 2. A HUNG BUS. Each transfer now runs the whole 500 ms bound and times out.
    const double shownBefore = Access::gainShown(app, name);
    const double readBefore = Access::gainReadback(app, name);
    wire->controlHoldMs = 500;
    const int timeoutsBefore = wire->controlTimeouts.load();
    {
        const Seen s = Access::command(app, gainCommand(name, 10.0));
        std::printf("  hung bus: the gain command held the control thread %lld ms\n", s.ms);
        CHECK(s.ms < 1000);   // the lane's inline budget (250 ms) and slack: not the ten seconds of the field report
        CHECK(Access::settle(app, 8000));
        const int timeouts = wire->controlTimeouts.load() - timeoutsBefore;
        std::printf("  hung bus: the driver waited out %d transfer timeout(s) for that one change\n", timeouts);
        CHECK(timeouts >= 1);
        CHECK(timeouts <= 2);   // one operation costs one timeout, not one per register write
        const std::string said = Access::sourceError(app);
        std::printf("  the status line says: %s\n", said.c_str());
        CHECK(said.find("did not answer") != std::string::npos);   // plain words: the radio did not answer
        CHECK(Access::gainShown(app, name) == shownBefore || Access::gainShown(app, name) == readBefore ||
              Access::gainShown(app, name) == Access::gainReadback(app, name));   // the slider shows what the radio really has, not the request
        CHECK(Access::gainShown(app, name) != 10.0);
        // the samples keep flowing while the bus is hung
        const long long at = g_samples.load();
        std::this_thread::sleep_for(Ms(1500));
        std::printf("  hung bus: %lld samples more in 1.5 s\n", g_samples.load() - at);
        CHECK(g_samples.load() - at > 20000);
    }

    // 3. SEVERAL GAIN COMMANDS WHILE HUNG: the latest value wins once the bus answers.
    {
        long long worst = 0;
        for (const double db : {10.0, 15.0, 20.0, 25.0}) {
            const Seen s = Access::command(app, gainCommand(name, db));
            if (s.ms > worst) { worst = s.ms; }
        }
        wire->controlHoldMs = 0;   // the bus answers again while the first of them is still waiting out its timeout
        std::printf("  four gain commands on a hung bus: the slowest held the control thread %lld ms\n", worst);
        CHECK(worst < 450);   // each is handed to the lane at once: no wait for the device the stuck call holds (a readback may wait only 50 ms)
        CHECK(Access::settle(app, 8000));
        const double now = Access::gainReadback(app, name);
        std::printf("  after the bus answered: the radio has %.1f dB (the last ask was 25.0)\n", now);
        CHECK(now > 21.0 && now < 29.0);
    }

    // 4. THE RADIO IS USABLE AGAIN: the next change lands.
    {
        const int timeoutsNow = wire->controlTimeouts.load();
        const Seen s = Access::command(app, gainCommand(name, 12.0));
        CHECK(Access::settle(app, 3000));
        const double now = Access::gainReadback(app, name);
        std::printf("  bus answering: gain command status %d, the radio has %.1f dB\n", static_cast<int>(s.result.status), now);
        CHECK(now > 8.0 && now < 16.0);
        CHECK(wire->controlTimeouts.load() == timeoutsNow);
    }

    // 5. A RETUNE AND A RATE CHANGE ON A HUNG BUS leave the control thread free as well.
    wire->controlHoldMs = 500;
    {
        const Seen s = Access::retune(app, 101.5e6);
        std::printf("  hung bus: the retune held the control thread %lld ms; driver thread %s the control thread\n", s.ms, g_tuneThread.load() == s.control ? "is" : "is not");
        CHECK(s.ms < 1000);
        CHECK(g_tuneThread.load() != s.control);
        CHECK(Access::settle(app, 8000));
        const double rate = Access::otherRate(app);
        const Seen r = Access::command(app, cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, rate));
        std::printf("  hung bus: the rate change held the control thread %lld ms\n", r.ms);
        CHECK(r.ms < 1000);
        CHECK(Access::settle(app, 8000));
    }
    wire->controlHoldMs = 0;
    CHECK(Access::settle(app, 3000));
    Access::stopReceiver(app);
    return testSummary("test_rtlsdr_gain_hang");
}
