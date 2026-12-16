// test_engine_rate_keeps_station.cpp - A RATE CHANGE KEEPS THE TUNED STATION (0.99.122).
//
// Tuned 103.300 MHz with the radio's centre at 103.000, a person chose 0.250 MS/s: the centre stayed, the screen covered 102.875 to 103.125 and the status went on
// saying 103.300 MHz receiving. Engine::followInputRate never asked whether the station was still inside the new span. The rate command of a person (the rate
// lists, the API, the browser) now keeps a station that no longer fits whole: the centre moves, the frequency, mode and filter stay. The dongles are the fake USB
// ones of test_engine_preset_rate.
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

#include "core/app_commands.hpp"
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
std::atomic<bool> g_refuseCentre{false};
const std::string kArgs2 = "serial=00000002";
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
    bool setCenterFrequencyHz(double hz) override { return !g_refuseCentre.load() && inner_.setCenterFrequencyHz(hz); }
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

std::vector<cascade::source::NativeDeviceInfo> fakeScan() { return {{"rtlsdr", "Generic RTL2832U", kArgs}, {"rtlsdr", "Generic RTL2832U", kArgs2}}; }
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
    const auto dir = fs::temp_directory_path() / ("foxsdr_rate_keeps_station_" + std::to_string(pid));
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
    struct Now {
        double centre = 0.0, offset = 0.0, tuned = 0.0, rate = 0.0, bandwidth = 0.0;
        int mode = -1;
    };
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            bool pending = false;
            passseam::custom(th::engine(a), [&] {
                for (std::size_t slot = 0; slot < 2; ++slot) {
                    if (!th::engine(a).receivers_[slot]) { continue; }
                    const cascade::engine::Engine::SlotScope scope(&th::engine(a), slot);
                    th::engine(a).pollSourceAsync();
                    pending = pending || th::engine(a).deviceOpenPending_;
                }
            });
            if (!pending) { return true; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    static void scanNative(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); }); }
    static void selectNative(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase + i); }); }
    // one command, as a window, the API or the browser hands it in; then the paced retune (if one was held back) goes to the radio
    static int send(AppWindow& a, std::uint32_t op, std::uint32_t target, double n0, std::int64_t i0 = 0, const char* text = "") {
        FoxCommand c = cascade::core::cmd::makeText(op, text, i0, 0, n0).c;
        c.target = target;
        const int status = passseam::read<int>(th::engine(a), [&] { return static_cast<int>(th::engine(a).applyCommand(c).status); });
        flush(a);
        return status;
    }
    static void flush(AppWindow& a) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        passseam::custom(th::engine(a), [&] {
            for (std::size_t slot = 0; slot < 2; ++slot) {
                if (!th::engine(a).receivers_[slot]) { continue; }
                const cascade::engine::Engine::SlotScope scope(&th::engine(a), slot);
                th::engine(a).pollPendingRetune();
            }
        });
    }
    static Now now(AppWindow& a, std::size_t slot = 0) {
        return passseam::read<Now>(th::engine(a), [&] {
            const cascade::engine::Engine::SlotScope scope(&th::engine(a), slot);
            auto& r = th::engine(a).rx();
            Now n;
            n.centre = r.pipeline_.activeSource().centerFrequencyHz();
            n.offset = r.pipeline_.vfoOffsetHz();
            n.tuned = th::engine(a).currentAbsoluteHz();
            n.rate = r.pipeline_.inputRateHz();
            n.bandwidth = r.vfoBandwidthHz_;
            n.mode = static_cast<int>(r.modeIndex_);
            return n;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

bool nearTo(double x, double y) { return std::fabs(x - y) < 2.0; }
bool fitsWhole(const Access::Now& n) { return std::fabs(n.offset) + 0.5 * n.bandwidth <= 0.5 * n.rate + 1.0; }
void say(const char* what, const Access::Now& n) {
    std::printf("  %-52s centre %.0f offset %.0f tuned %.0f rate %.0f filter %.0f\n", what, n.centre, n.offset, n.tuned, n.rate, n.bandwidth);
}
bool unmoved(const Access::Now& a, const Access::Now& b) { return nearTo(a.centre, b.centre) && nearTo(a.offset, b.offset) && nearTo(a.tuned, b.tuned); }

// centre 103.000, the station `offset` from it, WFM, at 2.4 MS/s
void tune(th::TestWindow& app, std::uint32_t target, double offset) {
    CHECK(Access::send(app, FOXAPI_OP_SET_SAMPLE_RATE, target, 2.4e6) == FOXAPI_OK);
    CHECK(Access::send(app, FOXAPI_OP_SET_MODE, target, 0.0, FOXAPI_DEMOD_WFM) >= 0);
    CHECK(Access::send(app, FOXAPI_OP_SET_CENTRE, target, 103.0e6) >= 0);
    CHECK(Access::send(app, FOXAPI_OP_SET_VFO_OFFSET, target, offset) >= 0);
}
int rate(th::TestWindow& app, std::uint32_t target, double hz) { return Access::send(app, FOXAPI_OP_SET_SAMPLE_RATE, target, hz); }

}  // namespace

int main() {
    isolate();
    Access::installHooks();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fakes.push_back(dongle());
        g_fakes.push_back(dongle());
    }
    th::TestWindow app;

    // NO RADIO (the signal generator, a source with a fixed centre): the rate command is refused and nothing moves.
    CHECK(Access::send(app, FOXAPI_OP_SET_VFO_OFFSET, 0, 300e3) >= 0);
    const Access::Now gen = Access::now(app);
    CHECK(rate(app, 0, 250e3) == FOXAPI_NO_DEVICE);
    CHECK(unmoved(gen, Access::now(app)));

    Access::scanNative(app);
    Access::selectNative(app, 0);
    CHECK(Access::settle(app));

    // WIDE TO NARROW, the station above the centre and below it: it is kept, the whole filter inside the new span, mode and filter as they were.
    for (const double off : {300e3, -300e3}) {
        tune(app, 0, off);
        const Access::Now before = Access::now(app);
        say("before", before);
        CHECK(nearTo(before.tuned, 103.0e6 + off));
        CHECK(rate(app, 0, 250e3) == FOXAPI_OK);
        const Access::Now after = Access::now(app);
        say("after 0.25 MS/s", after);
        CHECK(nearTo(after.rate, 250e3));
        CHECK(nearTo(after.tuned, before.tuned));
        CHECK(fitsWhole(after));
        CHECK(!nearTo(after.centre, before.centre));
        CHECK(after.offset * off > 0.0);   // the same side of the centre, not on the centre spike
        CHECK(after.mode == before.mode && nearTo(after.bandwidth, before.bandwidth));
    }
    // NARROW TO WIDE: it fits, nothing moves.
    {
        const Access::Now before = Access::now(app);
        CHECK(rate(app, 0, 2.4e6) == FOXAPI_OK);
        const Access::Now after = Access::now(app);
        say("back to 2.4 MS/s", after);
        CHECK(nearTo(after.rate, 2.4e6));
        CHECK(unmoved(before, after));
    }
    // STILL FITS AT THE NARROWER RATE: nothing moves.
    {
        tune(app, 0, 100e3);
        const Access::Now before = Access::now(app);
        CHECK(rate(app, 0, 1.024e6) == FOXAPI_OK);
        const Access::Now after = Access::now(app);
        say("100 kHz off, 1.024 MS/s", after);
        CHECK(nearTo(after.rate, 1.024e6));
        CHECK(unmoved(before, after));
    }
    // THE FREQUENCY LOCK: nothing moves the radio.
    {
        tune(app, 0, 300e3);
        CHECK(Access::send(app, FOXAPP_OP_RADIO_LOCK, 0, 0.0, 1) == FOXAPI_OK);
        const Access::Now before = Access::now(app);
        CHECK(rate(app, 0, 250e3) == FOXAPI_OK);
        const Access::Now after = Access::now(app);
        say("locked, 0.25 MS/s", after);
        CHECK(nearTo(after.centre, before.centre) && nearTo(after.offset, before.offset));
        CHECK(Access::send(app, FOXAPP_OP_RADIO_LOCK, 0, 0.0, 0) == FOXAPI_OK);
    }
    // THE RADIO REFUSES THE NEW CENTRE: the centre stays, the offset is inside the span, and the frequency said is the one received.
    {
        tune(app, 0, 300e3);
        g_refuseCentre = true;
        CHECK(rate(app, 0, 250e3) == FOXAPI_OK);
        const Access::Now after = Access::now(app);
        g_refuseCentre = false;
        say("centre refused, 0.25 MS/s", after);
        CHECK(nearTo(after.centre, 103.0e6));
        CHECK(fitsWhole(after));
        CHECK(nearTo(after.tuned, after.centre + after.offset));
    }
    // TWO RADIOS: only the radio whose rate changed.
    {
        tune(app, 0, 300e3);
        CHECK(Access::send(app, FOXAPI_OP_RADIO_ADD, 0, 0.0, 2, "rtlsdr:serial=00000002") == FOXAPI_OK);
        CHECK(Access::settle(app));
        const auto t0 = std::chrono::steady_clock::now();
        while (g_opens.load() < 2 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) { Access::flush(app); }
        Access::flush(app);
        tune(app, 2, 300e3);
        const Access::Now one = Access::now(app, 0);
        const Access::Now two = Access::now(app, 1);
        say("radio 2 before", two);
        CHECK(nearTo(two.tuned, 103.3e6));
        CHECK(rate(app, 1, 250e3) == FOXAPI_OK);
        const Access::Now oneAfter = Access::now(app, 0);
        say("radio 1 after its 0.25 MS/s", oneAfter);
        CHECK(nearTo(oneAfter.tuned, 103.3e6) && fitsWhole(oneAfter));
        CHECK(unmoved(two, Access::now(app, 1)));
        CHECK(rate(app, 2, 250e3) == FOXAPI_OK);
        const Access::Now twoAfter = Access::now(app, 1);
        say("radio 2 after its 0.25 MS/s", twoAfter);
        CHECK(nearTo(twoAfter.tuned, two.tuned) && fitsWhole(twoAfter));
        CHECK(unmoved(oneAfter, Access::now(app, 0)));
        CHECK(one.rate > 0.0);
    }
    return testSummary("test_engine_rate_keeps_station");
}
