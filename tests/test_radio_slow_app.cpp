// CF3 (0.99.118): NO RADIO SERVICE CALL BLOCKS THE ENGINE CONTROL THREAD, AND
// A SLOW RADIO SAYS SO.
//
// The 0.99.117 report: an RSPduo, an IF-gain drag, the SDRplay service not
// acknowledging ("IF gain change - no acknowledgement within 500 ms", again and
// again), and the engine pass stalled 6757 ms inside
// SdrPlaySource::updateLocked. Every wait was bounded; the pass applied the
// queued gain commands one after another and paid each of them.
//
// This is the engine itself, with the real SdrPlaySource on the fake SDRplay
// API (tests/sdrplay_fake_api.hpp) and a second radio, the shared fake of
// another driver (tests/engine_api_fake_radio.hpp). The commands of one pass are
// applied and timed; the slow-radio banner and each of its choices are driven
// through the commands a window sends.
//
// IN THE PRODUCT ONLY SDRPLAY'S SETTINGS LEAVE THE CONTROL THREAD (0.99.118;
// tests/test_radio_settings_thread.cpp). The cases here that use the other fake
// are about the lane and the banner themselves - a limit that is not SDRplay's,
// no restart key, a source left or FoxSDR quit while a call is inside, two
// banners at once - so this test switches that fake on through
// Engine::testHooks_.alsoOffControlThread, as a later lane would switch on a
// driver it had checked.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <cmath>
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

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/radio_reporter.hpp"
#include "engine/engine.hpp"
#include "engine_api_fake_radio.hpp"
#include "gui/app_window.hpp"
#include "imgui.h"
#include "pass_seam.hpp"
#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_source.hpp"
#include "stall_watch.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace src = cascade::source;
namespace abi = cascade::source::sdrplay_abi;
namespace rr = cascade::core::radioreport;
using Ms = std::chrono::milliseconds;

namespace {

const char* const kSerial = "FAKEDUO01";
const std::string kArgs = std::string("serial=") + kSerial;

fakesdrplay::FakeSdrPlayApi* g_fake = nullptr;
std::atomic<src::SdrPlaySource*> g_source{nullptr};  // the engine's latest, for what a test must set on the driver
std::atomic<int> g_made{0};  // SDRplay sources constructed (a pointer cannot tell a new one: it may be built where the old one was)

std::atomic<int> g_sdrOpenDelayMs{0};  // how long the next SDRplay open takes on its worker
std::atomic<bool> g_sdrOpenFails{false};  // R1 (engine finding 6): the next SDRplay open is refused
constexpr int kSwapHoldMs = 400;       // how long a call is held when a case switches radios while it is out

// The gain writes the SDRplay driver was asked for: those it took (or sent and is still waiting on the service for) and those it refused.
std::mutex g_gainMutex;
std::string g_gainTaken, g_gainRefused;

class SlowOpenSdrPlay final : public src::SdrPlaySource {
public:
    bool open(const std::string& args) override {
        if (const int delay = g_sdrOpenDelayMs.load(); delay > 0) { std::this_thread::sleep_for(Ms(delay)); }
        if (g_sdrOpenFails.load()) { return false; }
        return src::SdrPlaySource::open(args);
    }
    bool setGainDb(const std::string& name, double db) override {
        const bool ok = src::SdrPlaySource::setGainDb(name, db);
        std::lock_guard<std::mutex> lk(g_gainMutex);
        (ok || controlPending() ? g_gainTaken : g_gainRefused) += "[" + name + "]";
        return ok;
    }
};

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return engine_api_test::makeFakeRadio(kind); }
    auto s = std::make_unique<SlowOpenSdrPlay>();
    s->setApiForTest(&g_fake->table);
    g_source = s.get();
    ++g_made;
    return s;
}

