// test_engine_preset_rate.cpp - A PRESET WHOSE DECODER NEEDS A RATE THE RADIO DOES NOT HAVE (0.99.122).
//
// The GSM, LTE, DAB and AIS decoders declare requiredRateHz, and the host leaves such a decoder IDLE on a radio running below it. A preset asking for exactly that
// rate was sent to the driver as it is, the driver took its NEAREST, and nearest can be below: GSM's 1.083333 MS/s became 1.024 on an RTL-SDR, so the preset
// started nothing. The engine now takes the lowest listed rate that reaches the requirement. The dongle is the fake USB one of test_rtlsdr_repick_engine; the
// plug-in is fixtures/required_rate_plugin.cpp (argument 1). The refusal row for the rate the radio does not have is filed as before.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/preset_rate.hpp"
#include "core/radio_events.hpp"
#include "core/rate_follow_status.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "source/device_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

namespace fs = std::filesystem;
using cascade::usb::FakeUsbDevice;

namespace {

const std::string kArgs = "serial=00000001";

std::mutex g_mu;
std::deque<std::unique_ptr<FakeUsbDevice>> g_fakes;
std::atomic<int> g_opens{0};
std::atomic<long long> g_samples{0};
std::atomic<bool> g_faultedOnly{false};
class Adapter;
std::atomic<Adapter*> g_adapter{nullptr};
std::atomic<FakeUsbDevice*> g_live{nullptr};

class Adapter final : public cascade::source::DeviceSource {
public:
    Adapter() { g_adapter = this; }
    ~Adapter() override {
        Adapter* self = this;
        g_adapter.compare_exchange_strong(self, nullptr);
    }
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
    bool faulted() const override { return inner_.faulted() || g_faultedOnly.load(); }
    const char* driverKey() const override { return "rtlsdr"; }
    bool open(const std::string&) override {
        ++g_opens;
        std::unique_ptr<FakeUsbDevice> f;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            if (g_fakes.empty()) { return false; }
            f = std::move(g_fakes.front());
            g_fakes.pop_front();
        }
        FakeUsbDevice* raw = f.get();
        if (!inner_.openWithTransport(std::move(f), "fake R820T dongle")) { return false; }
        inner_.setReopenForTest([](std::string&, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = false;
            return nullptr;
        });
        inner_.setReopenBoundsForTest(5000, 100);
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
    bool reopening() const { return inner_.reopeningForTest(); }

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
    f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xA4});
    f->answerIn(0, 0x00a0, 0x0600, {0x00});
    f->onBeginBulk = [](FakeUsbDevice& d) {
        for (int i = 0; i < 4; ++i) { d.bulkQueue.push_back(std::vector<std::uint8_t>(2048, 0x80)); }
    };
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
    const auto dir = fs::temp_directory_path() / ("foxsdr_engine_preset_rate_" + std::to_string(pid));
    fs::create_directories(dir);
    const std::string s = dir.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

bool waitFor(const std::function<bool()>& pred, int ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < until) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    static bool pending(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; }); }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (pending(a)) {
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
    static double radioRate(AppWindow& a) {
        return passseam::read<double>(th::engine(a), [&] { return th::engine(a).device_ != nullptr ? th::engine(a).device_->sampleRateHz() : 0.0; });
    }
    static bool press(AppWindow& a, std::uint32_t index, const char* plugin = "Required Rate") {
        bool pressed = false;
        passseam::on(th::engine(a), [&] {
            for (const cascade::core::LoadedPlugin& lp : th::engine(a).pluginHost_.plugins()) {
                if (lp.name != plugin || lp.preset == nullptr) { continue; }
                CascadePreset ps{};
                ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
                if (lp.preset->get(index, &ps) != 1) { continue; }
                th::engine(a).applyPluginPreset(lp, ps);
                pressed = true;
                break;
            }
        });
        return pressed;
    }
    static std::string panel(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).rx().sourceError_; }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

std::string readAll(const fs::path& p) {
    std::ifstream in(p);
    std::ostringstream s;
    s << in.rdbuf();
    return s.str();
}

