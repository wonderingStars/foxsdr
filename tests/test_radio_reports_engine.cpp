// The radio reports through the REAL engine (wave 8): every call site that files a failed open, the journal's events for an opened radio, what a scan
// lists, and the scan_none repair (L1) - against a fake radio that fails, hangs or stays silent on command, a stand-in server and the Worker's own
// validator (node, where it is found). No radio, no network, no window on the desk (a hermetic engine behind a test window; run it on the hidden desktop).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/rtl_open_case.hpp"
#include "core/radio_events.hpp"
#include "core/radio_report.hpp"
#include "core/radio_handoff.hpp"
#include "core/radio_holder.hpp"
#include "core/radio_reporter.hpp"
#include "engine/engine.hpp"
#include "engine/wire_c.hpp"
#include "gui/app_window.hpp"
#include "hackrf_fake_usb.hpp"
#include "source/hackrf_source.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "source/device_source.hpp"
#include "source/rtl_tcp_source.hpp"
#include "source/sdrplay_source.hpp"
#include "stall_watch.hpp"
#include "test_check.hpp"
#include "usb/usb_device.hpp"

#ifndef CASCADE_SOURCE_ROOT
#error "CASCADE_SOURCE_ROOT is defined by tests/CMakeLists.txt"
#endif
#ifndef CASCADE_NODE_PATH
#define CASCADE_NODE_PATH ""
#endif

namespace rr = cascade::core::radioreport;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

const std::string kArgs = "serial=00000001";
const char* const kInstallId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const char* const kD3 = "the radio stopped answering while restoring the crystal trim: a control transfer failed (Windows error 31, serial 00000001)";

std::atomic<int> g_failures{0};        // fail this many more opens with g_failText
std::string g_failText;
std::atomic<bool> g_hold{false};       // an open waits here until released
std::atomic<bool> g_silent{false};     // the opened radio gives no samples at all
std::atomic<int> g_opens{0};
std::atomic<bool> g_unplug{false};     // the next read says the radio was unplugged, through the driver helper
void* g_lastFake = nullptr;           // the radio the engine opened last
std::atomic<bool> g_driverSaysRefusals{false};   // the fake radio reports its own refusals at the place it notices (as the wired drivers do)
std::atomic<bool> g_refuseTune{false};           // the fake radio refuses a tune
std::atomic<bool> g_netFault{false};             // the fake radio latches a fault the way a network source's reader does (faulted + deviceDead, no driver helper)
std::atomic<bool> g_refuseAsRange{false};        // ...and its own report of a refused tune says "outside what this radio can do" (as the RTL-SDR driver does)
std::atomic<bool> g_coerceRate{false};           // the fake radio takes a rate and runs at another one
std::vector<double> g_rateList;                  // not empty: the fake radio has only these rates and runs at the nearest (as an Airspy HF+ does)

std::atomic<bool> g_realTcp{false};   // the "rtltcp" kind is the REAL RtlTcpSource (against a local listener), not the scripted fake
std::atomic<int> g_soapyFailures{0};  // fail this many more SoapySDR opens, as a radio that is not there
cascade::usb::UsbHostPlace g_usbPlace;   // what the fake radio's "transport" leaves at open, as openWinUsb does; unknown = a radio with no USB numbers

class FakeRadio final : public cascade::source::DeviceSource {
public:
    // EVERY FAKE RADIO HAS AN ADDRESS OF ITS OWN (the memory is never given back): while a radio is still opening, its refusals are told apart by the object's
    // address (radio_events.cpp, pointerKey) and one in 5 s per address and control goes out, so the next case's radio, built where the last one was, said
    // nothing at all (lane RR1).
    static void* operator new(std::size_t n) { return ::operator new(n); }
    static void operator delete(void*) noexcept {}
    explicit FakeRadio(const char* key = "rtlsdr") : key_(key) {}
    bool start() override { abort_ = false; return true; }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override {
        if (!g_rateList.empty()) {
            rate_ = g_rateList.front();
            for (const double r : g_rateList) { if (std::fabs(r - hz) < std::fabs(rate_ - hz)) { rate_ = r; } }
            return true;
        }
        rate_ = g_coerceRate.load() ? 2.048e6 : hz;
        return true;
    }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override {
        if (g_refuseTune.load() && (hz < 24.0e6 || !g_refuseAsRange.load())) {
            if (g_driverSaysRefusals.load()) { rr::noteControlRefused(this, "rtlsdr", rr::Control::Frequency, "the tuner would not lock", g_refuseAsRange.load()); }
            error_ = "the tuner would not lock";
            return false;
        }
        centre_ = hz;
        return true;
    }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (g_unplug.exchange(false)) { rr::noteDeviceFault(this, "rtlsdr", "reading samples", "the device was unplugged"); }
        if (abort_ || g_silent.load()) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override { return "Fake radio"; }
    const char* lastError() const override { return error_.c_str(); }
    const char* driverKey() const override { return key_; }
    bool open(const std::string&) override {
        ++g_opens;
        while (g_hold.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        if (g_failures.load() > 0) {
            --g_failures;
            error_ = g_failText;
            return false;
        }
        open_ = true;
        g_lastFake = this;
        if (g_usbPlace.known()) {
            auto ticket = std::make_shared<cascade::usb::HostPlaceTicket>();
            ticket->answer(g_usbPlace);
            cascade::usb::noteOpenedPlace(ticket);
        }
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
    bool setAntenna(const std::string&) override {
        if (g_driverSaysRefusals.load()) { rr::noteControlRefused(this, "rtlsdr", rr::Control::Antenna, "no such antenna"); }
        error_ = "no such antenna";
        return false;
    }
    std::string antenna() const override { return {}; }
    std::vector<double> supportedSampleRatesHz() const override { return g_rateList.empty() ? std::vector<double>{2.4e6} : g_rateList; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return g_netFault.load(); }
    bool faulted() const override { return g_netFault.load(); }
    std::string faultedWhile() const override { return g_netFault.load() ? std::string("the network radio's connection failed") : std::string(); }

private:
    const char* key_;
    std::atomic<bool> abort_{true};
    double rate_ = 2.4e6;
    double centre_ = 100.0e6;
    bool open_ = false;
    std::string error_;
};

// SoapySDR's side of the E4000 route: the same fake, under the soapy key, never failing (the native one is what fails)
class FakeSoapy final : public cascade::source::DeviceSource {
public:
    FakeSoapy() : inner_() {}
    bool start() override { return inner_.start(); }
    void stop() override { inner_.stop(); }
    bool running() const override { return inner_.running(); }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return inner_.sampleRateHz(); }
    bool setSampleRateHz(double hz) override { return inner_.setSampleRateHz(hz); }
    double centerFrequencyHz() const override { return inner_.centerFrequencyHz(); }
    bool setCenterFrequencyHz(double hz) override { return inner_.setCenterFrequencyHz(hz); }
    std::size_t read(std::complex<float>* dst, std::size_t n) override { return inner_.read(dst, n); }
    const char* name() const override { return "Fake soapy radio"; }
    const char* lastError() const override { return error_; }
    const char* driverKey() const override { return "soapy"; }
    bool open(const std::string&) override {
        if (g_soapyFailures.load() > 0) {
            --g_soapyFailures;
            error_ = "SoapySDR::Device::make() no match";
            return false;
        }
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
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    FakeRadio inner_;
    bool open_ = false;
    const char* error_ = "";
};

// A stand-in HackRF bus (empty: no HackRF): the shipping driver opens it and the shipping list function names it.
std::mutex g_hackMutex;
std::vector<cascade::usb::UsbDeviceInfo> g_hackBus;
std::uint8_t g_hackBoardId = 2;
void setHack(const std::string& serial, const std::string& product, std::uint8_t boardId) {
    std::lock_guard<std::mutex> lk(g_hackMutex);
    g_hackBus.clear();
    if (!serial.empty()) {
        cascade::usb::UsbDeviceInfo d;
        d.vid = 0x1D50;
        d.pid = 0x6089;
        d.path = "\\\\?\\usb#vid_1d50&pid_6089#fake" + serial;
        d.serial = serial;
        d.description = product;
        g_hackBus.push_back(d);
    }
    g_hackBoardId = boardId;
}

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    if (kind == "hackrf") {
        std::lock_guard<std::mutex> lk(g_hackMutex);
        auto src = std::make_unique<cascade::source::HackRfSource>();
        auto owned = std::make_unique<cascade::test::FakeHackRfUsb>();
        owned->boardId = g_hackBoardId;
        auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        src->setTransportForTest(g_hackBus, [holder](const std::string&, std::string& error) {
            if (*holder == nullptr) { error = "fake: already handed out"; }
            return std::move(*holder);
        });
        return src;
    }
    if (kind == "soapy") { return std::make_unique<FakeSoapy>(); }
    if (kind == "rtltcp") {
        if (g_realTcp.load()) { return std::make_unique<cascade::source::RtlTcpSource>(); }
        return std::make_unique<FakeRadio>("rtltcp");
    }
    if (kind != "rtlsdr") { return nullptr; }
    return std::make_unique<FakeRadio>();
}

std::mutex g_scanMutex;
std::vector<cascade::source::NativeDeviceInfo> g_native;
std::vector<cascade::source::NativeDeviceInfo> fakeScan() {
    std::lock_guard<std::mutex> lk(g_scanMutex);
    std::vector<cascade::source::NativeDeviceInfo> out = g_native;
    std::lock_guard<std::mutex> hl(g_hackMutex);
    for (cascade::source::NativeDeviceInfo& d : cascade::source::hackRfDevicesFrom(g_hackBus)) { out.push_back(std::move(d)); }
    return out;
}
void setNative(std::vector<cascade::source::NativeDeviceInfo> v) {
    std::lock_guard<std::mutex> lk(g_scanMutex);
    g_native = std::move(v);
}
std::vector<cascade::source::SoapyDeviceInfo> g_soapyList;
std::vector<cascade::source::SoapyDeviceInfo> fakeSoapy() { return g_soapyList; }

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
    const auto dir = fs::temp_directory_path() / ("foxsdr_radio_reports_engine_" + std::to_string(pid));
    fs::create_directories(dir);
    const std::string s = dir.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    // A SETTING SENT TO A USB RADIO IS ANSWERED ON ITS OWN WORKER (engine_radio_ops.cpp): the sending thread waits for it no longer than
    // RadioOpLane::kInlineBudget (250 ms), and what follows the answer - a refusal's report among it - runs on a later pass. A busy PC takes longer than that,
    // so a helper below that can send a setting ends here: the radios' own step of the pass until none has a call out. False (a failed check) after 30 s.
    static bool lanesIdle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            passseam::custom(th::engine(a), [&] {
                auto& e = th::engine(a);
                for (std::size_t s = 0; s < cascade::engine::kMaxReceivers; ++s) {
                    if (!e.receivers_[s]) { continue; }
                    cascade::engine::Engine::SlotScope scope(&e, s);
                    e.pollRadioOps();
                }
            });
            const bool busy = passseam::read<bool>(th::engine(a), [&] {
                for (const auto& r : th::engine(a).receivers_) {
                    if (r && r->radioOps_.busy()) { return true; }
                }
                return false;
            });
            if (!busy) { return true; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    // Every radio setting's call starts this late (nullptr: at once): a radio, or a PC, slower than the inline wait, made on purpose.
    static void holdRadioWork(void (*hold)()) { cascade::engine::Engine::testHooks_.radioWorkStarting = hold; }
    static void restore(AppWindow& a, const cascade::core::AppConfig& c) {
        passseam::on(th::engine(a), [&] { th::applyConfig(a, c); });
        CHECK(lanesIdle(a));
    }
    static void clock(AppWindow& a, double t) { passseam::on(th::engine(a), [&] { th::engine(a).savedRadioRetryClockS_ = t; }); }
    static void poll(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).pollSavedRadioRetry(); }); }
    static bool pending(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; }); }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (pending(a)) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return lanesIdle(a);   // an open that landed can carry a tune across to the radio, on the radio's worker
    }
    static bool deviceOpen(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).device_ != nullptr; }); }
    static void selectFileRow(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(1); }); }
    static void healthPoll(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).healthPoll(); }); }
    static void stopReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("test"); }); }
    static bool silentWatching(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).rx().silentWatch_; }); }
    static void selectGenerator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }
    static int attempts(AppWindow& a) { return passseam::read<int>(th::engine(a), [&] { return th::engine(a).savedRadioRetryAttempts_; }); }
    static void usbArrives(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).hotplugArr_.store(1);
            th::engine(a).hotplugSettled_.store(true);
            th::engine(a).pumpHotplug();
        });
        // the walk it started must be over, or the retry is held off by "a scan is pending" and the test would prove nothing
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).soapyScanPending_; }) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(90)) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    static void openTcp(AppWindow& a, const std::string& addr) { passseam::on(th::engine(a), [&] { th::engine(a).openRtlTcpAt("rtltcp=" + addr); }); }
    // THE TIME THE ENGINE'S CONTROL THREAD IS HELD by one Open press, measured on that thread around the call (milliseconds)
    static long long openTcpBlockedMs(AppWindow& a, const std::string& addr) {
        return passseam::read<long long>(th::engine(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            th::engine(a).openRtlTcpAt("rtltcp=" + addr);
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        });
    }
    static std::size_t retiredOpens(AppWindow& a) { return passseam::read<std::size_t>(th::engine(a), [&] { return th::engine(a).rx().retiredOpens_.size(); }); }
    static void pollOpen(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); }); }
    static void cancelPending(AppWindow& a) { passseam::on(th::engine(a), [&] { (void)th::engine(a).cancelPendingNetworkOpen(); }); }
    static void reapPending(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).reapPendingDeviceOpen(); }); }
    // THE CONFIG THE ENGINE WOULD SAVE NOW (the exit save publishes it the same way: publishConfig, then the snapshot)
    static cascade::core::AppConfig savedConfig(AppWindow& a) {
        return passseam::read<cascade::core::AppConfig>(th::engine(a), [&] {
            th::engine(a).publishConfig();
            return th::engine(a).configSnapshot();
        });
    }
    static void selectSoapy(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(th::engine(a).soapyRowBase() + i); }); }
    static bool selectById(AppWindow& a, const std::string& id) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).selectSourceById(id); }); }
    static void selectNative(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase + i); }); }
    static void staleTheOpen(AppWindow& a) { passseam::on(th::engine(a), [&] { ++th::engine(a).rx().sourceGen_; }); }
    static void scanNative(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); }); }
    // 0.99.119: the whole of a walk's answer - the rows AND the radios present but not on WinUSB (testHooks_.nativeScanDetail wins over nativeScan).
    static inline std::vector<cascade::source::NativeDeviceInfo> walkRows;
    static inline std::vector<cascade::usb::UsbDeviceInfo> walkUnbound;
    static void fakeWalk(cascade::engine::Engine::NativeScanResult& out) {
        out.devices = walkRows;
        out.unbound = walkUnbound;
        for (const cascade::source::NativeDeviceInfo& d : walkRows) { out.sdrPlayRowsFound = out.sdrPlayRowsFound || d.driver == "sdrplay"; }
    }
    static void installWalk(bool on) { cascade::engine::Engine::testHooks_.nativeScanDetail = on ? &fakeWalk : nullptr; }
    static std::vector<cascade::usb::UsbDeviceInfo> unboundList(AppWindow& a) { return passseam::read<std::vector<cascade::usb::UsbDeviceInfo>>(th::engine(a), [&] { return th::engine(a).nativeUnbound_; }); }
    static std::vector<cascade::source::NativeDeviceInfo> nativeRows(AppWindow& a) { return passseam::read<std::vector<cascade::source::NativeDeviceInfo>>(th::engine(a), [&] { return th::engine(a).nativeDevices_; }); }
    // F2 (0.99.118): a radio the local-network search found, as that search would have left it (its answer, its address), then the walk lists it.
    static void foundOnNetwork(AppWindow& a, const std::string& ip, std::uint8_t board) {
        passseam::on(th::engine(a), [&] {
            cascade::source::hpsdr::NetworkRadio r;
            r.ip = ip;
            r.reply.boardId = board;
            r.reply.mac = {0x00, 0x1c, 0xc0, 0xa2, 0x13, 0x77};
            th::engine(a).netRadios_.push_back(r);
            th::engine(a).scanNative();
        });
    }
    static bool scanBoth(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            th::engine(a).scanSoapy();
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).soapyScanPending_; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(90)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static void pass(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).radioReportsPass(); }); }
    // The engine's clock moved on, as if the session were this many seconds old (the first-session record is due a minute in).
    static void ageSession(AppWindow& a, int seconds) { passseam::on(th::engine(a), [&] { th::engine(a).clockOrigin_ -= std::chrono::seconds(seconds); }); }
    // This engine's launch count (a hermetic engine never ran the usage journal's start-up, so it holds 0): the first session is launch 1.
    static void setLaunches(AppWindow& a, std::uint64_t n) { passseam::on(th::engine(a), [&] { th::engine(a).telemetryLaunches_ = n; }); }
    static void restoreExtra(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).restoreExtraRadioDevice("rtlsdr", kArgs, 2.4e6, std::string(), 100.0e6); }); }
    static void quit(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).radioReportsQuit(); }); }
    // The stand-in walk leaves the classic window's rows without the "(native)" the real walk adds; add it, so a test can see it kept.
    static void rowsAsTheRealWalkWritesThem(AppWindow& a) {
        passseam::on(th::engine(a), [&] { for (std::string& r : th::engine(a).nativeRowLabels_) { r += " (native)"; } });
    }
    // What a user reads about the radios: the found list (both windows' labels), the open source's name and the model the deck and the report use.
    struct Names { std::string list, row, source, model; };
    // The radio's name in the published DEVICES list, which the new window (and the browser page) shows.
    static std::string published(AppWindow& a, const std::string& serial) {
        passseam::on(th::engine(a), [&] { th::engine(a).publishReceiverState(); });
        const std::int32_t n = a.engineApi_->read_list(a.uiSession_, FOXAPI_LIST_DEVICES, 0, nullptr);
        for (std::int32_t i = 0; i < n; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            (void)a.engineApi_->read_list(a.uiSession_, FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it);
            if (std::string(it.name).find(serial) != std::string::npos) { return it.name; }
        }
        return {};
    }
    static Names names(AppWindow& a, const std::string& args) {
        return passseam::read<Names>(th::engine(a), [&] {
            auto& e = th::engine(a);
            Names n;
            for (std::size_t i = 0; i < e.nativeDevices_.size(); ++i) {
                if (e.nativeDevices_[i].args != args) { continue; }
                n.list = e.nativeDevices_[i].label;
                if (i < e.nativeRowLabels_.size()) { n.row = e.nativeRowLabels_[i]; }
            }
            if (e.device_ != nullptr) { n.source = e.device_->name(); }
            n.model = e.deviceModel_;
            return n;
        });
    }
    // The REAL consent command, as the checkbox's click sends it (mints or deletes the install id, then the reporter follows: radioReportsRefreshIdentity).
    static void consent(AppWindow& a, int on) { passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(cascade::core::cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, on)); }); }
    static std::uint64_t openFailures(AppWindow& a) { return passseam::read<std::uint64_t>(th::engine(a), [&] { return th::engine(a).radioOpenFailures_; }); }
    static void setOpenFailures(AppWindow& a, std::uint64_t n) { passseam::on(th::engine(a), [&] { th::engine(a).radioOpenFailures_ = n; }); }
    static void radioStart(AppWindow& a, const std::string& dir) { passseam::on(th::engine(a), [&] { th::engine(a).radioReportsStart(cascade::core::AppConfig{}, dir); }); }
    static std::string usageRecord(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).telemetrySnapshot().toJson(); }); }
    static void noteWindow(AppWindow& a, const std::string& w) { passseam::on(th::engine(a), [&] { th::engine(a).noteWindowKind(w); }); }
    // The opened radio's journal state, aged: as if it had been open this many seconds (the 20 s look is the engine's clock).
    static void ageOpenRadio(AppWindow& a, double seconds) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).radioJournal_[0].openedAtS -= seconds;
            th::engine(a).radioJournal_[0].lastMinuteS -= seconds;
        });
    }
    static void command(AppWindow& a, std::uint32_t op, const std::string& text) {
        const auto q = cascade::core::cmd::makeText(op, text);
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(q.c, q.longText); });
    }
    static void retune(AppWindow& a, double hz) {
        passseam::on(th::engine(a), [&] { th::engine(a).applyRetuneNow(hz); });
        CHECK(lanesIdle(a));
    }
    // SLEEP AND REPLUG, and where an out-of-range setting came from
    static void send(AppWindow& a, const FoxCommand& c) {
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(c, std::string()); });
        CHECK(lanesIdle(a));
    }
    static void tuneBookmarkAt(AppWindow& a, double hz) {
        passseam::on(th::engine(a), [&] {
            cascade::core::Bookmark b;
            b.name = "out of reach";
            b.freqHz = hz;
            b.mode = "NFM";
            b.bandwidthHz = 12500.0;
            th::engine(a).tuneToBookmark(b);
        });
        CHECK(lanesIdle(a));
    }
    static void tickedBookmarkAt(AppWindow& a, double hz) {
        passseam::on(th::engine(a), [&] {
            cascade::core::Bookmark b;
            b.name = "tower";
            b.freqHz = hz;
            b.mode = "AM";
            b.bandwidthHz = 10000.0;
            b.scan = true;
            th::engine(a).freqMgr_.add(b);
        });
    }
    static void restoreExtraAt(AppWindow& a, const std::string& args, double centreHz) {
        passseam::on(th::engine(a), [&] { th::engine(a).restoreExtraRadioDevice("rtlsdr", args, 2.4e6, std::string(), centreHz); });
        CHECK(lanesIdle(a));
    }
    // LISTEN on every ticked row, and the monitor's own pass step: a press made while the engine still has the patch view to close waits there for its first tune
    static void listenAirband(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            const auto q = cascade::core::cmd::makeText(FOXAPP_OP_AIRBAND, std::string(), 1);
            (void)th::engine(a).applyCommand(q.c, q.longText);
            for (int i = 0; i < 3 && th::engine(a).airbandStartPending_; ++i) { th::engine(a).airbandFrame(); }
        });
        CHECK(lanesIdle(a));
    }
    // a Patch page radio node tuned to `freqHz`, run until the patch has opened it (the shape tests/test_ppm_app.cpp uses)
    static bool openPatchRadioAt(AppWindow& a, const std::string& device, double freqHz) {
        namespace pc = cascade::core::patch;
        a.patchSeeded_ = true;
        const pc::NodeId id = passseam::read<pc::NodeId>(th::engine(a), [&] {
            const pc::NodeId n = th::engine(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            if (pc::Node* node = th::engine(a).patchGraph_.mutableNode(n)) {
                node->device = device;
                node->freqHz = freqHz;
                node->centreChosen = true;
                node->rateHz = 2.4e6;
                node->on = true;
            }
            return n;
        });
        passseam::on(th::engine(a), [&] {
            th::engine(a).patchRunning_ = true;
            th::engine(a).patchWasOpen_ = true;
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).patchRadios_.count(id) == 0; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).patchReconcile(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return lanesIdle(a);
    }
    // THE PATCH PAGE'S RADIO NODE, in steps: put one on a running patch, let the patch look at it, switch it off.
    static cascade::core::patch::NodeId addPatchRadio(AppWindow& a, const std::string& device) {
        namespace pc = cascade::core::patch;
        a.patchSeeded_ = true;
        return passseam::read<pc::NodeId>(th::engine(a), [&] {
            const pc::NodeId n = th::engine(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            if (pc::Node* node = th::engine(a).patchGraph_.mutableNode(n)) {
                node->device = device;
                node->freqHz = 100.0e6;
                node->centreChosen = true;
                node->rateHz = 2.4e6;
                node->on = true;
            }
            th::engine(a).patchRunning_ = true;
            th::engine(a).patchWasOpen_ = true;
            return n;
        });
    }
    static void patchStep(AppWindow& a) { passseam::custom(th::engine(a), [&] { th::engine(a).patchReconcile(); }); }
    static void patchNodeOff(AppWindow& a, cascade::core::patch::NodeId id) {
        passseam::on(th::engine(a), [&] {
            if (cascade::core::patch::Node* node = th::engine(a).patchGraph_.mutableNode(id)) { node->on = false; }
        });
    }
    // Steps the patch until the node's open has been answered (`wantRadioOrError`: it has a radio or a reason; otherwise only that nothing is pending).
    static bool patchAnswered(AppWindow& a, cascade::core::patch::NodeId id, bool wantRadioOrError) {
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            patchStep(a);
            const bool done = passseam::read<bool>(th::engine(a), [&] {
                if (th::engine(a).patchRadioPending_.count(id) != 0) { return false; }
                return !wantRadioOrError || th::engine(a).patchRadios_.count(id) != 0 || th::engine(a).patchRadioError_.count(id) != 0;
            });
            if (done) { return true; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    static double rateOf(AppWindow& a) { return passseam::read<double>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.activeSource().sampleRateHz(); }); }
    static void scanStep(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).scannerFrame(); });
        CHECK(lanesIdle(a));
    }
    static void pluginPreset(AppWindow& a, const CascadePreset& ps) {
        passseam::on(th::engine(a), [&] { th::engine(a).applyPluginPreset(cascade::core::LoadedPlugin{}, ps); });
        CHECK(lanesIdle(a));
    }
    static void pollRetune(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).pollPendingRetune(); });
        CHECK(lanesIdle(a));
    }
    // the engine's own power watcher (the one its first pass starts), told of an event the way the OS tells it
    static void powerEvent(AppWindow& a, cascade::core::sys::PowerEvent e) {
        passseam::on(th::engine(a), [&] {
            auto& power = th::engine(a).wireC().power();
            power.startResumeWatch();
            power.injectPowerEvent(e);
        });
    }
    // FIELD FIX A2: the radio hand-off between two FoxSDR windows (engine_handoff.cpp)
    static void startHandoff(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startHandoffServer("slint"); }); }
    static void pumpHandoff(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).pumpHandoff(); }); }
    static std::string handoffFact(AppWindow& a, const char* name) {
        return passseam::read<std::string>(th::engine(a), [&] {
            std::string v;
            th::engine(a).handoffFacts([&](const std::string& n, const std::string& val) { if (n == name) { v = val; } });
            return v;
        });
    }
    static bool retryArmed(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).savedRadioRetryBusy_; }); }
    // THE SERIES OF ONE NAMED RADIO (slot 0 is the first radio), for a question asked about a radio other than the first
    static bool retryArmedOf(AppWindow& a, std::size_t slot) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[slot] != nullptr && th::engine(a).receivers_[slot]->savedRadioRetryBusy_; });
    }
    static void armRetryOf(AppWindow& a, std::size_t slot) { passseam::on(th::engine(a), [&] { th::engine(a).receivers_[slot]->savedRadioRetryBusy_ = true; }); }
    // One retry poll of that radio, as the pass makes it for an added radio (engine_radios.cpp), and the wait for any open it started.
    static void pollRadio(AppWindow& a, std::size_t slot) {
        passseam::on(th::engine(a), [&] {
            cascade::engine::Engine::SlotScope scope(&th::engine(a), slot);
            th::engine(a).pollSavedRadioRetry();
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[slot]->deviceOpenPending_; }) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            passseam::custom(th::engine(a), [&] {
                cascade::engine::Engine::SlotScope scope(&th::engine(a), slot);
                th::engine(a).pollSourceAsync();
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    static void clockOf(AppWindow& a, std::size_t slot, double t) { passseam::on(th::engine(a), [&] { th::engine(a).receivers_[slot]->savedRadioRetryClockS_ = t; }); }
    // A PATCH or the AIRBAND MONITOR holding the radios, as far as the saved radio is concerned
    static void setPatchRunning(AppWindow& a, bool on) { passseam::on(th::engine(a), [&] { th::engine(a).patchRunning_ = on; }); }
    static void setAirbandListening(AppWindow& a, bool on) { passseam::on(th::engine(a), [&] { th::engine(a).airbandListening_ = on; }); }
    static bool savedKept(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).restoreKeep_.valid(); }); }
    static void answer(AppWindow& a, bool move) {
        auto q = cascade::core::cmd::make(FOXAPP_OP_RADIO_HANDOFF);
        q.ival[0] = move ? 1 : 0;
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(q, std::string()); });
    }
    static void removeRadio(AppWindow& a, int number) {
        auto q = cascade::core::cmd::makeInt(FOXAPI_OP_RADIO_REMOVE, number);
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(q, std::string()); });
    }
    static void takeQueued(AppWindow& a, bool on) { passseam::on(th::engine(a), [&] { th::engine(a).rx().iqStartQueued_ = on; }); }
    static std::string sourceError(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).rx().sourceError_; }); }
    static void startReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startReceiver(); }); }
    // THE TIME THE CONTROL THREAD IS HELD by one call of the engine, measured on that thread around the call (milliseconds; lane E27: a slow disk under the reports)
    static long long heldMs(AppWindow& a, const std::function<void(cascade::engine::Engine&)>& call) {
        return passseam::read<long long>(th::engine(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            call(th::engine(a));
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        });
    }
    static long long minuteHeldMs(AppWindow& a, std::uint64_t read) {
        return heldMs(a, [read](cascade::engine::Engine& e) { e.journalStreamMinute(read, 0, 0, 100, e.radioJournal_[0].lastMinuteS, e.rx().dspReadAtMinute_); });
    }
    static long long passHeldMs(AppWindow& a) { return heldMs(a, [](cascade::engine::Engine& e) { e.radioReportsPass(); }); }
    static long long consentHeldMs(AppWindow& a, int on) {
        return heldMs(a, [on](cascade::engine::Engine& e) { (void)e.applyCommand(cascade::core::cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, on)); });
    }
    static long long generatorHeldMs(AppWindow& a) { return heldMs(a, [](cascade::engine::Engine& e) { e.selectSource(0); e.radioReportsPass(); }); }
    static double accSec(AppWindow& a) { double v = -1.0; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].accSec; }); return v; }
    static double runningSecOf(AppWindow& a) { double v = -1.0; passseam::on(th::engine(a), [&] { v = (*th::engine(a).radioRun_)[0].runningSec; }); return v; }
    static void setRunningSec(AppWindow& a, double s) { passseam::on(th::engine(a), [&] { (*th::engine(a).radioRun_)[0].runningSec = s; }); }
    static std::uint64_t accRead(AppWindow& a) { std::uint64_t v = 0; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].accRead; }); return v; }
    static bool journalFaulted(AppWindow& a) { bool v = false; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].faulted; }); return v; }
    static void setJournalFaulted(AppWindow& a, bool f) { passseam::on(th::engine(a), [&] { th::engine(a).radioJournal_[0].faulted = f; }); }
    static void forgetJournalSlot(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).radioJournal_[0] = cascade::engine::Engine::RadioJournalSlot{}; }); }   // a slot the pass has not noticed the radio of
    static void setReadMarks(AppWindow& a, std::uint64_t readAtOpen, std::uint64_t minuteMark) {
        passseam::on(th::engine(a), [&] { th::engine(a).radioJournal_[0].readAtOpen = readAtOpen; th::engine(a).rx().dspReadAtMinute_ = minuteMark; });
    }
    // The DSP minute's close, as the journal sees it: the figures, the instant the minute's marks began (here: where the radio's own window last
    // began, which the aging helpers move), and the read counter at the close (here: the receiver's minute mark, which setReadMarks sets; the
    // pass moves that very mark to the counter before it calls the journal).
    static void minute(AppWindow& a, std::uint64_t read, std::uint64_t dropped) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).journalStreamMinute(read, dropped, 0, 100, th::engine(a).radioJournal_[0].lastMinuteS, th::engine(a).rx().dspReadAtMinute_);
        });
    }
    // THE FIRST WINDOW AFTER AN OPEN (review of 70d16f00, finding 4): the radio was opened `openAgoSec` ago and the minute clock armed only
    // `lenSec` ago (the marks, and the figures, began there). The window must be `lenSec` long, not the radio's whole age.
    // A DSP minute that began `beganAgoSec` ago (before or after the radio was known), with the figures the pipeline's marks gave it.
    static void minuteBegan(AppWindow& a, std::uint64_t read, std::uint64_t dropped, double beganAgoSec) {
        passseam::on(th::engine(a), [&] { th::engine(a).journalStreamMinute(read, dropped, 0, 100, th::engine(a).clockS() - beganAgoSec, ~0ull); });
    }
    static std::uint64_t accDropped(AppWindow& a) { std::uint64_t v = 0; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].accDropped; }); return v; }
    static bool slotOpen(AppWindow& a) { bool v = false; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].open; }); return v; }
    static bool slotOpenAdopted(AppWindow& a) { bool v = false; passseam::on(th::engine(a), [&] { v = th::engine(a).radioJournal_[0].open && th::engine(a).radioJournal_[0].adopted; }); return v; }
    static void minuteFirstWindow(AppWindow& a, std::uint64_t read, double lenSec, double openAgoSec) {
        passseam::on(th::engine(a), [&] {
            const double now = th::engine(a).clockS();
            th::engine(a).radioJournal_[0].openedAtS = now - openAgoSec;
            th::engine(a).radioJournal_[0].lastMinuteS = now - openAgoSec;
            th::engine(a).radioJournal_[0].accSec = 0.0;
            th::engine(a).radioJournal_[0].accRead = 0;
            th::engine(a).journalStreamMinute(read, 0, 0, 100, now - lenSec, ~0ull);
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

struct Rig {
    fs::path dir;
    std::mutex mu;
    std::vector<std::string> bodies;
    std::function<std::int64_t()> nowEpoch;   // set before start() to run the reporter on the test's own clock; empty: the system's
    explicit Rig(const char* tag) {
        dir = fs::temp_directory_path() / (std::string("rre-") + tag + "-" + rr::randomHex(8));
        fs::create_directories(dir);
    }
    ~Rig() {
        rr::global().configure(rr::Reporter::Options{});   // the process-wide reporter must not outlive the folder and the stand-in it sends to
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void start(bool usageOn = true) {
        rr::Reporter::Options o;
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = true;
        o.nowEpoch = nowEpoch;
        o.transport = [this](const std::string&, const std::string& body) {
            std::lock_guard<std::mutex> lk(mu);
            bodies.push_back(body);
            return rr::PostResult{true, 204, 0, ""};
        };
        if (usageOn) { o.identity.installId = kInstallId; }
        o.identity.version = "0.99.109";
        o.identity.os = "Windows 10.0.22631";
        o.identity.arch = "x64";
        o.identity.channel = "installer";
        o.identity.updateChannel = "stable";
        o.identity.launches = 4;
        rr::global().configure(o);
    }
    std::string qdir() const { return (dir / "radio-reports").string(); }
};

std::vector<json> queued(const std::string& dir) {
    CHECK(rr::global().waitDiskIdleForTest(30000));   // (a driver's report waits for no file, lane E27: the writer has finished before the folder is read, or the read is no proof)
    std::vector<json> out;
    std::error_code ec;
    std::vector<fs::path> files;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) { files.push_back(it->path()); }
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) {
        const std::string name = f.filename().string();
        std::ifstream in(f, std::ios::binary);
        if (name.rfind("fail-", 0) == 0 && f.extension() == ".json") {
            const json w = json::parse(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), nullptr, false);
            if (w.is_object() && w.contains("msg")) { out.push_back(w["msg"]); }
        } else if (name.rfind("journal-", 0) == 0 && f.extension() == ".jsonl") {
            std::string line;
            bool first = true;
            while (std::getline(in, line)) {
                if (first) { first = false; continue; }
                const json m = json::parse(line, nullptr, false);
                if (m.is_object()) { out.push_back(m); }
            }
        }
    }
    return out;
}

std::vector<json> ofKind(const std::vector<json>& all, const char* kind) {
    std::vector<json> out;
    for (const json& m : all) { if (m.value("kind", std::string()) == kind) { out.push_back(m); } }
    return out;
}

std::string wholeQueue(const std::string& dir) {
    std::string all;
    for (const std::string& f : rr::readQueueFiles(dir)) { all += f; }
    return all;
}

// cmd.exe (std::system on Windows) strips ONE outer pair of quotes from a line that starts with a quote; sh reads that pair as a single word and finds no
// such program. So the outer pair is Windows's alone.
static std::string systemLine(const std::string& inner) {
#if defined(_WIN32)
    return "\"" + inner + "\"";
#else
    return inner;
#endif
}

int validateWithWorker(const std::vector<json>& msgs) {
    // FOXSDR_DUMP_APP_MESSAGES=<file>: every message handed to the Worker's validator is also appended to that file, one JSON message a line. The website's
    // repository keeps the result as testdata/app-messages.jsonl and holds its own validators to it (must-fix lane E: what the application sends is what the site takes).
    if (const char* dump = std::getenv("FOXSDR_DUMP_APP_MESSAGES"); dump != nullptr && *dump != '\0') {
        std::ofstream df(dump, std::ios::binary | std::ios::app);
        for (const json& m : msgs) { df << m.dump(-1, ' ', false, json::error_handler_t::replace) << "\n"; }
    }
    const std::string node = CASCADE_NODE_PATH;
    if (node.empty()) { return -1; }
    Rig t("validate");
    const fs::path in = t.dir / "in.jsonl";
    const fs::path out = t.dir / "out.txt";
    {
        std::ofstream f(in, std::ios::binary);
        for (const json& m : msgs) { f << m.dump(-1, ' ', false, json::error_handler_t::replace) << "\n"; }
    }
    const std::string script = std::string(CASCADE_SOURCE_ROOT) + "/tests/radio_reports_validate.mjs";
    const std::string cmd = systemLine("\"" + node + "\" \"" + script + "\" \"" + in.string() + "\" > \"" + out.string() + "\"");
    const int rc = std::system(cmd.c_str());
    std::ifstream r(out);
    std::string line;
    int refused = 0;
    std::size_t n = 0;
    while (std::getline(r, line)) {
        ++n;
        if (line.rfind("OK ", 0) != 0) { ++refused; std::printf("WORKER VERDICT: %s\n", line.c_str()); }
    }
    if (rc != 0 || n != msgs.size()) { std::printf("validator run failed: rc=%d lines=%zu messages=%zu\n", rc, n, msgs.size()); return 1000; }
    return refused;
}

cascade::core::AppConfig savedRadio() {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "rtlsdr";
    cfg.nativeArgs = kArgs;
    cfg.sampleRateHz = 2.4e6;
    cfg.centerHz = 100.0e6;
    cfg.volume = 0.0f;   // a test run makes no sound
    return cfg;
}

void resetFake() {
    g_rateList.clear();
    g_failures = 0;
    g_failText.clear();
    g_hold = false;
    g_silent = false;
    g_opens = 0;
    g_unplug = false;
    g_driverSaysRefusals = false;
    g_refuseTune = false;
    g_netFault = false;
    g_refuseAsRange = false;
    g_coerceRate = false;
    g_soapyFailures = 0;
    g_usbPlace = cascade::usb::UsbHostPlace{};
    cascade::core::DiagLog::instance().resetForTest();
    setNative({{"rtlsdr", "Generic RTL2832U", kArgs}});
}

// THE FIRST SESSION THAT ENDS INSIDE ITS FIRST MINUTE (0.99.119): the record is sent once more by an orderly quit
// Its own function, not a block of main(): inside main the frame grew from 191 KB to 2.1 MB (dumpbin /disasm, the __chkstk size) and the program died with 0xC00000FD before its first line.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void quitInTheFirstMinuteTest() {
    std::printf("  a first session quit after 20 s sends one first-session record `at-quit`; a second session and Usage off send none\n");
    struct Case { const char* name; std::uint64_t launches; bool usageOn; std::size_t want; };
    const Case cases[] = {{"quit-first", 1, true, 1}, {"quit-second", 2, true, 0}, {"quit-off", 1, false, 0}};
    for (const Case& c : cases) {
        resetFake();
        th::TestWindow app;
        Rig rig(c.name);
        rr::Reporter::Options o;
        o.dir = (rig.dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = true;                       // WHAT LEAVES is what is looked at: every post the quit makes
        std::mutex mu;
        std::vector<json> posted;
        o.transport = [&](const std::string&, const std::string& body) {
            std::lock_guard<std::mutex> lk(mu);
            posted.push_back(json::parse(body, nullptr, false));
            return rr::PostResult{true, 204, 0, ""};
        };
        o.identity.installId = c.usageOn ? kInstallId : "";
        o.identity.version = "0.99.119";
        o.identity.os = "Windows 10.0.22631";
        o.identity.arch = "x64";
        o.identity.launches = c.launches;
        rr::global().configure(o);
        Access::setLaunches(app, c.launches);
        Access::ageSession(app, 20);
        Access::pass(app);
        Access::quit(app);
        rr::global().shutdown();                 // the sender is joined: `posted` is final, and this block's locals can go
        // What was posted is what left. A sent journal line STAYS in its file (only the read position moves), so the file is counted apart and not added to the posts.
        const std::vector<json> onDisk = queued(rig.qdir());
        const std::vector<json> firsts = ofKind(posted, "first_session");
        std::printf("    %s: %zu post(s), %zu of them first-session; %zu first-session line(s) in the queue\n", c.name, posted.size(), firsts.size(),
                    ofKind(onDisk, "first_session").size());
        CHECK(firsts.size() == c.want);
        CHECK(ofKind(onDisk, "first_session").size() == c.want);   // one is made, never two
        if (!c.usageOn) { CHECK(posted.empty() && onDisk.empty()); }   // USAGE OFF SENDS NOTHING, and writes nothing
        if (!firsts.empty()) {
            const json& b = firsts[0]["body"];
            CHECK(b["trigger"] == "at-quit" && b["launches"] == 1);
            CHECK(b.value("sessionSec", 0) >= 0);
            CHECK(!b.contains("id") && !b.contains("window") && !b.contains("exit_phase"));
        }
        rr::global().configure(rr::Reporter::Options{});
    }
}

}  // namespace

