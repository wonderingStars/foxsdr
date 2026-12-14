// test_native_drop_reopen - A USB RADIO THAT DROPPED OFF THE BUS IS OPENED AGAIN WHEN IT COMES BACK.
//
// A native USB radio whose transport faulted (the driver latched deviceDead) used to stay dead until the person picked it again, even
// when Windows listed it again a few seconds later. The engine now opens it again, once for each return, with the settings it had,
// and no more often than the rules below allow (core/usb_drop_reopen.hpp).
//
// The engine is the real one, headless; the radio is a stand-in handed to it through the test hooks (the bus, the arrival and the
// clock are the test's). No USB device is touched, nothing is sent anywhere (the report transport is a stand-in), nothing sounds.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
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

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/radio_events.hpp"
#include "core/radio_report.hpp"
#include "core/radio_reporter.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "pass_seam.hpp"
#include "source/device_source.hpp"
#include "test_check.hpp"

namespace rr = cascade::core::radioreport;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

const std::string kArgs = "serial=MR100001";
const std::string kArgs2 = "serial=MR100002";

// The three sentences the person can be told, in English (the catalogues are test_i18n's).
const char* const kReopened = "The radio dropped off USB and has been reopened.";
const char* const kKeepsDropping = "The radio keeps dropping off USB.";
const char* const kNotReopened = "The radio dropped off USB and could not be reopened.";
// ...and for a radio that STOPPED SENDING SAMPLES and is still on the bus (0.99.120, lane SH1): no USB arrival will ever come for it.
const char* const kStalledReopened = "The radio stopped sending samples and has been reopened.";
const char* const kStalledKeepsStopping = "The radio keeps stopping.";
const char* const kStalledNotReopened = "The radio stopped sending samples and could not be reopened.";

// --- the stand-in radio ----------------------------------------------------------------------------------------------------------
struct Seen {   // what the last radio opened for these args was set to
    double rate = 0.0;
    double centre = 0.0;
    double gain = -1.0;
    std::string antenna;
};
std::mutex g_mu;
std::map<std::string, std::shared_ptr<std::atomic<bool>>> g_dead;   // the open radio's "my transport is gone", per args
std::map<std::string, Seen> g_seen;
std::atomic<int> g_opens{0};
std::atomic<int> g_failures{0};
// What a dead stand-in says it was doing (DeviceSource::faultedWhile): the two places the RTL-SDR driver's own recovery ends by default.
std::mutex g_whileMu;
std::string g_faultedWhile = "reading samples";

class FakeRadio final : public cascade::source::DeviceSource {
public:
    explicit FakeRadio(std::string kind) : kind_(std::move(kind)) {}
    bool start() override { abort_ = false; return true; }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override { rate_ = hz; note(); return true; }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override { centre_ = hz; note(); return true; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (abort_ || deviceDead()) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override { return "Fake radio"; }
    const char* lastError() const override { return deviceDead() ? "a bulk read failed (Windows error 31)" : error_.c_str(); }
    const char* driverKey() const override { return kind_.c_str(); }
    bool open(const std::string& args) override {
        ++g_opens;
        if (g_failures.load() > 0) {
            --g_failures;
            error_ = "the radio did not answer";
            return false;
        }
        args_ = args;
        open_ = true;
        std::lock_guard<std::mutex> lk(g_mu);
        dead_ = std::make_shared<std::atomic<bool>>(false);
        g_dead[args_] = dead_;
        g_seen[args_] = Seen{rate_, centre_, gain_, antenna_};
        return true;
    }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {{"LNA", 0.0, 40.0, 1.0}}; }
    bool setGainDb(const std::string&, double db) override { gain_ = db; note(); return true; }
    double gainDb(const std::string&) const override { return gain_; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {"A", "B"}; }
    bool setAntenna(const std::string& a) override { antenna_ = a; note(); return true; }
    std::string antenna() const override { return antenna_; }
    std::vector<double> supportedSampleRatesHz() const override { return {2.0e6, 3.0e6}; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return dead_ && dead_->load(); }
    bool faulted() const override { return deviceDead(); }
    std::string faultedWhile() const override {
        std::lock_guard<std::mutex> lk(g_whileMu);
        return deviceDead() ? g_faultedWhile : std::string();
    }

private:
    void note() {
        if (!open_) { return; }
        std::lock_guard<std::mutex> lk(g_mu);
        g_seen[args_] = Seen{rate_, centre_, gain_, antenna_};
    }
    const std::string kind_;
    std::atomic<bool> abort_{true};
    double rate_ = 2.0e6;
    double centre_ = 100.0e6;
    double gain_ = 20.0;
    std::string antenna_ = "A";
    std::string args_;
    std::string error_;
    std::shared_ptr<std::atomic<bool>> dead_;
    bool open_ = false;
};

