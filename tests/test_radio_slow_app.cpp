// CF3 (0.99.118): NO RADIO SERVICE CALL BLOCKS THE ENGINE CONTROL THREAD.
//
// The 0.99.117 report: an RSPduo, an IF-gain drag, the SDRplay service not
// acknowledging ("IF gain change - no acknowledgement within 500 ms", again and
// again), and the engine pass stalled 6757 ms inside
// SdrPlaySource::updateLocked. Every wait was bounded; the pass applied the
// queued gain commands one after another and paid each of them.
//
// This is the engine itself, with the real SdrPlaySource on the fake SDRplay
// API (tests/sdrplay_fake_api.hpp): the commands of one pass are applied and
// timed.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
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
namespace abi = cascade::source::sdrplay_abi;
using Ms = std::chrono::milliseconds;

namespace {

const char* const kSerial = "FAKEDUO01";
const std::string kArgs = std::string("serial=") + kSerial;

fakesdrplay::FakeSdrPlayApi* g_fake = nullptr;
src::SdrPlaySource* g_source = nullptr;  // the engine's own, valid while it is open

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return nullptr; }
    auto s = std::make_unique<src::SdrPlaySource>();
    s->setApiForTest(&g_fake->table);
    g_source = s.get();
    return s;
}

std::vector<src::NativeDeviceInfo> scan() { return {{"sdrplay", "SDRplay RSPduo", kArgs}}; }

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

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeRadio;
        cascade::engine::Engine::testHooks_.nativeScan = &scan;
        cascade::engine::Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static cascade::engine::Engine& eng(AppWindow& a) { return th::engine(a); }
    // The engine's own part of one pass that matters here: the source polls.
    // (Absent before CF3: the first RED run is against an engine that has no
    // such poll, because it made every driver call on this thread.)
    template <class E>
    static void pollOps(E& e) {
        if constexpr (requires { e.pollRadioOps(); }) { e.pollRadioOps(); }
    }
    static void poll(AppWindow& a) {
        passseam::custom(eng(a), [&] {
            eng(a).pollSourceAsync();
            pollOps(eng(a));
        });
    }
    static bool openFakeRsp(AppWindow& a) {
        int row = -1;
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            for (std::size_t i = 0; i < eng(a).nativeDevices_.size(); ++i) {
                if (eng(a).nativeDevices_[i].args == kArgs) { row = AppWindow::kNativeRowBase + static_cast<int>(i); }
            }
            if (row >= 0) { eng(a).selectSource(row); }
        });
        if (row < 0) {
            std::printf("  the fake radio is not in the native list\n");
            return false;
        }
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(eng(a), [&] { return eng(a).deviceOpenPending_; })) {
            passseam::custom(eng(a), [&] { eng(a).pollSourceAsync(); });
            if (msSince(t0) > 20000) { return false; }
            std::this_thread::sleep_for(Ms(2));
        }
        return passseam::read<bool>(eng(a), [&] {
            if (eng(a).rx().device_ == nullptr) { std::printf("  open failed: row %d, %s\n", row, eng(a).rx().sourceError_.c_str()); }
            return eng(a).rx().device_ != nullptr;
        });
    }
    static FoxCommandResult apply(AppWindow& a, const FoxCommand& c, const std::string& longText = {}) {
        FoxCommandResult r{};
        passseam::on(eng(a), [&] { r = eng(a).applyCommand(c, longText); });
        return r;
    }
    // THE PASS THE REPORT FROZE IN: every queued command applied in one go,
    // timed on the thread that applies them.
    static long long onePassMs(AppWindow& a, const std::vector<cascade::core::cmd::QueuedCommand>& cmds) {
        long long took = 0;
        passseam::on(eng(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            for (const auto& q : cmds) { (void)eng(a).applyCommand(q.c, q.longText); }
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

// Passes until the driver holds `gr` for the IF reduction, or the time is up.
bool pumpUntil(AppWindow& app, const std::function<bool()>& what, int ms) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < ms) {
        Access::poll(app);
        if (what()) { return true; }
        std::this_thread::sleep_for(Ms(10));
    }
    return false;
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

    fakesdrplay::FakeSdrPlayApi fake;
    g_fake = &fake;
    fake.addRspDuo(kSerial);

    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    {
        th::TestWindow app;
        const bool opened = Access::openFakeRsp(app);
        CHECK(opened);
        if (!opened) { return testSummary("test_radio_slow_app"); }
        (void)Access::apply(app, cmd::makeInt(FOXAPI_OP_RUN, 1));
        fake.startService(2016, std::chrono::microseconds(1000), Ms(2000));
        std::this_thread::sleep_for(Ms(300));
        const std::string stage = Access::gainName(app);
        CHECK(!stage.empty());
        std::printf("  gain stage: %s\n", stage.c_str());

        // --- the report: thirteen gain steps in one pass, no acknowledgement ---------------------------------------------------------------------------
        std::printf("  the 0.99.117 report: a gain drag with no acknowledgement\n");
        fake.autoAck = false;
        {
            const long long took = Access::onePassMs(app, gainDrag(stage, 13, -55.0));
            std::printf("    one pass of 13 gain commands, ack never: %lld ms\n", took);
            CHECK(took < 1000);
        }
        (void)pumpUntil(app, [] { return false; }, 1500);
        fake.autoAck = true;

        // --- the brief's delays: the service holds the call 0, 2, 7 and 30 seconds ----------------------------------------------------------------------
        double from = -52.0;  // the IF stage is a reduction: -59 to -20 dB
        for (const int delayMs : {0, 2000, 7000, 30000}) {
            fake.updateDelayMs.store(delayMs);
            const long long took = Access::onePassMs(app, gainDrag(stage, 5, from));
            std::printf("    one pass of 5 gain commands, call held %d ms: %lld ms\n", delayMs, took);
            CHECK(took < 1000);
            from += 5.0;
            // Let the call in flight (and the one coalesced behind it) come back before the next case.
            fake.updateDelayMs.store(0);
            (void)pumpUntil(app, [] { return false; }, delayMs + 1500);
            if (delayMs >= 10000) { break; }  // past the driver's grace the radio is given up, as before
        }
    }
    ImGui::DestroyContext();
    fake.stopService();
    fs::remove_all(scratch, ec);
    return testSummary("test_radio_slow_app");
}