// FIELD FIX A2: "the other FoxSDR window", a child process of this very program (`--holder <mode>`): it holds the radio "rtlsdr|00000001" on the hand-off pipe under the test's own prefix and
// answers a release request as the mode says (release, refuse, hang).
int holderMain(const std::string& mode) {
    cascade::core::handoff::Hooks hooks;
    hooks.holds = [](const std::string& key) { return key == "rtlsdr|00000001"; };
    hooks.release = [mode](const std::string&) {
        cascade::core::handoff::ReleaseResult r;
        if (mode == "hang") { std::this_thread::sleep_for(std::chrono::seconds(9)); }
        if (mode == "refuse") { r.result = cascade::core::handoff::Release::Refused; r.code = "recording"; return r; }
        r.result = cascade::core::handoff::Release::Released;
        return r;
    };
    cascade::core::handoff::Server server;
    if (!server.start(cascade::core::handoff::defaultPrefix(), "slint", hooks)) { return 3; }
    std::this_thread::sleep_for(std::chrono::seconds(60));   // the parent ends this process
    return 0;
}

struct Holder {
    PROCESS_INFORMATION pi{};
    bool started = false;
    explicit Holder(const char* mode) {
        char exe[MAX_PATH] = {0};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string cl = std::string("\"") + exe + "\" --holder " + mode;
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        started = CreateProcessA(nullptr, cl.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != FALSE;
        cascade::core::handoff::Holder h;
        const auto t0 = std::chrono::steady_clock::now();
        while (started && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10) &&
               !cascade::core::handoff::findHolder(cascade::core::handoff::defaultPrefix(), "rtlsdr|00000001", 500, h)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    ~Holder() {
        if (started) {
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
    }
};

// pump the hand-off until the fact has "<seq><TAB><state><TAB>" (or the time is up)
bool waitHandoffState(cascade::gui::AppWindow& app, const char* state, int ms) {
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(ms)) {
        Access::pumpHandoff(app);
        if (Access::handoffFact(app, "radio.handoff").find(std::string("\t") + state + "\t") != std::string::npos) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::printf("    gave up waiting for %s; the fact is: %s\n", state, Access::handoffFact(app, "radio.handoff").c_str());
    return false;
}

// FIELD FIX A2 scenarios, out of main so its stack frame stays small
void handoffScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    // --- FIELD FIX A2: THE RADIO IS HELD BY ANOTHER FOXSDR WINDOW (core/radio_handoff.hpp, engine/engine_handoff.cpp) ------------------------------------------------------------------
    {
        std::printf("  busy, and the holder is another FoxSDR window: ONE question, one report, no retry loop; Move it here opens the radio and files nothing more\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Holder other("release");
        CHECK(other.started);
        th::TestWindow app;
        Rig rig("handoffmove");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        CHECK(waitHandoffState(app, "ask", 8000));
        const std::string ask = Access::handoffFact(app, "radio.handoff");
        std::printf("    fact: %s\n", ask.c_str());
        CHECK(ask.rfind("1\task\tGeneric RTL2832U\t0001\t", 0) == 0);   // sequence 1, the model, the last four of the serial and nothing more of it
        CHECK(ask.find("00000001") == std::string::npos);
        CHECK(!Access::retryArmed(app));   // no retry loop behind the question
        double t = 0.0;
        for (int i = 0; i < 5; ++i) {   // time passes, the retries that would have run do not, and the question is not asked again
            t += 20.0;
            Access::clock(app, t);
            Access::poll(app);
            Access::pumpHandoff(app);
        }
        CHECK(g_opens == 1);
        CHECK(Access::handoffFact(app, "radio.handoff") == ask);
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").size() == 1);
        Access::answer(app, true);
        const auto t0 = std::chrono::steady_clock::now();
        while (!Access::deviceOpen(app) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(10)) {
            Access::pumpHandoff(app);
            Access::settle(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(Access::deviceOpen(app));
        CHECK(Access::handoffFact(app, "radio.handoff").empty());
        const std::vector<json> q = queued(rig.qdir());
        CHECK(ofKind(q, "radio_fail").size() == 1);   // the move is not a failure
        std::size_t oks = 0;
        for (const json& o : ofKind(q, "radio_open")) { if (o["body"]["phase"] == "ok") { ++oks; } }
        CHECK(oks == 1);
        keep(q);
    }
    // TW1 (0.99.119): THE SAME, FOR RADIO 2. A freeze report of 0.99.112 from a PC with two FoxSDR windows shows the question asked about radio 2 and the saved-radio retry going on behind it
    // (attempts 1 to 3 of 4 after the "asking" line): the pass cancelled the FIRST radio's series, whichever radio the question was about.
    {
        std::printf("  busy on radio 2, and the holder is another FoxSDR window: radio 2's retries stop, the first radio's are left alone\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Holder other("release");
        CHECK(other.started);
        th::TestWindow app;
        Rig rig("handoffradio2");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        cascade::core::AppConfig cfg = savedRadio();
        cfg.sourceKind = "siggen";
        cfg.nativeArgs.clear();
        cascade::core::SavedRadio second;
        second.number = 2;
        second.sourceKind = "rtlsdr";
        second.args = kArgs;
        second.sampleRateHz = 2.4e6;
        second.centerHz = 100.0e6;
        second.volume = 0.0;
        cfg.radios = {second};
        Access::restore(app, cfg);
        CHECK(g_opens == 1);
        CHECK(Access::retryArmedOf(app, 1));   // radio 2 was busy: its series is armed until the search has answered
        Access::armRetryOf(app, 0);            // ...and the first radio is waiting for a radio of its own
        CHECK(waitHandoffState(app, "ask", 8000));
        CHECK(!Access::retryArmedOf(app, 1));  // no retry loop behind the question
        CHECK(Access::retryArmedOf(app, 0));   // the other radio's series is not the question's to end
        double t = 0.0;
        for (int i = 0; i < 5; ++i) {
            t += 20.0;
            Access::clockOf(app, 1, t);   // the retry clock is each radio's own
            Access::pollRadio(app, 1);
        }
        CHECK(g_opens == 1);                   // radio 2 was not tried again behind the question
        Access::answer(app, false);
        // The control for the line above: the same poll DOES try radio 2 once its series is armed again, so a poll that could never open
        // anything is not what made the count stay at one.
        Access::armRetryOf(app, 1);
        t += 100.0;
        Access::clockOf(app, 1, t);
        Access::pollRadio(app, 1);
        CHECK(g_opens == 2);
        keep(queued(rig.qdir()));
    }
    // TW1: the radio the question is about is REMOVED while the question is open. The question goes with it; "Move it here" afterwards has no
    // radio to open into (before the fix it reached through the removed radio's empty slot).
    {
        std::printf("  radio 2 is removed while its question is open: the question goes with it, and Move it here opens nothing\n");
        std::fflush(stdout);
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Holder other("release");
        CHECK(other.started);
        th::TestWindow app;
        Rig rig("handoffgone");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        cascade::core::AppConfig cfg = savedRadio();
        cfg.sourceKind = "siggen";
        cfg.nativeArgs.clear();
        cascade::core::SavedRadio second;
        second.number = 2;
        second.sourceKind = "rtlsdr";
        second.args = kArgs;
        second.sampleRateHz = 2.4e6;
        second.centerHz = 100.0e6;
        second.volume = 0.0;
        cfg.radios = {second};
        Access::restore(app, cfg);
        CHECK(waitHandoffState(app, "ask", 8000));
        Access::removeRadio(app, 2);
        CHECK(Access::handoffFact(app, "radio.handoff").find("\task\t") == std::string::npos);
        Access::answer(app, true);
        for (int i = 0; i < 300; ++i) {
            Access::pumpHandoff(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(g_opens == 1);
        CHECK(Access::handoffFact(app, "radio.handoff").find("\tmoving\t") == std::string::npos);
        keep(queued(rig.qdir()));
    }
    // TW1: removed while a worker is still out - the search for the holder, or the release it was asked for. The worker's answer is dropped.
    for (const bool whileMoving : {false, true}) {
        std::printf("  radio 2 is removed while %s: the answer is dropped, nothing opens\n", whileMoving ? "the move is under way" : "the holder is being looked for");
        std::fflush(stdout);
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Holder other("release");
        CHECK(other.started);
        th::TestWindow app;
        Rig rig(whileMoving ? "handoffgonemoving" : "handoffgonesearching");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        cascade::core::AppConfig cfg = savedRadio();
        cfg.sourceKind = "siggen";
        cfg.nativeArgs.clear();
        cascade::core::SavedRadio second;
        second.number = 2;
        second.sourceKind = "rtlsdr";
        second.args = kArgs;
        second.sampleRateHz = 2.4e6;
        second.centerHz = 100.0e6;
        second.volume = 0.0;
        cfg.radios = {second};
        Access::restore(app, cfg);
        if (whileMoving) {
            CHECK(waitHandoffState(app, "ask", 8000));
            Access::answer(app, true);
        }
        // Nothing has pumped since, so the worker's answer is still to be taken: "searching" or "moving", neither of which is put on the screen.
        CHECK(Access::handoffFact(app, "radio.handoff").empty());
        Access::removeRadio(app, 2);
        for (int i = 0; i < 300; ++i) {
            Access::pumpHandoff(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(g_opens == 1);
        CHECK(Access::handoffFact(app, "radio.handoff").empty());
        // The dropped answer left nothing behind: the next busy radio is asked about as the first one was.
        g_failures = 1;
        Access::restore(app, cfg);
        CHECK(waitHandoffState(app, "ask", 8000));
        Access::answer(app, false);
        keep(queued(rig.qdir()));
    }
    {
        std::printf("  busy, and no FoxSDR window holds it: the plain sentence, once, no move; the retries go on as before\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("handoffother");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        CHECK(waitHandoffState(app, "other", 8000));
        CHECK(Access::retryArmed(app));
        Access::answer(app, true);   // a move was never offered: an answer to "move" changes nothing about the radio
        CHECK(Access::handoffFact(app, "radio.handoff").empty());
        CHECK(!Access::deviceOpen(app));
        Access::answer(app, false);   // nothing is open any more
        keep(queued(rig.qdir()));
    }
    {
        // LANE KM1 (0.99.121, ledger row 12): busy, no FoxSDR window holds it, and a known SDR program is running: the sheet and the red line name the program (as "may be", never as
        // "holds"), and the name goes nowhere else: not into the failure report, not into the log
        std::printf("  busy, and a known SDR program is running: the sheet and the line name it; the report and the log do not\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        cascade::core::holder::setProcessListerForTest([] { return std::vector<std::string>{"explorer.exe", "SDRSharp.exe"}; });
        th::TestWindow app;
        Rig rig("handoffnamed");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        CHECK(waitHandoffState(app, "other", 8000));
        const std::string fact = Access::handoffFact(app, "radio.handoff");
        CHECK(fact.find("SDR# is running on this PC and may be the one using the radio. Close it, then pick the radio again.") != std::string::npos);
        const std::string line = Access::sourceError(app);
        CHECK(line.find("the radio is already in use by another program") != std::string::npos);
        CHECK(line.find("SDR# is running on this PC") != std::string::npos);
        const std::vector<json> q = queued(rig.qdir());
        for (const json& o : q) { CHECK(o.dump().find("SDR#") == std::string::npos && o.dump().find("SDRSharp") == std::string::npos); }
        CHECK(ofKind(q, "radio_fail").size() == 1 && ofKind(q, "radio_fail")[0]["body"]["reason"] == cascade::usb::kInUseError);
        std::string ring;
        for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) { ring += l + "\n"; }
        CHECK(ring.find("SDR#") == std::string::npos && ring.find("SDRSharp") == std::string::npos);
        cascade::core::holder::setProcessListerForTest(cascade::core::holder::ProcessLister());
        Access::answer(app, false);
        keep(q);
    }
    {
        // ...and with nothing known the line and the sheet are exactly what they were
        std::printf("  busy, and no known program is running: the plain sentence, as before\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        cascade::core::holder::setProcessListerForTest([] { return std::vector<std::string>{"explorer.exe"}; });
        th::TestWindow app;
        Rig rig("handoffplain");
        rig.start();
        Access::startHandoff(app);
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        CHECK(waitHandoffState(app, "other", 8000));
        CHECK(Access::sourceError(app).find(cascade::usb::kInUseError) != std::string::npos);   // (the saved radio's line wraps the driver's words in "did not open")
        CHECK(Access::sourceError(app).find("running on this PC") == std::string::npos && Access::sourceError(app).find("holding a USB device") == std::string::npos);
        const std::string fact = Access::handoffFact(app, "radio.handoff");
        CHECK(!fact.empty() && fact.back() == '\t');   // no detail
        cascade::core::holder::setProcessListerForTest(cascade::core::holder::ProcessLister());
        Access::answer(app, false);
        keep(queued(rig.qdir()));
    }
    for (const char* mode : {"refuse", "hang"}) {
        std::printf("  Move it here, and the other window %s: said, nothing changed, no failure report\n", std::string(mode) == "refuse" ? "refuses (a recording)" : "does not answer in time");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Holder other(mode);
        CHECK(other.started);
        th::TestWindow app;
        Rig rig("handoffno");
        rig.start();
        Access::startHandoff(app);
        Access::restore(app, savedRadio());
        CHECK(waitHandoffState(app, "ask", 8000));
        Access::answer(app, true);
        const bool refuse = std::string(mode) == "refuse";
        CHECK(waitHandoffState(app, refuse ? "refused" : "timeout", 12000));
        const std::string f = Access::handoffFact(app, "radio.handoff");
        if (refuse) { CHECK(f.find("recording") != std::string::npos); }
        CHECK(!Access::deviceOpen(app));
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").size() == 1);
        Access::answer(app, false);
        CHECK(Access::handoffFact(app, "radio.handoff").empty());
    }
    {
        std::printf("  the HOLDER side: asked to let its radio go, it goes to the generator and leaves the notice; refused while a take is queued\n");
        resetFake();
        th::TestWindow app;
        Rig rig("handoffholder");
        rig.start();
        Access::startHandoff(app);
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        cascade::core::handoff::Holder self;
        self.pipe = "FoxSDR-handoff-" + std::string(std::getenv("FOXSDR_INSTANCE_SCOPE")) + "-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
        auto ask = [&](cascade::core::handoff::ReleaseResult& out) {
            std::thread asker([&] { out = cascade::core::handoff::requestRelease(self, "rtlsdr|00000001", 8000); });
            const auto t1 = std::chrono::steady_clock::now();
            while (out.result == cascade::core::handoff::Release::NoAnswer && std::chrono::steady_clock::now() - t1 < std::chrono::seconds(6)) {
                Access::pumpHandoff(app);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                if (std::chrono::steady_clock::now() - t1 > std::chrono::milliseconds(500) && out.result != cascade::core::handoff::Release::NoAnswer) { break; }
            }
            asker.join();
        };
        Access::takeQueued(app, true);
        cascade::core::handoff::ReleaseResult r1;
        ask(r1);
        CHECK(r1.result == cascade::core::handoff::Release::Refused && r1.code == "recording");
        CHECK(Access::deviceOpen(app));   // the radio is still here
        Access::takeQueued(app, false);
        cascade::core::handoff::ReleaseResult r2;
        ask(r2);
        CHECK(r2.result == cascade::core::handoff::Release::Released);
        CHECK(!Access::deviceOpen(app));
        CHECK(Access::sourceError(app).find("moved to another FoxSDR window") != std::string::npos);
        CHECK(Access::handoffFact(app, "radio.handoffMoved").rfind("1\tmoved\tGeneric RTL2832U\t0001", 0) == 0);
        cascade::core::handoff::ReleaseResult r3;   // and a second request finds nothing held
        ask(r3);
        if (r3.result != cascade::core::handoff::Release::NotHeld) { std::printf("    third request answered %d (code %s)\n", static_cast<int>(r3.result), r3.code.c_str()); }
        CHECK(r3.result == cascade::core::handoff::Release::NotHeld);
    }

}

// FIELD FIX A3 scenarios
bool everyStartHasItsResult(const std::vector<json>& q);   // (below)
void seriesScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    // --- FIELD FIX A3: a series of busy retries that ends in giving up reports its first failure and its last, and the last one's attempt is the real ordinal ---
    {
        std::printf("  a busy series that never ends well: the restore and the final try are reported, the tries between are not\n");
        resetFake();
        g_failures = 100;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("busyfull");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        double t = 0.0;
        for (const double delay : {2.0, 4.0, 8.0, 16.0}) {
            t += delay;
            Access::clock(app, t);
            Access::poll(app);
            CHECK(Access::settle(app));
        }
        // the series is over: a fifth poll must not try again
        t += 64.0;
        Access::clock(app, t);
        Access::poll(app);
        CHECK(Access::settle(app));
        const std::vector<json> q = queued(rig.qdir());
        std::vector<json> fails = ofKind(q, "radio_fail");
        if (fails.size() == 2 && fails[0]["body"]["attempt"].get<long long>() > fails[1]["body"]["attempt"].get<long long>()) { fails[0].swap(fails[1]); }   // the queue is a directory: no order
        CHECK(fails.size() == 2);
        if (fails.size() == 2) {
            CHECK(fails[0]["body"]["trigger"] == "startup-restore" && fails[0]["body"]["attempt"] == 1);
            CHECK(fails[1]["body"]["trigger"] == "saved-retry" && fails[1]["body"]["attempt"] == 5);   // the ordinal counts the tries not sent
            CHECK(fails[1]["body"]["reasonClass"] == "busy");
        }
        std::size_t starts = 0;
        for (const json& o : ofKind(q, "radio_open")) { if (o["body"]["phase"] == "start") { ++starts; } }
        CHECK(starts == 2);   // the restore's and the last try's, the two that have a result to go with them (0.99.119)
        CHECK(everyStartHasItsResult(q));
        keep(q);
    }

    // --- FIELD FIX A3: a retry that fails for a DIFFERENT reason is reported at once, whatever its place in the series ---
    {
        std::printf("  a busy restore whose first retry fails another way: that failure is reported\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("busythenother");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        g_failures = 5;
        g_failText = "the radio is no longer present";
        Access::clock(app, 2.0);
        Access::poll(app);
        CHECK(Access::settle(app));
        std::vector<json> fails = ofKind(queued(rig.qdir()), "radio_fail");
        if (fails.size() == 2 && fails[0]["body"]["attempt"].get<long long>() > fails[1]["body"]["attempt"].get<long long>()) { fails[0].swap(fails[1]); }   // the queue is a directory: no order
        CHECK(fails.size() == 2);
        if (fails.size() == 2) { std::printf("    second: %s / %s / %s\n", fails[1]["body"]["trigger"].get<std::string>().c_str(), fails[1]["body"]["reasonClass"].get<std::string>().c_str(), fails[1]["body"]["reason"].get<std::string>().c_str()); }
        CHECK(fails.size() != 2 || (fails[1]["body"]["trigger"] == "saved-retry" && fails[1]["body"]["reasonClass"] != "busy"));
    }

}

// ---------------------------------------------------------------------------
// EVERY JOURNALLED START HAS ITS RESULT (0.99.119). The site pairs a radio_open start with the radio_open ok, or the radio_fail, of the same radio
// and the same `attempt`; a start with neither is shown as "an open started and never reported a result".
// ---------------------------------------------------------------------------

using OpenKey = std::pair<std::string, long long>;   // radio, attempt

std::multiset<OpenKey> startsOf(const std::vector<json>& q) {
    std::multiset<OpenKey> out;
    for (const json& m : ofKind(q, "radio_open")) {
        if (m["body"]["phase"] == "start") { out.insert({m.value("radioKey", std::string()), m["body"]["attempt"].get<long long>()}); }
    }
    return out;
}

std::multiset<OpenKey> resultsOf(const std::vector<json>& q) {
    std::multiset<OpenKey> out;
    for (const json& m : ofKind(q, "radio_open")) {
        if (m["body"]["phase"] == "ok") { out.insert({m.value("radioKey", std::string()), m["body"]["attempt"].get<long long>()}); }
    }
    for (const json& m : ofKind(q, "radio_fail")) { out.insert({m.value("radioKey", std::string()), m["body"]["attempt"].get<long long>()}); }
    return out;
}

bool everyStartHasItsResult(const std::vector<json>& q) {
    const std::multiset<OpenKey> starts = startsOf(q);
    const std::multiset<OpenKey> results = resultsOf(q);
    const bool all = std::includes(results.begin(), results.end(), starts.begin(), starts.end());
    if (!all) {
        for (const OpenKey& k : starts) { std::printf("    start  %s attempt %lld\n", k.first.c_str(), k.second); }
        for (const OpenKey& k : results) { std::printf("    result %s attempt %lld\n", k.first.c_str(), k.second); }
    }
    return all;
}

void pollAt(cascade::gui::AppWindow& app, double t) {
    Access::clock(app, t);
    Access::poll(app);
    CHECK(Access::settle(app));
}

void retryJournalScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    {
        std::printf("  journal: a busy radio tried three times, the third opening it: every start has its result\n");
        resetFake();
        g_failures = 3;   // the restore and two tries
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("pairbusy");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        pollAt(app, 2.0);
        pollAt(app, 6.0);
        CHECK(everyStartHasItsResult(queued(rig.qdir())));   // the series cut off here (a quit, a pick) leaves nothing unanswered
        pollAt(app, 14.0);
        CHECK(Access::deviceOpen(app));
        CHECK(Access::sourceError(app).empty());   // the restore's "did not open" no longer stands
        const std::vector<json> q = queued(rig.qdir());
        CHECK(everyStartHasItsResult(q));
        CHECK(startsOf(q).size() == 2);   // the restore's, and the try that opened it
        CHECK(resultsOf(q).size() == 2);
        keep(q);
    }
    {
        std::printf("  journal: a try that the user's own choice overtook: its start and its result\n");
        resetFake();
        g_failures = 2;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("pairstale");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        Access::clock(app, 2.0);
        Access::poll(app);
        Access::staleTheOpen(app);
        CHECK(Access::settle(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(everyStartHasItsResult(q));
        CHECK(startsOf(q).size() == 2);
        keep(q);
    }
    {
        std::printf("  journal: a try whose native driver leaves the tuner to SoapySDR: the native start has the native failure\n");
        resetFake();
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("pairfallback");
        rig.start();
        cascade::core::AppConfig cfg = savedRadio();
        cfg.sourceKind = "soapy";
        cfg.soapyArgs = "driver=rtlsdr, serial=00000001";
        cfg.nativeArgs.clear();
        Access::clock(app, 0.0);
        Access::restore(app, cfg);
        g_failures = 1;
        g_failText = "this dongle's tuner is not one this driver supports yet";
        pollAt(app, 2.0);
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(everyStartHasItsResult(q));
        CHECK(startsOf(q).size() == 2);   // the restore's, and the native try's with its failure
        keep(q);
    }
}

// ---------------------------------------------------------------------------
// A SAVED RADIO PLUGGED IN AFTER THE START (0.99.119)
// ---------------------------------------------------------------------------

const char* const kNotThere = "no RTL-SDR with serial 00000001 is present";

// The restore of a saved radio that is not on the bus.
void restoreUnplugged(cascade::gui::AppWindow& app) {
    setNative({});
    g_failures = 1;
    g_failText = kNotThere;
    Access::clock(app, 0.0);
    Access::restore(app, savedRadio());
    CHECK(g_opens == 1);
    CHECK(!Access::deviceOpen(app));
}

void plugInAndPass(cascade::gui::AppWindow& app, const std::string& args = kArgs) {
    setNative({{"rtlsdr", "Generic RTL2832U", args}});
    Access::usbArrives(app);
    Access::poll(app);
    CHECK(Access::settle(app));
}

void savedRadioArrivalScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    {
        std::printf("  plugged in later: opened once, with the journal's start and result\n");
        resetFake();
        th::TestWindow app;
        Rig rig("arrive");
        rig.start();
        restoreUnplugged(app);
        Access::usbArrives(app);   // something else arrived: the saved radio is still not listed
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 1);
        plugInAndPass(app);
        CHECK(g_opens == 2);
        CHECK(Access::deviceOpen(app));
        CHECK(!Access::savedKept(app));
        CHECK(Access::sourceError(app).empty());
        const std::vector<json> q = queued(rig.qdir());
        CHECK(everyStartHasItsResult(q));
        CHECK(startsOf(q).size() == 2);
        std::size_t oks = 0;
        for (const json& o : ofKind(q, "radio_open")) { if (o["body"]["phase"] == "ok" && o["body"]["trigger"] == "saved-retry") { ++oks; } }
        CHECK(oks == 1);
        CHECK(ofKind(q, "radio_fail").size() == 1);   // the restore's own, and no other
        plugInAndPass(app);   // a later arrival opens nothing more
        CHECK(g_opens == 2);
        keep(q);
    }
    {
        std::printf("  another radio arrives: it is not opened; the saved one still is when it comes\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        plugInAndPass(app, "serial=00000002");
        CHECK(g_opens == 1);
        CHECK(!Access::deviceOpen(app));
        plugInAndPass(app);
        CHECK(g_opens == 2);
        CHECK(Access::deviceOpen(app));
    }
    {
        std::printf("  listed again with no USB arrival: nothing is opened\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        setNative({{"rtlsdr", "Generic RTL2832U", kArgs}});
        Access::scanNative(app);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 1);
    }
    {
        std::printf("  the person picked a source first: the arrival opens nothing\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        Access::selectGenerator(app);
        plugInAndPass(app);
        CHECK(g_opens == 1);
        CHECK(!Access::deviceOpen(app));
    }
    {
        std::printf("  the person picked the I/Q file row (nothing opened there so far): still the person's pick\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        Access::selectFileRow(app);
        CHECK(Access::savedKept(app));   // the radio is still the one to remember at exit
        plugInAndPass(app);
        CHECK(g_opens == 1);
        CHECK(!Access::deviceOpen(app));
    }
    {
        std::printf("  the person opened a server by its address, and it failed: still the person's pick\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        g_failures = 1;
        g_failText = "nothing is listening there";
        Access::openTcp(app, "127.0.0.1:1234");
        CHECK(Access::settle(app));
        const int before = g_opens.load();
        plugInAndPass(app);
        CHECK(g_opens.load() == before);
        CHECK(!Access::deviceOpen(app));
    }
    {
        std::printf("  a running Patch holds the radios: not opened under it, opened when it has gone\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        Access::setPatchRunning(app, true);
        plugInAndPass(app);
        CHECK(g_opens == 1);
        Access::setPatchRunning(app, false);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 2);
        CHECK(Access::deviceOpen(app));
    }
    {
        std::printf("  the Airband monitor has the receiver: not opened under it\n");
        resetFake();
        th::TestWindow app;
        restoreUnplugged(app);
        Access::setAirbandListening(app, true);
        plugInAndPass(app);
        CHECK(g_opens == 1);
        Access::setAirbandListening(app, false);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 2);
    }
    {
        std::printf("  a busy saved radio is not tried under a Patch or the Airband monitor, and is when they have gone\n");
        resetFake();
        th::TestWindow app;
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        CHECK(g_opens == 1);
        Access::setPatchRunning(app, true);
        pollAt(app, 2.0);
        CHECK(g_opens == 1);
        Access::setPatchRunning(app, false);
        Access::setAirbandListening(app, true);
        pollAt(app, 3.0);
        CHECK(g_opens == 1);
        Access::setAirbandListening(app, false);
        pollAt(app, 4.0);
        CHECK(g_opens == 2);
        CHECK(Access::deviceOpen(app));
    }
    {
        std::printf("  the open on arrival fails for another reason: reported, and not tried again\n");
        resetFake();
        th::TestWindow app;
        Rig rig("arrivefail");
        rig.start();
        restoreUnplugged(app);
        g_failures = 5;
        g_failText = kD3;
        plugInAndPass(app);
        CHECK(g_opens == 2);
        plugInAndPass(app);
        Access::clock(app, 100000.0);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 2);
        const std::vector<json> q = queued(rig.qdir());
        CHECK(everyStartHasItsResult(q));
        CHECK(ofKind(q, "radio_fail").size() == 2);
        keep(q);
    }
    {
        std::printf("  busy when it arrives: reported, then waited out like a busy restore\n");
        resetFake();
        th::TestWindow app;
        Rig rig("arrivebusy");
        rig.start();
        restoreUnplugged(app);
        g_failures = 1;
        g_failText = cascade::usb::kInUseError;
        plugInAndPass(app);
        CHECK(g_opens == 2);
        CHECK(Access::retryArmed(app));
        CHECK(Access::attempts(app) == 0);
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").size() == 2);   // not there, then busy: two facts
        pollAt(app, 2.0);
        CHECK(Access::deviceOpen(app));
        CHECK(everyStartHasItsResult(queued(rig.qdir())));
        keep(queued(rig.qdir()));
    }
    {
        std::printf("  a restore that failed for another reason waits for no arrival\n");
        resetFake();
        th::TestWindow app;
        setNative({});
        g_failures = 1;
        g_failText = kD3;
        Access::restore(app, savedRadio());
        plugInAndPass(app);
        CHECK(g_opens == 1);
    }
    {
        std::printf("  an added radio's saved device (the restore radios 2 to 8 use) is opened on arrival too\n");
        resetFake();
        th::TestWindow app;
        setNative({});
        g_failures = 1;
        g_failText = kNotThere;
        Access::restoreExtra(app);
        CHECK(g_opens == 1);
        plugInAndPass(app);
        CHECK(g_opens == 2);
        CHECK(Access::deviceOpen(app));
    }
    {
        std::printf("  a saved SoapySDR radio: another serial is left alone, its own is opened\n");
        resetFake();
        g_soapyList.clear();
        setNative({});
        g_soapyFailures = 1;
        th::TestWindow app;
        cascade::core::AppConfig cfg = savedRadio();
        cfg.sourceKind = "soapy";
        cfg.soapyArgs = "driver=uhd, serial=30AA0001";
        cfg.nativeArgs.clear();
        Access::restore(app, cfg);
        CHECK(!Access::deviceOpen(app));
        g_soapyList = {{"B200", "driver=uhd, serial=30AA0002"}};
        Access::usbArrives(app);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(!Access::deviceOpen(app));
        g_soapyList = {{"B200", "driver=uhd, serial=30AA0001"}};
        Access::usbArrives(app);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        g_soapyList.clear();
    }
}


// A LISTENER THAT ACCEPTS AND SAYS NOTHING, on 127.0.0.1 (a saved rtl_tcp server that is up but never sends its header), or no listener at all.
//
// PORTABLE (BSD sockets; WinSock only behind the _WIN32 guard): a descriptor type, a close and a start-up call per platform, nothing else differs.
// It also says when it sends a header (a real rtl_tcp does, after a delay of its own) and sees when a client leaves, so a test can prove that a
// cancelled open really closed its connection.
#if defined(_WIN32)
using NetSock = SOCKET;
constexpr NetSock kNoSock = INVALID_SOCKET;
void closeNetSock(NetSock s) { closesocket(s); }
void startNet() { WSADATA d{}; WSAStartup(MAKEWORD(2, 2), &d); }
#else
using NetSock = int;
constexpr NetSock kNoSock = -1;
void closeNetSock(NetSock s) { ::close(s); }
void startNet() {}
#endif

struct SilentServer {
    struct Conn {
        NetSock sock = kNoSock;
        std::chrono::steady_clock::time_point at;
        bool sentHeader = false;
        bool open = true;
    };
    NetSock listener = kNoSock;
    std::atomic<bool> run{true};
    std::thread th;
    std::vector<Conn> held;
    int port = 0;
    std::atomic<int> headerAfterMs{-1};   // -1: never (silent); otherwise the 12-byte header goes out this long after the accept
    std::atomic<int> silentFirst{0};      // the first N connections stay silent whatever headerAfterMs says
    std::atomic<int> accepted{0};
    std::atomic<int> closedByClient{0};
    SilentServer() {
        startNet();
        listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        socklen_t len = sizeof(a);
        getsockname(listener, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        listen(listener, 8);
        th = std::thread([this] {
            while (run.load()) {
                fd_set r;
                FD_ZERO(&r);
                FD_SET(listener, &r);
                int maxFd = static_cast<int>(listener);
                for (const Conn& c : held) {
                    if (c.open) {
                        FD_SET(c.sock, &r);
                        maxFd = std::max(maxFd, static_cast<int>(c.sock));
                    }
                }
                timeval tv{0, 20000};
#if defined(_WIN32)
                const int nfds = 0;
                (void)maxFd;
#else
                const int nfds = maxFd + 1;
#endif
                if (select(nfds, &r, nullptr, nullptr, &tv) > 0 && FD_ISSET(listener, &r)) {
                    const NetSock c = accept(listener, nullptr, nullptr);
                    if (c != kNoSock) {
                        held.push_back(Conn{c, std::chrono::steady_clock::now(), false, true});
                        ++accepted;
                    }
                }
                for (std::size_t i = 0; i < held.size(); ++i) {
                    Conn& c = held[i];
                    if (!c.open) { continue; }
                    if (FD_ISSET(c.sock, &r)) {   // the client sent a command, or went away
                        char buf[256];
                        const int n = static_cast<int>(recv(c.sock, buf, sizeof(buf), 0));
                        if (n <= 0) {
                            c.open = false;
                            ++closedByClient;
                            closeNetSock(c.sock);
                            continue;
                        }
                    }
                    const int after = headerAfterMs.load();
                    if (!c.sentHeader && after >= 0 && static_cast<int>(i) >= silentFirst.load() &&
                        std::chrono::steady_clock::now() - c.at >= std::chrono::milliseconds(after)) {
                        const unsigned char hdr[12] = {'R', 'T', 'L', '0', 0, 0, 0, 5, 0, 0, 0, 29};   // an R820T, 29 gains
                        send(c.sock, reinterpret_cast<const char*>(hdr), sizeof(hdr), 0);
                        c.sentHeader = true;
                    }
                }
            }
        });
    }
    ~SilentServer() {
        run = false;
        th.join();
        for (const Conn& c : held) { if (c.open) { closeNetSock(c.sock); } }
        closeNetSock(listener);
    }
};

int freePortThatRefuses() {
    SilentServer tmp;
    return tmp.port;   // the listener is closed again when tmp goes: nothing listens there now
}

cascade::core::AppConfig savedTcp(const std::string& addr) {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "rtltcp";
    cfg.nativeArgs = "rtltcp=" + addr;
    cfg.sampleRateHz = 2.4e6;
    cfg.centerHz = 100.0e6;
    cfg.volume = 0.0f;   // a test run makes no sound
    return cfg;
}

const char* const kRefusedText = "could not reach the rtl_tcp server at 127.0.0.1:1234 - connect failed (network error 10061) (nothing at that address accepted the connection - is rtl_tcp running there?)";

// THE SAVED rtl_tcp SERVER'S SERIES (2026-11-23, the review of fix/rtltcp): one failure report per incident, the series stops where it ends, a USB arrival does
// not restart it, the log says what happened, a pick cancels a pending network open, and the start-up restore does not wait on the network.
// THE TWO TIMED RESTORES, on their own so that they can be repeated alone (--slow-restore-only). A restore that outlives its limit has every thread's stack
// printed by the test's own watchdog (stall_watch.hpp).
void startupRestoreTimingScenario() {
    {
        std::printf("  the start-up restore does not wait on a saved network radio: a silent server costs its short wait, not the patient 12 s\n");
        resetFake();
        g_realTcp = true;
        SilentServer srv;
        th::TestWindow app;
        Rig rig("tcprestore");
        rig.start();
        Access::clock(app, 0.0);
        const auto t0 = std::chrono::steady_clock::now();
        {
            const stallwatch::Watch watch("the restore with a silent saved server", 7000);
            Access::restore(app, savedTcp("127.0.0.1:" + std::to_string(srv.port)));
        }
        const auto silentMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("    restore with a saved server that is up but silent returned after %lld ms\n", static_cast<long long>(silentMs));
        CHECK(silentMs < 7000);
        CHECK(Access::retryArmed(app));   // and the patience is the series', in the background
        resetFake();
        g_realTcp = true;
        const int dead = freePortThatRefuses();
        th::TestWindow app2;
        const auto t1 = std::chrono::steady_clock::now();
        {
            const stallwatch::Watch watch("the restore with a saved server that is switched off", 4000);
            Access::restore(app2, savedTcp("127.0.0.1:" + std::to_string(dead)));
        }
        const auto refusedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count();
        std::printf("    restore with a saved server that is switched off returned after %lld ms\n", static_cast<long long>(refusedMs));
        CHECK(refusedMs < 4000);
        g_realTcp = false;
    }
}

void rtlTcpScenarios() {
    {
        std::printf("  a saved rtl_tcp server that stays off through the whole series: ONE failure report, the log says it did not answer\n");
        resetFake();
        g_failures = 100;
        g_failText = kRefusedText;
        th::TestWindow app;
        Rig rig("tcpoff");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedTcp("127.0.0.1:1234"));
        CHECK(Access::retryArmed(app));
        double t = 0.0;
        for (const double delay : {2.0, 4.0, 8.0, 16.0}) {
            t += delay;
            Access::clock(app, t);
            Access::poll(app);
            CHECK(Access::settle(app));
        }
        t += 64.0;
        Access::clock(app, t);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens == 5);   // the restore and four tries, no fifth
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> fails = ofKind(q, "radio_fail");
        CHECK(fails.size() == 1);
        if (fails.size() == 1) { CHECK(fails[0]["body"]["trigger"] == "startup-restore" && fails[0]["body"]["reasonClass"] == "absent"); }
        const std::string ring = [] { std::string all; for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) { all += l + "\n"; } return all; }();
        CHECK(ring.find("saved rtl_tcp server at its saved address did not answer after 4 more tries") != std::string::npos);
        CHECK(ring.find("in use by another program") == std::string::npos);
        // a USB device arriving afterwards does not start the series again (it did, for any saved radio that was merely waiting)
        const int before = g_opens.load();
        Access::usbArrives(app);
        t += 64.0;
        Access::clock(app, t);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(g_opens.load() == before);
        CHECK(Access::attempts(app) == 4);
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").size() == 1);
    }
    {
        std::printf("  a saved rtl_tcp server that comes up before the third try: one failure report, then the radio opens\n");
        resetFake();
        g_failures = 3;   // the restore and the first two tries
        g_failText = kRefusedText;
        th::TestWindow app;
        Rig rig("tcpappears");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedTcp("127.0.0.1:1234"));
        double t = 0.0;
        for (const double delay : {2.0, 4.0, 8.0}) {
            t += delay;
            Access::clock(app, t);
            Access::poll(app);
            CHECK(Access::settle(app));
        }
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(ofKind(q, "radio_fail").size() == 1);
        std::size_t oks = 0;
        for (const json& o : ofKind(q, "radio_open")) { if (o["body"]["phase"] == "ok" && o["body"]["trigger"] == "saved-retry") { ++oks; } }
        CHECK(oks == 1);
    }
    {
        std::printf("  a port that answers but is not rtl_tcp is not retried: four more connections to somebody else's server would be wrong\n");
        resetFake();
        g_failures = 100;
        g_failText = "nothing at 127.0.0.1:1234 speaks rtl_tcp (it answered, but not with an rtl_tcp header)";
        th::TestWindow app;
        Rig rig("tcpwrong");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedTcp("127.0.0.1:1234"));
        CHECK(!Access::retryArmed(app));
        Access::clock(app, 100.0);
        Access::poll(app);
        CHECK(g_opens == 1);
    }
    {
        std::printf("  picking another source cancels a pending rtl_tcp open: back within a second, no failure report\n");
        resetFake();
        g_realTcp = true;
        SilentServer srv;
        th::TestWindow app;
        Rig rig("tcpcancel");
        rig.start();
        Access::openTcp(app, "127.0.0.1:" + std::to_string(srv.port));
        CHECK(Access::pending(app));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));   // inside the (12 s) header wait
        CHECK(Access::pending(app));
        const auto t0 = std::chrono::steady_clock::now();
        Access::scanNative(app);
        Access::selectNative(app, 0);   // another radio (the generator is the row already selected, and re-picking a row does nothing)
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        std::printf("    the pick of another radio went through after %lld ms\n", static_cast<long long>(ms));
        CHECK(ms < 1500);
        CHECK(Access::settle(app));   // the pick's own open (the scripted radio) finishes
        CHECK(Access::deviceOpen(app));
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").empty());
        g_realTcp = false;
    }
    startupRestoreTimingScenario();
}

std::string firstWords(const std::vector<json>& fails) {
    std::string all;
    for (const json& f : fails) { all += f["body"]["reason"].get<std::string>() + "\n"; }
    return all;
}

// THE SECOND PRESS OF OPEN (review of 5a6caf27, finding A): while an rtl_tcp open is pending, pressing Open again (a wrong port, then the correction)
// must return to the control thread at once. Before, launchDeviceOpen assigned a new std::async future over the pending one, which blocks until the first
// worker returns: the whole patient wait (12 s of silence), or the refusal retries (about 8 s) - past the 5 s hang watchdog.
void doublePressScenarios() {
    {
        std::printf("  Open pressed twice against a server that stays silent the first time: the second press returns at once, the first connection is closed, ONE radio opens\n");
        resetFake();
        g_realTcp = true;
        SilentServer srv;
        srv.silentFirst = 1;
        srv.headerAfterMs = 0;   // from the second connection on, the header comes at once
        th::TestWindow app;
        Rig rig("tcpdouble1");
        rig.start();
        const std::string addr = "127.0.0.1:" + std::to_string(srv.port);
        Access::openTcp(app, addr);
        CHECK(Access::pending(app));
        std::this_thread::sleep_for(std::chrono::milliseconds(400));   // the first worker is inside its (12 s) header wait
        CHECK(Access::pending(app));
        const long long blockedMs = Access::openTcpBlockedMs(app, addr);
        std::printf("    the second press held the control thread for %lld ms\n", blockedMs);
        CHECK(blockedMs < 500);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));   // exactly one radio is open
        CHECK(Access::sourceError(app).empty());
        const auto t0 = std::chrono::steady_clock::now();
        while (srv.closedByClient.load() < 1 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3)) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
        CHECK(srv.closedByClient.load() >= 1);   // the first open's connection was cancelled and closed, not left waiting
        const auto t1 = std::chrono::steady_clock::now();
        while (Access::retiredOpens(app) != 0 && std::chrono::steady_clock::now() - t1 < std::chrono::seconds(3)) {
            Access::pollOpen(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(Access::retiredOpens(app) == 0);   // the retired open was reaped without anyone waiting for it
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").empty());
        g_realTcp = false;
    }
    {
        std::printf("  Open pressed twice against a port that refuses: the second press returns at once, ONE fault is shown and ONE report filed\n");
        resetFake();
        g_realTcp = true;
        const int dead = freePortThatRefuses();
        th::TestWindow app;
        Rig rig("tcpdouble2");
        rig.start();
        const std::string addr = "127.0.0.1:" + std::to_string(dead);
        Access::openTcp(app, addr);
        CHECK(Access::pending(app));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const long long blockedMs = Access::openTcpBlockedMs(app, addr);
        std::printf("    the second press held the control thread for %lld ms\n", blockedMs);
        CHECK(blockedMs < 500);
        CHECK(Access::settle(app));   // the second open's own refusal retries (about 8 s)
        CHECK(!Access::deviceOpen(app));
        CHECK(!Access::sourceError(app).empty());   // one fault, shown
        const auto t1 = std::chrono::steady_clock::now();
        while (Access::retiredOpens(app) != 0 && std::chrono::steady_clock::now() - t1 < std::chrono::seconds(5)) {
            Access::pollOpen(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(Access::retiredOpens(app) == 0);
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").size() == 1);   // the first, abandoned open filed nothing
        g_realTcp = false;
    }
}

// A CANCELLED OPEN KEEPS THE RADIO IT CLOSED (finding C): the exit save reads the remembered radio, and a cancel that forgot it wrote the generator over a
// radio that worked. Read off the config the engine would save.
void cancelKeepsRadioScenario() {
    std::printf("  a cancelled rtl_tcp open: the radio that was closed for it is still the one the config saves\n");
    resetFake();
    g_realTcp = true;
    SilentServer srv;
    th::TestWindow app;
    Rig rig("tcpkeep");
    rig.start();
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    Access::openTcp(app, "127.0.0.1:" + std::to_string(srv.port));
    CHECK(Access::pending(app));
    CHECK(!Access::deviceOpen(app));   // the radio was closed first
    Access::cancelPending(app);
    CHECK(!Access::pending(app));
    const cascade::core::AppConfig saved = Access::savedConfig(app);
    std::printf("    the config would save kind \"%s\", native args \"%s\"\n", saved.sourceKind.c_str(), saved.nativeArgs.c_str());
    CHECK(saved.sourceKind == "rtlsdr" && saved.nativeArgs == kArgs);
    CHECK(ofKind(queued(rig.qdir()), "radio_fail").empty());
    g_realTcp = false;
}

// QUITTING RAISES THE CANCEL FLAG (engine.cpp reapPendingDeviceOpen): a worker inside the 12 s header wait lets go within ~50 ms instead of holding the
// connection until the wait ends. The server sees the connection close.
void quitRaisesCancelScenario() {
    std::printf("  quitting during a pending rtl_tcp open: the worker lets go of its connection at once\n");
    resetFake();
    g_realTcp = true;
    SilentServer srv;
    th::TestWindow app;
    Rig rig("tcpquit");
    rig.start();
    Access::openTcp(app, "127.0.0.1:" + std::to_string(srv.port));
    CHECK(Access::pending(app));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(srv.accepted.load() == 1);
    Access::reapPending(app);
    CHECK(!Access::pending(app));
    const auto t0 = std::chrono::steady_clock::now();
    while (srv.closedByClient.load() < 1 && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1500)) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); }
    CHECK(srv.closedByClient.load() == 1);
    g_realTcp = false;
}

// WHO IS PATIENT (finding B, G): a server that sends its header 5 s after the accept (a real one was measured at 3.6 s) opens for the user's own pick AND for
// a try of the saved-radio series - both run on the worker - while the start-up restore, on the window's thread, gives up after its short wait.
void patientTriesScenario() {
    {
        std::printf("  a server whose header takes 5 s: the user's pick opens it\n");
        resetFake();
        g_realTcp = true;
        SilentServer srv;
        srv.headerAfterMs = 5000;
        th::TestWindow app;
        Rig rig("tcppatient1");
        rig.start();
        Access::openTcp(app, "127.0.0.1:" + std::to_string(srv.port));
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        g_realTcp = false;
    }
    {
        std::printf("  a server whose header takes 5 s: the start-up restore gives up on it, a try of the series opens it\n");
        resetFake();
        g_realTcp = true;
        SilentServer srv;
        srv.headerAfterMs = 5000;
        th::TestWindow app;
        Rig rig("tcppatient2");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedTcp("127.0.0.1:" + std::to_string(srv.port)));
        CHECK(!Access::deviceOpen(app));
        CHECK(Access::retryArmed(app));
        Access::clock(app, 2.0);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        g_realTcp = false;
    }
}

// THE START-UP RESTORE'S ONE BUDGET (decision F): radio 1 and radio 2 are both saved network radios on servers that accept and stay silent. Each, alone, would
// cost its 4 s short wait (8 s together, past the 5 s freeze watchdog); with one shared budget the restore ends after about 4 s and radio 2 is handed to the
// background series without a wait.
void restoreBudgetScenario() {
    std::printf("  two saved network radios on silent servers: the start-up restore spends ONE budget of 4 s, the second is left to the background series\n");
    resetFake();
    g_realTcp = true;
    SilentServer one;
    SilentServer two;
    th::TestWindow app;
    Rig rig("tcpbudget");
    rig.start();
    Access::clock(app, 0.0);
    cascade::core::AppConfig cfg = savedTcp("127.0.0.1:" + std::to_string(one.port));
    cascade::core::SavedRadio second;
    second.number = 2;
    second.sourceKind = "rtltcp";
    second.args = "rtltcp=127.0.0.1:" + std::to_string(two.port);
    second.sampleRateHz = 2.4e6;
    cfg.radios.push_back(second);
    const auto t0 = std::chrono::steady_clock::now();
    Access::restore(app, cfg);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("    the restore of two silent saved network radios returned after %lld ms\n", static_cast<long long>(ms));
    CHECK(ms >= 3500 && ms < 5500);
    CHECK(one.accepted.load() == 1);
    CHECK(two.accepted.load() == 0);   // the second server was not even dialled: the budget was spent
    const std::string reasons = firstWords(ofKind(queued(rig.qdir()), "radio_fail"));
    CHECK(reasons.find("time start-up allows for network radios") != std::string::npos);
    g_realTcp = false;
}

// W2 (field data 2026-11-19): a radio SoapySDR lists that a native driver already listed (the same serial) is one radio_found, not a phantom row. (A function of
// its own: main's frame is already near the stack limit and one more block of locals overflowed it.)
static __declspec(noinline) void phantomFoundTest() {
    std::printf("  a radio listed by the native driver and again by SoapySDR is said once per scan\n");
    resetFake();
    g_soapyList = {{"RTL-SDR", "driver=rtlsdr, serial=00000001"}, {"Other Radio", "driver=other, serial=ZZ12345678"}};
    th::TestWindow app;
    Rig rig("phantom");
    rig.start();
    Access::scanBoth(app);
    g_soapyList.clear();
    int stock = 0, other = 0;
    for (const json& f : ofKind(queued(rig.qdir()), "radio_found")) {
        if (f["body"]["serial"] == "00000001") { ++stock; }
        if (f["body"]["serial"] == "ZZ12345678") { ++other; }
    }
    std::printf("stock=%d other=%d\n", stock, other);
    CHECK(stock == 1);   // the native row only: the soapy twin of it is the same radio
    CHECK(other == 1);   // a radio only SoapySDR lists is still said
}

// H1 (0.99.119): a working SDRplay RSP on SDRplay's own driver was listed as "plugged in but not bound to WinUSB" (three RSP ids are also the Mirics driver's), both
// windows told its owner to replace that driver with Zadig, and the journal said wrong-driver. An SDRplay id is never in that list; the radio setup check and the
// Source section's SDRplay note say what to install. Any other radio on the wrong driver is listed and journalled as before.
// Break-it: drop withoutSdrPlayRadios() from scanNative's hooked walk in engine.cpp and the three RSP cases are listed and journalled again.
static __declspec(noinline) void sdrPlayRadioIsNotUnboundTest() {
    std::printf("  an SDRplay RSP that is not on WinUSB is not listed as unbound and not journalled wrong-driver\n");
    const auto dev = [](std::uint16_t vid, std::uint16_t pid) {
        cascade::usb::UsbDeviceInfo u;
        u.vid = vid;
        u.pid = pid;
        return u;
    };
    struct Case {
        const char* what;
        std::uint16_t pid;
        const char* usbId;
        bool apiRow;       // the SDRplay API lists a radio in the same scan
        bool apiPresent;   // the SDRplay software is on the PC
    };
    const Case cases[] = {{"an RSP1 the SDRplay API lists in the same scan", 0x2500, "1df7:2500", true, true},
                          {"an RSP1A, no API row, the SDRplay software installed", 0x3000, "1df7:3000", false, true},
                          {"an RSP2, nothing of SDRplay's on the PC", 0x3010, "1df7:3010", false, false}};
    resetFake();
    th::TestWindow app;
    Rig rig("rspunbound");
    rig.start();
    Access::installWalk(true);
    for (const Case& c : cases) {
        std::printf("    %s\n", c.what);
        cascade::source::setSdrPlayApiPresentForTest(c.apiPresent);
        Access::walkRows.clear();
        if (c.apiRow) { Access::walkRows.push_back({"sdrplay", "SDRplay RSP1", "serial=2305012345"}); }
        Access::walkUnbound = {dev(0x1df7, c.pid)};
        Access::scanNative(app);
        CHECK(Access::unboundList(app).empty());
    }
    // THE REAL CASE IS NOT SILENCED: an RTL-SDR on the DVB-T driver, and a Mirics television stick (its own id, nothing of SDRplay's), beside an RSP.
    Access::walkRows.clear();
    Access::walkUnbound = {dev(0x0bda, 0x2838), dev(0x1df7, 0x2500), dev(0x2040, 0xd300)};
    Access::scanNative(app);
    const std::vector<cascade::usb::UsbDeviceInfo> left = Access::unboundList(app);
    CHECK(left.size() == 2u);
    if (left.size() == 2u) {
        CHECK(left[0].vid == 0x0bda && left[0].pid == 0x2838);
        CHECK(left[1].vid == 0x2040 && left[1].pid == 0xd300);
    }
    Access::installWalk(false);
    cascade::source::setSdrPlayApiPresentForTest(std::nullopt);
    int rsp = 0, rtl = 0, stick = 0;
    for (const json& f : ofKind(queued(rig.qdir()), "radio_found")) {
        if (f["body"]["binding"] != "wrong-driver") { continue; }
        const std::string id = f["body"].value("usbId", std::string());
        if (id.rfind("1df7:", 0) == 0) { ++rsp; }
        if (id == "0bda:2838") { ++rtl; }
        if (id == "2040:d300") { ++stick; }
    }
    std::printf("wrong-driver events: SDRplay ids %d, the RTL-SDR %d, the television stick %d\n", rsp, rtl, stick);
    CHECK(rsp == 0);
    CHECK(rtl == 1);
    CHECK(stick == 1);
}

// THE REAL WALK CANNOT HAVE A RADIO PUT ON ITS BUS (it asks Windows), so its one line is pinned as text, the way test_hydrasdr_app pins the registrations no device
// hook reaches: without it the hooked walk above would still pass while a user's scan listed the RSP again.
static __declspec(noinline) void realWalkLeavesSdrPlayOutPin() {
    std::ifstream in(fs::path(CASCADE_SOURCE_DIR) / "src/engine/engine.cpp", std::ios::binary);
    const std::string engine((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!engine.empty());
    CHECK(engine.find("nativeUnbound_ = withoutSdrPlayRadios(cascade::usb::enumerateUnbound(ids));") != std::string::npos);
}

// F2 (0.99.118): a radio found by the local-network search is NOT a radio_found event: its row carries the radio's ADDRESS, which a report never holds.
// Break-it: drop the isNetworkRadioRow skips in engine_radio_reports.cpp and the radio is journalled under its address.
static __declspec(noinline) void networkRowNotReportedTest() {
    std::printf("  a radio found on the local network is not journalled (no address leaves the machine)\n");
    resetFake();
    th::TestWindow app;
    Rig rig("netfound");
    rig.start();
    Access::scanBoth(app);
    const std::size_t afterFirst = ofKind(queued(rig.qdir()), "radio_found").size();   // what a scan of the fake bus says
    const std::uint64_t refusedBefore = rr::global().stats().guardRefused;   // (the reporter's own guard also refuses an event that carries an address: a second wall that the skip must not lean on)
    Access::foundOnNetwork(app, "192.168.7.44", 6);   // the same scan again, now with the network radio in the list
    bool sawRow = false;
    for (const cascade::source::NativeDeviceInfo& d : Access::nativeRows(app)) {
        if (d.driver == "hpsdr1" && d.label.find("192.168.7.44") != std::string::npos) { sawRow = true; }
    }
    CHECK(sawRow);   // (it IS in the list the user sees)
    const std::size_t afterSecond = ofKind(queued(rig.qdir()), "radio_found").size();
    std::printf("radio_found events: %zu after the first scan, %zu after the second (the network radio adds none)\n", afterFirst, afterSecond);
    CHECK(afterFirst >= 1 && afterSecond == 2 * afterFirst);
    CHECK(rr::global().stats().guardRefused == refusedBefore);   // the event was never even offered to the reporter
    bool anywhere = false;
    for (const json& f : queued(rig.qdir())) { if (f.dump().find("192.168.7.44") != std::string::npos) { anywhere = true; } }
    CHECK(!anywhere);
}

// THE FIRST STREAM WINDOW OF A RADIO HAS ONE ORIGIN FOR ITS FIGURES AND ITS LENGTH (review of 70d16f00, finding 4). The digest minute now begins at the
// first drain, not at the radio's open, so the minute's read count covers 60 s while the radio is older than that; the window used to be measured from the
// open and understated the rate (75 s for 60 s of samples = 80%). A radio opened 75 s ago whose minute began 60 s ago, at a known 2.4 MS/s, says 2.4 MS/s.
// Break-it: measure the window from the open again (journalStreamMinute's `origin`) and samplesPerSec comes out 1.92 MS/s.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void firstWindowRateTest() {
    std::printf("  the first stream window after an open is measured from the minute's own start\n");
    resetFake();
    th::TestWindow app;
    Rig rig("firstwindow");
    rig.start();
    Access::scanBoth(app);
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    Access::pass(app);
    Access::setRunningSec(app, 60.0);
    Access::minuteFirstWindow(app, 144000000ull, 60.0, 75.0);   // 60 s of samples at 2.4 MS/s
    Access::selectGenerator(app);
    Access::pass(app);
    const std::vector<json> streams = ofKind(queued(rig.qdir()), "radio_stream");
    CHECK(streams.size() == 1);
    if (!streams.empty()) {
        const long long perSec = streams[0]["body"]["samplesPerSec"].get<long long>();
        const long long window = streams[0]["body"]["windowSec"].get<long long>();
        std::printf("    first window: %lld samples a second over %lld s\n", perSec, window);
        CHECK(window >= 60 && window <= 62);
        CHECK(perSec >= 2352000LL && perSec <= 2448000LL);   // within 2% of the known 2.4 MS/s
    }
}

// LANE E27, THE 0.99.117 FREEZE'S OWN STACK (journalStreamMinute -> Reporter::event -> appendJournal, 28.3 s): with every file call of the reports' queue taking two seconds, the calls
// the engine's pass makes about a radio - the minute's stream window, the pass's look, the radio's close, the Usage switch's two edges - hold the control thread for milliseconds, and the
// journal holds what happened, in order, once the disk answers.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void slowDiskUnderTheEngineTest() {
    std::printf("  every file call of the reports takes 2000 ms: the engine's calls on its control thread are not held by one of them\n");
    resetFake();
    th::TestWindow app;
    Rig rig("slowdisk");
    rig.start();
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    Access::pass(app);
    CHECK(rr::global().waitDiskIdleForTest(10000));
    auto off = std::make_shared<std::atomic<bool>>(false);
    rr::Reporter::setFileCallHookForTest([off] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (std::chrono::steady_clock::now() < until && !off->load()) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    });
    long long longest = 0;
    auto held = [&longest](const char* what, long long ms) {
        std::printf("    %-34s held the control thread %lld ms\n", what, ms);
        longest = std::max(longest, ms);
        CHECK(ms < 250);
    };
    Access::ageOpenRadio(app, 60.0);
    Access::setReadMarks(app, 0, 0);
    Access::setRunningSec(app, 60.0);
    held("the minute's stream window", Access::minuteHeldMs(app, 144000000ull));
    held("a pass", Access::passHeldMs(app));
    held("the radio closed", Access::generatorHeldMs(app));
    held("Usage reporting switched off", Access::consentHeldMs(app, 0));
    held("Usage reporting switched on", Access::consentHeldMs(app, 1));
    held("a pass", Access::passHeldMs(app));
    std::printf("    longest: %lld ms\n", longest);
    off->store(true);
    CHECK(rr::global().waitDiskIdleForTest(30000));
    rr::Reporter::setFileCallHookForTest(nullptr);
}

// FIELD DATA 2026-12-07: a stream window was judged against the rate asked for when it CLOSED. A window the rate changed in holds samples of both rates, so
// "under 90% of the rate asked for" was said of windows that had lost nothing. Such a window is not said; a real shortfall at a steady rate still is.
// Break-it: drop the `run.rateChanged` return in journalStreamMinute (the first three windows are said again), or the pass's noteRate (the third is).
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void rateChangeInsideAWindowTest(std::vector<json>& everything) {
    std::printf("  a stream window the sample rate changed in is not judged; a real shortfall still is\n");
    resetFake();
    th::TestWindow app;
    Rig rig("ratechange");
    auto clock = std::make_shared<std::atomic<std::int64_t>>(static_cast<std::int64_t>(std::time(nullptr)));
    rig.nowEpoch = [clock] { return clock->load(); };   // the reporter takes one stream event a minute: each window below is a minute later
    rig.start();
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    Access::pass(app);
    Access::setReadMarks(app, 0, 0);
    auto setRate = [&app](double hz) {
        Access::send(app, cascade::core::cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, hz));
        CHECK(Access::rateOf(app) == hz);
    };
    // one minute of a running receiver that delivered `samples`
    auto minute = [&app, &clock](std::uint64_t samples) {
        clock->fetch_add(61);
        Access::ageOpenRadio(app, 60.0);
        Access::setRunningSec(app, 60.0);
        Access::minute(app, samples, 0);
    };
    // one minute of a stopped receiver: nothing read, nothing summed
    auto stoppedMinute = [&app, &clock] {
        clock->fetch_add(61);
        Access::ageOpenRadio(app, 60.0);
        Access::setRunningSec(app, 0.0);
        Access::minute(app, 0, 0);
    };
    // the windows only (the pass also says "opened, no samples" once, over 20 s)
    auto windows = [&rig] {
        std::vector<json> out;
        for (const json& m : ofKind(queued(rig.qdir()), "radio_stream")) {
            if (m["body"]["windowSec"].get<long long>() >= 60) { out.push_back(m); }
        }
        return out;
    };
    auto report = [&windows](const char* what, std::size_t wanted) {
        const std::vector<json> w = windows();
        std::printf("    %-44s windows said: %zu (wanted %zu)", what, w.size(), wanted);
        if (!w.empty()) { std::printf(", last %s S/s of %s", w.back()["body"]["samplesPerSec"].dump().c_str(), w.back()["body"].value("expectedSps", json()).dump().c_str()); }
        std::printf("\n");
        CHECK(w.size() == wanted);
    };

    setRate(2.0e6);
    stoppedMinute();
    // 2 MS/s for 30 s, then 1 MS/s for 30 s: everything delivered
    Access::pass(app);
    setRate(1.0e6);
    Access::pass(app);
    minute(90000000ull);
    report("2 MS/s then 1 MS/s, all delivered", 0);
    // 1 MS/s then 2 MS/s, changed just before the close with no pass between: 75% of the rate chosen last
    setRate(2.0e6);
    minute(90000000ull);
    report("1 MS/s then 2 MS/s, all delivered", 0);
    // changed and changed back inside one window: the close sees the rate it began with
    setRate(1.0e6);
    Access::pass(app);
    setRate(2.0e6);
    Access::pass(app);
    minute(105000000ull);
    report("2, 1 and 2 MS/s again, all delivered", 0);
    // A REAL SHORTFALL at a steady rate is still said
    minute(60000000ull);
    report("steady 2 MS/s, half delivered", 1);
    if (!windows().empty()) {
        const json b = windows().back()["body"];
        CHECK(b["expectedSps"] == 2000000);
        CHECK(b["samplesPerSec"].get<long long>() >= 980000 && b["samplesPerSec"].get<long long>() <= 1020000);
    }
    // a rate changed while the receiver was stopped belongs to no window: the next one is judged at the new rate
    setRate(1.0e6);
    Access::pass(app);
    stoppedMinute();
    minute(60000000ull);
    report("changed while stopped, then a full minute", 2);
    if (windows().size() == 2) { CHECK(windows().back()["body"]["expectedSps"] == 1000000); }
    const std::vector<json> said = windows();
    everything.insert(everything.end(), said.begin(), said.end());
}

// FIELD DATA 2026-12-07 (ledger B15): a radio opened from a Patch radio node wrote its failures and refusals to the journal and never "open started" or "opened".
// Break-it: remove journalOpenStart or journalPatchOpenOk from patchReconcile.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void patchOpenJournalTest(std::vector<json>& everything) {
    const std::string device = cascade::core::patch::makeDeviceKey("rtlsdr", kArgs);
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    auto phases = [](const std::vector<json>& q) {
        std::string out;
        for (const json& o : ofKind(q, "radio_open")) { out += (out.empty() ? "" : ",") + o["body"]["phase"].get<std::string>(); }
        return out;
    };
    {
        std::printf("  a Patch radio node that opens: open started, opened\n");
        resetFake();
        th::TestWindow app;
        Rig rig("patchok");
        rig.start();
        Access::scanNative(app);
        const auto id = Access::addPatchRadio(app, device);
        CHECK(Access::patchAnswered(app, id, true));
        const std::vector<json> q = queued(rig.qdir());
        std::printf("    radio_open phases: '%s'\n", phases(q).c_str());
        CHECK(phases(q) == "start,ok");
        const std::vector<json> opens = ofKind(q, "radio_open");
        for (const json& o : opens) {
            CHECK(o["body"]["trigger"] == "patch-radio" && o["body"]["sampleRateSps"] == 2400000);
            CHECK(o["radioKey"] == "generic-rtl2832u:00000001");
        }
        if (opens.size() == 2) { CHECK(opens[1]["body"].contains("openMs") && opens[1]["body"]["band"] == "fm-broadcast"); }
        keep(q);
        // ...and a session whose radio was opened on the Patch page is not reported as one that opened none
        Access::quit(app);
        CHECK(ofKind(queued(rig.qdir()), "session_end").empty());
    }
    {
        std::printf("  a Patch radio node that does not open: open started, and the failure\n");
        resetFake();
        g_failures = 1;
        g_failText = "the radio is already in use by another program";
        th::TestWindow app;
        Rig rig("patchfail");
        rig.start();
        Access::scanNative(app);
        const auto id = Access::addPatchRadio(app, device);
        CHECK(Access::patchAnswered(app, id, true));
        const std::vector<json> q = queued(rig.qdir());
        std::printf("    radio_open phases: '%s', radio_fail: %zu\n", phases(q).c_str(), ofKind(q, "radio_fail").size());
        CHECK(phases(q) == "start");
        const std::vector<json> fails = ofKind(q, "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) { CHECK(fails[0]["body"]["trigger"] == "patch-radio" && fails[0]["body"]["superseded"] == false && fails[0]["body"].contains("openMs")); }
        keep(q);
    }
    // A NODE SWITCHED OFF WHILE ITS RADIO WAS STILL OPENING: the start has been written, so the end is too
    for (const bool opens : {true, false}) {
        std::printf("  a Patch radio node switched off while it opens (%s)\n", opens ? "the open then works" : "the open then fails");
        resetFake();
        g_failures = opens ? 0 : 1;
        g_failText = "the radio is already in use by another program";
        g_hold = true;
        th::TestWindow app;
        Rig rig(opens ? "patchlateok" : "patchlatefail");
        rig.start();
        Access::scanNative(app);
        const auto id = Access::addPatchRadio(app, device);
        Access::patchStep(app);   // the open starts and waits inside the fake
        Access::patchNodeOff(app, id);
        g_hold = false;
        CHECK(Access::patchAnswered(app, id, false));
        const std::vector<json> q = queued(rig.qdir());
        std::printf("    radio_open phases: '%s', radio_close: %zu, radio_fail: %zu\n", phases(q).c_str(), ofKind(q, "radio_close").size(), ofKind(q, "radio_fail").size());
        if (opens) {
            CHECK(phases(q) == "start,ok");
            CHECK(ofKind(q, "radio_close").size() == 1);
        } else {
            CHECK(phases(q) == "start");
            const std::vector<json> fails = ofKind(q, "radio_fail");
            CHECK(fails.size() == 1);
            if (!fails.empty()) { CHECK(fails[0]["body"]["superseded"] == true); }
        }
        keep(q);
    }
}

// FIELD DATA 2026-12-07 (ledger B22): failure sentences reached the journal in the window's language, and the site reads each translation as a new reason.
// The row carries the English; the screen keeps its language. Break-it: take englishOf() out of radio_reporter.cpp.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void failureSentencesLeaveInEnglishTest(std::vector<json>& everything) {
    std::printf("  a Spanish window: the screen says it in Spanish, the journal in English\n");
    resetFake();
    th::TestWindow app;
    Rig rig("spanish");
    rig.start();
    CHECK(cascade::i18n::setLanguage("es") == "es");
    const std::string english = cascade::core::rtlopen::kNotPluggedEnglish;
    const std::string spanish = cascade::core::rtlopen::sentence(cascade::core::rtlopen::Case::NotPlugged);
    CHECK(spanish != english);
    g_failures = 1;
    g_failText = spanish;   // what the RTL-SDR driver sets in a Spanish window
    cascade::core::AppConfig cfg = savedRadio();
    cfg.language = "es";
    Access::restore(app, cfg);
    CHECK(cascade::i18n::current() == "es");
    CHECK(Access::sourceError(app).find(spanish) != std::string::npos);   // the window's own text
    std::vector<json> q = queued(rig.qdir());
    const std::vector<json> fails = ofKind(q, "radio_fail");
    CHECK(fails.size() == 1);
    if (!fails.empty()) {
        const std::string reason = fails[0]["body"]["reason"].get<std::string>();
        std::printf("    radio_fail reason: %s\n", reason.c_str());
        CHECK(reason.find(english) != std::string::npos);
        CHECK(reason.find(spanish) == std::string::npos);
        CHECK(fails[0]["body"]["reasonClass"] == "absent");
    }
    // THE OTHER ROWS THAT CARRY A SENTENCE (a refused setting, a radio that ended): an English sentence with a translated tail, as the SDRplay driver builds it
    const char* const advice = "The SDRplay API Service is stopped - press RESTART SDRPLAY SERVICE to start it.";
    const std::string head = "the SDRplay service did not answer: sdrplay_api_Fail. Check that the SDRplay API service is running. ";
    const std::string translated = cascade::i18n::tr(advice);
    CHECK(translated != advice);
    for (const char* kind : {"radio_settings", "radio_close"}) {
        rr::Event ev;
        ev.kind = kind;
        ev.radio = rr::identify("rtlsdr", kArgs, "Generic RTL2832U");
        if (std::string(kind) == "radio_settings") {
            ev.word = "refused-rate";
            ev.set("why", "user");
        } else {
            ev.word = "fault";
            ev.set("cause", "fault").set("openSec", 1);
        }
        ev.text("reason", head + translated, 400);
        rr::global().event(ev);
    }
    q = queued(rig.qdir());
    for (const char* kind : {"radio_settings", "radio_close"}) {
        const std::vector<json> rows = ofKind(q, kind);
        CHECK(rows.size() == 1);
        if (rows.empty()) { continue; }
        const std::string reason = rows[0]["body"]["reason"].get<std::string>();
        std::printf("    %s reason: %s\n", kind, reason.c_str());
        CHECK(reason == head + advice);
    }
    // A SENTENCE LONGER THAN ITS FIELD is put into English first and cut second: a cut translation would match nothing and leave as it was
    rr::Event longer;
    longer.kind = "radio_recovery";
    longer.radio = rr::identify("rtlsdr", kArgs, "Generic RTL2832U");
    longer.word = "start";
    longer.set("phase", "start").set("what", "reopen");
    longer.text("reason", head + translated, head.size() + 40);
    rr::global().event(longer);
    q = queued(rig.qdir());
    const std::vector<json> cut = ofKind(q, "radio_recovery");
    CHECK(cut.size() == 1);
    if (!cut.empty()) {
        const std::string reason = cut[0]["body"]["reason"].get<std::string>();
        std::printf("    cut to its field: %s\n", reason.c_str());
        CHECK(reason.find("The SDRplay API Service") != std::string::npos);
        CHECK(reason.find("El servicio") == std::string::npos);
    }
    everything.insert(everything.end(), q.begin(), q.end());
    CHECK(cascade::i18n::setLanguage("en") == "en");
}

