// CF3 NARROWED (0.99.118): ONLY AN SDRPLAY SOURCE'S (AND, SINCE LANE E43, AN RTL-SDR'S) SETTINGS LEAVE THE ENGINE CONTROL THREAD.
// (The "not an SDRplay" radio below is the generic fake listed as a HackRF: the RTL-SDR's own case is tests/test_rtlsdr_gain_hang.cpp.)
//
// The first CF3 build moved EVERY driver's setting calls onto a worker per radio. About thirty drivers were never checked for a setter on one thread beside a
// readback or a stop on another, so for 0.99.118 one named choice per source decides (Engine::settingsMayRunOffControlThread): SDRplay yes, everything else no.
// This test asks the DRIVER which thread each call arrived on:
//
//   - a radio that is not an SDRplay: set-frequency, rate, gain (both gain commands), antenna and automatic gain arrive on the control thread, the pass waits
//     for them as at 0.99.117, the setter is the first thing asked of the radio (no new readback before it), no banner ever appears (setting or open);
//   - an SDRplay radio: the same settings arrive on another thread and the pass does not wait;
//   - a patch radio's live retune arrives on the control thread for either driver (it never went through the lane, at 0.99.117 or since).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/app_commands.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_graph.hpp"
#include "engine/engine.hpp"
#include "engine_api_fake_radio.hpp"
#include "gui/app_window.hpp"
#include "imgui.h"
#include "pass_seam.hpp"
#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace src = cascade::source;
namespace pc = cascade::core::patch;
namespace cmd = cascade::core::cmd;
using Ms = std::chrono::milliseconds;
using Calls = std::vector<std::pair<std::string, std::thread::id>>;

namespace {

const char* const kSerial = "FAKEDUO01";
const std::string kArgs = std::string("serial=") + kSerial;

fakesdrplay::FakeSdrPlayApi* g_fake = nullptr;

std::atomic<bool> g_sdrQuiet{false};  // the SDRplay radio stops writing the log: what is left in it came to the other fake
void note(const char* what) {
    if (!g_sdrQuiet.load()) { engine_api_test::fakeRadioCalls().note(what); }
}

// The real SDRplay driver on the fake vendor API, saying which thread each setter arrived on.
class NotingSdrPlay final : public src::SdrPlaySource {
public:
    bool setSampleRateHz(double hz) override {
        note("setSampleRateHz");
        return src::SdrPlaySource::setSampleRateHz(hz);
    }
    bool setCenterFrequencyHz(double hz) override {
        note("setCenterFrequencyHz");
        return src::SdrPlaySource::setCenterFrequencyHz(hz);
    }
    bool setGainDb(const std::string& name, double db) override {
        note("setGainDb");
        return src::SdrPlaySource::setGainDb(name, db);
    }
    bool setAutoGain(bool on) override {
        note("setAutoGain");
        return src::SdrPlaySource::setAutoGain(on);
    }
    bool setAntenna(const std::string& name) override {
        note("setAntenna");
        return src::SdrPlaySource::setAntenna(name);
    }
};

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return engine_api_test::makeFakeRadio(kind); }
    auto s = std::make_unique<NotingSdrPlay>();
    s->setApiForTest(&g_fake->table);
    return s;
}

// THE GENERIC FAKE STANDS FOR "A RADIO THAT IS NOT AN SDRPLAY AND NOT AN RTL-SDR": since lane E43 an RTL-SDR's settings leave the control thread too (a hung USB
// transfer froze the program, field report 2 Dec 2026; tests/test_rtlsdr_gain_hang.cpp holds that), so the fake is listed under another driver's name.
constexpr const char* kStaysKind = "hackrf";

// 0.99.118 fix lane C: THE GENERIC FAKE AGAIN, listed as a Soapy radio (a MSi2500 through SoapyMiri froze the pass, field report 0E98DE15, 0.99.116): a Soapy
// radio's settings leave the control thread too. A different serial, so the pick is told apart from the "stays" one.
constexpr const char* kSoapyKind = "soapy";
const std::string kSoapyArgs = "serial=00000009";