std::vector<src::NativeDeviceInfo> scan() {
    return {{"sdrplay", "SDRplay RSPduo", kArgs},
            {engine_api_test::kFakeRadioDriver, "Mock RTL-SDR (serial 00000001)", engine_api_test::kFakeRadioArgs}};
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

// What the radio reporter would have posted.
std::mutex g_sentMutex;
std::string g_sent;

void startReporter(const fs::path& dir, bool usageOn) {
    rr::global().shutdown();
    {
        std::lock_guard<std::mutex> lk(g_sentMutex);
        g_sent.clear();
    }
    rr::Reporter::Options o;
    o.dir = dir.string();
    o.endpoint = "http://127.0.0.1:9/";
    o.transport = [](const std::string&, const std::string& body) {
        std::lock_guard<std::mutex> lk(g_sentMutex);
        g_sent += body + "\n";
        return rr::PostResult{true, 204, 0, ""};
    };
    o.liveSend = true;
    if (usageOn) { o.identity.installId = "0123456789abcdef0123456789abcdef"; }
    o.identity.version = "0.99.117";
    o.identity.os = "Windows 10.0.22631";
    o.identity.arch = "x64";
    o.identity.launches = 3;
    rr::global().configure(o);
}

std::string flushReports() {
    rr::global().runBatchNow();
    std::lock_guard<std::mutex> lk(g_sentMutex);
    return g_sent;
}

// Every file the reporter left under its folder, as one string.
std::string reportFiles(const fs::path& dir) {
    std::string all;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) { continue; }
        std::FILE* f = std::fopen(it->path().string().c_str(), "rb");
        if (f == nullptr) { continue; }
        char buf[4096];
        std::size_t n = 0;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) { all.append(buf, n); }
        std::fclose(f);
    }
    return all;
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    using Slow = cascade::engine::Engine::SlowRadio;
    // A pass that outlives this has every thread's stack printed (stall_watch.hpp). None of these cases has a pass that should near it.
    static constexpr long long kPassLimitMs = 3000;
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeRadio;
        cascade::engine::Engine::testHooks_.nativeScan = &scan;
        cascade::engine::Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
        cascade::engine::Engine::testHooks_.alsoOffControlThread = engine_api_test::kFakeRadioDriver;
    }
    static void openLimit(int ms) { cascade::engine::Engine::testHooks_.openSlowLimitMs = ms; }
    static cascade::engine::Engine& eng(AppWindow& a) { return th::engine(a); }
    // (Absent before CF3: the first RED run is against an engine that has no
    // such poll, because it made every driver call on this thread.)
    template <class E>
    static void pollOps(E& e) {
        if constexpr (requires { e.pollRadioOps(); }) { e.pollRadioOps(); }
    }
    // The engine's own part of one pass that matters here: the source polls, for every radio.
    static void poll(AppWindow& a) {
        const stallwatch::Watch watch("a pass (polls)", kPassLimitMs);
        passseam::custom(eng(a), [&] {
            eng(a).pollSourceAsync();
            pollOps(eng(a));
            eng(a).pumpExtraReceivers();
        });
    }
    static int rowOf(cascade::engine::Engine& e, const std::string& args) {
        for (std::size_t i = 0; i < e.nativeDevices_.size(); ++i) {
            if (e.nativeDevices_[i].args == args) { return AppWindow::kNativeRowBase + static_cast<int>(i); }
        }
        return -1;
    }
    static void choose(AppWindow& a, const std::string& args) {
        const stallwatch::Watch watch("a pass (a source chosen)", kPassLimitMs);
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            const int row = rowOf(eng(a), args);
            if (row >= 0) { eng(a).selectSource(row); }
        });
    }
    static void chooseGenerator(AppWindow& a) {
        const stallwatch::Watch watch("a pass (the generator chosen)", kPassLimitMs);
        passseam::on(eng(a), [&] { eng(a).selectSource(0); });
    }
    static bool opening(AppWindow& a) { return passseam::read<bool>(eng(a), [&] { return eng(a).rx().deviceOpenPending_; }); }
    static std::string deviceArgs(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().deviceArgs_; }); }
    static bool waitOpen(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (opening(a)) {
            poll(a);
            if (msSince(t0) > 20000) {
                stallwatch::dumpAllThreads("an open did not finish in 20 s");
                return false;
            }
            std::this_thread::sleep_for(Ms(2));
        }
        return passseam::read<bool>(eng(a), [&] {
            if (eng(a).rx().device_ == nullptr) { std::printf("  open failed: %s\n", eng(a).rx().sourceError_.c_str()); }
            return eng(a).rx().device_ != nullptr;
        });
    }
    static FoxCommandResult apply(AppWindow& a, const FoxCommand& c, const std::string& longText = {}) {
        FoxCommandResult r{};
        const stallwatch::Watch watch("a pass (one command)", kPassLimitMs);
        passseam::on(eng(a), [&] { r = eng(a).applyCommand(c, longText); });
        return r;
    }
    // THE PASS THE REPORT FROZE IN: every queued command applied in one go,
    // timed on the thread that applies them.
    static long long onePassMs(AppWindow& a, const std::vector<cascade::core::cmd::QueuedCommand>& cmds, bool say = false) {
        long long took = 0;
        const stallwatch::Watch watch("a pass (the commands of one drag)", kPassLimitMs);
        passseam::on(eng(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            for (const auto& q : cmds) {
                const auto one = std::chrono::steady_clock::now();
                (void)eng(a).applyCommand(q.c, q.longText);
                if (say) { std::printf("      command: %lld ms\n", msSince(one)); }
            }
            took = msSince(t0);
        });
        return took;
    }
    static std::string gainName(AppWindow& a) {
        return passseam::read<std::string>(eng(a), [&] {
            for (const std::string& n : eng(a).rx().deviceGainNames_) {
                if (n.find("IF") != std::string::npos) { return n; }
            }
            return eng(a).rx().deviceGainNames_.empty() ? std::string() : eng(a).rx().deviceGainNames_.front();
        });
    }
    // What the radio itself holds, and what the engine shows for it.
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
    static std::vector<std::string> gainNames(AppWindow& a) {
        return passseam::read<std::vector<std::string>>(eng(a), [&] { return eng(a).rx().deviceGainNames_; });
    }
    // The banner for radio `radio` (1-based).
    static bool banner(AppWindow& a, int radio, Slow& out) {
        return passseam::read<bool>(eng(a), [&] { return eng(a).slowRadioOf(static_cast<std::size_t>(radio - 1), out); });
    }
    static std::string restoreKeepKind(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().restoreKeep_.kind; }); }
    static bool laneBusy(AppWindow& a) { return passseam::read<bool>(eng(a), [&] { return eng(a).rx().radioOps_.busy(); }); }
    static bool laneBusySlot(AppWindow& a, int radio) {
        return passseam::read<bool>(eng(a), [&] {
            const auto& r = eng(a).receivers_[static_cast<std::size_t>(radio - 1)];
            return r != nullptr && r->radioOps_.busy();
        });
    }
    static void retune(AppWindow& a, double hz) {
        const stallwatch::Watch watch("a pass (a retune)", kPassLimitMs);
        passseam::on(eng(a), [&] { eng(a).applyRetuneNow(hz); });
    }
    static std::string laneState(AppWindow& a) { return passseam::read<std::string>(eng(a), [&] { return eng(a).rx().radioOps_.describe(); }); }
    // The settings as the final save at quit takes them (EngineService::saveNow: publish, then the snapshot).
    static double savedCentre(AppWindow& a) {
        double hz = 0.0;
        passseam::on(eng(a), [&] {
            eng(a).publishConfig();
            hz = eng(a).configSnapshot().centerHz;
        });
        return hz;
    }
    static double radioCentre(AppWindow& a) {
        return passseam::read<double>(eng(a), [&] { return eng(a).rx().pipeline_.activeSource().centerFrequencyHz(); });
    }
    // What the radio itself was told (the source's own figure), and an up-converter and a crystal correction put on the view as the Source section would.
    static double toldCentre(AppWindow& a) {
        return passseam::read<double>(eng(a), [&] { return eng(a).rx().pipeline_.rawSource().centerFrequencyHz(); });
    }
    static void setConverterAndPpm(AppWindow& a, double loHz, double ppm) {
        passseam::on(eng(a), [&] {
            cascade::core::ConverterSetting s;
            if (loHz > 0.0) {
                s.mode = cascade::core::ConverterMode::Up;
                s.loHz = loHz;
            }
            eng(a).rx().pipeline_.setConverter(s);
            eng(a).rx().pipeline_.setSoftwarePpm(ppm);
        });
    }
    static bool openingSlot(AppWindow& a, int radio) {
        return passseam::read<bool>(eng(a), [&] {
            const auto& r = eng(a).receivers_[static_cast<std::size_t>(radio - 1)];
            return r != nullptr && r->deviceOpenPending_;
        });
    }
    static bool hasDevice(AppWindow& a, int radio) {
        return passseam::read<bool>(eng(a), [&] {
            const auto& r = eng(a).receivers_[static_cast<std::size_t>(radio - 1)];
            return r != nullptr && r->device_ != nullptr;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;
namespace cmd = cascade::core::cmd;

namespace {

std::vector<cmd::QueuedCommand> gainDrag(const std::string& stage, int steps, double from) {
    std::vector<cmd::QueuedCommand> v;
    for (int i = 0; i < steps; ++i) {
        v.push_back(cmd::makeText(FOXAPI_OP_SET_GAIN, stage, 0, 0, from + i));
    }
    return v;
}

// Passes until `what`, or the time is up.
bool pumpUntil(AppWindow& app, const std::function<bool()>& what, long long ms) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < ms) {
        Access::poll(app);
        if (what()) { return true; }
        std::this_thread::sleep_for(Ms(10));
    }
    return false;
}
void pumpFor(AppWindow& app, long long ms) { (void)pumpUntil(app, [] { return false; }, ms); }

bool settled(AppWindow& app, long long ms) {
    const auto t0 = std::chrono::steady_clock::now();
    const bool done = pumpUntil(app, [&] { return !Access::laneBusy(app); }, ms);
    if (!done) {
        src::SdrPlaySource* const s = g_source.load();
        std::printf("    NOT SETTLED after %lld ms: %s; sdrplay updates asked %d\n", msSince(t0), Access::laneState(app).c_str(), g_fake->updateNumber.load());
        (void)s;
        const std::vector<std::string> lines = cascade::core::DiagLog::instance().ringSnapshot();
        for (std::size_t i = lines.size() > 25 ? lines.size() - 25 : 0; i < lines.size(); ++i) { std::printf("    log: %s\n", lines[i].c_str()); }
        stallwatch::dumpAllThreads("the lane did not settle");
    }
    return done;
}

bool bannerUp(AppWindow& app, int radio = 1) {
    Access::Slow s;
    return Access::banner(app, radio, s);
}

// Waits for the banner and says how long after `t0` it came. (`mustCome` false: a wait whose miss ends a loop, not a fault.)
bool waitBanner(AppWindow& app, std::chrono::steady_clock::time_point t0, long long within, Access::Slow& out, long long& at, int radio = 1, bool mustCome = true) {
    const bool came = pumpUntil(app, [&] { return Access::banner(app, radio, out); }, within);
    at = msSince(t0);
    if (!came && mustCome) {
        std::printf("    NO BANNER after %lld ms: %s\n", at, Access::laneState(app).c_str());
        stallwatch::dumpAllThreads("a banner that was waited for did not come");
    }
    return came;
}

std::int32_t choice(AppWindow& app, int radio, int what, std::uint64_t serial) {
    FoxCommand c = cmd::makeInt(FOXAPP_OP_RADIO_SLOW, what, static_cast<std::int64_t>(serial));
    c.num[0] = radio;
    return Access::apply(app, c).status;
}

void sdrPlayCases(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake, const std::string& stage) {
    // --- the report: thirteen gain steps in one pass, no acknowledgement ---------------------------------------------------------------------------
    std::printf("  the 0.99.117 report: a gain drag with no acknowledgement\n");
    fake.autoAck = false;
    {
        const long long took = Access::onePassMs(app, gainDrag(stage, 13, -55.0));
        std::printf("    one pass of 13 gain commands, ack never: %lld ms\n", took);
        CHECK(took < 1000);
    }
    const bool drained = settled(app, 5000);
    CHECK(drained);
    if (!drained) {
        // What the radio and the log say when the drag's last step does not go out in time.
        src::SdrPlaySource* const s = g_source.load();
        std::printf("    STUCK: pending %d, updates asked %d, gain %.1f, lastError \"%s\"\n", s->controlPending() ? 1 : 0, fake.updateNumber.load(), Access::radioGain(app, stage), s->lastError());
        const std::vector<std::string> lines = cascade::core::DiagLog::instance().ringSnapshot();
        for (std::size_t i = lines.size() > 40 ? lines.size() - 40 : 0; i < lines.size(); ++i) { std::printf("    log: %s\n", lines[i].c_str()); }
    }
    CHECK(std::fabs(Access::radioGain(app, stage) - (-43.0)) < 0.6);  // the last step of the drag is what the radio has
    fake.autoAck = true;

    // --- a healthy radio answers in the same pass -------------------------------------------------------------------------------------------------
    std::printf("  delay 0\n");
    {
        const long long took = Access::onePassMs(app, gainDrag(stage, 5, -52.0), /*say=*/true);
        std::printf("    one pass of 5 gain commands, call held 0 ms: %lld ms\n", took);
        CHECK(took < 1000);
        CHECK(settled(app, 5000));
        CHECK(std::fabs(Access::radioGain(app, stage) - (-48.0)) < 0.6);
        CHECK(!bannerUp(app));
    }

    // --- 2 s: inside the SDRplay limit, no banner ---------------------------------------------------------------------------------------------------
    std::printf("  delay 2000 ms: no banner\n");
    {
        fake.delayUpdates(2000);
        const auto t0 = std::chrono::steady_clock::now();
        const long long took = Access::onePassMs(app, gainDrag(stage, 1, -45.0));
        std::printf("    the pass: %lld ms\n", took);
        CHECK(took < 1000);
        bool seen = false;
        (void)pumpUntil(app, [&] {
            seen = seen || bannerUp(app);
            return msSince(t0) > 1000 && !Access::laneBusy(app);
        }, 8000);
        fake.clearUpdateDelayOnceTaken();
        CHECK(!seen);
        CHECK(std::fabs(Access::radioGain(app, stage) - (-45.0)) < 0.6);
    }

    // --- 7 s, nobody presses anything: banner at 3 s, the late reply closes it and the change applies -------------------------------------------------
    std::printf("  delay 7000 ms: banner at 3 s, the late reply closes it\n");
    {
        fake.delayUpdates(7000);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(Access::onePassMs(app, gainDrag(stage, 1, -40.0)) < 1000);
        fake.clearUpdateDelayOnceTaken();
        Access::Slow s;
        long long at = 0;
        CHECK(waitBanner(app, t0, 6000, s, at));
        std::printf("    banner after %lld ms: \"%s\" sdrplay %d open %d\n", at, s.name.c_str(), s.sdrplay ? 1 : 0, s.open ? 1 : 0);
        CHECK(at >= 2900 && at < 4500);
        CHECK(s.sdrplay && !s.open && !s.name.empty());
        CHECK(settled(app, 10000));
        CHECK(!bannerUp(app));
        CHECK(std::fabs(Access::radioGain(app, stage) - (-40.0)) < 0.6);
        CHECK(std::fabs(Access::shownGain(app, stage) - (-40.0)) < 0.6);
        // The banner has gone: an answer to it does nothing.
        CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_NO_CHANGE);
    }

    // --- keep waiting, past the driver's own ten seconds, then success -----------------------------------------------------------------------------
    std::printf("  keep waiting, then success (the call held 12 s)\n");
    {
        fake.delayUpdates(12000);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(Access::onePassMs(app, gainDrag(stage, 1, -36.0)) < 1000);
        fake.clearUpdateDelayOnceTaken();
        Access::Slow s;
        long long at = 0;
        int presses = 0;
        while (msSince(t0) < 11500 && waitBanner(app, t0, 11500 - msSince(t0), s, at, 1, /*mustCome=*/false)) {
            CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_KEEP_WAITING, s.serial) == FOXAPI_OK);
            CHECK(!bannerUp(app));
            ++presses;
            std::printf("    keep waiting pressed at %lld ms\n", at);
        }
        CHECK(presses >= 2);
        CHECK(settled(app, 10000));
        CHECK(!bannerUp(app));
        CHECK(std::fabs(Access::radioGain(app, stage) - (-36.0)) < 0.6);
    }

    // --- cancel: the change is dropped and the last good setting is restored ------------------------------------------------------------------------
    std::printf("  cancel restores the setting\n");
    {
        const double before = Access::radioGain(app, stage);
        fake.delayUpdates(4500);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(Access::onePassMs(app, gainDrag(stage, 3, -30.0)) < 1000);
        fake.clearUpdateDelayOnceTaken();
        Access::Slow s;
        long long at = 0;
        CHECK(waitBanner(app, t0, 6000, s, at));
        CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_OK);
        CHECK(!bannerUp(app));
        CHECK(settled(app, 10000));
        pumpFor(app, 500);
        std::printf("    gain before %.1f, after the late reply %.1f, shown %.1f\n", before, Access::radioGain(app, stage), Access::shownGain(app, stage));
        CHECK(std::fabs(Access::radioGain(app, stage) - before) < 0.6);
        CHECK(std::fabs(Access::shownGain(app, stage) - before) < 0.6);
    }

    // --- restart the service: recorded, then the radio is opened again -----------------------------------------------------------------------------
    std::printf("  restart the service, then reopen\n");
    {
        // (R1, engine finding 6: the radio is on 145 MHz when its service is restarted and comes back on it, not on the generator's frequency)
        Access::retune(app, 145.0e6);
        CHECK(settled(app, 10000));
        fake.delayUpdates(5000);
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(Access::onePassMs(app, gainDrag(stage, 1, -33.0)) < 1000);
        fake.clearUpdateDelayOnceTaken();
        Access::Slow s;
        long long at = 0;
        CHECK(waitBanner(app, t0, 6000, s, at));
        CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_SERVICE_RESTARTED, 0) == FOXAPI_NO_CHANGE);  // nothing was asked for yet
        CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_RESTART_SERVICE, s.serial) == FOXAPI_OK);
        CHECK(!bannerUp(app));
        CHECK(settled(app, 10000));  // the restarted service lets the stuck call come back
        const int madeBefore = g_made.load();
        CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_SERVICE_RESTARTED, 0) == FOXAPI_OK);
        const bool reopened = Access::waitOpen(app);
        CHECK(reopened);
        CHECK(g_made.load() == madeBefore + 1);
        CHECK(Access::deviceArgs(app) == kArgs);
        CHECK(std::fabs(Access::radioCentre(app) - 145.0e6) < 1.0);
    }
}

