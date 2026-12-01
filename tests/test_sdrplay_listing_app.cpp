// CF3 FOLLOW-ON (crash triage, group 956570bb72, 0.99.117 "wireCFacts" freeze):
// A NATIVE LISTING DOES NOT HOLD THE ENGINE CONTROL THREAD FOR THE SDRPLAY
// SERVICE. The log of that report: "listing native radios", then 3.2 s later
// "SDRplay enumeration abandoned - the SDRplay service did not answer within
// 3 s", on the control thread (scanNative ran enumerateSdrPlay inline).
//
// The engine itself, with the real driver's enumeration on the fake SDRplay API
// whose GetDevices does not come back until told to; a listing is triggered by
// the rescan command and by the hot-plug notice, and the thread that runs it is
// timed. And the second case the triage asks for: with no SDRplay library there
// is nothing to wait for at all.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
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
namespace cmd = cascade::core::cmd;
using Ms = std::chrono::milliseconds;

namespace {

fakesdrplay::FakeSdrPlayApi* g_fake = nullptr;

std::vector<src::NativeDeviceInfo> sdrPlayList() { return src::enumerateSdrPlayWith(g_fake->table); }
std::vector<src::NativeDeviceInfo> otherRows() {
    return {{engine_api_test::kFakeRadioDriver, "Mock RTL-SDR (serial 00000001)", engine_api_test::kFakeRadioArgs}};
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

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        cascade::engine::Engine::testHooks_.nativeScan = &otherRows;
        cascade::engine::Engine::testHooks_.sdrPlayList = &sdrPlayList;
        cascade::engine::Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    // The rescan command, timed on the thread that applies it.
    static long long rescanMs(AppWindow& a) {
        long long took = 0;
        passseam::on(th::engine(a), [&] {
            const cmd::QueuedCommand q{cmd::make(FOXAPI_OP_SCAN_DEVICES), {}};
            const auto t0 = std::chrono::steady_clock::now();
            (void)th::engine(a).applyCommand(q.c, q.longText);
            took = msSince(t0);
        });
        return took;
    }
    // The hot-plug notice's own pass step, timed.
    static long long hotplugMs(AppWindow& a) {
        long long took = 0;
        passseam::on(th::engine(a), [&] {
            th::engine(a).hotplugArr_.store(1);
            th::engine(a).hotplugSettled_.store(true);
            const auto t0 = std::chrono::steady_clock::now();
            th::engine(a).pumpHotplug();
            took = msSince(t0);
        });
        return took;
    }
    // One of the engine's once-a-pass polls, timed.
    static long long pollMs(AppWindow& a) {
        long long took = 0;
        passseam::custom(th::engine(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            th::engine(a).pollSourceAsync();
            took = msSince(t0);
        });
        return took;
    }
    // The listing a start-up restore of an SDRplay radio makes: it waits for the answer.
    static long long restoreListingMs(AppWindow& a) {
        long long took = 0;
        passseam::on(th::engine(a), [&] {
            const auto t0 = std::chrono::steady_clock::now();
            th::engine(a).scanNative(/*waitForSdrPlay=*/true);
            took = msSince(t0);
        });
        return took;
    }
    static int sdrPlayRows(AppWindow& a) {
        return passseam::read<int>(th::engine(a), [&] {
            int n = 0;
            for (const auto& d : th::engine(a).nativeDevices_) { n += d.driver == "sdrplay" ? 1 : 0; }
            return n;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

namespace {

// Passes until `what`; the longest single poll is kept.
bool pumpUntil(AppWindow& app, const std::function<bool()>& what, long long ms, long long* longest = nullptr) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < ms) {
        const long long one = Access::pollMs(app);
        if (longest != nullptr && one > *longest) { *longest = one; }
        if (what()) { return true; }
        std::this_thread::sleep_for(Ms(10));
    }
    return false;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_sdrplay_listing_app\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_sdrplay_listing_app_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    // Static: a worker the driver abandons may outlive main's frame.
    static fakesdrplay::FakeSdrPlayApi fake;
    g_fake = &fake;
    fake.addRspDuo("FAKEDUO01");

    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    {
        th::TestWindow app;

        std::printf("  a listing the service answers at once\n");
        {
            const long long took = Access::rescanMs(app);
            const int atReturn = Access::sdrPlayRows(app);
            std::printf("    rescan: %lld ms, SDRplay rows at return %d\n", took, atReturn);
            CHECK(took < 1000);
            // Usually there when the command returns. On a loaded PC the answer can miss the 500 ms the pass waits (seen at 100%% CPU): then it
            // arrives on a later pass, which is the contract - not within the call.
            CHECK(pumpUntil(app, [&] { return Access::sdrPlayRows(app) == 1; }, 8000));
        }

        std::printf("  rescan while the service does not answer: the pass goes on, the rows arrive when it does\n");
        {
            fake.insideGetDevices = false;
            fake.releaseHang = false;
            fake.hangInGetDevices = true;
            fake.addRspDuo("FAKEDUO02");  // what the late answer will list
            std::thread letGo([] {
                std::this_thread::sleep_for(Ms(1800));
                g_fake->hangInGetDevices = false;
                g_fake->releaseHang = true;
            });
            const long long took = Access::rescanMs(app);
            std::printf("    rescan: %lld ms\n", took);
            CHECK(took < 1000);
            CHECK(Access::sdrPlayRows(app) == 1);  // the last answer's rows meanwhile
            long long longest = 0;
            // A second listing while the first is out: no second wait.
            const long long again = Access::rescanMs(app);
            std::printf("    a second rescan meanwhile: %lld ms\n", again);
            CHECK(again < 250);
            const bool arrived = pumpUntil(app, [&] { return Access::sdrPlayRows(app) == 2; }, 8000, &longest);
            std::printf("    the new rows arrived: %d (longest pass poll %lld ms)\n", arrived ? 1 : 0, longest);
            CHECK(arrived);
            CHECK(longest < 1000);
            letGo.join();
        }

        std::printf("  the listing a start-up restore of an SDRplay radio makes has its row when it returns\n");
        {
            fake.insideGetDevices = false;
            fake.releaseHang = false;
            fake.hangInGetDevices = true;
            fake.addRspDuo("FAKEDUO03");
            std::thread letGo([] {
                std::this_thread::sleep_for(Ms(1200));
                g_fake->hangInGetDevices = false;
                g_fake->releaseHang = true;
            });
            const long long took = Access::restoreListingMs(app);
            std::printf("    restore listing: %lld ms, SDRplay rows %d\n", took, Access::sdrPlayRows(app));
            CHECK(took >= 1100 && took < 3000);
            CHECK(Access::sdrPlayRows(app) == 3);
            letGo.join();
        }

        std::printf("  hot-plug while the service never answers: the pass goes on, and the listing still says the service did not answer\n");
        {
            fake.insideGetDevices = false;
            fake.leftGetDevices = false;
            fake.releaseHang = false;
            fake.hangInGetDevices = true;
            const long long took = Access::hotplugMs(app);
            std::printf("    hot-plug pass: %lld ms\n", took);
            CHECK(took < 1000);
            long long longest = 0;
            const bool said = pumpUntil(app, [&] { return src::sdrPlayLastEnumerationSkip().find("did not answer") != std::string::npos && Access::sdrPlayRows(app) == 0; }, 8000, &longest);
            std::printf("    after the driver's 3 s: \"%.80s\" (longest pass poll %lld ms)\n", src::sdrPlayLastEnumerationSkip().c_str(), longest);
            CHECK(said);
            CHECK(longest < 1000);
        }

        std::printf("  no SDRplay library: no wait, and no talk of a service that did not answer\n");
        {
            // (The driver's 60 s hold-off from the case above is still armed.)
            fakesdrplay::FakeSdrPlayApi& f = *g_fake;
            f.table.resolved = false;
            const long long took = Access::rescanMs(app);
            const std::string skip = src::sdrPlayLastEnumerationSkip();
            std::printf("    rescan: %lld ms, skip \"%.80s\"\n", took, skip.c_str());
            CHECK(took < 1000);
            CHECK(skip.find("did not answer") == std::string::npos);
            CHECK(!skip.empty());
            // Not even behind a lock somebody else holds.
            {
                std::unique_lock<std::mutex> held;
                std::thread holder;
                std::atomic<bool> holding{false};
                std::atomic<bool> release{false};
                holder = std::thread([&] {
                    std::lock_guard<std::mutex> lk(f.table.sessionMutex);
                    holding = true;
                    while (!release.load()) { std::this_thread::sleep_for(Ms(2)); }
                });
                while (!holding.load()) { std::this_thread::sleep_for(Ms(1)); }
                const auto t0 = std::chrono::steady_clock::now();
                const std::size_t n = src::enumerateSdrPlayWith(f.table).size();
                const long long direct = msSince(t0);
                release = true;
                holder.join();
                std::printf("    the driver alone: %lld ms, %zu rows\n", direct, n);
                CHECK(n == 0);
                CHECK(direct < 100);
                CHECK(src::sdrPlayLastEnumerationSkip().find("did not answer") == std::string::npos);
            }
            f.table.resolved = true;
        }
    }
    // Let the abandoned worker out of the fake before it goes.
    g_fake->hangInGetDevices = false;
    g_fake->releaseHang = true;
    for (int i = 0; i < 400 && !g_fake->leftGetDevices.load(); ++i) { std::this_thread::sleep_for(Ms(5)); }
    std::this_thread::sleep_for(Ms(100));
    ImGui::DestroyContext();
    fs::remove_all(scratch, ec);
    return testSummary("test_sdrplay_listing_app");
}