void testTheChoice() {
    using cascade::core::presetDeviceRateHz;
    constexpr double kGsm = 13.0e6 / 12.0;
    const std::vector<double> rtl = {250000.0, 1024000.0, 1200000.0, 2048000.0, 2400000.0, 2880000.0, 3200000.0};
    const std::vector<double> sdrplay = {192000.0, 1000000.0, 2000000.0, 2048000.0, 3000000.0};
    const std::vector<double> mini = {6000000.0, 3000000.0, 1500000.0, 750000.0, 375000.0, 187500.0};   // any order
    CHECK(presetDeviceRateHz(kGsm, kGsm, rtl) == 1200000.0);        // nearest was 1.024: below
    CHECK(presetDeviceRateHz(kGsm, kGsm, sdrplay) == 2000000.0);    // nearest was 1.0: below
    CHECK(presetDeviceRateHz(2048000.0, 2048000.0, mini) == 3000000.0);   // DAB: nearest was 1.5
    CHECK(presetDeviceRateHz(192000.0, 192000.0, mini) == 375000.0);      // AIS: nearest was 187.5
    // An Airspy Mini left at decimation 8 lists 750 and 375 kS/s; every decimation is still considered, so DAB finds 3 MS/s.
    const std::vector<double> at8 = cascade::core::everyDecimatedRateHz({750000.0, 375000.0}, 8u, {1u, 2u, 4u, 8u, 16u});
    CHECK(at8.size() == 10u);
    CHECK(presetDeviceRateHz(2048000.0, 2048000.0, at8) == 3000000.0);
    CHECK(presetDeviceRateHz(192000.0, 192000.0, at8) == 375000.0);
    // Published decoders that declare no required rate and fail below one (each measured on its published build).
    using cascade::core::minimumWorkingRateHz;
    const std::vector<double> sdr{192000.0, 1000000.0, 2000000.0, 2048000.0, 3000000.0, 4000000.0};
    CHECK(presetDeviceRateHz(2400000.0, minimumWorkingRateHz("ADS-B"), sdr) == 3000000.0);
    CHECK(presetDeviceRateHz(2400000.0, minimumWorkingRateHz("UAT 978 MHz (EXPERIMENTAL)"), sdr) == 3000000.0);
    CHECK(presetDeviceRateHz(2400000.0, minimumWorkingRateHz("WORKBENCH"), sdr) == 3000000.0);
    CHECK(presetDeviceRateHz(4000000.0, minimumWorkingRateHz("Bluetooth LE Advertising"), mini) == 6000000.0);
    // ... and where today's rate already works, or nothing higher exists, nothing changes.
    CHECK(presetDeviceRateHz(2400000.0, minimumWorkingRateHz("ADS-B"), rtl) == 2400000.0);
    CHECK(presetDeviceRateHz(2400000.0, minimumWorkingRateHz("ADS-B"), {2500000.0, 1250000.0}) == 2400000.0);
    CHECK(presetDeviceRateHz(4000000.0, minimumWorkingRateHz("Bluetooth LE Advertising"), rtl) == 4000000.0);
    CHECK(minimumWorkingRateHz("Radiosondes (EXPERIMENTAL)") == 0.0);
    CHECK(minimumWorkingRateHz("Wireless M-Bus meters (EXPERIMENTAL)") == 0.0);
    CHECK(minimumWorkingRateHz("") == 0.0);
    // Unchanged: no requirement; the radio has it; the nearest already reaches it; nothing reaches it; no list.
    CHECK(presetDeviceRateHz(2400000.0, 0.0, sdrplay) == 2400000.0);
    CHECK(presetDeviceRateHz(3000000.0, 0.0, rtl) == 3000000.0);
    CHECK(presetDeviceRateHz(2048000.0, 2048000.0, rtl) == 2048000.0);
    CHECK(presetDeviceRateHz(192000.0, 192000.0, rtl) == 192000.0);       // AIS on an RTL-SDR: 250 is nearest and above
    CHECK(presetDeviceRateHz(1920000.0, 1920000.0, sdrplay) == 1920000.0);   // LTE: nearest 2.0 is above
    CHECK(presetDeviceRateHz(kGsm, kGsm, {192000.0, 768000.0, 912000.0}) == kGsm);   // HF+: nothing reaches it
    CHECK(presetDeviceRateHz(kGsm, kGsm, {}) == kGsm);
    CHECK(presetDeviceRateHz(2000000.0, 2000000.0, {2500000.0, 1500000.0}) == 2500000.0);   // a tie counts as the lower one
}