// WHAT THE USER ASKED FOR WHILE THE SDRPLAY RADIO IS SLOW. At 0.99.117 a tune was over before anything else could happen, so what the radio read back was what
// the user had asked for. On the lane the readback is the OLD frequency until the retune has been answered: the settings saved at quit, the next step of a tuning
// wheel and the radio chosen next must all start from what was asked, not from that.
void sdrPlayAskedCases(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake, const std::string& stage) {
    std::printf("  what was asked while the radio is slow: saved, stepped from and carried\n");
    CHECK(settled(app, 10000));
    Access::retune(app, 104.0e6);
    CHECK(settled(app, 10000));
    CHECK(std::fabs(Access::radioCentre(app) - 104.0e6) < 1.0);

    // A retune waiting behind a call that is out: the final save at quit must hold it, because a quit now never sends it.
    fake.delayUpdates(700);
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, -29.0)) < 1000);
    Access::retune(app, 105.2e6);
    double saved = Access::savedCentre(app);
    std::printf("    queued retune to 105.2 MHz: saved %.4f MHz, the radio still on %.4f MHz\n", saved / 1e6, Access::radioCentre(app) / 1e6);
    CHECK(std::fabs(saved - 105.2e6) < 1.0);
    fake.clearUpdateDelayOnceTaken();
    CHECK(settled(app, 10000));
    CHECK(std::fabs(Access::radioCentre(app) - 105.2e6) < 1.0);
    CHECK(std::fabs(Access::savedCentre(app) - 105.2e6) < 1.0);

    // A retune that is itself out.
    fake.delayUpdates(700);
    Access::retune(app, 106.3e6);
    saved = Access::savedCentre(app);
    std::printf("    retune to 106.3 MHz still out: saved %.4f MHz\n", saved / 1e6);
    CHECK(std::fabs(saved - 106.3e6) < 1.0);
    fake.clearUpdateDelayOnceTaken();
    CHECK(settled(app, 10000));

    // Two steps of the tuning wheel while the first is still out: each from where the one before it was going.
    const double base = Access::radioCentre(app);
    fake.delayUpdates(900);
    const FoxCommand up = cmd::makeNumInt(FOXAPI_OP_STEP_TUNE, 100000.0, 1);
    CHECK(Access::apply(app, up).status == FOXAPI_OK);
    std::this_thread::sleep_for(Ms(120));  // (past the 50 ms the retune pacing holds a burst for)
    CHECK(Access::apply(app, up).status == FOXAPI_OK);
    fake.clearUpdateDelayOnceTaken();
    CHECK(settled(app, 10000));
    pumpFor(app, 200);
    CHECK(settled(app, 10000));
    std::printf("    two 100 kHz steps while slow: moved %.1f kHz\n", (Access::radioCentre(app) - base) / 1e3);
    CHECK(std::fabs(Access::radioCentre(app) - (base + 200000.0)) < 1.0);

    // A retune the radio refuses, and one the user cancels, are not what is saved afterwards: the radio's own figure is.
    fake.delayUpdates(700);
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, -28.0)) < 1000);
    const double kept = Access::radioCentre(app);
    Access::retune(app, 3.0e9);  // outside the RSP's range
    fake.clearUpdateDelayOnceTaken();
    CHECK(settled(app, 10000));
    CHECK(std::fabs(Access::savedCentre(app) - kept) < 1.0);

    fake.delayUpdates(4500);
    const auto t0 = std::chrono::steady_clock::now();
    Access::retune(app, 107.1e6);  // itself out when it is cancelled
    fake.clearUpdateDelayOnceTaken();
    Access::Slow s;
    long long at = 0;
    CHECK(waitBanner(app, t0, 6000, s, at));
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_OK);
    CHECK(std::fabs(Access::savedCentre(app) - kept) < 1.0);
    CHECK(settled(app, 12000));
    CHECK(std::fabs(Access::radioCentre(app) - kept) < 1.0);

    // Another radio chosen with the retune still waiting: it is given the frequency asked for. (Held only just past the pass's 250 ms: a swap that finds the
    // service not answered after the driver's one second gives the SDRplay session up, and every SDRplay case after it fails - seen once in 60 runs at 700 ms.)
    fake.delayUpdates(kSwapHoldMs);
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, -26.5)) < 1000);
    Access::retune(app, 108.4e6);
    fake.clearUpdateDelayOnceTaken();
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(Access::waitOpen(app));
    CHECK(settled(app, 10000));  // (the other fake's tune is on its own lane in this test)
    std::printf("    the next radio, chosen with a retune to 108.4 MHz waiting: %.4f MHz\n", Access::radioCentre(app) / 1e6);
    CHECK(std::fabs(Access::radioCentre(app) - 108.4e6) < 1.0);
    pumpFor(app, 1500);  // the SDRplay call comes back and that radio is released
    Access::choose(app, kArgs);
    CHECK(Access::waitOpen(app));
    (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_RUN, 1));
    std::this_thread::sleep_for(Ms(300));
}