std::vector<src::NativeDeviceInfo> scan() {
    return {{"sdrplay", "SDRplay RSPduo", kArgs},
            {kStaysKind, "Mock radio (serial 00000001)", engine_api_test::kFakeRadioArgs},
            {kSoapyKind, "Mock Soapy radio (serial 00000009)", kSoapyArgs}};
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

long long msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
}

// What one piece of engine work did: how long the pass was in it, which thread ran it, what the radio was asked and on which thread.
struct Seen {
    long long ms = 0;
    std::thread::id control;
    Calls calls;
    bool laneBusy = false;
    FoxCommandResult result{};

    // The index of the first call of that name, or -1.
    int first(const char* what) const {
        for (std::size_t i = 0; i < calls.size(); ++i) {
            if (calls[i].first == what) { return static_cast<int>(i); }
        }
        return -1;
    }
    bool onControl(const char* what) const {
        const int i = first(what);
        return i >= 0 && calls[static_cast<std::size_t>(i)].second == control;
    }
    bool offControl(const char* what) const {
        const int i = first(what);
        return i >= 0 && calls[static_cast<std::size_t>(i)].second != control;
    }
    // Every call of any name arrived on the control thread.
    bool allOnControl() const {
        for (const auto& c : calls) {
            if (c.second != control) { return false; }
        }
        return !calls.empty();
    }
    std::string list() const {
        std::string s;
        for (const auto& c : calls) { s += c.first + (c.second == control ? "" : "[worker]") + " "; }
        return s;
    }
};

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHooks() {
        Engine::testHooks_.makeDevice = &makeRadio;
        Engine::testHooks_.nativeScan = &scan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static void openLimit(int ms) { Engine::testHooks_.openSlowLimitMs = ms; }
    static void installWorkerHold(void (*hold)()) { Engine::testHooks_.radioWorkStarting = hold; }
    static void retuneOnly(AppWindow& a, double hz) { passseam::on(eng(a), [&] { eng(a).applyRetuneNow(hz); }); }
    static Engine& eng(AppWindow& a) { return th::engine(a); }
    static void poll(AppWindow& a) {
        passseam::custom(eng(a), [&] {
            eng(a).pollSourceAsync();
            eng(a).pollRadioOps();
            eng(a).pumpExtraReceivers();
        });
    }
    static void choose(AppWindow& a, const std::string& args) {
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            for (std::size_t i = 0; i < eng(a).nativeDevices_.size(); ++i) {
                if (eng(a).nativeDevices_[i].args == args) { eng(a).selectSource(AppWindow::kNativeRowBase + static_cast<int>(i)); }
            }
        });
    }
    static void chooseGenerator(AppWindow& a) { passseam::on(eng(a), [&] { eng(a).selectSource(0); }); }
    static bool opening(AppWindow& a) { return passseam::read<bool>(eng(a), [&] { return eng(a).rx().deviceOpenPending_; }); }
    static bool waitOpen(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (opening(a)) {
            poll(a);
            if (msSince(t0) > 20000) { return false; }
            std::this_thread::sleep_for(Ms(2));
        }
        return passseam::read<bool>(eng(a), [&] { return eng(a).rx().device_ != nullptr; });
    }
    template <class Work>
    static Seen watch(AppWindow& a, Work work) {
        Seen s;
        passseam::on(eng(a), [&] {
            s.control = std::this_thread::get_id();
            engine_api_test::fakeRadioCalls().begin();
            const auto t0 = std::chrono::steady_clock::now();
            work(eng(a), s);
            s.ms = msSince(t0);
            s.laneBusy = eng(a).rx().radioOps_.busy();
        });
        // (a call the lane started is allowed a moment to arrive before the log is closed)
        const auto t1 = std::chrono::steady_clock::now();
        while (s.laneBusy && msSince(t1) < 100) { std::this_thread::sleep_for(Ms(10)); }
        s.calls = engine_api_test::fakeRadioCalls().end();
        return s;
    }
    static Seen command(AppWindow& a, const FoxCommand& c, const std::string& longText = {}) {
        return watch(a, [&](Engine& e, Seen& s) { s.result = e.applyCommand(c, longText); });
    }
    static Seen command(AppWindow& a, const cmd::QueuedCommand& q) { return command(a, q.c, q.longText); }
    static Seen retune(AppWindow& a, double hz) {
        return watch(a, [&](Engine& e, Seen&) { e.applyRetuneNow(hz); });
    }
    static bool settle(AppWindow& a, long long within) {
        const auto t0 = std::chrono::steady_clock::now();
        while (msSince(t0) < within) {
            poll(a);
            if (!passseam::read<bool>(eng(a), [&] { return eng(a).rx().radioOps_.busy(); })) { return true; }
            std::this_thread::sleep_for(Ms(10));
        }
        return false;
    }
    static bool bannerUp(AppWindow& a) {
        return passseam::read<bool>(eng(a), [&] {
            Engine::SlowRadio s;
            return eng(a).slowRadioOf(0, s);
        });
    }
    static std::string gainName(AppWindow& a, const char* contains) {
        return passseam::read<std::string>(eng(a), [&] {
            for (const std::string& n : eng(a).rx().deviceGainNames_) {
                if (n.find(contains) != std::string::npos) { return n; }
            }
            return std::string();
        });
    }
    static double otherRate(AppWindow& a) {
        return passseam::read<double>(eng(a), [&] {
            const double now = eng(a).rx().pipeline_.activeSource().sampleRateHz();
            for (const double r : eng(a).rx().deviceRatesHz_) {
                if (r != now) { return r; }
            }
            return now;
        });
    }
    // What the radio itself holds for a gain stage, and what the engine shows for it.
    static double radioGain(AppWindow& a, const std::string& stage) {
        return passseam::read<double>(eng(a), [&] { return eng(a).rx().device_ == nullptr ? std::nan("") : eng(a).rx().device_->gainDb(stage); });
    }
    static double shownGain(AppWindow& a, const std::string& stage) {
        return passseam::read<double>(eng(a), [&] {
            for (std::size_t i = 0; i < eng(a).rx().deviceGainNames_.size(); ++i) {
                if (eng(a).rx().deviceGainNames_[i] == stage) { return static_cast<double>(eng(a).rx().deviceGainsDb_[i]); }
            }
            return std::nan("");
        });
    }
    static std::string antennaName(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] {
            const std::vector<std::string> all = eng(a).rx().device_->antennas();
            return all.empty() ? std::string() : all.front();
        });
    }
    // --- the patch page's radio ---------------------------------------------
    static std::uint32_t addPart(AppWindow& a, const std::string& device) {
        std::uint32_t id = 0;
        passseam::on(eng(a), [&] {
            id = eng(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            pc::Node* n = eng(a).patchGraph_.mutableNode(id);
            n->device = device;
            n->on = true;
            n->freqHz = 100.0e6;
            n->centreChosen = true;
            eng(a).patchRunning_ = true;
        });
        return id;
    }
    static bool waitPartOpen(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (msSince(t0) < 15000) {
            bool open = false;
            passseam::on(eng(a), [&] {
                eng(a).patchReconcile();
                open = !eng(a).patchRadios_.empty();
            });
            if (open) { return true; }
            std::this_thread::sleep_for(Ms(5));
        }
        return false;
    }
    static Seen retunePart(AppWindow& a, std::uint32_t id, double hz) {
        return watch(a, [&](Engine& e, Seen&) {
            if (pc::Node* n = e.patchGraph_.mutableNode(id)) { n->freqHz = hz; }
            e.patchReconcile();
        });
    }
    static void removePart(AppWindow& a, std::uint32_t id) {
        passseam::on(eng(a), [&] {
            eng(a).patchRunning_ = false;
            eng(a).patchReconcile();
            (void)eng(a).patchGraph_.removeNode(id);
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

namespace {

void say(const char* what, const Seen& s) { std::printf("    %-22s %5lld ms  %s\n", what, s.ms, s.list().c_str()); }

void otherDriver(AppWindow& app) {
    std::printf("  a radio that is not an SDRplay: every setting on the control thread, as at 0.99.117\n");
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(Access::waitOpen(app));
    std::this_thread::sleep_for(Ms(100));

    Seen s = Access::command(app, cmd::makeNum(FOXAPI_OP_SET_CENTRE, 101.0e6));
    say("set centre", s);
    CHECK(s.onControl("setCenterFrequencyHz"));
    CHECK(s.allOnControl());
    CHECK(!s.laneBusy);
    // (0.99.117 asked the range only when a tune had been refused or had landed elsewhere)
    CHECK(s.first("frequencyRangeHz") < 0 || s.first("frequencyRangeHz") > s.first("setCenterFrequencyHz"));

    s = Access::command(app, cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, 1024000.0));
    say("set rate", s);
    CHECK(s.onControl("setSampleRateHz"));
    CHECK(s.allOnControl());
    CHECK(s.result.status == FOXAPI_OK);
    CHECK(s.result.applied[0] == 1024000.0);

    s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 20.0));
    say("set gain", s);
    CHECK(s.allOnControl());
    CHECK(s.first("setGainDb") == 0);  // the write is the first thing asked: no new read-back before it
    CHECK(s.result.status == FOXAPI_OK);

    s = Access::command(app, cmd::makeText(FOXAPP_OP_SET_GAIN_NO_READBACK, "TUNER", 0, 0, 21.0));
    say("set gain (slider)", s);
    CHECK(s.allOnControl());
    CHECK(s.first("setGainDb") == 0);

    s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_ANTENNA, "RX"));
    say("set antenna", s);
    CHECK(s.allOnControl());
    CHECK(s.first("setAntenna") == 0);
    CHECK(s.result.status == FOXAPI_OK);

    s = Access::command(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 1));
    say("auto gain on", s);
    CHECK(s.onControl("setAutoGain"));
    CHECK(s.allOnControl());
    s = Access::command(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 0));
    say("auto gain off", s);
    CHECK(s.onControl("setAutoGain") && s.onControl("setGainDb"));
    CHECK(s.allOnControl());

    std::printf("  a refusal is the command's own answer, in the same pass\n");
    engine_api_test::fakeRadioRefuses().store(true);
    s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 30.0));
    engine_api_test::fakeRadioRefuses().store(false);
    say("refused gain", s);
    CHECK(s.result.status == FOXAPI_FAILED);
    CHECK(s.first("setGainDb") == 0 && s.first("gainDb") < 0);  // 0.99.117 read nothing back after a refused gain

    std::printf("  a slow one blocks the pass as before, and no banner appears\n");
    engine_api_test::fakeRadioGainDelayMs().store(700);
    s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 22.0));
    say("gain held 700 ms", s);
    CHECK(s.ms >= 690);
    CHECK(!s.laneBusy);
    s = Access::retune(app, 102.0e6);
    say("retune held 700 ms", s);
    CHECK(s.ms >= 690);
    CHECK(s.onControl("setCenterFrequencyHz"));
    CHECK(!s.laneBusy);
    engine_api_test::fakeRadioGainDelayMs().store(5600);  // past every banner limit a setting has
    s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 23.0));
    engine_api_test::fakeRadioGainDelayMs().store(0);
    say("gain held 5600 ms", s);
    CHECK(s.ms >= 5500);
    CHECK(!s.laneBusy);
    CHECK(!Access::bannerUp(app));

    std::printf("  a slow open of it shows no banner either\n");
    Access::chooseGenerator(app);
    Access::openLimit(300);
    engine_api_test::fakeRadioOpenDelayMs().store(1500);
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    bool seen = false;
    const auto t0 = std::chrono::steady_clock::now();
    while (Access::opening(app) && msSince(t0) < 20000) {
        Access::poll(app);
        seen = seen || Access::bannerUp(app);
        std::this_thread::sleep_for(Ms(10));
    }
    std::printf("    the open took %lld ms, banner seen %d\n", msSince(t0), seen ? 1 : 0);
    CHECK(msSince(t0) >= 1200);
    CHECK(!seen);
    engine_api_test::fakeRadioOpenDelayMs().store(0);
    Access::openLimit(0);
    Access::chooseGenerator(app);
}