// (its own function: main() is at the stack limit, see the 0.99.112 review fixes)
// A RADIO THAT OPENS AND SENDS NOTHING IS SAID ON SCREEN (silent-user-loss L3, 2026-12-08). The report of it (below) reaches us; the person at the
// window saw an open radio, an empty spectrum and no word why, because several drivers take a read that times out for ever. Usage reporting is OFF
// here: what a person is told does not depend on it. Break-it: take noteSilentRadio out of Engine::healthPoll and the two "is said" checks fail;
// take its samples test out and "gone once samples arrive" fails; take its running test out and "a stopped receiver" fails.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void silentRadioIsSaidOnScreenTest() {
    std::printf("  a radio that opens and sends nothing is said on screen after 10 s, and only while it is true\n");
    const std::string kSaid = "The radio opened but no data is arriving from it. Check its cable and power. To try again, switch to the signal generator, "
                              "then pick the radio again. If it is on a USB hub, try a port on the computer itself.";
    resetFake();
    g_silent = true;
    th::TestWindow app;
    Rig rig("silentsaid");
    rig.start(false);
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    // A STOPPED RECEIVER READS NOTHING AND THAT IS NOT THE RADIO'S FAULT
    Access::startReceiver(app);
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) != kSaid);   // only just started
    Access::stopReceiver(app);
    Access::healthPoll(app);
    Access::ageSession(app, 11);   // (the engine's clock is moved on; nothing sleeps)
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) != kSaid);
    // started again: the ten seconds are counted from here
    Access::startReceiver(app);
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) != kSaid);
    Access::ageSession(app, 8);
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) != kSaid);   // eight seconds is not yet ten
    Access::ageSession(app, 3);
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) == kSaid);   // is said
    // ...gone once samples arrive
    g_silent = false;
    for (int i = 0; i < 100; ++i) {   // (up to five seconds for the source thread's next read, on a loaded machine)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        Access::healthPoll(app);
        if (Access::sourceError(app) != kSaid) { break; }
    }
    CHECK(Access::sourceError(app) != kSaid);
    // a radio that opens silent again, and the person leaves it: the sentence goes with it
    g_silent = true;
    Access::restore(app, savedRadio());
    Access::startReceiver(app);
    Access::healthPoll(app);
    Access::ageSession(app, 11);
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) == kSaid);   // is said
    // THE WATCH IS THE RADIO'S AND ENDS WITH IT: the next source may rightly send nothing (a paused recording). Left stopped, so that no sample of the
    // generator can end the watch for it.
    Access::stopReceiver(app);
    Access::selectGenerator(app);
    CHECK(!Access::silentWatching(app));
    Access::healthPoll(app);
    CHECK(Access::sourceError(app) != kSaid);
    g_silent = false;
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void journalOfAnOpenedRadioTest(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    {
        std::printf("  an opened radio: radio_found, radio_open, radio_settings, a minute's radio_stream, radio_close\n");
        resetFake();
        th::TestWindow app;
        Rig rig("journal");
        rig.start();
        Access::scanBoth(app);   // radio_found for what the scan listed
        Access::setRunningSec(app, 40.0);   // what a previous radio in this slot ran for: not this one's (review S4)
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        Access::pass(app);
        CHECK(Access::runningSecOf(app) == 0.0);
        // FAULT E (field data 2026-11-23): a minute in which the receiver was STOPPED (nothing read, the pipeline not running) is not a silent stream
        // and is not said; the minute that follows is its own window
        Access::ageOpenRadio(app, 60.0);
        Access::minute(app, 0, 0);
        // ...but a minute in which the receiver RAN for most of it and read nothing is a silent stream and IS counted (a user who stopped it
        // inside the minute does not hide it); a stopped one adds nothing to the window
        Access::minute(app, 0, 0);
        CHECK(Access::accSec(app) == 0.0);
        Access::setRunningSec(app, 50.0);
        Access::minute(app, 0, 0);
        CHECK(Access::accSec(app) >= 1.0);
        Access::ageOpenRadio(app, 60.0);
        Access::minute(app, 144000000, 0);   // a minute's samples at 2.4 MS/s
        Access::selectGenerator(app);
        Access::pass(app);
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> found = ofKind(q, "radio_found");
        CHECK(found.size() >= 1);
        if (!found.empty()) {
            CHECK(found[0]["body"]["binding"] == "usable" && found[0]["body"]["source"] == "scan");
            CHECK(found[0]["radioKey"] == "generic-rtl2832u:00000001");
        }
        for (const json& f : found) { CHECK(f["body"]["model"] != "other" || true); }   // (the Pluto and rtl_tcp ADDRESS rows are not radios that were found)
        for (const json& f : found) { CHECK(f["body"]["driver"] != "pluto" && f["body"]["driver"] != "rtltcp"); }
        const std::vector<json> streams = ofKind(q, "radio_stream");
        CHECK(streams.size() == 1);
        if (!streams.empty()) {
            // 144 million samples over the minute's window (the window is the aged 60 s plus however long this run took, whole seconds):
            // samples a second times the window is the figure that was handed in, to the rounding of one second
            const long long perSec = streams[0]["body"]["samplesPerSec"].get<long long>();
            const long long window = streams[0]["body"]["windowSec"].get<long long>();
            CHECK(window >= 60 && window <= 120);
            CHECK(perSec * window >= 143000000LL && perSec * window <= 145000000LL);
            CHECK(streams[0]["body"]["drops"] == 0);
        }
        const std::vector<json> closes = ofKind(q, "radio_close");
        CHECK(closes.size() == 1);
        if (!closes.empty()) { CHECK(closes[0]["body"]["cause"] == "user" && closes[0]["radioKey"] == "generic-rtl2832u:00000001"); }
        keep(q);
    }
}