// AUTOMATIC GAIN SWITCHED OFF, ANSWERED LATE. Leaving it, every stage is given its manual value again; those writes belong to the change and follow the service's
// answer. (The driver refuses a write while another waits for the service, and returns "not yet" for the late one itself.)
void sdrPlayLateAutoGainCase(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake, const std::string& stage) {
    std::printf("  automatic gain off, answered late: the manual gains are still put back\n");
    CHECK(settled(app, 10000));
    (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 0));
    CHECK(settled(app, 10000));
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, -40.0)) < 1000);
    CHECK(settled(app, 10000));
    (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 1));
    CHECK(settled(app, 10000));
    const std::vector<std::string> stages = Access::gainNames(app);
    CHECK(stages.size() >= 2);
    {
        std::lock_guard<std::mutex> lk(g_gainMutex);
        g_gainTaken.clear();
        g_gainRefused.clear();
    }
    fake.delayUpdates(1500);  // past the driver's own one-second wait: the answer is a late one
    (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_SET_DEVICE_AGC, 0));
    fake.clearUpdateDelayOnceTaken();
    CHECK(settled(app, 10000));
    pumpFor(app, 300);
    std::string taken, refused;
    {
        std::lock_guard<std::mutex> lk(g_gainMutex);
        taken = g_gainTaken;
        refused = g_gainRefused;
    }
    std::printf("    gain writes taken after it: %s refused: %s; shown %s %.1f\n", taken.c_str(), refused.c_str(), stage.c_str(), Access::shownGain(app, stage));
    for (const std::string& n : stages) { CHECK(taken.find("[" + n + "]") != std::string::npos); }
    CHECK(refused.empty());
    CHECK(std::fabs(Access::radioGain(app, stage) - (-40.0)) < 0.6);
    CHECK(std::fabs(Access::shownGain(app, stage) - (-40.0)) < 0.6);
}