// A SOAPY RADIO'S GAIN BURST (field report 0E98DE15). Eight gain commands arrive in one pass and the driver takes 1.2 s over each: on the control thread
// that is about 10 s of one pass (the watchdog's 5 s); off it the pass is the queueing only, and the last value wins.
void soapyDriver(AppWindow& app) {
    std::printf("  a Soapy radio: a burst of slow gain commands does not hold the pass, and the last one lands\n");
    Access::choose(app, kSoapyArgs);
    CHECK(Access::waitOpen(app));
    std::this_thread::sleep_for(Ms(100));
    CHECK(Access::settle(app, 10000));

    const Seen one = Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 10.0));
    say("one gain command", one);
    CHECK(one.offControl("setGainDb"));  // off the control thread, whatever the driver takes

    CHECK(Access::settle(app, 10000));
    engine_api_test::fakeRadioGainDelayMs().store(1200);
    long long longest = 0;
    const Seen all = Access::watch(app, [&](cascade::engine::Engine& e, Seen&) {
        for (int i = 0; i < 8; ++i) {
            const auto c0 = std::chrono::steady_clock::now();
            const cmd::QueuedCommand q = cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 12.0 + i);
            (void)e.applyCommand(q.c, q.longText);
            longest = std::max(longest, msSince(c0));
        }
    });
    engine_api_test::fakeRadioGainDelayMs().store(0);
    std::printf("    8 gain commands, each held 1200 ms: the pass took %lld ms, the longest command %lld ms\n", all.ms, longest);
    CHECK(all.ms < 400);
    CHECK(longest < 400);
    CHECK(Access::settle(app, 30000));
    // What the radio really has, and what the screen shows: the last command's value.
    CHECK(std::fabs(Access::radioGain(app, "TUNER") - 19.0) < 0.05);
    CHECK(std::fabs(Access::shownGain(app, "TUNER") - 19.0) < 0.05);
    Access::chooseGenerator(app);
}

