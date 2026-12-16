// THE DECK'S BIAS TEE KEY, THROUGH THE REAL AppWindow AND A REAL DRIVER.
//
// The owner asked for the bias tee on the main panel (a tester, 2026-09-25).
// This drives the AppWindow members the key and its dialog call - the same
// ones the drawing code calls on a press and on each answer - with the
// SHIPPING HackRF driver behind them on a fake USB transport, so every "on"
// and "off" below is a control transfer the driver actually sent, and every
// lamp state is the driver's own readback:
//
//   * the key exists only while the open radio has a bias tee: not over the
//     generator, not over a SoapySDR radio, yes over the HackRF;
//   * ON needs the dialog's "Turn it on" the first time for a radio: a press
//     alone sends nothing, Cancel sends nothing, and only the answer switches;
//   * OFF is immediate, every time;
//   * once confirmed for a serial-named radio the next ON is immediate; a
//     radio named only by position (index=0) is asked every time;
//   * the key and the Source panel's checkbox are one state: a tick lights the
//     key and a key press unticks the box;
//   * a refused change (the fake failing the bias-T request) leaves the key,
//     the box and the driver where they were, with the driver's error in
//     sourceError_ - where the Source panel prints refusals;
//   * a dialog whose radio went away switches nothing when answered.
//
// Hermetic, like test_converter_app_paths: no config is read or written, the
// per-user folders point at a scratch directory, no USB enumeration runs
// (testHooks_.nativeScan) and no real device is ever opened
// (testHooks_.makeDevice hands out fakes).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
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

#include "airspy_fake_usb.hpp"
#include "core/config.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "core/bias_tee.hpp"
#include "hackrf_fake_usb.hpp"
#include "source/airspy_source.hpp"
#include "source/device_source.hpp"
#include "source/hackrf_source.hpp"
#include "test_check.hpp"

namespace {

using cascade::test::FakeHackRfUsb;

// --- the radios ------------------------------------------------------------------

// The HackRF's bias-T request (libhackrf's ANTENNA_ENABLE), as the fake sees it.
constexpr std::uint8_t kAntennaEnable = 23;
constexpr const char* kSerial = "0000000000000000457863c8";
const std::string kHackArgs = std::string("serial=") + kSerial;
const std::string kHackIndexArgs = "index=0";
// A SECOND HackRF, and an Airspy: the radios a remembered "on" must never
// reach (repair round 1, F1).
constexpr const char* kSerialB = "00000000000000000000000b";
const std::string kHackArgsB = std::string("serial=") + kSerialB;
constexpr const char* kAirspySerial = "644866c83f1a51df";
const std::string kAirspyArgs = std::string("serial=") + kAirspySerial;

struct Registry {
    std::mutex m;
    // The fake behind the most recently made HackRF (owned by that driver).
    FakeHackRfUsb* hack = nullptr;
    int hackMade = 0;
    cascade::test::FakeAirspyUsb* airspy = nullptr;
};
Registry g_reg;

// A radio with no bias tee at all: what a SoapySDR-opened radio is to the key.
class PlainRadio final : public cascade::source::DeviceSource {
public:
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return false; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2.4e6; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override {
        centre_ = hz;
        return true;
    }
    std::size_t read(std::complex<float>*, std::size_t) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return 0;
    }
    const char* name() const override { return "Plain radio"; }
    const char* lastError() const override { return ""; }
    const char* driverKey() const override { return "soapy"; }
    bool open(const std::string&) override {
        open_ = true;
        return true;
    }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {}; }
    bool setAntenna(const std::string&) override { return false; }
    std::string antenna() const override { return {}; }
    std::vector<double> supportedSampleRatesHz() const override { return {2.4e6}; }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = 24.0e6;
        hi = 1766.0e6;
        return true;
    }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    double centre_ = 100.0e6;
    bool open_ = false;
};

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    if (kind == "hackrf") {
        // THE SHIPPING DRIVER on a fake wire: its open() enumerates this list
        // instead of WinUSB and gets this device instead of a real handle.
        auto src = std::make_unique<cascade::source::HackRfSource>();
        // TWO HackRFs on the bus, told apart by serial (the driver's open
        // picks the one its args name; index=0 is the first).
        std::vector<cascade::usb::UsbDeviceInfo> devs;
        for (const char* serial : {kSerial, kSerialB}) {
            cascade::usb::UsbDeviceInfo d;
            d.vid = 0x1D50;
            d.pid = 0x6089;
            d.path = std::string("\\\\?\\usb#vid_1d50&pid_6089#fake") + serial;
            d.serial = serial;
            d.description = "HackRF One";
            devs.push_back(d);
        }
        auto owned = std::make_unique<FakeHackRfUsb>();
        {
            std::lock_guard<std::mutex> lk(g_reg.m);
            g_reg.hack = owned.get();
            ++g_reg.hackMade;
        }
        auto holder =
            std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        src->setTransportForTest(devs, [holder](const std::string&, std::string& error) {
            if (*holder == nullptr) { error = "fake: already handed out"; }
            return std::move(*holder);
        });
        return src;
    }
    if (kind == "airspy") {
        // THE SHIPPING Airspy driver on its own fake wire: another family.
        auto src = std::make_unique<cascade::source::AirspySource>();
        cascade::usb::UsbDeviceInfo d;
        d.vid = 0x1D50;
        d.pid = 0x60A1;
        d.path = "\\\\?\\usb#vid_1d50&pid_60a1#fake#{a5dcbf10}";
        d.serial = kAirspySerial;
        d.description = "AIRSPY";
        auto owned = std::make_unique<cascade::test::FakeAirspyUsb>();
        {
            std::lock_guard<std::mutex> lk(g_reg.m);
            g_reg.airspy = owned.get();
        }
        auto holder =
            std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        src->setTransportForTest({d}, [holder](const std::string&, std::string& error) {
            if (*holder == nullptr) { error = "fake: already handed out"; }
            return std::move(*holder);
        });
        return src;
    }
    return std::make_unique<PlainRadio>();
}