// THE LANE'S RETUNE THROUGH THE CONVERTER AND THE CRYSTAL CORRECTION. The worker calls the radio itself, so the figure is worked out before (Pipeline::planTune)
// and the view's record made after (finishTune): the radio is told the converted, corrected frequency, and the view reads the air frequency back exactly.
void sdrPlayConverterCase(AppWindow& app) {
    std::printf("  a retune on the lane with an up-converter and a crystal correction\n");
    CHECK(settled(app, 10000));
    Access::setConverterAndPpm(app, 125.0e6, 50.0);
    Access::retune(app, 7.0e6);
    CHECK(settled(app, 10000));
    const double told = Access::toldCentre(app);
    const double air = Access::radioCentre(app);
    const double wanted = cascade::core::ppmRequestHz(125.0e6 + 7.0e6, 50.0);
    std::printf("    air 7.000000 MHz: the radio told %.0f Hz (wanted %.0f), read back %.3f Hz\n", told, wanted, air);
    CHECK(std::fabs(told - wanted) < 0.5);
    CHECK(std::fabs(air - 7.0e6) < 0.05);  // (without the view's record of this tune the readback is a fraction of a hertz out)
    Access::setConverterAndPpm(app, 0.0, 0.0);
    Access::retune(app, 104.0e6);
    CHECK(settled(app, 10000));
}

// THE PATH THAT SHIPS, left while a call is inside it: another source chosen with an SDRplay setting still on the lane. The pass waits only what the radio's stop
// is allowed (the driver's own bound on its lock), the radio is not destroyed under the call, and it opens again afterwards. (The service here answers inside the
// driver's own one-second wait. A stop that finds a control the service has NOT answered gives it up and the process's SDRplay session with it: that is the
// driver's rule since 0.99.50, unchanged, and why this case is not held longer.)
void sdrPlayLeftCases(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake, const std::string& stage) {
    std::printf("  a source chosen while a call is inside the SDRplay radio\n");
    CHECK(settled(app, 10000));
    fake.delayUpdates(kSwapHoldMs);  // (see sdrPlayAskedCases)
    CHECK(Access::onePassMs(app, gainDrag(stage, 2, -26.0)) < 1000);
    fake.clearUpdateDelayOnceTaken();
    CHECK(Access::laneBusy(app));
    const auto swapAt = std::chrono::steady_clock::now();
    Access::chooseGenerator(app);
    const long long swap = msSince(swapAt);
    std::printf("    the swap took %lld ms\n", swap);
    CHECK(swap < 4000);
    CHECK(!Access::laneBusy(app));
    CHECK(!bannerUp(app));
    pumpFor(app, 3500);  // the call comes back on its worker, and the radio is released there
    Access::choose(app, kArgs);
    CHECK(Access::waitOpen(app));
    CHECK(Access::deviceArgs(app) == kArgs);
}