void sdrPlay(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake) {
    std::printf("  an SDRplay radio: the settings leave the control thread, and the pass does not wait\n");
    Access::choose(app, kArgs);
    CHECK(Access::waitOpen(app));
    (void)Access::command(app, cmd::makeInt(FOXAPI_OP_RUN, 1));
    fake.startService(2016, std::chrono::microseconds(1000), Ms(120000));
    std::this_thread::sleep_for(Ms(400));
    CHECK(Access::settle(app, 10000));
    const std::string stage = Access::gainName(app, "IF");
    CHECK(!stage.empty());

    const auto one = [&](const char* name, const char* setter, auto run) {
        fake.updateDelayMs.store(1500);
        const Seen s = run();
        fake.updateDelayMs.store(0);
        say(name, s);
        CHECK(s.offControl(setter));
        CHECK(s.ms < 1000);
        CHECK(Access::settle(app, 20000));
    };
    one("set gain", "setGainDb", [&] { return Access::command(app, cmd::makeText(FOXAPI_OP_SET_GAIN, stage, 0, 0, -37.0)); });
    one("set gain (slider)", "setGainDb", [&] { return Access::command(app, cmd::makeText(FOXAPP_OP_SET_GAIN_NO_READBACK, stage, 0, 0, -38.0)); });
    std::this_thread::sleep_for(Ms(100));
    one("retune", "setCenterFrequencyHz", [&] { return Access::retune(app, 103.0e6); });
    const double rate = Access::otherRate(app);
    one("set rate", "setSampleRateHz", [&] { return Access::command(app, cmd::makeNum(FOXAPI_OP_SET_SAMPLE_RATE, rate)); });
    const std::string antenna = Access::antennaName(app);
    // (the antenna the radio is on already: nothing for the service to do, so only the thread is asked)
    const Seen s = Access::command(app, cmd::makeText(FOXAPI_OP_SET_ANTENNA, antenna));
    say("set antenna", s);
    CHECK(s.offControl("setAntenna"));
    CHECK(Access::settle(app, 20000));
    one("auto gain on", "setAutoGain", [&] { return Access::command(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 1)); });
    (void)Access::command(app, cmd::makeInt(FOXAPI_OP_RUN, 0));
    CHECK(Access::settle(app, 20000));
    Access::chooseGenerator(app);
}