// A radio that stopped answering and has LEFT THE BUS (0.99.120): since lane SH1 the engine looks at the bus when a native radio's transport is seen dead, and a
// radio that is still listed has only stalled and is opened again at once - so a stand-in that stays listed forever is reopened by the free-running pass (a new
// device, a key again), and the cases below that are about the key over a radio that is GONE read the reopened one. Those cases set this: the scan then lists
// nothing, the engine waits for an arrival, and the key stays gone. SH1's own reopen is tests/test_native_drop_reopen.cpp's.
std::atomic<bool> g_busEmpty{false};

bool g_twinListed = false;   // a second radio that says A's serial is plugged in

std::vector<cascade::source::NativeDeviceInfo> fakeScan() {
    if (g_busEmpty.load()) { return {}; }
    std::vector<cascade::source::NativeDeviceInfo> rows = {{"hackrf", "HackRF One", kHackArgs},
                                                           {"hackrf", "HackRF One (by index)", kHackIndexArgs},
                                                           {"hackrf", "HackRF One B", kHackArgsB},
                                                           {"airspy", "Airspy R2", kAirspyArgs}};
    if (g_twinListed) { rows.push_back({"hackrf", "HackRF One (twin)", kHackArgs}); }
    return rows;
}

FakeHackRfUsb* hack() {
    std::lock_guard<std::mutex> lk(g_reg.m);
    return g_reg.hack;
}

// Every bias-T request the driver sent since the fake's transcript was last
// cleared, as the values it asked for (1 on, 0 off).
std::vector<int> biasRequests() {
    std::vector<int> out;
    if (hack() == nullptr) { return out; }
    for (const cascade::test::ControlRecord& c : hack()->controls()) {
        if (!c.in && c.request == kAntennaEnable) { out.push_back(c.value); }
    }
    return out;
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

std::filesystem::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = std::filesystem::temp_directory_path() /
                ("foxsdr_bias_key_app_" + std::to_string(pid));
    std::filesystem::create_directories(g_scratch);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME",
                          "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, s);
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

}  // namespace