// The kind of radio the bus lists and the saved settings name: Mirics unless a case says otherwise (the stalled-radio cases run one case on each of the others).
std::string g_kind = "mirisdr";

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    if (kind != "mirisdr" && kind != "rtlsdr" && kind != "hackrf" && kind != "airspyhf" && kind != "rx888") { return nullptr; }
    return std::make_unique<FakeRadio>(kind);
}

std::mutex g_busMutex;
std::vector<cascade::source::NativeDeviceInfo> g_bus;
std::vector<cascade::source::NativeDeviceInfo> fakeScan() {
    std::lock_guard<std::mutex> lk(g_busMutex);
    return g_bus;
}
std::vector<cascade::source::SoapyDeviceInfo> fakeSoapy() { return {}; }
void setBus(const std::vector<std::string>& args) {
    std::lock_guard<std::mutex> lk(g_busMutex);
    g_bus.clear();
    for (const std::string& a : args) { g_bus.push_back({g_kind, "Stand-in radio", a}); }
}
// The transport of the open radio with these args fails, as one failed read that nothing could clear does.
void drop(const std::string& args) {
    std::lock_guard<std::mutex> lk(g_mu);
    const auto it = g_dead.find(args);
    CHECK(it != g_dead.end());
    if (it != g_dead.end()) { it->second->store(true); }
}
Seen seen(const std::string& args) {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_seen[args];
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// The reports this run would send, kept on disk and read back.
struct Rig {
    fs::path dir;
    explicit Rig(const char* tag) {
        dir = fs::temp_directory_path() / (std::string("ndr-") + tag + "-" + rr::randomHex(8));
        fs::create_directories(dir);
        rr::Reporter::Options o;
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = true;
        o.transport = [](const std::string&, const std::string&) { return rr::PostResult{false, 0, 0, "stand-in: kept"}; };
        o.identity.installId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
        o.identity.version = "0.99.119";
        o.identity.os = "Windows 10.0.22631";
        o.identity.arch = "x64";
        o.identity.channel = "installer";
        o.identity.updateChannel = "stable";
        o.identity.launches = 4;
        rr::global().configure(o);
    }
    ~Rig() {
        rr::global().configure(rr::Reporter::Options{});
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    // every queued message, as text
    std::vector<std::string> queued() const {
        (void)rr::global().waitDiskIdleForTest(5000);
        std::vector<std::string> out;
        for (const std::string& f : rr::readQueueFiles((dir / "radio-reports").string())) {
            std::size_t at = 0;
            while (at < f.size()) {
                std::size_t end = f.find('\n', at);
                if (end == std::string::npos) { end = f.size(); }
                const json m = json::parse(f.substr(at, end - at), nullptr, false);
                if (m.is_object() && m.contains("kind")) { out.push_back(m.dump(-1, ' ', false, json::error_handler_t::replace)); }
                if (m.is_object() && m.contains("msg")) { out.push_back(m["msg"].dump(-1, ' ', false, json::error_handler_t::replace)); }
                at = end + 1;
            }
        }
        return out;
    }
    int count(const std::string& kind, const std::string& key, const std::string& value) const {
        int n = 0;
        for (const std::string& s : queued()) {
            const json m = json::parse(s, nullptr, false);
            if (!m.is_object() || m.value("kind", std::string()) != kind) { continue; }
            if (key.empty() || (m.contains("body") && m["body"].value(key, std::string()) == value)) { ++n; }
        }
        return n;
    }
};

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    using E = cascade::engine::Engine;
    static void installHooks() {
        E::testHooks_.makeDevice = &makeFake;
        E::testHooks_.nativeScan = &fakeScan;
        E::testHooks_.soapyScan = &fakeSoapy;
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& c) { passseam::on(th::engine(a), [&] { th::applyConfig(a, c); }); }
    // Radio 2, opened and playing, as the RADIOS page's Add does it.
    static void addRadio(AppWindow& a, const std::string& args) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            const auto q = cascade::core::cmd::makeText(FOXAPI_OP_RADIO_ADD, "mirisdr:" + args, 2, 1);
            (void)th::engine(a).applyCommand(q.c, q.longText);
        });
    }
    static void clock(AppWindow& a, double t, std::size_t slot = 0) {
        passseam::on(th::engine(a), [&] { if (th::engine(a).receivers_[slot]) { th::engine(a).receivers_[slot]->savedRadioRetryClockS_ = t; } });
    }
    static bool pending(AppWindow& a, std::size_t slot) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[slot] && th::engine(a).receivers_[slot]->deviceOpenPending_; });
    }
    // One pass of the radio polls (radio 1's, then the added radios'), and any open it started carried to its end.
    static void pass(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).pollSavedRadioRetry();
            th::engine(a).pumpExtraReceivers();
        });
        const auto t0 = std::chrono::steady_clock::now();
        while ((pending(a, 0) || pending(a, 1)) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            passseam::custom(th::engine(a), [&] {
                th::engine(a).pollSourceAsync();
                th::engine(a).pumpExtraReceivers();
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    static void usbArrives(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).hotplugArr_.store(1);
            th::engine(a).hotplugSettled_.store(true);
            th::engine(a).pumpHotplug();
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).soapyScanPending_; }) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(90)) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    static bool deviceOpen(AppWindow& a, std::size_t slot = 0) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[slot] && th::engine(a).receivers_[slot]->device_ != nullptr; });
    }
    static bool deviceAlive(AppWindow& a, std::size_t slot = 0) {
        return passseam::read<bool>(th::engine(a), [&] {
            const auto& r = th::engine(a).receivers_[slot];
            return r && r->device_ != nullptr && !r->device_->deviceDead();
        });
    }
    static bool running(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.running() && !th::engine(a).rx().pipeline_.faulted(); }); }
    static bool faulted(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).rx().pipeline_.faulted(); }); }
    static void startReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startReceiver(); }); }
    static void stopReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("the person"); }); }
    static std::string notice(AppWindow& a, std::size_t slot = 0) {
        return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).receivers_[slot] ? th::engine(a).receivers_[slot]->sourceError_ : std::string(); });
    }
    static void selectGenerator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }
    static void pickRadio(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase); });
        pass(a);
    }
    // what the person would set while listening
    // The walk that a USB arrival or removal sets off (pumpHotplug): the engine lists what the bus has now.
    static void rescan(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); }); }
    static void settle(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            auto& e = th::engine(a);
            (void)e.rx().device_->setGainDb("LNA", 33.0);
            if (!e.rx().deviceGainsDb_.empty()) { e.rx().deviceGainsDb_[0] = 33.0f; }
            (void)e.rx().device_->setAntenna("B");
            e.rx().deviceAntenna_ = "B";
        });
    }
    static void holdPatch(AppWindow& a, bool on) { passseam::on(th::engine(a), [&] { th::engine(a).patchRunning_ = on; }); }
    static void holdAirband(AppWindow& a, bool on) { passseam::on(th::engine(a), [&] { th::engine(a).airbandListening_ = on; }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

cascade::core::AppConfig saved() {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = g_kind;
    cfg.nativeArgs = kArgs;
    cfg.sampleRateHz = 3.0e6;
    cfg.centerHz = 127.5e6;
    cfg.volume = 0.0f;   // a test run makes no sound
    return cfg;
}

void reset(const std::vector<std::string>& bus = {kArgs}, const char* kind = "mirisdr") {
    g_kind = kind;
    {
        std::lock_guard<std::mutex> lk(g_whileMu);
        g_faultedWhile = "reading samples";
    }
    g_opens = 0;
    g_failures = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_dead.clear();
        g_seen.clear();
    }
    cascade::core::DiagLog::instance().resetForTest();
    setBus(bus);
}

// A window with the radio open and playing, the clock at `t`.
void playing(cascade::gui::AppWindow& app, double t = 1000.0) {
    Access::clock(app, t);
    Access::restore(app, saved());
    CHECK(Access::deviceAlive(app));
    Access::startReceiver(app);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
}

// The radio drops off the bus (its transport fails and the list loses it), and the engine has had a pass to see it.
void dropsOff(cascade::gui::AppWindow& app) {
    drop(kArgs);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    setBus({});
    Access::pass(app);
}

// A STALL (0.99.120, lane SH1): the driver gave up on the stream (three restarts, or a restart's first transfer refused) and latched the radio dead, and the radio
// is STILL ON THE BUS: the list keeps it and Windows raises nothing, because nothing came or went. The engine has had a pass to see it.
void stalls(cascade::gui::AppWindow& app) {
    drop(kArgs);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    Access::pass(app);
}

// ...and comes back: Windows says something arrived, the walk lists it, and the engine has its pass.
void comesBack(cascade::gui::AppWindow& app) {
    setBus({kArgs});
    Access::usbArrives(app);
    Access::pass(app);
}

bool has(const std::string& text, const char* part) { return text.find(part) != std::string::npos; }

// NOTHING NEW IS SENT: every message this run queued is put to the validator the deployed Worker runs (telemetry-worker/radio-reports.js), which
// refuses a kind, a field or a word it does not know. -1 where there is no node to run it with.
int refusedByTheWorker(const Rig& rig) {
    const std::string node = CASCADE_NODE_PATH;
    if (node.empty()) { return -1; }
    const std::vector<std::string> msgs = rig.queued();
    const fs::path in = rig.dir / "in.jsonl";
    const fs::path out = rig.dir / "out.txt";
    {
        std::ofstream f(in, std::ios::binary);
        for (const std::string& m : msgs) { f << m << "\n"; }
    }
    const std::string script = std::string(CASCADE_SOURCE_ROOT) + "/tests/radio_reports_validate.mjs";
    std::string cmd = "\"" + node + "\" \"" + script + "\" \"" + in.string() + "\" > \"" + out.string() + "\"";
#if defined(_WIN32)
    cmd = "\"" + cmd + "\"";   // cmd.exe strips one outer pair
#endif
    const int rc = std::system(cmd.c_str());
    std::ifstream r(out);
    std::string line;
    int refused = 0;
    std::size_t n = 0;
    while (std::getline(r, line)) {
        ++n;
        if (line.rfind("OK ", 0) != 0) { ++refused; }
        std::printf("    the Worker's validator: %s\n", line.c_str());
    }
    std::printf("    the Worker's validator: %zu messages, %d refused\n", n, refused);
    if (rc != 0 || n != msgs.size() || n == 0) { return 1000; }
    return refused;
}

#if defined(_MSC_VER)
#define MR1_NOINLINE __declspec(noinline)
#else
#define MR1_NOINLINE __attribute__((noinline))
#endif

MR1_NOINLINE void reopenedOnceWithItsSettings() {
    std::printf("  dropped and back: opened once, with its frequency, rate, gain and antenna, playing, and said\n");
    reset();
    th::TestWindow app;
    Rig rig("once");
    playing(app);
    Access::settle(app);
    dropsOff(app);
    CHECK(g_opens == 1);   // nothing is opened while it is not there
    comesBack(app);
    CHECK(g_opens == 2);
    CHECK(Access::deviceAlive(app));
    CHECK(Access::running(app));
    const Seen s = seen(kArgs);
    CHECK(std::fabs(s.rate - 3.0e6) < 1.0);
    CHECK(std::fabs(s.centre - 127.5e6) < 1000.0);
    CHECK(std::fabs(s.gain - 33.0) < 0.5);
    CHECK(s.antenna == "B");
    CHECK(Access::notice(app) == kReopened);
    Access::usbArrives(app);   // something else arrives: nothing more
    Access::pass(app);
    CHECK(g_opens == 2);
    CHECK(rig.count("radio_open", "trigger", "auto-reopen") >= 1);
    CHECK(refusedByTheWorker(rig) <= 0);
}

MR1_NOINLINE void aStoppedReceiverStaysStopped() {
    std::printf("  a receiver that was stopped stays stopped\n");
    reset();
    th::TestWindow app;
    Access::clock(app, 1000.0);
    Access::restore(app, saved());
    CHECK(Access::deviceAlive(app));
    dropsOff(app);   // (never started: no source thread, so only the driver says it is dead)
    comesBack(app);
    CHECK(g_opens == 2);
    CHECK(Access::deviceAlive(app));
    CHECK(!Access::running(app));
}

MR1_NOINLINE void notListedMeansNotOpened() {
    std::printf("  another device arrives while the radio is not listed: nothing; no arrival: nothing\n");
    reset();
    th::TestWindow app;
    playing(app);
    dropsOff(app);
    Access::usbArrives(app);
    Access::pass(app);
    CHECK(g_opens == 1);
    setBus({kArgs2});
    Access::usbArrives(app);
    Access::pass(app);
    CHECK(g_opens == 1);
    comesBack(app);
    CHECK(g_opens == 2);
}

MR1_NOINLINE void thePersonsChoiceEndsTheWait() {
    std::printf("  the person chose another source, or the radio again themselves: nothing is opened for them later\n");
    {
        reset();
        th::TestWindow app;
        playing(app);
        dropsOff(app);
        Access::selectGenerator(app);
        comesBack(app);
        CHECK(g_opens == 1);
        CHECK(!Access::deviceOpen(app));
    }
    {
        reset();
        th::TestWindow app;
        playing(app);
        dropsOff(app);
        setBus({kArgs});
        Access::rescan(app);   // (the person plugs it back in: the walk lists it)
        Access::pickRadio(app);
        CHECK(g_opens == 2);
        Access::usbArrives(app);
        Access::pass(app);
        CHECK(g_opens == 2);
        CHECK(Access::notice(app) != kReopened);
    }
}

MR1_NOINLINE void heldWhileOthersHaveTheRadios() {
    std::printf("  a running Patch or the Airband monitor holds the radios: waited out\n");
    for (int which = 0; which < 2; ++which) {
        reset();
        th::TestWindow app;
        playing(app);
        dropsOff(app);
        if (which == 0) { Access::holdPatch(app, true); } else { Access::holdAirband(app, true); }
        comesBack(app);
        CHECK(g_opens == 1);
        if (which == 0) { Access::holdPatch(app, false); } else { Access::holdAirband(app, false); }
        Access::pass(app);
        CHECK(g_opens == 2);
    }
}

MR1_NOINLINE void holdOffAndCap() {
    std::printf("  a radio that keeps dropping: a minute between reopens, three in ten minutes, then it stays closed and says so\n");
    reset();
    th::TestWindow app;
    playing(app, 1000.0);
    dropsOff(app);
    comesBack(app);
    CHECK(g_opens == 2);   // the first: at once
    Access::clock(app, 1005.0);
    dropsOff(app);
    comesBack(app);
    CHECK(g_opens == 2);   // five seconds later: held off
    Access::clock(app, 1059.0);
    Access::pass(app);
    CHECK(g_opens == 2);
    Access::clock(app, 1061.0);
    Access::pass(app);
    CHECK(g_opens == 3);   // the minute is over: the second
    Access::clock(app, 1130.0);
    dropsOff(app);
    comesBack(app);
    CHECK(g_opens == 4);   // the third
    Access::clock(app, 1200.0);
    dropsOff(app);
    CHECK(has(Access::notice(app), kKeepsDropping));
    CHECK(has(Access::notice(app), "another USB port"));
    CHECK(has(Access::notice(app), "shorter cable"));
    CHECK(has(Access::notice(app), "powered hub"));
    comesBack(app);
    Access::clock(app, 1500.0);
    Access::usbArrives(app);
    Access::pass(app);
    CHECK(g_opens == 4);   // the fourth is not made, now or later
    CHECK(has(Access::notice(app), kKeepsDropping));
    // the person chooses it again: a fresh start
    Access::pickRadio(app);
    CHECK(g_opens == 5);
    CHECK(Access::deviceAlive(app));
    Access::clock(app, 1510.0);
    dropsOff(app);
    comesBack(app);
    CHECK(g_opens == 6);
}

MR1_NOINLINE void theCapForgets() {
    std::printf("  three drops spread over more than ten minutes do not add up\n");
    reset();
    th::TestWindow app;
    playing(app, 1000.0);
    int opens = 1;
    for (double t : {1000.0, 1250.0, 1500.0, 1750.0, 2000.0}) {
        Access::clock(app, t);
        dropsOff(app);
        comesBack(app);
        ++opens;
        CHECK(g_opens == opens);
    }
}

MR1_NOINLINE void aFailedReopenSaysSoAndWaitsForTheNextReturn() {
    std::printf("  the reopen fails: said without asking for a restart, and the next return gets one more\n");
    reset();
    th::TestWindow app;
    Rig rig("fail");
    playing(app, 1000.0);
    Access::settle(app);
    dropsOff(app);
    g_failures = 1;
    comesBack(app);
    CHECK(g_opens == 2);
    CHECK(!Access::deviceOpen(app));
    CHECK(has(Access::notice(app), kNotReopened));
    CHECK(!has(Access::notice(app), "restart FoxSDR"));
    Access::pass(app);
    CHECK(g_opens == 2);   // no retry without a return
    Access::clock(app, 1100.0);
    comesBack(app);
    CHECK(g_opens == 3);
    CHECK(Access::deviceAlive(app));
    CHECK(Access::running(app));
    const Seen s = seen(kArgs);
    CHECK(std::fabs(s.rate - 3.0e6) < 1.0);
    CHECK(std::fabs(s.centre - 127.5e6) < 1000.0);
    CHECK(std::fabs(s.gain - 33.0) < 0.5);
    CHECK(s.antenna == "B");
    CHECK(Access::notice(app) == kReopened);
}

MR1_NOINLINE void anAddedRadioIsTreatedTheSame() {
    std::printf("  radio 2: dropped and back, opened again; radio 1 is not touched\n");
    reset({kArgs, kArgs2});
    th::TestWindow app;
    playing(app);
    Access::addRadio(app, kArgs2);
    Access::pass(app);
    CHECK(Access::deviceAlive(app, 1));
    const int before = g_opens.load();
    Access::clock(app, 1000.0, 1);
    drop(kArgs2);
    setBus({kArgs});
    Access::pass(app);
    setBus({kArgs, kArgs2});
    Access::usbArrives(app);
    Access::pass(app);
    CHECK(g_opens == before + 1);
    CHECK(Access::deviceAlive(app, 1));
    CHECK(Access::deviceAlive(app, 0));
    CHECK(Access::notice(app, 1) == kReopened);
    CHECK(Access::notice(app, 0).empty());
}

// --- A STALLED RADIO THAT IS STILL ON THE BUS (0.99.120, lane SH1) -------------------------------------------------------------------------------------------
// The journal of 0.99.115-0.99.118: HackRF (and the others) whose stream stopped and whose restarts failed were latched dead and stayed so until the person
// pulled the plug, although the radio never left the bus. The engine opened a dead radio again only on a USB arrival, and none comes. Now it looks once at the
// bus: a radio that is still listed is opened again at once, under the same rules (a minute between two, three in ten minutes).

MR1_NOINLINE void aStalledRadioStillOnTheBusIsReopened(const char* kind) {
    std::printf("  stalled, still on the bus (%s): opened again with no arrival, once, with what the person had set, playing, and said\n", kind);
    reset({kArgs}, kind);
    th::TestWindow app;
    Rig rig("stall");
    playing(app);
    Access::settle(app);
    stalls(app);
    CHECK(g_opens == 2);
    CHECK(Access::deviceAlive(app));
    CHECK(Access::running(app));
    const Seen s = seen(kArgs);
    CHECK(std::fabs(s.rate - 3.0e6) < 1.0);
    CHECK(std::fabs(s.centre - 127.5e6) < 1000.0);
    CHECK(std::fabs(s.gain - 33.0) < 0.5);
    CHECK(s.antenna == "B");
    CHECK(Access::notice(app) == kStalledReopened);
    Access::pass(app);
    Access::pass(app);
    CHECK(g_opens == 2);   // nothing more: no loop
    CHECK(rig.count("radio_open", "trigger", "auto-reopen") >= 1);
    CHECK(refusedByTheWorker(rig) <= 0);
}

// UB1, 0.99.121. The RTL-SDR driver reopens a radio itself first; when its recovery ENDED on the stream (it latched the radio dead while "reading samples" or "starting
// the stream") and the radio is still listed, nothing will ever arrive for it: 30 rows of "reopening it did not help" and "keeps dropping" in the journal of 0.99.119
// and 0.99.120 stayed dead until the person pulled the plug.
MR1_NOINLINE void anRtlSdrWhoseOwnRecoveryEndedIsReopenedWhileListed() {
    std::printf("  an RTL-SDR whose driver gave up on the stream and that is still on the bus: opened again once, with no arrival, and said\n");
    for (const char* doing : {"reading samples", "starting the stream"}) {
        reset({kArgs}, "rtlsdr");
        {
            std::lock_guard<std::mutex> lk(g_whileMu);
            g_faultedWhile = doing;
        }
        th::TestWindow app;
        playing(app);
        stalls(app);
        CHECK(g_opens == 2);
        CHECK(Access::deviceAlive(app));
        CHECK(Access::notice(app) == kStalledReopened);
        Access::pass(app);
        Access::pass(app);
        CHECK(g_opens == 2);   // no loop
    }
}

MR1_NOINLINE void anRtlSdrCondemnedOrStoppedIsLeftAlone() {
    std::printf("  an RTL-SDR dead for another reason (reader thread abandoned, a stop while reconnecting): not opened again by the engine\n");
    for (const char* doing : {"stopping the reader thread", "reconnecting the radio"}) {
        reset({kArgs}, "rtlsdr");
        {
            std::lock_guard<std::mutex> lk(g_whileMu);
            g_faultedWhile = doing;
        }
        th::TestWindow app;
        playing(app);
        stalls(app);
        Access::pass(app);
        CHECK(g_opens == 1);
        CHECK(!Access::deviceAlive(app));
    }
}

MR1_NOINLINE void anRtlSdrThatLeftTheBusWaitsForItsReturn() {
    std::printf("  an RTL-SDR whose driver gave up and that is gone from the bus: nothing until it is listed again, then the old sentence\n");
    reset({kArgs}, "rtlsdr");
    th::TestWindow app;
    playing(app);
    dropsOff(app);
    Access::pass(app);
    CHECK(g_opens == 1);
    comesBack(app);
    CHECK(g_opens == 2);
    CHECK(Access::notice(app) == kReopened);
}

MR1_NOINLINE void anRtlSdrThatKeepsGivingUpIsReopenedThreeTimesAndTold() {
    std::printf("  an RTL-SDR that keeps giving up while listed: three reopens in ten minutes, then it stays closed and says what to try\n");
    reset({kArgs}, "rtlsdr");
    th::TestWindow app;
    playing(app, 1000.0);
    stalls(app);
    CHECK(g_opens == 2);
    Access::clock(app, 1061.0);
    stalls(app);
    CHECK(g_opens == 3);
    Access::clock(app, 1130.0);
    stalls(app);
    CHECK(g_opens == 4);
    Access::clock(app, 1200.0);
    stalls(app);
    CHECK(has(Access::notice(app), kStalledKeepsStopping));
    CHECK(has(Access::notice(app), "another USB port"));
    CHECK(has(Access::notice(app), "shorter cable"));
    CHECK(has(Access::notice(app), "powered hub"));
    Access::clock(app, 1300.0);
    Access::pass(app);
    CHECK(g_opens == 4);
}

MR1_NOINLINE void aStalledRadioThatAlsoLeftWaitsForItsReturn() {
    std::printf("  stalled and gone from the bus as well: nothing until it is listed again, then the old sentence\n");
    reset();
    th::TestWindow app;
    playing(app);
    drop(kArgs);
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    setBus({});
    Access::pass(app);
    Access::pass(app);
    CHECK(g_opens == 1);
    comesBack(app);
    CHECK(g_opens == 2);
    CHECK(Access::notice(app) == kReopened);
}

MR1_NOINLINE void aRadioThatKeepsStalling() {
    std::printf("  a radio that stalls again and again: a minute between reopens, three in ten minutes, then it stays closed and says so, with no loop\n");
    reset();
    th::TestWindow app;
    playing(app, 1000.0);
    stalls(app);
    CHECK(g_opens == 2);   // the first: at once
    Access::clock(app, 1005.0);
    stalls(app);
    CHECK(g_opens == 2);   // five seconds later: held off
    Access::clock(app, 1059.0);
    Access::pass(app);
    CHECK(g_opens == 2);
    Access::clock(app, 1061.0);
    Access::pass(app);
    CHECK(g_opens == 3);   // the minute is over: the second
    Access::clock(app, 1130.0);
    stalls(app);
    CHECK(g_opens == 4);   // the third
    Access::clock(app, 1200.0);
    stalls(app);
    CHECK(has(Access::notice(app), kStalledKeepsStopping));
    CHECK(has(Access::notice(app), "another USB port"));
    CHECK(has(Access::notice(app), "powered hub"));
    for (double t : {1300.0, 1400.0, 1500.0}) {
        Access::clock(app, t);
        Access::pass(app);
    }
    CHECK(g_opens == 4);   // the fourth is not made, now or later
    CHECK(has(Access::notice(app), kStalledKeepsStopping));
    // the person chooses it again: a fresh start
    Access::pickRadio(app);
    CHECK(g_opens == 5);
    CHECK(Access::deviceAlive(app));
}

MR1_NOINLINE void aStalledReopenThatFailsSaysSoAndDoesNotLoop() {
    std::printf("  stalled, and the reopen fails: said without asking for a restart; not tried again until the radio is plugged in or chosen\n");
    reset();
    th::TestWindow app;
    playing(app, 1000.0);
    g_failures = 1;
    stalls(app);
    CHECK(g_opens == 2);
    CHECK(!Access::deviceOpen(app));
    CHECK(has(Access::notice(app), kStalledNotReopened));
    CHECK(!has(Access::notice(app), "restart FoxSDR"));
    for (double t : {1100.0, 1300.0, 1700.0}) {
        Access::clock(app, t);
        Access::pass(app);
    }
    CHECK(g_opens == 2);
    Access::clock(app, 1800.0);
    comesBack(app);   // a plug-in arrives: the old rule gives it one more
    CHECK(g_opens == 3);
    CHECK(Access::deviceAlive(app));
}

MR1_NOINLINE void aStopAfterTheStallIsNotUndone() {
    std::printf("  the person stops the receiver after the stall: the radio is opened again and stays stopped; the person's other choice ends the wait\n");
    {
        reset();
        th::TestWindow app;
        playing(app, 1000.0);
        drop(kArgs);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        Access::stopReceiver(app);
        Access::pass(app);
        CHECK(g_opens == 2);
        CHECK(Access::deviceAlive(app));
        CHECK(!Access::running(app));
    }
    {
        reset();
        th::TestWindow app;
        playing(app, 1000.0);
        drop(kArgs);
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        Access::selectGenerator(app);
        Access::pass(app);
        Access::pass(app);
        CHECK(g_opens == 1);
        CHECK(!Access::deviceOpen(app));
    }
}

MR1_NOINLINE void aStalledRadioIsHeldWhileOthersHaveTheRadios() {
    std::printf("  stalled while a Patch or the Airband monitor holds the radios: waited out, then opened\n");
    reset();
    th::TestWindow app;
    playing(app);
    Access::holdPatch(app, true);
    stalls(app);
    CHECK(g_opens == 1);
    Access::holdPatch(app, false);
    Access::pass(app);
    CHECK(g_opens == 2);
}

}  // namespace