std::atomic<int> g_holdWorkerMs{0};
void holdWorker() {
    if (const int ms = g_holdWorkerMs.exchange(0); ms > 0) { std::this_thread::sleep_for(Ms(ms)); }
}

// A SOURCE CHOSEN IN THE FIRST INSTANTS OF AN SDRPLAY RETUNE, before the radio's worker has made its driver call. The retune belongs to the radio it was sent
// to: the one chosen instead must hear nothing from that worker.
void sdrPlaySwapBeforeTheRetuneRuns(AppWindow& app) {
    std::printf("  another radio chosen before an SDRplay retune's worker has run\n");
    Access::choose(app, kArgs);
    CHECK(Access::waitOpen(app));
    std::this_thread::sleep_for(Ms(200));
    CHECK(Access::settle(app, 10000));
    g_holdWorkerMs.store(1500);
    g_sdrQuiet = true;
    engine_api_test::fakeRadioCalls().begin();
    Access::retuneOnly(app, 109.5e6);
    std::thread::id control;
    passseam::on(Access::eng(app), [&] { control = std::this_thread::get_id(); });
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(Access::waitOpen(app));
    std::this_thread::sleep_for(Ms(2000));  // the held worker has run by now
    int strays = 0;
    for (const auto& call : engine_api_test::fakeRadioCalls().end()) {
        if (call.first == "setCenterFrequencyHz" && call.second != control) { ++strays; }
    }
    g_sdrQuiet = false;
    std::printf("    tunes the new radio got from a worker: %d\n", strays);
    CHECK(strays == 0);
    Access::chooseGenerator(app);
}