void otherRadioCases(AppWindow& app) {
    std::printf("  a radio that is not an SDRplay: its limit, its banner, no restart key\n");
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(Access::waitOpen(app));
    const std::string stage = Access::gainName(app);
    CHECK(stage == "TUNER");
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, 10.0)) < 1000);
    CHECK(settled(app, 10000));  // (the baseline is in the radio before the next write is made slow)
    engine_api_test::fakeRadioDelayCalls(6500);
    const auto t0 = std::chrono::steady_clock::now();
    const long long took = Access::onePassMs(app, gainDrag(stage, 4, 20.0));
    engine_api_test::fakeRadioClearDelayOnceTaken();
    std::printf("    one pass of 4 gain commands, call held 6500 ms: %lld ms\n", took);
    CHECK(took < 1000);
    Access::Slow s;
    long long at = 0;
    CHECK(waitBanner(app, t0, 8000, s, at));
    std::printf("    banner after %lld ms: \"%s\" sdrplay %d\n", at, s.name.c_str(), s.sdrplay ? 1 : 0);
    CHECK(at >= 4900 && at < 6400);
    CHECK(!s.sdrplay && !s.open);
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_RESTART_SERVICE, s.serial) == FOXAPI_UNSUPPORTED);
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_OK);
    CHECK(settled(app, 10000));
    CHECK(std::fabs(Access::radioGain(app, stage) - 10.0) < 0.05);
    CHECK(std::fabs(Access::shownGain(app, stage) - 10.0) < 0.05);

    std::printf("  a source chosen while a call is inside the radio: no wait, no crash\n");
    engine_api_test::fakeRadioDelayCalls(3000);
    CHECK(Access::onePassMs(app, gainDrag(stage, 2, 30.0)) < 1000);
    engine_api_test::fakeRadioClearDelayOnceTaken();
    const int liveBefore = engine_api_test::fakeRadioLive().load();
    const auto swapAt = std::chrono::steady_clock::now();
    Access::chooseGenerator(app);
    std::printf("    the swap took %lld ms; radios open: %d then %d\n", msSince(swapAt), liveBefore, engine_api_test::fakeRadioLive().load());
    CHECK(msSince(swapAt) < 1500);
    CHECK(engine_api_test::fakeRadioLive().load() == liveBefore);  // not destroyed under the call
    pumpFor(app, 3500);
    CHECK(engine_api_test::fakeRadioLive().load() == liveBefore - 1);  // released when it came back
    CHECK(!bannerUp(app));
}

// A REFUSAL THE RADIO GIVES AFTER IT HAS BEEN LEFT IS STILL REPORTED. At 0.99.117 the call was over before anything else could happen, so its refusal was
// always said. On the lane a slow call can outlive the radio's selection: the report must not depend on the completion that no longer runs.
void refusalAfterTheRadioIsLeft(AppWindow& app, const fs::path& reports) {
    std::printf("  a radio that refuses (silently) after it has been left: the refusal is still reported\n");
    const struct {
        const char* name;
        bool tune;
        const char* want;
    } cases[] = {{"gain", false, "refused: gain"}, {"tune outside the radio's range", true, "outside the range this radio can do"}};
    for (const auto& one : cases) {
        rr::global().shutdown();
        std::error_code ec;
        fs::remove_all(reports, ec);
        startReporter(reports, /*usageOn=*/true);
        Access::choose(app, engine_api_test::kFakeRadioArgs);
        CHECK(Access::waitOpen(app));
        pumpFor(app, 300);
        engine_api_test::fakeRadioRefuses().store(true);
        engine_api_test::fakeRadioDelayCalls(1500);
        if (one.tune) {
            Access::retune(app, 5.0e6);  // the fake's range is 24 to 1766 MHz
        } else {
            (void)Access::onePassMs(app, gainDrag("TUNER", 1, 12.0));
        }
        CHECK(Access::laneBusy(app));
        Access::chooseGenerator(app);  // left while the call is inside it
        pumpFor(app, 2500);
        engine_api_test::fakeRadioRefuses().store(false);
        engine_api_test::fakeRadioClearDelayOnceTaken();
        const std::string sent = flushReports() + reportFiles(reports);
        const bool said = sent.find(one.want) != std::string::npos;
        std::printf("    %s: reported %d\n", one.name, said ? 1 : 0);
        CHECK(said);
    }
    rr::global().shutdown();
}

void openCases(AppWindow& app) {
    std::printf("  a slow open: the banner, keep waiting, then it opens\n");
    Access::openLimit(500);
    engine_api_test::fakeRadioOpenDelayMs().store(2000);
    auto t0 = std::chrono::steady_clock::now();
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    Access::Slow s;
    long long at = 0;
    CHECK(waitBanner(app, t0, 1500, s, at));
    CHECK(s.open && !s.sdrplay);
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_KEEP_WAITING, s.serial) == FOXAPI_OK);
    CHECK(!bannerUp(app));
    CHECK(Access::waitOpen(app));
    CHECK(!bannerUp(app));

    std::printf("  a slow open cancelled: the radio that was open before comes back\n");
    engine_api_test::fakeRadioOpenDelayMs().store(0);
    Access::chooseGenerator(app);
    Access::choose(app, kArgs);  // the RSPduo is the radio open "before"
    CHECK(Access::waitOpen(app));
    // R1 (review of 0.99.118, engine finding 6): the radio is on 145 MHz when the slow open of the other one is cancelled; it comes back on 145 MHz, not on the
    // generator's frequency (the reopen read the carried centre after the radio had been closed).
    Access::retune(app, 145.0e6);
    CHECK(settled(app, 10000));
    CHECK(std::fabs(Access::radioCentre(app) - 145.0e6) < 1.0);
    engine_api_test::fakeRadioOpenDelayMs().store(2500);
    t0 = std::chrono::steady_clock::now();
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(waitBanner(app, t0, 1500, s, at));
    const auto cancelAt = std::chrono::steady_clock::now();
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_OK);
    const long long cancelTook = msSince(cancelAt);
    std::printf("    cancel returned after %lld ms\n", cancelTook);
    CHECK(cancelTook < 1000);
    engine_api_test::fakeRadioOpenDelayMs().store(0);
    CHECK(Access::waitOpen(app));
    CHECK(Access::deviceArgs(app) == kArgs);
    std::printf("    the radio came back on %.3f MHz\n", Access::radioCentre(app) / 1.0e6);
    CHECK(std::fabs(Access::radioCentre(app) - 145.0e6) < 1.0);
    pumpFor(app, 3000);  // the abandoned open comes back and is closed
    CHECK(Access::deviceArgs(app) == kArgs);

    // THE REOPEN FAILS: the radio that was open before is still the one remembered for the next start (the exit save must not name the generator).
    std::printf("  a slow open cancelled and the radio before it will not reopen: it is still the one remembered\n");
    engine_api_test::fakeRadioOpenDelayMs().store(2500);
    t0 = std::chrono::steady_clock::now();
    Access::choose(app, engine_api_test::kFakeRadioArgs);
    CHECK(waitBanner(app, t0, 1500, s, at));
    g_sdrOpenFails.store(true);
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_CANCEL, s.serial) == FOXAPI_OK);
    engine_api_test::fakeRadioOpenDelayMs().store(0);
    CHECK(pumpUntil(app, [&] { return !Access::opening(app); }, 10000));
    CHECK(!Access::hasDevice(app, 1));
    const std::string kept = Access::restoreKeepKind(app);
    std::printf("    the radio remembered for the next start: \"%s\"\n", kept.c_str());
    CHECK(kept == "sdrplay");
    g_sdrOpenFails.store(false);
    pumpFor(app, 3000);  // (the abandoned open comes back and is closed)
    Access::openLimit(0);
}