// The final look of 7421b4c6 (F5, F6, S4): what the journal's minute does for a radio that streams again after a fault, how long it calls a minute, whose
// samples are its first window's, and that a slot's running seconds start at zero at BOTH places a slot becomes open. (A function of its own: main() is at
// the stack limit.)
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void journalMinuteRulesTest() {
    std::printf("  the journal's minute: running time, the open's own samples, a fault that ends, running seconds reset at both opens\n");
    resetFake();
    th::TestWindow app;
    Rig rig("minute");
    rig.start();
    Access::restore(app, savedRadio());
    CHECK(Access::deviceOpen(app));
    Access::pass(app);
    // F5: a radio the journal latched as faulted and that then streams (the pipeline has no fault of its own) is in use again
    Access::setJournalFaulted(app, true);
    Access::minute(app, 0, 0);
    CHECK(Access::journalFaulted(app));            // a silent minute does not lift it
    Access::minute(app, 1000, 0);
    CHECK(!Access::journalFaulted(app));           // samples flowing again do
    Access::minute(app, 1000, 0);
    CHECK(Access::accRead(app) >= 2000);          // and the minutes count again
    // F6a: the minute is the time the pipeline ran in it (20 s of 60), not the wall time
    Access::forgetJournalSlot(app);
    Access::pass(app);                             // the slot is noticed again (the pass opens it)
    Access::ageOpenRadio(app, 60.0);
    Access::setReadMarks(app, 0, 0);
    Access::setRunningSec(app, 20.0);
    const double accBefore = Access::accSec(app);
    Access::minute(app, 100, 0);
    CHECK(Access::accSec(app) - accBefore == 20.0);
    // F6b: the samples read before the radio opened (the previous source's) are not its first window's: readAtOpen 700 of the 1000 read since the mark
    Access::forgetJournalSlot(app);
    Access::pass(app);
    Access::setReadMarks(app, 700, 1000);          // the window started at mark 0 and read 1000; the open was at 700
    Access::minute(app, 1000, 0);
    CHECK(Access::accRead(app) == 300);
    Access::setReadMarks(app, 700, 2000);          // closeDspMinute moved the mark to 2000: the next window started at 1000, after the open
    Access::minute(app, 1000, 0);                  // nothing to cut
    CHECK(Access::accRead(app) == 1300);
}