void patchRadio(AppWindow& app, const char* what, const std::string& device) {
    std::printf("  a patch radio (%s): its live retune is on the control thread\n", what);
    const std::uint32_t id = Access::addPart(app, device);
    const bool open = Access::waitPartOpen(app);
    CHECK(open);
    if (open) {
        const Seen s = Access::retunePart(app, id, 104.0e6);
        say("patch retune", s);
        CHECK(s.onControl("setCenterFrequencyHz"));
    }
    Access::removePart(app, id);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_radio_settings_thread\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_radio_settings_thread_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    fakesdrplay::FakeSdrPlayApi fake;
    g_fake = &fake;
    fake.addRspDuo(kSerial);
    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    {
        th::TestWindow app;
        otherDriver(app);
        soapyDriver(app);
        patchRadio(app, "not an SDRplay", pc::makeDeviceKey(kStaysKind, engine_api_test::kFakeRadioArgs));
        sdrPlay(app, fake);
        Access::installWorkerHold(&holdWorker);
        sdrPlaySwapBeforeTheRetuneRuns(app);
        Access::installWorkerHold(nullptr);
        std::this_thread::sleep_for(Ms(500));
        patchRadio(app, "SDRplay", pc::makeDeviceKey("sdrplay", kArgs));
    }
    ImGui::DestroyContext();
    fake.stopService();
    fs::remove_all(scratch, ec);
    return testSummary("test_radio_settings_thread");
}