void sdrPlayOpenCase(AppWindow& app) {
    std::printf("  a slow SDRplay open: the banner with the restart key, keep waiting, then it opens\n");
    Access::openLimit(500);
    g_sdrOpenDelayMs.store(2000);
    const auto t0 = std::chrono::steady_clock::now();
    Access::choose(app, kArgs);
    Access::Slow s;
    long long at = 0;
    CHECK(waitBanner(app, t0, 1500, s, at));
    CHECK(s.open && s.sdrplay);
    CHECK(choice(app, 1, FOXAPP_RADIO_SLOW_KEEP_WAITING, s.serial) == FOXAPI_OK);
    CHECK(!bannerUp(app));
    CHECK(Access::waitOpen(app));
    CHECK(Access::deviceArgs(app) == kArgs);
    CHECK(!bannerUp(app));
    g_sdrOpenDelayMs.store(0);
    Access::openLimit(0);
}

void twoRadios(AppWindow& app, fakesdrplay::FakeSdrPlayApi& fake) {
    std::printf("  two radios slow at once: two banners\n");
    const cmd::QueuedCommand add = cmd::makeText(FOXAPI_OP_RADIO_ADD, std::string(engine_api_test::kFakeRadioDriver) + ":" + engine_api_test::kFakeRadioArgs);
    const FoxCommandResult added = Access::apply(app, add.c, add.longText);
    CHECK(added.status == FOXAPI_OK);
    CHECK(pumpUntil(app, [&] { return !Access::openingSlot(app, 2) && Access::hasDevice(app, 2); }, 10000));
    Access::choose(app, kArgs);
    CHECK(Access::waitOpen(app));
    std::this_thread::sleep_for(Ms(300));
    const std::string stage = Access::gainName(app);
    fake.delayUpdates(6500);
    engine_api_test::fakeRadioDelayCalls(8000);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(Access::onePassMs(app, gainDrag(stage, 1, -27.0)) < 1000);
    cmd::QueuedCommand second = cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 12.0);
    second.c.target = 2;
    CHECK(Access::onePassMs(app, {second}) < 1000);
    fake.clearUpdateDelayOnceTaken();
    engine_api_test::fakeRadioClearDelayOnceTaken();
    Access::Slow one, two;
    const bool both = pumpUntil(app, [&] { return Access::banner(app, 1, one) && Access::banner(app, 2, two); }, 6400 - msSince(t0));
    std::printf("    both banners at %lld ms: \"%s\" and \"%s\"\n", msSince(t0), one.name.c_str(), two.name.c_str());
    CHECK(both);
    if (both) {
        CHECK(one.sdrplay && !two.sdrplay);
        // An answer is for the radio it names, with that banner's serial.
        CHECK(choice(app, 2, FOXAPP_RADIO_SLOW_CANCEL, two.serial + 7) == FOXAPI_NO_CHANGE);
        CHECK(bannerUp(app, 2));
        CHECK(choice(app, 2, FOXAPP_RADIO_SLOW_KEEP_WAITING, two.serial) == FOXAPI_OK);
        CHECK(!bannerUp(app, 2));
        CHECK(bannerUp(app, 1));
    }
    CHECK(pumpUntil(app, [&] { return !bannerUp(app, 1) && !bannerUp(app, 2); }, 12000));
    pumpFor(app, 3000);
}