// THE USB CONTROLLER NUMBERS (0.99.119): in the radio_open ok row when they are known, no field at all when they are not, nothing with Usage reporting off.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void usbControllerNumbersTest() {
    std::printf("  radio_open carries the USB controller's numbers: present when known, absent when not, nothing while Usage reporting is off\n");
    const auto okRows = [](const std::vector<json>& all) {
        std::vector<json> v;
        for (const json& o : ofKind(all, "radio_open")) { if (o["body"]["phase"] == "ok") { v.push_back(o["body"]); } }
        return v;
    };
    {
        resetFake();
        g_usbPlace = {0x1022, 0x43EE, 1, 3};
        th::TestWindow app;
        Rig rig("usbplace");
        rig.start();
        Access::restore(app, savedRadio());
        const std::vector<json> ok = okRows(queued(rig.qdir()));
        CHECK(ok.size() == 1);
        if (!ok.empty()) {
            CHECK(ok[0].value("usbHostId", std::string()) == "1022:43ee");
            CHECK(ok[0].value("usbHubs", -1) == 1);
            CHECK(ok[0].value("usbPort", -1) == 3);
        }
        for (const json& o : ofKind(queued(rig.qdir()), "radio_open")) {
            if (o["body"]["phase"] == "start") { CHECK(!o["body"].contains("usbHostId")); }
        }
        CHECK(validateWithWorker(queued(rig.qdir())) <= 0);   // the Worker's validator refuses no row for the new fields (-1: no node here)
    }
    {
        resetFake();   // the numbers are unknown: a query that failed, or a radio that is not on this application's USB transport
        th::TestWindow app;
        Rig rig("usbnone");
        rig.start();
        Access::restore(app, savedRadio());
        const std::vector<json> ok = okRows(queued(rig.qdir()));
        CHECK(ok.size() == 1);
        if (!ok.empty()) {
            CHECK(!ok[0].contains("usbHostId"));
            CHECK(!ok[0].contains("usbHubs"));
            CHECK(!ok[0].contains("usbPort"));
        }
    }
    {
        resetFake();   // known numbers, Usage reporting OFF: nothing is queued and nothing posted, and nothing from the OFF period follows the switch to ON
        g_usbPlace = {0x1022, 0x43EE, 0, 3};
        th::TestWindow app;
        Rig rig("usboff");
        rig.start(/*usageOn=*/false);
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        CHECK(queued(rig.qdir()).empty());
        Access::consent(app, 1);
        CHECK(okRows(queued(rig.qdir())).empty());
        std::lock_guard<std::mutex> lk(rig.mu);
        CHECK(rig.bodies.empty());
    }
}