int main() {
    std::printf("test_native_drop_reopen\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
#if defined(_WIN32)
    const unsigned long pid = GetCurrentProcessId();
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    setEnv("FOXSDR_INSTANCE_SCOPE", "ndr" + std::to_string(pid));
    const fs::path profile = fs::temp_directory_path() / ("foxsdr_native_drop_reopen_" + std::to_string(pid));
    fs::create_directories(profile);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, profile.string());
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    Access::installHooks();

    reopenedOnceWithItsSettings();
    aStoppedReceiverStaysStopped();
    notListedMeansNotOpened();
    thePersonsChoiceEndsTheWait();
    heldWhileOthersHaveTheRadios();
    holdOffAndCap();
    theCapForgets();
    aFailedReopenSaysSoAndWaitsForTheNextReturn();
    anAddedRadioIsTreatedTheSame();
    for (const char* kind : {"mirisdr", "hackrf", "airspyhf", "rx888"}) { aStalledRadioStillOnTheBusIsReopened(kind); }
    anRtlSdrWhoseOwnRecoveryEndedIsReopenedWhileListed();
    anRtlSdrCondemnedOrStoppedIsLeftAlone();
    anRtlSdrThatLeftTheBusWaitsForItsReturn();
    anRtlSdrThatKeepsGivingUpIsReopenedThreeTimesAndTold();
    aStalledRadioThatAlsoLeftWaitsForItsReturn();
    aRadioThatKeepsStalling();
    aStalledReopenThatFailsSaysSoAndDoesNotLoop();
    aStopAfterTheStallIsNotUndone();
    aStalledRadioIsHeldWhileOthersHaveTheRadios();

    std::error_code ec;
    fs::remove_all(profile, ec);
    return testSummary("test_native_drop_reopen");
}