namespace cascade::gui {

// The friend AppWindow names for its tests (see AppWindow::testHooks_).
struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
    }
    // EVERY REACH INTO THE ENGINE is made on the pass's thread with the pass out of the way (passseam::read / on; the pump
    // move's P6). The open's wait reads the flag through passseam::read; inline and stepped it runs the poll a frame's workers
    // run (pollSourceAsync), free-running the pass runs its own workers and the wait only watches.
    static bool waitOpen(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        const auto pending = [&] { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; }); };
        while (pending()) {
            if (passseam::mode() != passseam::Mode::Free) { passseam::on(th::engine(a), [&] { th::engine(a).pollSourceAsync(); }); }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static bool selectNative(AppWindow& a, const std::string& args) {
        const bool found = passseam::read<bool>(th::engine(a), [&] {
            th::engine(a).scanNative();
            for (std::size_t i = 0; i < th::engine(a).nativeDevices_.size(); ++i) {
                if (th::engine(a).nativeDevices_[i].args == args) {
                    th::engine(a).selectSource(AppWindow::kNativeRowBase + static_cast<int>(i));
                    return true;
                }
            }
            return false;
        });
        return found && waitOpen(a);
    }
    static bool selectSoapy(AppWindow& a, const std::string& args, const std::string& label) {
        // The native rows first, so the SoapySDR row's number is the one it
        // keeps: a row picked before the scan is renumbered by it, and the
        // next native pick would land on the "same" row and do nothing.
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            th::engine(a).soapyDevices_.clear();
            th::engine(a).soapyDevices_.push_back({label, args});
            th::engine(a).selectSource(th::engine(a).soapyRowBase());
        });
        return waitOpen(a);
    }
    static void selectGenerator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }

    // THE WINDOW READS ITS ENGINE API SESSION (window port, group 4), so without
    // a frame what it draws from is the last frame's. A frame's own order is run
    // by hand, in the helpers that stand in for one: the engine publishes, the
    // window looks (look); the window submits, the engine's pass applies and
    // publishes, the answers are drained (pass) as pumpTransmitKey does.
    static void look(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishReceiverState(); });
        a.refreshUiState();
    }
    static void pass(AppWindow& a) {
        passseam::pass(th::engine(a), [&] {
            th::engine(a).pumpFrameBegin();
            (void)th::engine(a).pumpPublish();
        });
        FoxCommandResult r[16];
        for (;;) {
            for (auto& x : r) { x.structSize = sizeof(x); }
            if (a.engineApi_->poll_results(a.uiSession_, r, 16) < 16) { break; }
        }
    }
    // A WHOLE engine pass (Engine::pump(): the workers, the radio's own housekeeping - the stalled-radio reopen of 0.99.120 - and the rest), which pass() above is not.
    static void pumpWhole(AppWindow& a) { passseam::whole(th::engine(a), [&] { th::engine(a).pump(); }); }
    // THE KEY, as drawToolbar draws it: shown and lit from biasKeyPanel().
    static bool keyShown(AppWindow& a) {
        look(a);
        return a.biasKeyPanel().present;
    }
    static bool keyLit(AppWindow& a) {
        look(a);
        return a.biasKeyPanel().shown;
    }
    // THE CHECKBOX, as the Source panel draws it: shown and ticked from
    // biasTeePanel_ (the stand-in never reaches it).
    static bool boxShown(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).biasTeePanel_.present; }); }
    static bool boxTicked(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).biasTeePanel_.shown; }); }
    // A press of the key, and the two answers - the members the deck and the
    // dialog call.
    // A press and an answer SUBMIT a command (on the window's session since
    // group 4); the engine's next pass applies it, and so does this.
    static void press(AppWindow& a) {
        look(a);
        a.biasKeyPressed();
        pass(a);
    }
    static void answer(AppWindow& a, bool turnOn) {
        look(a);
        a.biasKeyAnswered(turnOn);
        pass(a);
    }
    // The same, from a window that has NOT looked since the radio changed under
    // it: what a frame's draw sees when the engine's pass runs on its own
    // thread and swaps the radio between the window's last read and its submit.
    static void pressStale(AppWindow& a) {
        a.biasKeyPressed();
        pass(a);
    }
    static void answerStale(AppWindow& a, bool turnOn) {
        a.biasKeyAnswered(turnOn);
        pass(a);
    }
    // The dialog is asked for (queued for the top level to open).
    static bool asking(AppWindow& a) { return a.biasKeyAskQueued_ && a.biasKeyGate_.asking; }
    // What the dialog would do if it were drawn now: the question still stands.
    static void clearQueued(AppWindow& a) { a.biasKeyAskQueued_ = false; }
    // A tick or untick of the Source panel's checkbox.
    static void tick(AppWindow& a, bool want) { passseam::on(th::engine(a), [&] { th::engine(a).switchBiasTee(want); }); }
    // (Copies, made with the pass out of the way: a reference into the engine would be read beside the pass.)
    static std::string sourceError(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).sourceError_; });
    }
    static std::string kind(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).sourceKind_; }); }
    static std::string args(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).deviceArgs_; }); }
    static void clearSourceError(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).sourceError_.clear(); }); }
    // The HackRF fake refuses the bias-T request (true) or nothing (false). Its failure list is read by the driver inside a
    // transfer, on the pass's thread, so it is changed there.
    static void failBiasRequests(AppWindow& a, bool fail) {
        passseam::on(th::engine(a), [&] {
            if (fail) {
                hack()->failingRequests.push_back(kAntennaEnable);
            } else {
                hack()->failingRequests.clear();
            }
        });
    }
    // The HackRF driver the application opened, for its readback.
    static bool driverBiasT(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] {
            auto* h = dynamic_cast<cascade::source::HackRfSource*>(th::engine(a).device_);
            return h != nullptr && h->biasT();
        });
    }
    // The open radio's bias tee as its OWN driver reports it, any family
    // (false when there is no radio or it has none).
    static bool radioBiasT(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] {
            return th::engine(a).device_ != nullptr && withBiasTee(th::engine(a).device_, [](auto& d) { return d.biasT(); });
        });
    }
    static std::string radioName(AppWindow& a) {
        return passseam::read<std::string>(th::engine(a), [&] {
            return th::engine(a).device_ != nullptr ? std::string(th::engine(a).device_->name()) : std::string("(none)");
        });
    }
    // What the application would save now, and a restore from it.
    static cascade::core::AppConfig config(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishConfig(); });   // the engine's frame hands its half over (OPEN 2)
        return th::currentConfig(a);
    }
    // (Always made on a window just built, before its first pass: the engine's control thread is not started yet.)
    static void restore(AppWindow& a, const cascade::core::AppConfig& cfg) { th::applyConfig(a, cfg); }
    static void seedMemory(AppWindow& a, const std::string& key, bool on) {
        passseam::on(th::engine(a), [&] { th::engine(a).biasTeePanel_.remembered[key] = on; });
    }
    // Whether the dialog, drawn now, would PROMISE that the radio comes back
    // on at its next open (the restore sentence) - the fact it draws from.
    static bool promisesRestore(AppWindow& a) {
        look(a);
        return a.uiFact("fact.biasTee.mayRemember") == "1";
    }
    // ...and the engine's own rule for it, which the fact must agree with.
    static bool enginePromisesRestore(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).biasKeyMayRememberNow(); });
    }
    static std::size_t memorySize(AppWindow& a) {
        return passseam::read<std::size_t>(th::engine(a), [&] { return th::engine(a).biasTeePanel_.remembered.size(); });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

void testNoKeyWithoutABiasTee() {
    std::printf("  [1] the key is drawn only for a radio with a bias tee\n");
    th::TestWindow app;
    // The generator at start.
    std::printf("      generator: shown %d\n", Access::keyShown(app));
    CHECK(!Access::keyShown(app));
    Access::press(app);  // a press with no key does nothing, asks nothing
    CHECK(!Access::asking(app));

    // A SoapySDR radio: no bias tee this application reaches.
    CHECK(Access::selectSoapy(app, "driver=uhd,serial=31E0000", "B200"));
    std::printf("      SoapySDR radio: shown %d\n", Access::keyShown(app));
    CHECK(!Access::keyShown(app));
    CHECK(!Access::boxShown(app));

    // The HackRF: it has one, opened OFF (the driver switches it off at open).
    CHECK(Access::selectNative(app, kHackArgs));
    std::printf("      HackRF: shown %d lit %d (kind %s, args %s, error \"%s\")\n",
                Access::keyShown(app), Access::keyLit(app), Access::kind(app).c_str(),
                Access::args(app).c_str(), Access::sourceError(app).c_str());
    CHECK(Access::keyShown(app));
    CHECK(Access::boxShown(app));
    CHECK(!Access::keyLit(app));
    CHECK(!Access::driverBiasT(app));

    // ...and back to the generator: gone again.
    Access::selectGenerator(app);
    CHECK(!Access::keyShown(app));
}

void testOnAsksOffDoesNot() {
    std::printf("  [2] on needs the dialog's yes; off is immediate; the yes is remembered\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(hack() != nullptr);
    hack()->clearControls();

    // A press ASKS and switches nothing.
    Access::press(app);
    std::printf("      press: asking %d, requests sent %zu, lit %d\n", Access::asking(app),
                biasRequests().size(), Access::keyLit(app));
    CHECK(Access::asking(app));
    CHECK(biasRequests().empty());
    CHECK(!Access::keyLit(app));
    CHECK(!Access::driverBiasT(app));

    // Cancel: still nothing sent, nothing remembered - the next press asks again.
    Access::clearQueued(app);
    Access::answer(app, false);
    CHECK(biasRequests().empty());
    CHECK(!Access::keyLit(app));
    Access::press(app);
    CHECK(Access::asking(app));
    CHECK(biasRequests().empty());

    // "Turn it on": ONE request for on, and the lamp is the driver's readback.
    Access::clearQueued(app);
    Access::answer(app, true);
    std::printf("      confirmed: requests %zu (last %d), driver %d, key %d, box %d\n",
                biasRequests().size(), biasRequests().empty() ? -1 : biasRequests().back(),
                Access::driverBiasT(app), Access::keyLit(app), Access::boxTicked(app));
    CHECK(biasRequests() == std::vector<int>{1});
    CHECK(Access::driverBiasT(app));
    CHECK(Access::keyLit(app));
    CHECK(Access::boxTicked(app));  // the checkbox shows the same state

    // OFF: immediate, no dialog.
    hack()->clearControls();
    Access::press(app);
    std::printf("      off: asking %d, requests %zu (last %d), key %d\n", Access::asking(app),
                biasRequests().size(), biasRequests().empty() ? -1 : biasRequests().back(),
                Access::keyLit(app));
    CHECK(!Access::asking(app));
    CHECK(biasRequests() == std::vector<int>{0});
    CHECK(!Access::driverBiasT(app));
    CHECK(!Access::keyLit(app));
    CHECK(!Access::boxTicked(app));

    // ON AGAIN, this session, same serial-named radio: no second question.
    hack()->clearControls();
    Access::press(app);
    std::printf("      on again: asking %d, requests %zu\n", Access::asking(app),
                biasRequests().size());
    CHECK(!Access::asking(app));
    CHECK(biasRequests() == std::vector<int>{1});
    CHECK(Access::keyLit(app));
}

void testKeyAndBoxAreOneState() {
    std::printf("  [3] the key and the checkbox are one state\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    // A tick of the box lights the key...
    Access::tick(app, true);
    CHECK(Access::driverBiasT(app));
    CHECK(Access::boxTicked(app));
    CHECK(Access::keyLit(app));
    // ...and a press of the key unticks the box (off: no dialog).
    Access::press(app);
    CHECK(!Access::asking(app));
    CHECK(!Access::driverBiasT(app));
    CHECK(!Access::boxTicked(app));
    CHECK(!Access::keyLit(app));
}

void testRefusalChangesNothing() {
    std::printf("  [4] a refused change leaves the key, the box and the radio where they were\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    // The radio refuses every bias-T request from here on.
    g_busEmpty = true;   // (a radio that stops answering is gone from the bus here: see g_busEmpty)
    Access::failBiasRequests(app, true);
    Access::clearSourceError(app);
    Access::press(app);
    CHECK(Access::asking(app));
    Access::clearQueued(app);
    Access::answer(app, true);
    std::printf("      refused on: driver %d key %d box %d error \"%s\"\n",
                Access::driverBiasT(app), Access::keyLit(app), Access::boxTicked(app),
                Access::sourceError(app).c_str());
    CHECK(!Access::driverBiasT(app));
    CHECK(!Access::keyLit(app));
    CHECK(!Access::boxTicked(app));
    CHECK(!Access::sourceError(app).empty());
    Access::failBiasRequests(app, false);

    // On, then the radio refuses the OFF: the lamp stays lit, because the
    // power is still on the port. A FRESH radio: on a HackRF a failed control
    // transfer is a radio that stopped answering, and the driver treats the
    // one above as dead from then on (the error says so).
    g_busEmpty = false;   // (the new window finds the radio again)
    th::TestWindow app2;
    CHECK(Access::selectNative(app2, kHackArgs));
    g_busEmpty = true;
    Access::tick(app2, true);
    CHECK(Access::keyLit(app2));
    Access::clearSourceError(app2);
    Access::failBiasRequests(app2, true);
    Access::press(app2);
    std::printf("      refused off: asking %d driver %d key shown %d box %d error \"%s\"\n",
                Access::asking(app2), Access::driverBiasT(app2), Access::keyShown(app2),
                Access::boxTicked(app2), Access::sourceError(app2).c_str());
    CHECK(!Access::asking(app2));  // off is never asked about, refused or not
    CHECK(Access::driverBiasT(app2));
    // The box still shows the readback (power is still on the port); the key
    // is gone, because on a HackRF a refused transfer is a radio that stopped
    // answering (repair round 1, F3: no key over a dead radio - [12]).
    CHECK(Access::boxTicked(app2));
    CHECK(!Access::keyShown(app2));
    CHECK(!Access::sourceError(app2).empty());
    Access::failBiasRequests(app2, false);
    g_busEmpty = false;
}

// --- REPAIR ROUND 1 (review of 97815fc) -------------------------------------------

// F1: a "yes" on radio A fed the ONE saved nativeBiasT, which every HackRF,
// Airspy, Airspy HF+, SDRplay, Mirics and RX888 then opened with.
void testOnIsRememberedForThatRadioOnly() {
    std::printf("  [7] an on remembered for one radio powers no other radio at its open\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    Access::press(app);
    Access::clearQueued(app);
    Access::answer(app, true);
    CHECK(Access::radioBiasT(app));
    // Another HackRF (same family, another serial).
    CHECK(Access::selectNative(app, kHackArgsB));
    std::printf("      HackRF B at open: %s, bias tee %d\n", Access::radioName(app).c_str(),
                Access::radioBiasT(app));
    CHECK(Access::keyShown(app));
    CHECK(!Access::radioBiasT(app));
    CHECK(!Access::keyLit(app));
    // Another family.
    CHECK(Access::selectNative(app, kAirspyArgs));
    std::printf("      Airspy at open: %s, bias tee %d\n", Access::radioName(app).c_str(),
                Access::radioBiasT(app));
    CHECK(Access::keyShown(app));
    CHECK(!Access::radioBiasT(app));
    // ...and A itself comes back ON at its own next open this session.
    CHECK(Access::selectNative(app, kHackArgs));
    std::printf("      HackRF A reopened: bias tee %d\n", Access::radioBiasT(app));
    CHECK(Access::radioBiasT(app));
    CHECK(Access::keyLit(app));
}

void testRememberedAcrossALaunch() {
    std::printf("  [8] the saved memory: A comes up on at a later launch, B and the Airspy do not\n");
    cascade::core::AppConfig saved;
    {
        th::TestWindow app;
        CHECK(Access::selectNative(app, kHackArgs));
        Access::press(app);
        Access::clearQueued(app);
        Access::answer(app, true);
        CHECK(Access::radioBiasT(app));
        saved = Access::config(app);
    }
    for (const std::string& args : {kHackArgs, kHackArgsB, kAirspyArgs}) {
        th::TestWindow app;
        Access::restore(app, saved);
        CHECK(Access::selectNative(app, args));
        const bool want = args == kHackArgs;
        std::printf("      fresh launch, %s: bias tee %d (want %d)\n", args.c_str(),
                    Access::radioBiasT(app), want);
        CHECK(Access::radioBiasT(app) == want);
        CHECK(Access::keyLit(app) == want);
    }
}

void testPositionNamedRadioIsNeverRemembered() {
    std::printf("  [9] a radio named by position is never remembered: it opens off every time\n");
    cascade::core::AppConfig saved;
    {
        th::TestWindow app;
        CHECK(Access::selectNative(app, kHackIndexArgs));
        Access::press(app);
        Access::clearQueued(app);
        Access::answer(app, true);
        CHECK(Access::radioBiasT(app));
        // Reopened in the same session: off.
        Access::selectGenerator(app);
        CHECK(Access::selectNative(app, kHackIndexArgs));
        std::printf("      index=0 reopened: bias tee %d\n", Access::radioBiasT(app));
        CHECK(!Access::radioBiasT(app));
        // It powers nothing else either.
        CHECK(Access::selectNative(app, kHackArgsB));
        CHECK(!Access::radioBiasT(app));
        saved = Access::config(app);
    }
    th::TestWindow app;
    Access::restore(app, saved);
    CHECK(Access::selectNative(app, kHackIndexArgs));
    CHECK(!Access::radioBiasT(app));
    // THE OPEN'S OWN GUARD: an "on" for a position that got into the memory
    // anyway (no rule writes one, and a load drops one - this is the third
    // line) is still not applied.
    Access::selectGenerator(app);
    Access::seedMemory(app, cascade::core::biasTeeRadioKey("hackrf", kHackIndexArgs), true);
    CHECK(Access::selectNative(app, kHackIndexArgs));
    std::printf("      index=0 with an on forced into the memory: bias tee %d\n",
                Access::radioBiasT(app));
    CHECK(!Access::radioBiasT(app));
}

void testOldGlobalSettingIgnored() {
    std::printf("  [10] a config carrying the old global nativeBiasT powers nothing\n");
    const std::filesystem::path p = g_scratch / "old_config.json";
    {
        std::FILE* f = std::fopen(p.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (f != nullptr) {
            std::fputs("{\"schemaVersion\":1,\"nativeBiasT\":true}\n", f);
            std::fclose(f);
        }
    }
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load(p.string(), cfg, err));
    for (const std::string& args : {kHackArgs, kAirspyArgs}) {
        th::TestWindow app;
        Access::restore(app, cfg);
        CHECK(Access::selectNative(app, args));
        std::printf("      %s under the old setting: bias tee %d\n", args.c_str(),
                    Access::radioBiasT(app));
        CHECK(!Access::radioBiasT(app));
    }
}

void testCheckboxSharesTheRule() {
    std::printf("  [11] the checkbox remembers exactly as the key does\n");
    cascade::core::AppConfig saved;
    {
        th::TestWindow app;
        CHECK(Access::selectNative(app, kHackArgs));
        Access::tick(app, true);
        CHECK(Access::radioBiasT(app));
        CHECK(Access::selectNative(app, kAirspyArgs));
        CHECK(!Access::radioBiasT(app));
        saved = Access::config(app);
    }
    for (const std::string& args : {kHackArgs, kHackArgsB, kAirspyArgs}) {
        th::TestWindow app;
        Access::restore(app, saved);
        CHECK(Access::selectNative(app, args));
        CHECK(Access::radioBiasT(app) == (args == kHackArgs));
    }
    // And an untick forgets: A opens off afterwards.
    {
        th::TestWindow app;
        Access::restore(app, saved);
        CHECK(Access::selectNative(app, kHackArgs));
        CHECK(Access::radioBiasT(app));
        Access::tick(app, false);
        saved = Access::config(app);
    }
    th::TestWindow app;
    Access::restore(app, saved);
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(!Access::radioBiasT(app));
}

// REVIEW ROUND 2 (L2): the dialog promises a restore only when the "on" will
// actually be kept.
void testDialogPromisesOnlyWhatIsKept() {
    std::printf("  [13] the dialog's restore promise is true: kept radio yes, full memory no\n");
    {
        th::TestWindow app;
        CHECK(Access::selectNative(app, kHackArgs));
        CHECK(Access::promisesRestore(app));  // serial-named, room in the memory
        CHECK(Access::selectNative(app, kHackIndexArgs));
        CHECK(!Access::promisesRestore(app));  // a position: nothing kept
    }
    // THE MEMORY IS FULL (64 other radios): an "on" for a NEW radio would not
    // be kept, so the dialog must not promise it.
    th::TestWindow app;
    for (int i = 0; i < 64; ++i) {
        Access::seedMemory(app, "airspy|serial=" + std::to_string(5000 + i), false);
    }
    CHECK(Access::memorySize(app) == 64);
    CHECK(Access::selectNative(app, kHackArgs));
    std::printf("      memory full, a new radio: promise %d\n", Access::promisesRestore(app));
    CHECK(!Access::promisesRestore(app));
    // ...and it is right not to: switched on, it is not remembered.
    Access::tick(app, true);
    CHECK(Access::radioBiasT(app));
    const cascade::core::AppConfig saved = Access::config(app);
    CHECK(saved.biasTee.count(cascade::core::biasTeeRadioKey("hackrf", kHackArgs)) == 0);
    // A radio ALREADY in the full memory can still be kept: the promise holds.
    Access::seedMemory(app, cascade::core::biasTeeRadioKey("hackrf", kHackArgsB), false);
    // (65 now only because the test forced it; the rule is about the key.)
    CHECK(Access::selectNative(app, kHackArgsB));
    CHECK(Access::promisesRestore(app));
}

// F3: no key over a radio that has stopped answering.
void testNoKeyOverADeadRadio() {
    std::printf("  [12] a radio that stopped answering has no key\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(Access::keyShown(app));
    // A failed control transfer is a HackRF that stopped answering.
    g_busEmpty = true;   // (...and gone from the bus: see g_busEmpty)
    Access::failBiasRequests(app, true);
    Access::tick(app, true);
    Access::failBiasRequests(app, false);
    std::printf("      after the fault: key shown %d\n", Access::keyShown(app));
    CHECK(!Access::keyShown(app));
    // And a press on it (a stale frame) does nothing and asks nothing.
    Access::press(app);
    CHECK(!Access::asking(app));
    g_busEmpty = false;
}

// F3b (0.99.120, the other half of the g_busEmpty cases): a radio that refused the request and STAYS ON THE BUS. Lane SH1 reopens a native radio that is still listed
// when its transport is seen dead, so this is what a stalled HackRF does for real: the engine opens it again (a new driver behind a new fake), and the key over the
// reopened radio is shown, NOT lit - hackrf_source.cpp programs the bias tee OFF on every open, so an unlit key is true of the hardware - the driver's bias tee is off,
// and nothing is asking. Before 0.99.120 the stand-in stayed listed forever and the cases above read this state by accident.
void testStalledRadioStillOnTheBusIsReopened() {
    std::printf("  [12b] a radio that refused the request and is still on the bus is reopened: key shown, not lit, bias tee off, no question\n");
    g_busEmpty = false;
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(Access::keyShown(app));
    int made0 = 0;
    {
        std::lock_guard<std::mutex> lk(g_reg.m);
        made0 = g_reg.hackMade;
    }
    // The request the key sends is refused: a failed control transfer is a HackRF that stopped answering (the driver latches it dead).
    Access::failBiasRequests(app, true);
    Access::tick(app, true);
    Access::failBiasRequests(app, false);   // (what it is asked to do when it is opened again is not refused)
    int made = made0;
    for (int i = 0; i < 400 && made == made0; ++i) {
        Access::pumpWhole(app);
        Access::pass(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        std::lock_guard<std::mutex> lk(g_reg.m);
        made = g_reg.hackMade;
    }
    std::printf("      drivers made: %d before, %d now\n", made0, made);
    CHECK(made > made0);                     // the engine opened the stalled radio again
    for (int i = 0; i < 40; ++i) {
        Access::pumpWhole(app);
        Access::pass(app);
    }
    std::printf("      reopened: key shown %d lit %d, driver bias tee %d, asking %d\n", Access::keyShown(app), Access::keyLit(app), Access::driverBiasT(app),
                Access::asking(app));
    CHECK(Access::keyShown(app));
    CHECK(!Access::keyLit(app));
    CHECK(!Access::driverBiasT(app));
    CHECK(!Access::radioBiasT(app));
    CHECK(!Access::asking(app));
}

void testQuestionThatNoLongerApplies() {
    std::printf("  [5] a dialog whose radio went away switches nothing\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    Access::press(app);
    CHECK(Access::asking(app));
    Access::clearQueued(app);
    // The radio is closed (the generator selected) while the dialog is up.
    Access::selectGenerator(app);
    Access::answer(app, true);
    CHECK(!Access::keyShown(app));
    // Back on the HackRF (a fresh open, off): the stale yes was not
    // remembered, so the next press asks rather than switching on.
    CHECK(Access::selectNative(app, kHackArgs));
    hack()->clearControls();
    CHECK(!Access::keyLit(app));
    Access::press(app);
    std::printf("      after the stale yes: asking %d, requests %zu\n", Access::asking(app),
                biasRequests().size());
    CHECK(Access::asking(app));
    CHECK(biasRequests().empty());
    Access::clearQueued(app);
    Access::answer(app, false);

    // THE DANGEROUS CASE: the dialog asked about one radio, and ANOTHER radio
    // with a bias tee is open when it is answered. The yes was given for the
    // first; it must not put power on the second, which nobody was asked
    // about. (With a closed radio there is nothing to switch either way, so
    // only this case shows a yes that ignores which radio it was for.)
    Access::press(app);  // asks about the serial-named HackRF
    CHECK(Access::asking(app));
    Access::clearQueued(app);
    CHECK(Access::selectNative(app, kHackIndexArgs));  // a different radio, off
    CHECK(Access::keyShown(app));
    hack()->clearControls();
    Access::answer(app, true);
    std::printf("      yes for the other radio: key %d, driver %d, requests %zu\n",
                Access::keyLit(app), Access::driverBiasT(app), biasRequests().size());
    CHECK(!Access::keyLit(app));
    CHECK(!Access::driverBiasT(app));
    CHECK(biasRequests().empty());
}

// THE HAZARD GROUP 4 CLOSES (window port): the window decides from what it last
// READ, and the engine's pass - on its own thread, once the pump moves - may
// have swapped the radio before the command lands. A yes for A must not switch
// B on, however fresh the submit's own view of "which radio" is. The engine
// refuses a command that names another radio than the open one.
void testStaleViewNeverSwitchesTheOtherRadio() {
    std::printf("  [14] a yes (or a press) decided on a stale view of radio A switches nothing on radio B\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(Access::keyShown(app));
    Access::press(app);  // asks about A, a serial-named HackRF
    CHECK(Access::asking(app));
    Access::clearQueued(app);
    // B opens in the engine; the window has not looked since: its view still says A.
    CHECK(Access::selectNative(app, kHackArgsB));
    hack()->clearControls();
    Access::answerStale(app, true);
    std::printf("      stale yes: requests on the wire %zu, lamp %d\n", biasRequests().size(), Access::keyLit(app));
    CHECK(biasRequests().empty());
    CHECK(!Access::keyLit(app));
    CHECK(!Access::driverBiasT(app));

    // ...and the same for a press that needs no question: A was confirmed this
    // session (a serial-named radio), B opens under the window's stale view.
    th::TestWindow app2;
    CHECK(Access::selectNative(app2, kHackArgs));
    Access::press(app2);
    Access::clearQueued(app2);
    Access::answer(app2, true);  // the yes for A: confirmed for the session
    CHECK(Access::keyLit(app2));
    Access::press(app2);  // off
    CHECK(!Access::keyLit(app2));
    CHECK(Access::selectNative(app2, kHackArgsB));
    hack()->clearControls();
    Access::pressStale(app2);  // the stale view says: A, confirmed - switch on
    std::printf("      stale press: requests on the wire %zu, lamp %d\n", biasRequests().size(), Access::keyLit(app2));
    CHECK(biasRequests().empty());
    CHECK(!Access::keyLit(app2));
    CHECK(!Access::driverBiasT(app2));
    // Looking again, the key is B's, B is not confirmed, and the next press asks.
    Access::press(app2);
    CHECK(Access::asking(app2));
    CHECK(biasRequests().empty());
}

void testPositionNamedRadioIsAlwaysAsked() {
    std::printf("  [6] a radio named by position (index=0) is asked every time\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackIndexArgs));
    CHECK(Access::keyShown(app));
    Access::press(app);
    CHECK(Access::asking(app));
    Access::clearQueued(app);
    Access::answer(app, true);
    CHECK(Access::keyLit(app));
    Access::press(app);  // off
    CHECK(!Access::keyLit(app));
    hack()->clearControls();
    Access::press(app);  // on again: asked again
    std::printf("      on again: asking %d, requests %zu\n", Access::asking(app),
                biasRequests().size());
    CHECK(Access::asking(app));
    CHECK(biasRequests().empty());
}

// 0.99.122: while another radio of the driver says the same serial, a remembered "on" is not applied: it may be the other's, and so may the aerial.
void testATwinSerialIsNotSwitchedOnAtOpen() {
    std::printf("  [twin] an on remembered for a serial two radios say is not applied at open\n");
    th::TestWindow app;
    CHECK(Access::selectNative(app, kHackArgs));
    Access::press(app);
    Access::clearQueued(app);
    Access::answer(app, true);
    CHECK(Access::radioBiasT(app));
    g_twinListed = true;                             // plugged in while the first one runs
    CHECK(Access::selectNative(app, kHackArgsB));    // the first is closed
    CHECK(Access::selectNative(app, kHackArgs));     // and one of that serial opened
    CHECK(Access::keyShown(app));
    CHECK(!Access::radioBiasT(app));
    CHECK(!Access::keyLit(app));
    CHECK(!Access::promisesRestore(app));                // the dialog says it will not be switched on again
    Access::tick(app, true);                         // by hand, as ever
    CHECK(Access::radioBiasT(app));
    g_twinListed = false;                            // and alone again, it comes on
    CHECK(Access::selectNative(app, kHackArgsB));
    CHECK(Access::selectNative(app, kHackArgs));
    CHECK(Access::radioBiasT(app));
}

}  // namespace

int main() {
    std::printf("test_bias_key_app\n");
    isolate();
    Access::installHooks();

    testNoKeyWithoutABiasTee();
    testOnAsksOffDoesNot();
    testKeyAndBoxAreOneState();
    testRefusalChangesNothing();
    testQuestionThatNoLongerApplies();
    testPositionNamedRadioIsAlwaysAsked();
    testOnIsRememberedForThatRadioOnly();
    testRememberedAcrossALaunch();
    testATwinSerialIsNotSwitchedOnAtOpen();
    testPositionNamedRadioIsNeverRemembered();
    testOldGlobalSettingIgnored();
    testCheckboxSharesTheRule();
    testNoKeyOverADeadRadio();
    testStalledRadioStillOnTheBusIsReopened();
    testDialogPromisesOnlyWhatIsKept();
    testStaleViewNeverSwitchesTheOtherRadio();

    std::error_code ec;
    std::filesystem::remove_all(g_scratch, ec);
    return testSummary("test_bias_key_app");
}