// S4, both places a slot becomes open: the open that said so (journalOpenOk, via the saved-radio restore) and the pass that noticed a radio nobody said.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void runningSecondsResetAtBothOpensTest() {
    std::printf("  a slot's running seconds start at zero when it opens: said by the open, and noticed by the pass\n");
    resetFake();
    th::TestWindow app;
    Rig rig("runreset");
    rig.start();
    Access::setRunningSec(app, 40.0);
    Access::restore(app, savedRadio());            // journalOpenOk
    CHECK(Access::deviceOpen(app));
    CHECK(Access::runningSecOf(app) == 0.0);
    Access::setRunningSec(app, 40.0);
    Access::forgetJournalSlot(app);                // the radio is open, the journal does not know it
    Access::pass(app);                             // the pass opens the slot itself
    CHECK(Access::runningSecOf(app) == 0.0);
}

// =====================================================================================================================================================
// SLEEP, REPLUG AND WHERE AN OUT-OF-RANGE SETTING CAME FROM, through the real engine (the owner, 2026-11-27 "Yes, add them"; job U of the week of 30 Nov)
// =====================================================================================================================================================
cascade::core::AppConfig savedRadioAs(const std::string& args) {
    cascade::core::AppConfig cfg = savedRadio();
    cfg.nativeArgs = args;
    return cfg;
}

// A distinct radio for each case (a repeated refusal of one control within five seconds is folded, by radio), listed by the fake scan so that it has its own label.
// A SECOND RUN OF THE SAME SCENARIOS TAKES OTHER SERIALS: a radio's refusal is said once in 5 s (radio_events), so the same serial again is silent.
int g_radioArgsBase = 0;
std::string radioArgs(int n) {
    const std::string args = "serial=E1ENG" + std::to_string(1000 + g_radioArgsBase + n);
    setNative({{"rtlsdr", "Generic RTL2832U", args}});
    return args;
}

// The `from` word of the one out-of-range refusal of `control` queued: "(no field)" when it has none, "(no refusal)" when there is not exactly one such refusal.
std::string fromOf(const std::vector<json>& q, const char* control) {
    std::vector<json> hits;
    for (const json& m : ofKind(q, "radio_settings")) {
        if (m["body"].value("refused", std::string()) == control && m["body"].value("refusedClass", std::string()) == "range") { hits.push_back(m); }
    }
    if (hits.size() != 1) {
        std::printf("    %zu range refusals of %s\n", hits.size(), control);
        for (const json& m : hits) { std::printf("      %s\n", m["body"].dump().c_str()); }
        return "(no refusal)";
    }
    return hits[0]["body"].value("from", std::string("(no field)"));
}