// R1 (review of 0.99.118, engine finding 1 and core-2 finding 1, HIGH): A RADIO REMOVED WHILE A DRIVER CALL IS STILL INSIDE IT. Radio 2 to 8 are removed by destroying the
// Receiver, and its pipeline frees the device; the worker holding the setting call then returned into freed memory. The radio must go to the lane, which releases it
// when the call returns (as a source change and the quit already do), and the removal must not wait for the call.
void removedWhileACallIsInside(AppWindow& app) {
    std::printf("  a radio removed while a call is inside it: not destroyed under the call\n");
    CHECK(Access::hasDevice(app, 2));
    CHECK(pumpUntil(app, [&] { return !Access::laneBusySlot(app, 2); }, 12000));
    const int liveBefore = engine_api_test::fakeRadioLive().load();
    engine_api_test::fakeRadioDelayCalls(1500);
    cmd::QueuedCommand gain = cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 7.0);
    gain.c.target = 2;
    CHECK(Access::onePassMs(app, {gain}) < 1000);
    engine_api_test::fakeRadioClearDelayOnceTaken();
    CHECK(Access::laneBusySlot(app, 2));
    const auto t0 = std::chrono::steady_clock::now();
    const FoxCommandResult removed = Access::apply(app, cmd::makeInt(FOXAPI_OP_RADIO_REMOVE, 2));
    const long long took = msSince(t0);
    std::printf("    the removal took %lld ms; radios open: %d then %d\n", took, liveBefore, engine_api_test::fakeRadioLive().load());
    CHECK(removed.status == FOXAPI_OK);
    CHECK(took < 1000);
    CHECK(!Access::hasDevice(app, 2));
    CHECK(engine_api_test::fakeRadioLive().load() == liveBefore);  // not destroyed under the call
    pumpFor(app, 2500);
    CHECK(engine_api_test::fakeRadioLive().load() == liveBefore - 1);  // released when it came back
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_radio_slow_app\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_radio_slow_app_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    // THE DRIVER ALONE: a start the service never answers is bounded. On a fake of
    // its own: the process's SDRplay session is lost afterwards, by design.
    std::printf("  an Init that is not answered: start() gives up inside its wait\n");
    {
        fakesdrplay::FakeSdrPlayApi own;
        own.addRspDuo(kSerial);
        auto s = std::make_unique<src::SdrPlaySource>();
        if constexpr (requires(src::SdrPlaySource& x) { x.setStartWaitForTest(Ms(1)); }) {
            s->setApiForTest(&own.table);
            CHECK(s->open(kArgs));
            s->setStartWaitForTest(Ms(300));
            // An Init that misses the caller's wait is now given the late-answer grace before the radio is given up (drivers finding 4 of the 0.99.118 review,
            // test_sdrplay_slow_init holds that half); a grace no longer than the wait gives it up at once, which is the case this one is about.
            s->setControlGraceForTest(Ms(200));
            own.initDelayMs.store(1500);
            const auto t0 = std::chrono::steady_clock::now();
            const bool started = s->start();
            const long long took = msSince(t0);
            std::printf("    start() answered %d after %lld ms: %s\n", started ? 1 : 0, took, s->lastError());
            CHECK(!started);
            CHECK(took >= 290 && took < 900);
            CHECK(s->faulted());
            const auto t1 = std::chrono::steady_clock::now();
            s.reset();  // no vendor call from the teardown, and no wait for the parked one
            CHECK(msSince(t1) < 500);
            std::this_thread::sleep_for(Ms(1800));  // the late Init comes back into a stranded Link
            own.stopService();
        } else {
            CHECK(false);
        }
    }

    fakesdrplay::FakeSdrPlayApi fake;
    g_fake = &fake;
    fake.addRspDuo(kSerial);

    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    const fs::path reports = scratch / "radio-reports";
    {
        th::TestWindow app;
        startReporter(reports, /*usageOn=*/true);
        Access::choose(app, kArgs);
        const bool opened = Access::waitOpen(app);
        CHECK(opened);
        if (!opened) { return testSummary("test_radio_slow_app"); }
        (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_RUN, 1));
        fake.startService(2016, std::chrono::microseconds(1000), Ms(60000));
        std::this_thread::sleep_for(Ms(300));
        const std::string stage = Access::gainName(app);
        CHECK(!stage.empty());
        std::printf("  gain stage: %s\n", stage.c_str());

        sdrPlayCases(app, fake, stage);
        (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_RUN, 1));  // (the radio reopened after the restart is running again for the next case)
        std::this_thread::sleep_for(Ms(300));
        sdrPlayAskedCases(app, fake, stage);
        sdrPlayLateAutoGainCase(app, fake, stage);
        sdrPlayConverterCase(app);
        sdrPlayLeftCases(app, fake, stage);
        otherRadioCases(app);

        std::printf("  the reports, usage reporting on\n");
        const std::string sent = flushReports() + reportFiles(reports);
        CHECK(sent.find("slow to answer: gain change, waited ") != std::string::npos);
        CHECK(sent.find("the user kept waiting") != std::string::npos);
        CHECK(sent.find("the user cancelled") != std::string::npos);
        const std::size_t at = sent.find("slow to answer");
        if (at != std::string::npos) { std::printf("    e.g. %s\n", sent.substr(at, 90).c_str()); }

        std::printf("  usage reporting off: nothing of it is kept or sent\n");
        rr::global().shutdown();
        std::error_code rec;
        fs::remove_all(reports, rec);
        startReporter(reports, /*usageOn=*/false);
        Access::choose(app, engine_api_test::kFakeRadioArgs);
        CHECK(Access::waitOpen(app));
        engine_api_test::fakeRadioDelayCalls(5600);
        CHECK(Access::onePassMs(app, gainDrag("TUNER", 1, 25.0)) < 1000);
        engine_api_test::fakeRadioClearDelayOnceTaken();
        CHECK(settled(app, 12000));
        pumpFor(app, 300);
        const std::string posted = flushReports();
        const std::string kept = reportFiles(reports);
        std::printf("    posted %zu bytes; on disk %zu bytes: %s\n", posted.size(), kept.size(), kept.c_str());
        CHECK(posted.empty());
        const std::string off = posted + kept;
        CHECK(off.find("slow to answer") == std::string::npos);
        CHECK(off.find("waited ") == std::string::npos);
        rr::global().shutdown();
        Access::chooseGenerator(app);

        refusalAfterTheRadioIsLeft(app, reports);
        Access::chooseGenerator(app);
        openCases(app);
        Access::chooseGenerator(app);
        sdrPlayOpenCase(app);
        Access::chooseGenerator(app);
        twoRadios(app, fake);
        removedWhileACallIsInside(app);

        std::printf("  quit while a call is inside a radio\n");
        Access::choose(app, engine_api_test::kFakeRadioArgs);
        if (Access::waitOpen(app)) {
            engine_api_test::fakeRadioDelayCalls(1500);
            (void)Access::onePassMs(app, gainDrag("TUNER", 1, 5.0));
            engine_api_test::fakeRadioClearDelayOnceTaken();
        }
    }
    std::this_thread::sleep_for(Ms(2000));  // the call that was inside the radio at the quit comes back

    std::printf("  quit while a call is inside the SDRplay radio\n");
    {
        th::TestWindow last;
        Access::choose(last, kArgs);
        const bool open = Access::waitOpen(last);
        CHECK(open);
        if (open) {
            (void)Access::apply(last, cmd::makeInt(FOXAPI_OP_RUN, 1));
            std::this_thread::sleep_for(Ms(300));
            fake.delayUpdates(2000);
            CHECK(Access::onePassMs(last, gainDrag(Access::gainName(last), 1, -24.0)) < 1000);
            fake.clearUpdateDelayOnceTaken();
            CHECK(Access::laneBusy(last));
        }
    }
    std::this_thread::sleep_for(Ms(2500));
    ImGui::DestroyContext();
    fake.stopService();
    fs::remove_all(scratch, ec);
    return testSummary("test_radio_slow_app");
}