// The refused-setting row is filed for the rate ASKED, as before, whichever listed rate was handed to the driver in its place; a rate the radio has files none.
void testTheRowIsKept() {
    constexpr double kGsm = 13.0e6 / 12.0;
    cascade::source::RtlSdrSource r;
    CHECK(r.openWithTransport(dongle(), "fake R820T dongle"));
    std::uint64_t before = cascade::core::radioreport::refusalSequence();
    const cascade::gui::RateSetOutcome o = cascade::gui::applySourceRate(r, 1200000.0, "", true, nullptr, kGsm);
    CHECK(o.ok);
    CHECK(cascade::core::radioreport::refusalSequence() - before == 1u);
    CHECK(o.sourceError.find("1.08333") != std::string::npos);
    before = cascade::core::radioreport::refusalSequence();
    CHECK(cascade::gui::applySourceRate(r, 2400000.0, "", true, nullptr, 2400000.0).ok);
    CHECK(cascade::core::radioreport::refusalSequence() == before);
}

}  // namespace

int main(int argc, char** argv) {
    isolate();
    testTheChoice();
    testTheRowIsKept();

    if (argc < 2) {
        std::printf("no fixture plug-in named\n");
        CHECK(argc >= 2);
        return testSummary("test_engine_preset_rate");
    }
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_engine_preset_rate_plugins_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK(fs::copy_file(fs::path(argv[1]), dir / fs::path(argv[1]).filename(), fs::copy_options::overwrite_existing, ec));
    CHECK(fs::copy_file(fs::path(argv[2]), dir / fs::path(argv[2]).filename(), fs::copy_options::overwrite_existing, ec));
    const fs::path log = dir / "created.log";
    fs::remove(log, ec);
    setEnv("CASCADE_PLUGIN_DIR_TEST", dir.string());
    setEnv("REQUIRED_RATE_LOG", log.string());

    Access::installHooks();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
    }
    {
        th::TestWindow app;
        Access::scanNative(app);
        Access::selectNative(app, 0);
        CHECK(Access::settle(app));
        Access::startReceiver(app);
        CHECK(waitFor([] { return g_samples.load() > 3000; }, 8000));

        CHECK(Access::press(app, 0));
        CHECK(waitFor([&] { return std::fabs(Access::radioRate(app) - 1200000.0) < 2.0; }, 4000));
        std::printf("  after the 1.083 MS/s preset the radio runs at %.0f\n", Access::radioRate(app));
        CHECK(waitFor([&] { return readAll(log).find("create 1083333") != std::string::npos; }, 4000));   // the decoder was built
        std::printf("  decoder log: %s\n", readAll(log).c_str());
        // The person is told the same thing as before: the rate asked is not one this radio has.
        CHECK(waitFor([&] { return Access::panel(app).find("cannot run at 1.08333 MS/s, so it runs at 1.2 MS/s") != std::string::npos; }, 4000));

        // A preset whose rate the radio has keeps it, requirement or not.
        CHECK(Access::press(app, 1));
        CHECK(waitFor([&] { return std::fabs(Access::radioRate(app) - 2400000.0) < 2.0; }, 4000));

        // A decoder that declares nothing but is known not to work below a rate: its preset's 2.1 would land on 2.048; it gets 2.4.
        CHECK(Access::press(app, 0, "ADS-B"));
        CHECK(waitFor([&] { return Access::panel(app).find("cannot run at 2.1 MS/s, so it runs at 2.4 MS/s") != std::string::npos; }, 4000));
        std::printf("  after the ADS-B fixture's 2.1 MS/s preset the radio runs at %.0f\n", Access::radioRate(app));
        CHECK(std::fabs(Access::radioRate(app) - 2400000.0) < 2.0);
        Access::stopReceiver(app);
    }
    fs::remove_all(dir, ec);
    return testSummary("test_engine_preset_rate");
}