// WHEN NOBODY CHOSE A RATE, THE PROGRAM ASKS ONE THE RADIO HAS (0.99.122). Field data to 16 Dec 2026: an Airspy HF+ and an Airspy R2 filed "cannot run at the sample rate
// asked", and showed the coercion line, at every first open, for the 2 MS/s the program itself had picked. A rate the person chose, or a saved one, is as before.
static void unchosenRateScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    struct Case {
        const char* what;
        std::vector<double> rates;
        double saved;        // > 0: the radio comes back by the start-up restore with this saved rate; 0: it is picked from the list
        double wantRate;
        bool wantReport;
    };
    const std::vector<Case> cases = {
        {"picked, no 2 MS/s: the nearest it has, nothing said", {192000.0, 384000.0, 768000.0, 912000.0}, 0.0, 912000.0, false},
        {"picked, only 2.5 and 10 MS/s: 2.5, nothing said", {10.0e6, 2.5e6}, 0.0, 2.5e6, false},
        {"picked, has 2 MS/s: 2 MS/s as before", {250000.0, 2.0e6, 2.4e6}, 0.0, 2.0e6, false},
        {"a saved rate the radio has not got: as before, said", {192000.0, 912000.0}, 2.0e6, 912000.0, true},
    };
    int n = 60;
    for (const Case& k : cases) {
        std::printf("  nobody chose a rate: %s\n", k.what);
        resetFake();
        g_rateList = k.rates;
        const std::string args = radioArgs(++n);
        th::TestWindow app;
        Rig rig("unchosen");
        rig.start();
        Access::scanNative(app);
        if (k.saved > 0.0) {
            cascade::core::AppConfig cfg = savedRadioAs(args);
            cfg.sampleRateHz = k.saved;
            Access::restore(app, cfg);
        } else {
            Access::selectNative(app, 0);
            CHECK(Access::settle(app));
        }
        CHECK(Access::deviceOpen(app));
        const double got = Access::savedConfig(app).sampleRateHz;
        if (got != k.wantRate) { std::printf("    runs at %.0f, wanted %.0f\n", got, k.wantRate); }
        CHECK(got == k.wantRate);
        const std::vector<json> q = queued(rig.qdir());
        int refused = 0;
        for (const json& m : ofKind(q, "radio_settings")) { refused += m["body"].value("refused", std::string()) == "rate" ? 1 : 0; }
        if ((refused > 0) != k.wantReport) { std::printf("    %d rate refusals reported\n", refused); }
        CHECK((refused > 0) == k.wantReport);
        const std::string line = Access::sourceError(app);
        if (line.empty() == k.wantReport) { std::printf("    source line: \"%s\"\n", line.c_str()); }
        CHECK(line.empty() != k.wantReport);
        keep(q);
    }
    g_rateList.clear();
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void settingFromScenarios(std::vector<json>& everything, const char* radio = "a radio that answers at once") {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    std::printf("  where an out-of-range setting came from, with %s\n", radio);
    constexpr double kTooLow = 10.0e6;   // below the fake radio's 24 MHz
    struct Case {
        const char* what;
        const char* control;
        const char* want;
        std::function<void(cascade::gui::AppWindow&)> act;
    };
    auto setFrequency = [](double hz, int from) {
        return [hz, from](cascade::gui::AppWindow& a) {
            FoxCommand c = cascade::core::cmd::makeNum(FOXAPI_OP_SET_FREQUENCY, hz);
            c.ival[1] = from;
            Access::send(a, c);
        };
    };
    const std::vector<Case> cases = {
        {"a typed frequency", "frequency", "typed", setFrequency(kTooLow, FOXAPP_TUNE_FROM_TYPED)},
        {"a band picked from the list of bands", "frequency", "band-list", setFrequency(kTooLow, FOXAPP_TUNE_FROM_BAND_LIST)},
        {"a bookmark's name clicked on the picture", "frequency", "bookmark", setFrequency(kTooLow, FOXAPP_TUNE_FROM_BOOKMARK)},
        {"a frequency nothing marked (a drag, the web remote, CAT)", "frequency", "(no field)", setFrequency(kTooLow, 0)},
        {"a number that is no word", "frequency", "(no field)", setFrequency(kTooLow, 77)},
        {"a bookmark tuned from the list", "frequency", "bookmark", [](cascade::gui::AppWindow& a) { Access::tuneBookmarkAt(a, kTooLow); }},
        {"the scanner's own step", "frequency", "scanner",
         [](cascade::gui::AppWindow& a) {
             FoxCommand run = cascade::core::cmd::makeInt(FOXAPI_OP_SCANNER_RUN, 1);
             run.num[0] = kTooLow;
             run.num[1] = kTooLow + 500000.0;
             run.num[2] = 100000.0;
             Access::send(a, run);
             Access::scanStep(a);
             Access::scanStep(a);
         }},
        {"the air-band monitor's own block tune", "frequency", "scanner",
         [](cascade::gui::AppWindow& a) {
             Access::tickedBookmarkAt(a, kTooLow);
             Access::listenAirband(a);
         }},
        {"a plugin preset's frequency", "frequency", "plugin-preset",
         [](cascade::gui::AppWindow& a) {
             CascadePreset ps{};
             ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
             ps.frequencyHz = kTooLow;
             ps.demodMode = CASCADE_DEMOD_UNCHANGED;
             Access::pluginPreset(a, ps);
         }},
        {"a plugin preset's rate", "rate", "plugin-preset",
         [](cascade::gui::AppWindow& a) {
             g_coerceRate = true;
             CascadePreset ps{};
             ps.structSize = static_cast<std::uint32_t>(sizeof(CascadePreset));
             ps.frequencyHz = 100.0e6;
             ps.sampleRateHz = 3.2e6;
             ps.demodMode = CASCADE_DEMOD_UNCHANGED;
             Access::pluginPreset(a, ps);
         }},
        {"a typed frequency the retune pacing held for a moment", "frequency", "typed",
         [setFrequency](cascade::gui::AppWindow& a) {
             std::this_thread::sleep_for(std::chrono::milliseconds(120));
             setFrequency(100.1e6, 0)(a);                              // applied at once: the pacing's clock starts here
             setFrequency(kTooLow, FOXAPP_TUNE_FROM_TYPED)(a);         // held by the pacing
             std::this_thread::sleep_for(std::chrono::milliseconds(120));
             Access::pollRetune(a);                                    // applied later, from the pass, with no scope of its own
         }},
    };
    int n = 0;
    for (const Case& k : cases) {
        std::printf("  out of range, from: %s -> %s\n", k.what, k.want);
        resetFake();
        const std::string args = radioArgs(++n);
        th::TestWindow app;
        Rig rig("from");
        rig.start();
        Access::scanNative(app);
        Access::restore(app, savedRadioAs(args));
        CHECK(Access::deviceOpen(app));
        g_refuseTune = true;      // from here the radio refuses a tune below the 24 MHz it publishes
        g_refuseAsRange = true;
        k.act(app);
        const std::vector<json> q = queued(rig.qdir());
        const std::string got = fromOf(q, k.control);
        if (got != k.want) { std::printf("    got %s\n", got.c_str()); }
        CHECK(got == k.want);
        keep(q);
    }
    {
        std::printf("  out of range, from: the frequency an open carries across to the radio just picked -> restore\n");
        resetFake();
        (void)radioArgs(40);
        th::TestWindow app;
        Rig rig("from-carry");
        rig.start();
        Access::scanNative(app);
        Access::selectGenerator(app);
        Access::send(app, cascade::core::cmd::makeNum(FOXAPI_OP_SET_CENTRE, kTooLow));   // where the user "was": nothing refuses the generator
        g_refuseTune = true;
        Access::selectNative(app, 0);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(fromOf(q, "frequency") == "restore");
        keep(q);
    }
    {
        std::printf("  out of range, from: the rate the background open of a picked radio applies -> restore\n");
        resetFake();
        (void)radioArgs(46);
        g_coerceRate = true;
        th::TestWindow app;
        Rig rig("from-openrate");
        rig.start();
        Access::scanNative(app);
        Access::selectNative(app, 0);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(fromOf(q, "rate") == "restore");
        keep(q);
    }
    {
        std::printf("  out of range, from: the saved frequency the start-up restore puts back -> restore\n");
        resetFake();
        const std::string args = radioArgs(41);
        g_refuseTune = true;
        g_driverSaysRefusals = true;
        g_refuseAsRange = true;
        th::TestWindow app;
        Rig rig("from-restore");
        rig.start();
        Access::scanNative(app);
        cascade::core::AppConfig cfg = savedRadioAs(args);
        cfg.centerHz = kTooLow;
        Access::restore(app, cfg);
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(fromOf(q, "frequency") == "restore");
        keep(q);
    }
    {
        std::printf("  out of range, from: the saved frequency of a further radio, put back at start-up -> restore\n");
        resetFake();
        const std::string args = radioArgs(44);
        g_refuseTune = true;
        g_driverSaysRefusals = true;
        g_refuseAsRange = true;
        th::TestWindow app;
        Rig rig("from-extra");
        rig.start();
        Access::restoreExtraAt(app, args, kTooLow);
        const std::vector<json> q = queued(rig.qdir());
        CHECK(fromOf(q, "frequency") == "restore");
        keep(q);
    }
    {
        std::printf("  out of range, from: a Patch page radio's saved frequency, put on it as it opens -> restore\n");
        resetFake();
        const std::string args = radioArgs(45);
        g_refuseTune = true;
        g_driverSaysRefusals = true;
        g_refuseAsRange = true;
        th::TestWindow app;
        Rig rig("from-patch");
        rig.start();
        Access::scanNative(app);
        CHECK(Access::openPatchRadioAt(app, cascade::core::patch::makeDeviceKey("rtlsdr", args), kTooLow));
        const std::vector<json> q = queued(rig.qdir());
        // THE OPEN'S OWN REFUSAL comes first. The running patch then puts the node's centre on the radio again (which a live edit on the page also does), and that one says nothing.
        std::vector<std::string> froms;
        for (const json& m : ofKind(q, "radio_settings")) {
            if (m["body"].value("refused", std::string()) == "frequency" && m["body"].value("refusedClass", std::string()) == "range") { froms.push_back(m["body"].value("from", std::string("(no field)"))); }
        }
        CHECK(!froms.empty() && froms[0] == "restore");
        for (std::size_t i = 1; i < froms.size(); ++i) { CHECK(froms[i] == "(no field)"); }
        keep(q);
    }
    {
        std::printf("  out of range, from: the saved sample rate the start-up restore puts back -> restore\n");
        resetFake();
        const std::string args = radioArgs(42);
        g_coerceRate = true;
        th::TestWindow app;
        Rig rig("from-rate");
        rig.start();
        Access::scanNative(app);
        Access::restore(app, savedRadioAs(args));
        CHECK(Access::deviceOpen(app));
        const std::vector<json> q = queued(rig.qdir());
        CHECK(fromOf(q, "rate") == "restore");
        keep(q);
    }
    {
        std::printf("  out of range with Usage reporting OFF: nothing is queued\n");
        resetFake();
        const std::string args = radioArgs(43);
        th::TestWindow app;
        Rig rig("from-off");
        rig.start(/*usageOn=*/false);
        Access::scanNative(app);
        Access::restore(app, savedRadioAs(args));
        setFrequency(kTooLow, FOXAPP_TUNE_FROM_TYPED)(app);
        CHECK(queued(rig.qdir()).empty());
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void slowSettingFromScenarios(std::vector<json>& everything) {
    Access::holdRadioWork(+[] { std::this_thread::sleep_for(std::chrono::milliseconds(400)); });   // past RadioOpLane::kInlineBudget (250 ms)
    g_radioArgsBase = 100;
    settingFromScenarios(everything, "a radio slower than the engine's inline wait");
    g_radioArgsBase = 0;
    Access::holdRadioWork(nullptr);
}

// waits (the pass running) until the queue holds a message of `kind`
bool waitQueued(cascade::gui::AppWindow& a, const Rig& rig, const char* kind, int ms = 10000) {
    const auto t0 = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(ms)) {
        Access::pass(a);
        if (!ofKind(queued(rig.qdir()), kind).empty()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

#if defined(_MSC_VER)
__declspec(noinline)
#endif
static void sleepAndReplugScenarios(std::vector<json>& everything) {
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };
    {
        std::printf("  the PC sleeps and wakes (the engine's own power watcher), then the radio goes: the close carries sleptSec\n");
        resetFake();
        const std::string args = radioArgs(60);
        th::TestWindow app;
        Rig rig("sleep");
        rig.start();
        Access::scanNative(app);
        Access::restore(app, savedRadioAs(args));
        CHECK(Access::deviceOpen(app));
        Access::startReceiver(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Access::powerEvent(app, cascade::core::sys::PowerEvent::Suspend);
        Access::powerEvent(app, cascade::core::sys::PowerEvent::ResumeAutomatic);
        g_unplug = true;
        CHECK(waitQueued(app, rig, "radio_close"));
        const std::vector<json> closes = ofKind(queued(rig.qdir()), "radio_close");
        CHECK(closes.size() == 1);
        if (closes.size() == 1) {
            const long long slept = closes[0]["body"].value("sleptSec", -1LL);
            CHECK(slept >= 0 && slept <= 10);
            CHECK(closes[0]["body"]["cause"] == "unplugged");
        }
        keep(closes);
    }
    {
        std::printf("  a radio unplugged and seen again by the engine's own scan: one radio_back; a scan without it says nothing\n");
        resetFake();
        const std::string args = radioArgs(61);
        th::TestWindow app;
        Rig rig("replug");
        rig.start();
        Access::scanNative(app);
        Access::restore(app, savedRadioAs(args));
        CHECK(Access::deviceOpen(app));
        Access::startReceiver(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        g_unplug = true;
        CHECK(waitQueued(app, rig, "radio_close"));
        setNative({});
        Access::scanNative(app);                                    // the removal's scan: it is not on the bus
        CHECK(ofKind(queued(rig.qdir()), "radio_back").empty());
        setNative({{"rtlsdr", "Generic RTL2832U", args}});
        Access::scanNative(app);                                    // plugged in again
        Access::scanNative(app);
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> backs = ofKind(q, "radio_back");
        const std::vector<json> closes = ofKind(q, "radio_close");
        CHECK(backs.size() == 1);
        if (backs.size() == 1 && closes.size() == 1) {
            CHECK(backs[0]["radioKey"] == closes[0]["radioKey"]);
            CHECK(backs[0]["body"]["cause"] == "unplugged");
            const long long back = backs[0]["body"].value("backSec", -1LL);
            CHECK(back >= 0 && back <= 20);
        }
        keep(backs);
        keep(closes);
    }
    {
        std::printf("  a radio SoapySDR lists that a native driver listed first (one radio_found, the second not said) still counts as seen\n");
        resetFake();
        const std::string args = radioArgs(62);
        const std::string soapyArgs = "driver=rtlsdr, serial=E1ENG1062";
        g_soapyList = {{"RTL-SDR", soapyArgs}};
        th::TestWindow app;
        Rig rig("replug-soapy");
        rig.start();
        const rr::RadioIdentity viaSoapy = rr::identify("soapy", soapyArgs);
        CHECK(viaSoapy.key != rr::identify("rtlsdr", args, "Generic RTL2832U").key);   // two keys, or the native listing alone would answer and this would prove nothing
        rr::Event closed;
        closed.kind = "radio_close";
        closed.radio = viaSoapy;
        closed.word = "unplugged";
        closed.set("cause", "unplugged").set("openSec", 5);
        rr::global().event(closed);
        CHECK(Access::scanBoth(app));
        g_soapyList.clear();
        const std::vector<json> backs = ofKind(queued(rig.qdir()), "radio_back");
        CHECK(backs.size() == 1 && backs[0]["radioKey"] == viaSoapy.key);
        keep(backs);
    }
}

// THE HACKRF PRO (it has the One's USB id; the board id says which it is): every name a user or a report reads once it is open.
__declspec(noinline) void hackRfProScenarios(std::vector<json>& everything) {   // (its frame stays out of main's)
    const auto check = [](const char* what, const std::string& got, const std::string& want) {
        if (got != want) { std::printf("     %s is \"%s\", wanted \"%s\"\n", what, got.c_str(), want.c_str()); }
        CHECK(got == want);
    };
    const auto namesAre = [&check](const Access::Names& n, const std::string& name, const std::string& serial, const std::string& rowSuffix) {
        check("the found list", n.list, name + " (serial " + serial + ")");
        check("the classic window's row", n.row, name + " (serial " + serial + ")" + rowSuffix);
        check("the source's name", n.source, "HackRF: " + name + " (serial " + serial + ")");
        check("the model", n.model, name);
    };
    // the opens' and the scan's reports carry the model and a radio key made of it
    const auto reportsAre = [&check](const std::vector<json>& q, const std::string& name, const std::string& slug, const std::string& serial) {
        int oks = 0;
        for (const json& o : ofKind(q, "radio_open")) {
            if (o["body"]["phase"] != "ok") { continue; }
            ++oks;
            check("radio_open ok model", o["body"]["model"].get<std::string>(), name);
            check("radio_open ok radioKey", o["radioKey"].get<std::string>(), slug + ":" + serial);
        }
        CHECK(oks == 1);
    };
    const struct { const char* tag; const char* serial; const char* product; std::uint8_t boardId; const char* before; const char* after; const char* slug; } picks[] = {
        // a Pro as its firmware presents it
        {"hpro", "00000000000000000000000033000001", "HackRF Pro", 5, "HackRF Pro", "HackRF Pro", "hackrf-pro"},
        // board id 5 behind a product string that says One: the open corrects the list
        {"hpro-late", "00000000000000000000000033000002", "HackRF One", 5, "HackRF One", "HackRF Pro", "hackrf-pro"},
        {"hone", "00000000000000000000000033000003", "HackRF One", 4, "HackRF One", "HackRF One", "hackrf-one"},
    };
    for (const auto& p : picks) {
        std::printf("  HackRF: picked from the list (%s)\n", p.tag);
        resetFake();
        setNative({});
        setHack(p.serial, p.product, p.boardId);
        const std::string args = std::string("serial=") + p.serial;
        const auto window = std::make_unique<th::TestWindow>();   // (on the heap: a window is too big for main's stack)
        cascade::gui::AppWindow& app = *window;
        Rig rig(p.tag);
        rig.start();
        Access::scanNative(app);
        check("the list before the open", Access::names(app, args).list, std::string(p.before) + " (serial " + p.serial + ")");
        Access::rowsAsTheRealWalkWritesThem(app);
        Access::selectNative(app, 0);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        namesAre(Access::names(app, args), p.after, p.serial, " (native)");
        check("the published device list", Access::published(app, p.serial), std::string(p.after) + " (serial " + p.serial + ")");
        const std::vector<json> q = queued(rig.qdir());
        reportsAre(q, p.after, p.slug, p.serial);
        everything.insert(everything.end(), q.begin(), q.end());
        Access::scanNative(app);   // a later walk goes on saying it
        namesAre(Access::names(app, args), p.after, p.serial, "");
        Access::selectGenerator(app);
    }
    {
        // A configuration saved while the radio was called "HackRF One" holds the driver and the serial: the radio is found and opened, and is a Pro from then on.
        std::printf("  HackRF: a saved radio from before the new name is restored\n");
        resetFake();
        setNative({});
        const std::string serial = "00000000000000000000000033000004";
        setHack(serial, "HackRF One", 5);
        cascade::core::AppConfig cfg = savedRadioAs("serial=" + serial);
        cfg.sourceKind = "hackrf";
        const auto window = std::make_unique<th::TestWindow>();   // (on the heap: a window is too big for main's stack)
        cascade::gui::AppWindow& app = *window;
        Rig rig("hpro-saved");
        rig.start();
        Access::restore(app, cfg);
        CHECK(Access::deviceOpen(app));
        namesAre(Access::names(app, "serial=" + serial), "HackRF Pro", serial, "");
        check("the published device list", Access::published(app, serial), "HackRF Pro (serial " + serial + ")");
        const std::vector<json> q = queued(rig.qdir());
        reportsAre(q, "HackRF Pro", "hackrf-pro", serial);
        everything.insert(everything.end(), q.begin(), q.end());
        const cascade::core::AppConfig saved = Access::savedConfig(app);
        CHECK(saved.sourceKind == "hackrf" && saved.nativeArgs == "serial=" + serial);
        Access::selectGenerator(app);
    }
    {
        std::printf("  HackRF: a patch-page radio\n");
        resetFake();
        setNative({});
        const std::string serial = "00000000000000000000000033000005";
        setHack(serial, "HackRF One", 5);
        const auto window = std::make_unique<th::TestWindow>();   // (on the heap: a window is too big for main's stack)
        cascade::gui::AppWindow& app = *window;
        Rig rig("hpro-patch");
        rig.start();
        Access::scanNative(app);
        CHECK(Access::openPatchRadioAt(app, cascade::core::patch::makeDeviceKey("hackrf", "serial=" + serial), 100.0e6));
        check("the found list", Access::names(app, "serial=" + serial).list, "HackRF Pro (serial " + serial + ")");
        const std::vector<json> q = queued(rig.qdir());
        reportsAre(q, "HackRF Pro", "hackrf-pro", serial);
        everything.insert(everything.end(), q.begin(), q.end());
    }
    setHack("", "", 2);
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--holder") { return holderMain(argv[2]); }
    std::printf("test_radio_reports_engine\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
    setEnv("FOXSDR_INSTANCE_SCOPE", "rre" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())));
    isolate();
    Access::installHooks();
    if (argc >= 2 && std::string(argv[1]) == "--slow-restore-only") {
        startupRestoreTimingScenario();
        return testSummary("test_radio_reports_engine (the start-up restore alone)");
    }
    // The radio that sends nothing, alone: FOXSDR_RRE_ONLY=silentradio.
    if (const char* only = std::getenv("FOXSDR_RRE_ONLY"); only != nullptr && std::string(only) == "silentradio") {
        silentRadioIsSaidOnScreenTest();
        return testSummary("test_radio_reports_engine (silentradio only)");
    }
    // The saved radio's scenarios alone: FOXSDR_RRE_ONLY=savedradio.
    if (const char* only = std::getenv("FOXSDR_RRE_ONLY"); only != nullptr && std::string(only) == "savedradio") {
        std::vector<json> mine;
        retryJournalScenarios(mine);
        savedRadioArrivalScenarios(mine);
        return testSummary("test_radio_reports_engine (savedradio only)");
    }
    // The rate nobody chose, alone: FOXSDR_RRE_ONLY=unchosen.
    if (const char* only = std::getenv("FOXSDR_RRE_ONLY"); only != nullptr && std::string(only) == "unchosen") {
        std::vector<json> mine;
        unchosenRateScenarios(mine);
        return testSummary("test_radio_reports_engine (unchosen rate only)");
    }
    // The `from` word's scenarios alone: FOXSDR_RRE_ONLY=from.
    if (const char* only = std::getenv("FOXSDR_RRE_ONLY"); only != nullptr && std::string(only) == "from") {
        std::vector<json> mine;
        settingFromScenarios(mine);
        slowSettingFromScenarios(mine);
        return testSummary("test_radio_reports_engine (from only)");
    }
    // The lane's own scenario alone, for a quick look (the whole file takes about a minute): FOXSDR_RRE_ONLY=slowdisk.
    if (const char* only = std::getenv("FOXSDR_RRE_ONLY"); only != nullptr && std::string(only) == "slowdisk") {
        slowDiskUnderTheEngineTest();
        return testSummary("test_radio_reports_engine (slowdisk only)");
    }
    std::vector<json> everything;
    auto keep = [&everything](const std::vector<json>& m) { everything.insert(everything.end(), m.begin(), m.end()); };

    // --- THE START-UP RESTORE THAT FAILS BUSY, AND THE SAVED-RADIO RETRIES: every failure its own report, a busy-again retry included ----------------
    {
        std::printf("  start-up restore fails busy; the retries fail busy; the fourth finds it free\n");
        resetFake();
        g_failures = 3;
        g_failText = cascade::usb::kInUseError;
        th::TestWindow app;
        Rig rig("busy");
        rig.start();
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());
        double t = 0.0;
        for (const double delay : {2.0, 4.0}) {
            t += delay;
            Access::clock(app, t);
            Access::poll(app);
            CHECK(Access::settle(app));
        }
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> fails = ofKind(q, "radio_fail");
        // FIELD FIX A3 (2026-11-19): three failures, ONE report. A busy-again retry in the middle of a series is the same incident as the start-up
        // restore's report (the 42958e install sent five reports in thirty seconds for one held dongle); the series' LAST failure is reported (below)
        // and so is a different reason. The retries are counted in `attempt`; their journal start is not written (0.99.119: a start whose result is not sent
        // reads on the site as an open that never came back).
        CHECK(fails.size() == 1);
        std::set<std::string> triggers;
        long long maxAttempt = 0;
        for (const json& f : fails) {
            triggers.insert(f["body"]["trigger"].get<std::string>());
            maxAttempt = std::max<long long>(maxAttempt, f["body"]["attempt"].get<long long>());
            CHECK(f["body"]["driver"] == "rtlsdr");
            CHECK(f["body"]["model"] == "Generic RTL2832U");
            CHECK(f["body"]["serial"] == "00000001");
            CHECK(f["body"]["reasonClass"] == "busy");
            CHECK(f["radioKey"] == "generic-rtl2832u:00000001");
            CHECK(f["body"]["sampleRateSps"] == 2400000);
            CHECK(f["body"].contains("openMs"));
            CHECK(f["body"]["superseded"] == false);
            CHECK(f["installId"] == kInstallId);
        }
        CHECK(triggers == (std::set<std::string>{"startup-restore"}));
        CHECK(maxAttempt == 1);
        // the serial is its own field and nowhere in the sentence
        for (const json& f : fails) { CHECK(f["body"]["reason"].get<std::string>().find("00000001") == std::string::npos); }
        // the journal: the restore's open that began (on disk before the call), and nothing "ok" yet; the two busy-again tries wrote nothing
        const std::vector<json> opens = ofKind(q, "radio_open");
        CHECK(opens.size() == 1);
        for (const json& o : opens) { CHECK(o["body"]["phase"] == "start"); }
        CHECK(!opens.empty() && opens.front()["body"]["trigger"] == "startup-restore");
        // the third retry finds it free
        t += 8.0;
        Access::clock(app, t);
        Access::poll(app);
        CHECK(Access::settle(app));
        CHECK(Access::deviceOpen(app));
        const std::vector<json> after = queued(rig.qdir());
        const std::vector<json> ok = [&]() { std::vector<json> v; for (const json& o : ofKind(after, "radio_open")) { if (o["body"]["phase"] == "ok") { v.push_back(o); } } return v; }();
        CHECK(ok.size() == 1);
        if (!ok.empty()) {
            CHECK(ok[0]["body"]["trigger"] == "saved-retry");
            CHECK(ok[0]["body"].contains("openMs") && ok[0]["body"]["band"] == "fm-broadcast");   // 100 MHz: a band by NAME, never the frequency
            CHECK(ok[0]["radioKey"] == "generic-rtl2832u:00000001");
        }
        const std::vector<json> settings = ofKind(after, "radio_settings");
        CHECK(settings.size() >= 1);
        if (!settings.empty()) { CHECK(settings[0]["body"]["why"] == "open" && settings[0]["body"]["sampleRateSps"] == 2400000); }
        CHECK(rr::global().stats().failuresQueued == 1);   // (field fix A3: the two busy-again retries are counted in `attempt`, not queued)
        keep(after);
    }

    handoffScenarios(everything);   // (a function of its own: main's frame was at the stack's limit)
    seriesScenarios(everything);
    retryJournalScenarios(everything);
    savedRadioArrivalScenarios(everything);
    rtlTcpScenarios();
    doublePressScenarios();
    cancelKeepsRadioScenario();
    quitRaisesCancelScenario();
    patientTriesScenario();
    restoreBudgetScenario();

    // --- the D3 sentence through the real engine -------------------------------------------------------------------------------------------------
    {
        std::printf("  the Airspy HF+ sentence: class control, no serial in the reason\n");
        resetFake();
        g_failures = 1;
        g_failText = kD3;
        th::TestWindow app;
        Rig rig("d3");
        rig.start();
        Access::restore(app, savedRadio());
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> fails = ofKind(q, "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) {
            CHECK(fails[0]["body"]["reasonClass"] == "control");
            const std::string reason = fails[0]["body"]["reason"].get<std::string>();
            CHECK(reason.find("00000001") == std::string::npos);
            CHECK(reason.find("control transfer failed") != std::string::npos);
        }
        keep(q);
    }

    // --- Usage reporting off: NOTHING is queued, not even the failure (the owner's decision of 2026-11-24 reversed "reported anonymously") ------------------------------------------------------
    {
        std::printf("  Usage reporting off: no failure report and no journal are queued\n");
        resetFake();
        g_failures = 1;
        g_failText = "the radio is already in use by another program";
        th::TestWindow app;
        Rig rig("anon");
        rig.start(/*usageOn=*/false);
        Access::restore(app, savedRadio());
        const std::vector<json> q = queued(rig.qdir());
        CHECK(q.empty());
        std::lock_guard<std::mutex> lk(rig.mu);
        CHECK(rig.bodies.empty());   // and nothing was posted
    }

    // --- review 73 of lane 62: the REAL consent command with a failure in the queue, and the engine's own counter -------------------------------------------------------
    {
        std::printf("  Usage reporting off then on through the consent command: a failure from before is never reported, the count starts again\n");
        resetFake();
        g_failures = 2;
        g_failText = "the radio is already in use by another program";
        th::TestWindow app;
        Rig rig("consent");
        {
            rr::Reporter::Options o;
            o.dir = (rig.dir / "radio-reports").string();
            o.endpoint = "http://127.0.0.1:9/";
            o.liveSend = false;   // inspect the queue, do not send it
            o.identity.version = "0.99.115";
            o.identity.os = "Windows 10.0.22631";
            o.identity.arch = "x64";
            o.identity.launches = 4;
            rr::global().configure(o);   // Usage reporting OFF
        }
        Access::restore(app, savedRadio());           // the saved radio fails (busy) with Usage reporting off
        CHECK(Access::openFailures(app) == 0);        // the engine's early return: nothing is counted for it (a removed return raises this)
        Access::consent(app, 1);                      // switched ON (an id is minted, the reporter follows)
        CHECK(queued(rig.qdir()).empty());            // nothing from the OFF period arrived

        Access::restore(app, savedRadio());           // fails again, now with Usage reporting ON: reported
        const std::vector<json> fails = ofKind(queued(rig.qdir()), "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) { CHECK(fails[0]["body"]["attempt"] == 1); }   // the first failure after the ON is attempt 1
        CHECK(Access::openFailures(app) == 1);
        Access::consent(app, 0);                      // switched OFF with a failure report queued: gone, and the engine's count with it
        CHECK(ofKind(queued(rig.qdir()), "radio_fail").empty());
        CHECK(Access::openFailures(app) == 0);
        Access::consent(app, 1);
        Access::quit(app);
        for (const json& m : queued(rig.qdir())) {
            CHECK(m.value("kind", std::string()) != "radio_fail");
            if (m.value("kind", std::string()) == "session_end") { CHECK(m["body"]["openFailures"] == 0); }
        }
    }
    {
        std::printf("  a failure counted before the queue was opened is forgotten when it opens with Usage reporting off\n");
        resetFake();
        th::TestWindow app;
        Rig rig("prestart");
        Access::setOpenFailures(app, 3);              // what a start-up restore failure raised before radioReportsStart (the switch was not yet known)
        Access::radioStart(app, rig.dir.string());    // the engine's own start: the identity says Usage reporting is off
        CHECK(Access::openFailures(app) == 0);
    }

    // --- THE OPEN THE USER MOVED ON FROM is still a failed open ------------------------------------------------------------------------------------
    {
        std::printf("  a failed open the user had moved on from: filed with superseded set\n");
        resetFake();
        g_failures = 1;
        g_failText = "the radio is already in use by another program";
        g_hold = true;
        th::TestWindow app;
        Rig rig("superseded");
        rig.start();
        Access::scanNative(app);
        Access::selectNative(app, 0);   // the open starts and waits inside the fake
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Access::staleTheOpen(app);      // another route (the web page, a file drop) installs a source meanwhile: the open in flight is no longer wanted
        g_hold = false;
        CHECK(Access::settle(app));
        const std::vector<json> fails = ofKind(queued(rig.qdir()), "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) {
            CHECK(fails[0]["body"]["superseded"] == true);
            CHECK(fails[0]["body"]["trigger"] == "user-pick");
            CHECK(fails[0]["body"]["reasonClass"] == "busy");
        }
        keep(fails);
    }

    // --- A REAL SESSION IN THE REAL ENGINE leaves nothing of the machine or of what was tuned in what it queued ----------------------------------------------
    {
        std::printf("  a session tuned to 433.920 MHz, opened and failed again: no frequency, path or account name in the queue\n");
        resetFake();
        th::TestWindow app;
        Rig rig("secrets");
        rig.start();
        cascade::core::AppConfig cfg = savedRadio();
        cfg.centerHz = 433.920e6;
        Access::restore(app, cfg);                 // opens, tuned to 433.920 MHz (the real engine writes its real log lines)
        CHECK(Access::deviceOpen(app));
        Access::pass(app);
        Access::selectGenerator(app);
        g_failures = 1;
        g_failText = "could not open " + std::string(kArgs) + " (the account is at " + cascade::core::DiagLog::instance().filePath() + ") tuned to 433.920 MHz";
        Access::restore(app, cfg);                 // fails, with the log ring holding the real session
        Access::pass(app);
        const std::string all = wholeQueue(rig.qdir());
        CHECK(!all.empty());
        std::string low = all;
        for (char& c : low) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); } }
        CHECK(low.find("433.9") == std::string::npos);
        CHECK(low.find("433,9") == std::string::npos);
        CHECK(low.find("433920000") == std::string::npos);
        CHECK(low.find("foxsdr_radio_reports_engine_") == std::string::npos);   // the scratch folder this run isolated itself in
        const char* const user = std::getenv("USERNAME");
        if (user != nullptr && std::string(user).size() >= 4) {
            std::string u = user;
            for (char& c : u) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); } }
            // (the account name is the machine's, so it is looked for in what the real engine queued, not assumed)
            CHECK(low.find("\\users\\" + u) == std::string::npos && low.find("/users/" + u) == std::string::npos);
        }
        keep(queued(rig.qdir()));
    }

    // --- THE FIRST SESSION (L7): sent about a minute in, never a launch, and it takes nothing off the ledgers the usage record carries ------------------------
    {
        std::printf("  the first-session record: a minute in, the health counts so far, and the ledgers untouched\n");
        resetFake();
        auto ledger = cascade::core::health::globalLedger();
        ledger->reset();
        ledger->arm("", cascade::core::newInstallId(), false);
        cascade::core::health::noteRadioOpen("rtlsdr");
        th::TestWindow app;
        Rig rig("first");
        {
            rr::Reporter::Options o;
            o.dir = (rig.dir / "radio-reports").string();
            o.endpoint = "http://127.0.0.1:9/";
            o.liveSend = false;
            o.identity.installId = kInstallId;
            o.identity.version = "0.99.109";
            o.identity.os = "Windows 10.0.22631";
            o.identity.arch = "x64";
            o.identity.launches = 1;   // the install's first session
            rr::global().configure(o);
        }
        Access::setLaunches(app, 1);
        const std::string ledgerBefore = ledger->encoded();
        Access::pass(app);
        CHECK(ofKind(queued(rig.qdir()), "first_session").empty());   // not yet: it is about a minute in
        Access::ageSession(app, 70);
        Access::pass(app);
        Access::pass(app);   // (once: the engine does not say it twice)
        const std::vector<json> firsts = ofKind(queued(rig.qdir()), "first_session");
        std::printf("    first-session look: %zu queued, guard refused %llu, journal queued %llu\n", firsts.size(), static_cast<unsigned long long>(rr::global().stats().guardRefused),
                    static_cast<unsigned long long>(rr::global().stats().journalQueued));
        CHECK(firsts.size() == 1);
        if (!firsts.empty()) {
            const json& b = firsts[0]["body"];
            CHECK(b["launches"] == 1 && b["trigger"] == "after-minute");
            CHECK(b["health"].get<std::string>().find("radio_open.rtlsdr=1") != std::string::npos);   // the health tokens counted so far
            CHECK(!b.contains("id") && !b.contains("window"));   // `window` is not a first-session column
        }
        CHECK(ledger->encoded() == ledgerBefore);   // nothing was settled: the usage record at the next start still carries every token
        keep(firsts);
    }

    quitInTheFirstMinuteTest();

    // --- RADIOS 2 TO 8 (the same function restores each of them) --------------------------------------------------------------------------------------
    {
        std::printf("  the restore of an added radio that fails is its own report\n");
        resetFake();
        g_failures = 1;
        g_failText = "no RTL-SDR with serial 00000001 is present";
        th::TestWindow app;
        Rig rig("extra");
        rig.start();
        Access::restoreExtra(app);
        const std::vector<json> fails = ofKind(queued(rig.qdir()), "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) {
            CHECK(fails[0]["body"]["trigger"] == "startup-restore" && fails[0]["body"]["reasonClass"] == "absent");
            CHECK(fails[0]["radioKey"] == "generic-rtl2832u:00000001");
        }
        keep(fails);
    }

    // --- THE CALL SITES THAT ARE NOT DRIVEN HERE are held structurally: each file that opens a radio files its failure --------------------------------
    {
        std::printf("  every place a radio open fails calls reportFailedOpen (a source scan, not a drive)\n");
        auto text = [](const char* rel) {
            std::ifstream in(std::string(CASCADE_SOURCE_ROOT) + "/src/engine/" + rel, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        };
        auto count = [](const std::string& hay, const std::string& needle) {
            int n = 0;
            for (std::size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + 1)) { ++n; }
            return n;
        };
        const std::string engine = text("engine.cpp");
        CHECK(count(engine, "reportFailedOpen(") >= 3);   // finishDeviceOpen (twice: the open the user moved on from, and the failure) and the start-up restore
        CHECK(count(text("engine_radio_saved.cpp"), "reportFailedOpen(") == 1);
        CHECK(count(text("engine_patch_radios.cpp"), "reportFailedOpen(") == 3);   // would not open, opened and would not start, and failed after the node was switched off or changed
        CHECK(count(text("engine_soundcard.cpp"), "reportFailedOpen(\"soundcard\"") == 1);
        // ...and each sits beside the anonymous count it must never replace
        CHECK(count(engine, "noteRadioFail(") >= 2 && count(text("engine_soundcard.cpp"), "noteRadioFail(") == 1);
    }

    phantomFoundTest();
    sdrPlayRadioIsNotUnboundTest();
    realWalkLeavesSdrPlayOutPin();
    networkRowNotReportedTest();
    journalMinuteRulesTest();
    runningSecondsResetAtBothOpensTest();
    usbControllerNumbersTest();
    firstWindowRateTest();
    slowDiskUnderTheEngineTest();

    // --- THE JOURNAL OF A RADIO THAT OPENS: found, open, settings, stream, close ---------------------------------------------------------------------
    journalOfAnOpenedRadioTest(everything);

    // --- THE THREE FAULTS OF THE JOURNAL FOUND IN THE 2026-12-07 FIELD DATA ----------------------------------------------------------------------------
    rateChangeInsideAWindowTest(everything);
    patchOpenJournalTest(everything);
    failureSentencesLeaveInEnglishTest(everything);

    silentRadioIsSaidOnScreenTest();

    // --- OPENED, NO SAMPLES (L3) -----------------------------------------------------------------------------------------------------------------------
    {
        std::printf("  a radio that opens and gives no samples: reported after 20 s; one that gives samples: nothing\n");
        resetFake();
        g_silent = true;
        th::TestWindow app;
        Rig rig("silent");
        rig.start();
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        Access::startReceiver(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        Access::pass(app);
        CHECK(ofKind(queued(rig.qdir()), "radio_stream").empty());   // not yet: it was only just opened
        Access::ageOpenRadio(app, 30.0);
        Access::pass(app);
        const std::vector<json> streams = ofKind(queued(rig.qdir()), "radio_stream");
        CHECK(streams.size() == 1);
        if (!streams.empty()) {
            CHECK(streams[0]["body"]["samplesPerSec"] == 0 && streams[0]["body"]["windowSec"] == 20);
            CHECK(streams[0]["body"]["expectedSps"] == 2400000);
        }
        keep(streams);
        // the same, with samples flowing: no event
        resetFake();
        g_silent = false;
        th::TestWindow app2;
        Rig rig2("flowing");
        rig2.start();
        Access::restore(app2, savedRadio());
        Access::startReceiver(app2);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        Access::pass(app2);
        Access::ageOpenRadio(app2, 30.0);
        Access::pass(app2);
        CHECK(ofKind(queued(rig2.qdir()), "radio_stream").empty());
    }

    // --- A SESSION THAT ENDED WITH NO RADIO OPENED (L1): what the scan listed, how many scans, how many opens failed ------------------------------------
    {
        std::printf("  a session that ends with no radio opened says so, with what the scan listed\n");
        resetFake();
        g_failures = 1;
        g_failText = "the radio is already in use by another program";
        th::TestWindow app;
        Rig rig("sessionend");
        rig.start();
        {
            rr::Reporter::Options o;
            o.dir = (rig.dir / "radio-reports").string();
            o.endpoint = "http://127.0.0.1:9/";
            o.liveSend = false;   // inspect the queue, do not send it
            o.identity.installId = kInstallId;
            o.identity.version = "0.99.109";
            o.identity.os = "Windows 10.0.22631";
            o.identity.arch = "x64";
            o.identity.launches = 4;
            rr::global().configure(o);
        }
        Access::scanBoth(app);
        Access::restore(app, savedRadio());   // fails busy
        CHECK(!Access::deviceOpen(app));
        Access::quit(app);
        const std::vector<json> ends = ofKind(queued(rig.qdir()), "session_end");
        CHECK(ends.size() == 1);
        if (!ends.empty()) {
            const json& b = ends[0]["body"];
            CHECK(b["opened"] == false && b["openFailures"] == 1 && b["scans"].get<long long>() >= 2);
            CHECK(b["listed"].size() == 1 && b["listed"][0] == "Generic RTL2832U");
            CHECK(ends[0]["radioKey"] == "");
            // must-fix lane E, issue 2: the Worker's own validator now knows the kind (it answered `unknown-kind` before), and takes this message
            const int endsRefused = validateWithWorker(ends);
            CHECK(endsRefused <= 0);   // 0 refused; -1 = node was not found (skipped)
        }
        // ...and a session that opened a radio does not
        resetFake();
        th::TestWindow app2;
        Access::restore(app2, savedRadio());
        CHECK(Access::deviceOpen(app2));
        Rig rig2("sessionend2");
        {
            rr::Reporter::Options o;
            o.dir = (rig2.dir / "radio-reports").string();
            o.endpoint = "http://127.0.0.1:9/";
            o.liveSend = false;
            o.identity.installId = kInstallId;
            o.identity.version = "0.99.109";
            o.identity.os = "x";
            o.identity.arch = "x64";
            rr::global().configure(o);
        }
        Access::pass(app2);
        Access::quit(app2);
        CHECK(ofKind(queued(rig2.qdir()), "session_end").empty());
    }

    // --- the usage record: the window, the update channel (L11a), the marker -----------------------------------------------------------------------------
    {
        std::printf("  the usage record says which window, the update channel, and nothing of a test\n");
        resetFake();
        th::TestWindow app;
        const json before = json::parse(Access::usageRecord(app));
        CHECK(!before.contains("window"));
        CHECK(before.contains("uch") && before["uch"] == "stable");    // the application DOES send the update channel (since 0.99.104)
        Access::noteWindow(app, "new");
        CHECK(json::parse(Access::usageRecord(app))["window"] == "new");
        Access::noteWindow(app, "legacy");
        CHECK(json::parse(Access::usageRecord(app))["window"] == "legacy");
        Access::noteWindow(app, "something else");
        CHECK(!json::parse(Access::usageRecord(app)).contains("window"));
    }

    // --- scan_none (L1): the two address rows are not radios that were found -------------------------------------------------------------------------
    {
        std::printf("  a scan that finds no radio counts scan_none; one that finds a radio does not\n");
        auto g = cascade::core::health::globalLedger();
        g->reset();
        g->arm("", cascade::core::newInstallId(), false);
        // THE REAL SCAN ALWAYS ADDS THE TWO ADDRESS ROWS (an ADALM-Pluto's and an rtl_tcp server's): a hook that lists them is the machine with no radio on it
        setNative({{"pluto", "ADALM-Pluto (network)", "uri=ip:192.168.2.1"}, {"rtltcp", "rtl_tcp server (network)", "rtltcp=127.0.0.1:1234"}});
        {
            th::TestWindow app;
            CHECK(Access::scanBoth(app));
            std::string tokens;
            for (const auto& kv : g->counts()) { tokens += kv.first + ";"; }
            std::printf("    health after an empty scan: %s\n", tokens.c_str());
            CHECK(g->counts().count("scan_none") == 1);
        }
        g->reset();
        g->arm("", cascade::core::newInstallId(), false);
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        {
            th::TestWindow app;
            CHECK(Access::scanBoth(app));
            CHECK(g->counts().count("scan_none") == 0);
        }
        setNative({});
    }

    // --- WHAT HAPPENS AFTER A RADIO OPENED (part 2): a refused setting, an unplug said once, the saved radio kind that names no device ------------------------
    {
        std::printf("  a refused setting and an unplug are said by the driver at the place it sees them; the engine's own close of the same ending is not a second\n");
        resetFake();
        th::TestWindow app;
        Rig rig("after-open");
        rig.start();
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        Access::startReceiver(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        rr::noteControlRefused(g_lastFake, "rtlsdr", rr::Control::Gain, "the tuner refused that gain");
        g_unplug = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        Access::pass(app);
        Access::quit(app);
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> refusals = ofKind(q, "radio_settings");
        int gain = 0;
        for (const json& m : refusals) { if (m["body"].value("refused", std::string()) == "gain") { ++gain; CHECK(m["radioKey"] == "generic-rtl2832u:00000001"); } }
        CHECK(gain == 1);
        const std::vector<json> closes = ofKind(q, "radio_close");
        CHECK(closes.size() == 1);   // the driver's, once: the engine's close at quit is not a second one
        if (!closes.empty()) { CHECK(closes[0]["body"]["cause"] == "unplugged"); }
        keep(q);
    }
    {
        std::printf("  a saved radio kind that names no device is an open that failed, not a silent generator\n");
        resetFake();
        th::TestWindow app;
        Rig rig("nodevice");
        rig.start();
        cascade::core::AppConfig cfg = savedRadio();
        cfg.nativeArgs.clear();
        Access::restore(app, cfg);
        CHECK(!Access::deviceOpen(app));
        const std::vector<json> fails = ofKind(queued(rig.qdir()), "radio_fail");
        CHECK(fails.size() == 1);
        if (!fails.empty()) {
            CHECK(fails[0]["body"]["trigger"] == "startup-restore");
            CHECK(std::string(fails[0]["body"]["reason"]).find("not which one") != std::string::npos);
            CHECK(fails[0]["body"]["reasonClass"] == "absent");   // a real class, not "other" (hw-findings item 4)
        }
        keep(fails);
    }

    // --- MUSTFIX-B: a refusal the driver did not say is said by the engine, once; one the driver said is not said again; a network-style fault is one close -----------
    for (const bool driverSays : {false, true}) {
        std::printf("  a refused antenna and a refused tune are said once whether the driver said them (%s) or not\n", driverSays ? "driver says" : "driver silent");
        resetFake();
        g_driverSaysRefusals = driverSays;
        if (driverSays) { std::this_thread::sleep_for(std::chrono::milliseconds(5500)); }   // the helper folds a repeated refusal of one radio and control for five seconds
        th::TestWindow app;
        Rig rig("refusals");
        rig.start();
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        Access::command(app, FOXAPI_OP_SET_ANTENNA, "Z");
        g_refuseTune = true;
        Access::retune(app, 5.0e6);   // below the radio's published range: a refusal that is a fact about the radio (an in-range one is a busy driver and is not filed)
        g_refuseTune = false;
        Access::quit(app);
        const std::vector<json> q = queued(rig.qdir());
        int antenna = 0, freq = 0;
        for (const json& m : ofKind(q, "radio_settings")) {
            if (m["body"].value("refused", std::string()) == "antenna") { ++antenna; }
            const std::string reason = m["body"].value("reason", std::string());
            if (reason.find("frequency") != std::string::npos) { ++freq; }
        }
        CHECK(antenna == 1);
        CHECK(freq == 1);
        const std::string whole = wholeQueue(rig.qdir());
        CHECK(whole.find("5000000") == std::string::npos);   // the tuned frequency is in no event
        keep(q);
    }
    {
        std::printf("  a network-style fault (the pipeline's latch, no driver helper) is one radio_close with a cause\n");
        resetFake();
        th::TestWindow app;
        Rig rig("netfault");
        rig.start();
        Access::restore(app, savedRadio());
        CHECK(Access::deviceOpen(app));
        Access::startReceiver(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        g_netFault = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        Access::pass(app);
        Access::pass(app);
        // A2 (field data 2026-11-19: 38 radio_stream events after a radio's close, one install): a radio that faulted is over, and its minutes stop. The
        // slot stays open until the pass sees the radio leave (or the quit), but the windows that follow a fault say nothing about a radio that is gone.
        Access::ageOpenRadio(app, 60.0);
        Access::minute(app, 0, 0);
        Access::ageOpenRadio(app, 60.0);
        Access::minute(app, 0, 0);
        Access::pass(app);
        g_netFault = false;
        Access::quit(app);
        CHECK(ofKind(queued(rig.qdir()), "radio_stream").empty());
        const std::vector<json> closes = ofKind(queued(rig.qdir()), "radio_close");
        CHECK(closes.size() == 1);
        if (!closes.empty()) { CHECK(closes[0]["body"]["cause"] == "fault"); }
    }

    // --- MUSTFIX-B, the route fallback: the NATIVE failure, with its sentence, is filed as a radio_fail even though SoapySDR then opened the radio -----------------
    for (const bool saved : {true, false}) {
        std::printf("  the native open that failed and was served by SoapySDR is a radio_fail of its own (%s)\n", saved ? "saved radio at start-up" : "the user's pick");
        resetFake();
        g_failures = 1;
        g_failText = "this dongle's tuner is not one this driver supports yet";
        th::TestWindow app;
        Rig rig("fallback");
        rig.start(/*usageOn=*/true);   // the failure report needs Usage reporting ON (owner's decision of 2026-11-24 reversed "reaches the owner with it off too")
        cascade::core::AppConfig cfg;
        cfg.sourceKind = "soapy";
        cfg.soapyArgs = "driver=rtlsdr, serial=00000001";
        cfg.sampleRateHz = 2.4e6;
        cfg.centerHz = 100.0e6;
        cfg.volume = 0.0f;   // a test run makes no sound
        if (saved) {
            Access::restore(app, cfg);
            CHECK(Access::deviceOpen(app));
        } else {
            // the user picks the SoapySDR row of a dongle the application drives natively: the open prefers native, the native driver refuses its tuner, SoapySDR serves it
            g_soapyList = {{"RTL-SDR", "driver=rtlsdr, serial=00000001"}};
            CHECK(Access::scanBoth(app));
            g_failures = 1;
            // asked for by name: while FoxSDR's own row of the same dongle is listed, the SoapySDR row of it is not one of the numbered rows
            CHECK(Access::selectById(app, "soapy:driver=rtlsdr, serial=00000001"));
            CHECK(Access::settle(app));
            g_soapyList.clear();
        }
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> fails = ofKind(q, "radio_fail");
        int tuner = 0;
        for (const json& m : fails) { if (std::string(m["body"].value("reason", std::string())).find("tuner is not one this driver supports") != std::string::npos && m["body"]["driver"] == "rtlsdr") { ++tuner; } }
        CHECK(tuner == 1);
        keep(fails);
    }

    // --- A RADIO OPEN WHEN USAGE REPORTING IS SWITCHED ON (0.99.115, brief 83, review 4 D2 and U3) --------------------------------------------------------
    {
        std::printf("  a radio already open at the ON edge is adopted by the pass: it gets a close line, and the minute it was found in is not counted (no OFF-period drops in the first stream window)\n");
        resetFake();
        th::TestWindow app;
        Rig rig("adopt-on");
        rig.start(/*usageOn=*/false);                  // Usage reporting OFF
        Access::clock(app, 0.0);
        Access::restore(app, savedRadio());            // the saved radio opens with the switch OFF: nothing is journalled
        CHECK(Access::deviceOpen(app));
        CHECK(!Access::slotOpen(app));
        Access::consent(app, 1);                       // ON, with the radio streaming (and dropping, in the minute that is running)
        Access::pass(app);                             // the pass finds it open and adopts it
        CHECK(Access::slotOpen(app));
        CHECK(Access::slotOpenAdopted(app));
        Access::minuteBegan(app, 480000, 5000, 50.0);  // the DSP minute that closes now began 50 s ago: before the radio was known - the figures hold what the OFF period lost
        CHECK(Access::accDropped(app) == 0);           // not summed
        CHECK(Access::accRead(app) == 0);
        Access::minuteBegan(app, 100000, 7, 0.0);      // the next minute began after the adoption: the first one counted
        CHECK(Access::accDropped(app) == 7);
        CHECK(Access::accRead(app) == 100000);
        Access::quit(app);
        const std::vector<json> q = queued(rig.qdir());
        const std::vector<json> closes = ofKind(q, "radio_close");
        CHECK(closes.size() == 1);                     // a radio open at the ON edge does get a close line, through the adoption (the old comment and test U3 said it never did)
        if (!closes.empty()) { CHECK(closes[0]["body"]["cause"] == "quit"); }
    }

    unchosenRateScenarios(everything);
    settingFromScenarios(everything);
    // THE SAME AGAIN WITH THE RADIO'S WORKER SLOWER THAN THE INLINE WAIT (a busy PC, a slow USB radio): each report is filed on a LATER pass, and must still
    // be there with the same word, which the radio's lane carries across (RadioOpLane::Op::context). Break-it: drop that carry, or Access::lanesIdle.
    slowSettingFromScenarios(everything);
    sleepAndReplugScenarios(everything);
    hackRfProScenarios(everything);

    // --- the Worker's own validator over every message the engine made ---------------------------------------------------------------------------------
    {
        const int refused = validateWithWorker(everything);
        if (refused < 0) {
            std::printf("SKIPPED: node was not found, so the Worker's validator did not see the %zu messages the engine made\n", everything.size());
        } else {
            std::printf("the Worker's validator saw %zu messages the engine made: %d refused\n", everything.size(), refused);
            CHECK(everything.size() >= 8);
            CHECK(refused == 0);
        }
    }

    return testSummary("test_radio_reports_engine");
}
