// CF3, END TO END: the real engine with the real SDRplay driver on the fake SDRplay API (and the shared fake of another driver), the facts it publishes read
// through the engine's table by the window's own reader (../slow_radio.hpp), the real banner component rendered with those rows, and its real keys clicked -
// each click turned into the command the window sends. A screenshot of each banner is saved beside the test.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

// (Before anything that brings in windows.h: it defines `near`, which the render harness uses as a name.)
#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include "slow_radio_sheet.h"
#include <slint-testing.h>
#include "render_harness.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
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
#include "slow_radio.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace src = cascade::source;
namespace cmd = cascade::core::cmd;
using Ms = std::chrono::milliseconds;

namespace {

const std::string kArgs = "serial=FAKEDUO01";
fakesdrplay::FakeSdrPlayApi* g_fake = nullptr;

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return engine_api_test::makeFakeRadio(kind); }
    auto s = std::make_unique<src::SdrPlaySource>();
    s->setApiForTest(&g_fake->table);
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

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeRadio;
        cascade::engine::Engine::testHooks_.nativeScan = &scan;
        cascade::engine::Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
        // In the product only SDRplay's settings leave the control thread (0.99.118). The "another driver" banner below - the same one with no restart key - is
        // drawn for the other fake switched on here, so the window's own rule for that key stays tested.
        cascade::engine::Engine::testHooks_.alsoOffControlThread = engine_api_test::kFakeRadioDriver;
    }
    // One pass of the engine, published, and the window's look at it.
    static void pass(AppWindow& a) {
        passseam::pass(th::engine(a), [&] {
            th::engine(a).pumpFrameBegin();
            th::engine(a).pumpInputs();
            th::engine(a).pollSourceAsync();
            th::engine(a).pollRadioOps();
            (void)th::engine(a).pumpPublish();
        });
        a.refreshUiState();
    }
    static void choose(AppWindow& a, const std::string& args) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            for (std::size_t i = 0; i < th::engine(a).nativeDevices_.size(); ++i) {
                if (th::engine(a).nativeDevices_[i].args == args) { th::engine(a).selectSource(AppWindow::kNativeRowBase + static_cast<int>(i)); return; }
            }
        });
    }
    static bool opened(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] { return !th::engine(a).rx().deviceOpenPending_ && th::engine(a).rx().device_ != nullptr; });
    }
    static FoxCommandResult apply(AppWindow& a, const cmd::QueuedCommand& q) {
        FoxCommandResult r{};
        passseam::on(th::engine(a), [&] { r = th::engine(a).applyCommand(q.c, q.longText); });
        return r;
    }
    static double gain(AppWindow& a, const std::string& stage) {
        return passseam::read<double>(th::engine(a), [&] { return th::engine(a).rx().device_ == nullptr ? std::nan("") : th::engine(a).rx().device_->gainDb(stage); });
    }
    static bool busy(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).rx().radioOps_.busy(); }); }
    // THE FACTS AS THE TABLE SERVES THEM to a window.
    static std::vector<foxsdr::slintslow::Row> rows(AppWindow& a) {
        return foxsdr::slintslow::readRows([&a](const std::string& key, std::string& out) {
            out = a.uiFact(key.c_str());
            return !out.empty();
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::AppWindow;

namespace {

using Sheet = slint::ComponentHandle<SlowRadioSheet>;

void show(const Sheet& sheet, const std::vector<foxsdr::slintslow::Row>& rows) {
    auto model = std::make_shared<slint::VectorModel<SlowRadioRow>>();
    for (const auto& r : rows) {
        SlowRadioRow row{};
        row.radio = r.radio;
        row.name = slint::SharedString(r.name.c_str());
        row.sdrplay = r.sdrplay;
        row.serial = static_cast<int>(r.serial);
        model->push_back(row);
    }
    sheet->set_rows(model);
    foxsdr::slinttest::settle();
}

std::size_t keys(const Sheet& sheet, const char* label) {
    return slint::testing::ElementHandle::find_by_accessible_label(sheet, label).size();
}

// Clicks the key drawn with `label`, at the middle of where it is drawn.
bool clickKey(const Sheet& sheet, const char* label) {
    const auto all = slint::testing::ElementHandle::find_by_accessible_label(sheet, label);
    if (all.size() == 0) { return false; }
    const auto at = all[0].absolute_position();
    const auto size = all[0].size();
    if (size.width <= 0 || size.height <= 0 || at.x < 0 || at.x + size.width > 900) {
        std::printf("    \"%s\" is not on the sheet: x %.0f width %.0f\n", label, static_cast<double>(at.x), static_cast<double>(size.width));
        return false;
    }
    foxsdr::slinttest::click(sheet->window(), at.x + size.width / 2, at.y + size.height / 2);
    foxsdr::slinttest::settle(Ms(50));
    return true;
}

bool shot(const Sheet& sheet, const fs::path& to) {
    const foxsdr::slinttest::Frame f = foxsdr::slinttest::render(sheet, 900, 96);
    const bool saved = f.savePng(to.string());
    std::printf("    screenshot %s %s\n", saved ? "saved:" : "NOT saved:", to.string().c_str());
    return saved;
}

bool pumpUntil(AppWindow& app, const std::function<bool()>& what, long long ms) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < ms) {
        Access::pass(app);
        if (what()) { return true; }
        std::this_thread::sleep_for(Ms(15));
    }
    return false;
}

const char* const kRestartLabel = "Restart the SDRplay service (Windows may ask for admin)";

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_slow_radio\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path shots = fs::current_path() / "slow-radio-shots";
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_slint_slow_radio_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    fs::create_directories(shots, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    foxsdr::slinttest::installHeadlessPlatform();
    fakesdrplay::FakeSdrPlayApi fake;
    g_fake = &fake;
    fake.addRspDuo("FAKEDUO01");
    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    {
        th::TestWindow app;
        auto sheet = SlowRadioSheet::create();
        std::vector<std::tuple<int, int, int>> clicked;
        sheet->on_choose([&](int radio, int what, int serial) {
            clicked.emplace_back(radio, what, serial);
            (void)Access::apply(app, foxsdr::slintslow::answer(radio, what, static_cast<std::uint64_t>(serial)));
        });
        sheet->show();

        // --- the SDRplay banner ----------------------------------------------------------------------------------------------------------------
        Access::choose(app, kArgs);
        CHECK(pumpUntil(app, [&] { return Access::opened(app); }, 20000));
        (void)Access::apply(app, cmd::QueuedCommand{cmd::makeInt(FOXAPI_OP_RUN, 1), {}});
        fake.startService(2016, std::chrono::microseconds(1000), Ms(60000));
        std::this_thread::sleep_for(Ms(300));
        pumpUntil(app, [] { return false; }, 200);
        CHECK(Access::rows(app).empty());
        const double before = Access::gain(app, "IF");
        fake.updateDelayMs.store(9000);
        (void)Access::apply(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "IF", 0, 0, -31.0));
        fake.updateDelayMs.store(0);
        std::vector<foxsdr::slintslow::Row> rows;
        CHECK(pumpUntil(app, [&] { rows = Access::rows(app); return !rows.empty(); }, 6000));
        CHECK(rows.size() == 1 && rows[0].radio == 1 && rows[0].sdrplay && rows[0].name == "SDRplay RSPduo");
        show(sheet, rows);
        CHECK(keys(sheet, "The SDRplay RSPduo is slow to respond.") == 1);
        CHECK(keys(sheet, "Keep waiting") == 1);
        CHECK(keys(sheet, "Cancel") == 1);
        CHECK(keys(sheet, kRestartLabel) == 1);
        CHECK(shot(sheet, shots / "banner-sdrplay.png"));
        CHECK(clickKey(sheet, "Keep waiting"));
        CHECK(clicked.size() == 1 && std::get<1>(clicked.back()) == FOXAPP_RADIO_SLOW_KEEP_WAITING);
        CHECK(pumpUntil(app, [&] { return Access::rows(app).empty(); }, 1000));
        // It comes back after another limit; this time Cancel.
        CHECK(pumpUntil(app, [&] { rows = Access::rows(app); return !rows.empty(); }, 5000));
        show(sheet, rows);
        CHECK(clickKey(sheet, "Cancel"));
        CHECK(clicked.size() == 2 && std::get<1>(clicked.back()) == FOXAPP_RADIO_SLOW_CANCEL);
        CHECK(pumpUntil(app, [&] { return !Access::busy(app); }, 12000));
        CHECK(Access::rows(app).empty());
        CHECK(std::fabs(Access::gain(app, "IF") - before) < 0.6);
        show(sheet, Access::rows(app));
        CHECK(shot(sheet, shots / "banner-gone.png"));

        // --- a late reply closes it ------------------------------------------------------------------------------------------------------------
        fake.updateDelayMs.store(4500);
        (void)Access::apply(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "IF", 0, 0, -29.0));
        fake.updateDelayMs.store(0);
        CHECK(pumpUntil(app, [&] { return !Access::rows(app).empty(); }, 6000));
        CHECK(pumpUntil(app, [&] { return Access::rows(app).empty(); }, 6000));
        CHECK(std::fabs(Access::gain(app, "IF") - (-29.0)) < 0.6);

        // --- another driver: the same banner without the restart key ----------------------------------------------------------------------------
        Access::choose(app, engine_api_test::kFakeRadioArgs);
        CHECK(pumpUntil(app, [&] { return Access::opened(app); }, 20000));
        engine_api_test::fakeRadioGainDelayMs().store(6500);
        (void)Access::apply(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, 22.0));
        engine_api_test::fakeRadioGainDelayMs().store(0);
        CHECK(pumpUntil(app, [&] { rows = Access::rows(app); return !rows.empty(); }, 8000));
        CHECK(rows.size() == 1 && !rows[0].sdrplay);
        show(sheet, rows);
        CHECK(keys(sheet, "Keep waiting") == 1);
        CHECK(keys(sheet, "Cancel") == 1);
        CHECK(keys(sheet, kRestartLabel) == 0);
        CHECK(shot(sheet, shots / "banner-other-radio.png"));
        CHECK(pumpUntil(app, [&] { return Access::rows(app).empty(); }, 6000));
        CHECK(std::fabs(Access::gain(app, "TUNER") - 22.0) < 0.05);

        // --- two rows, drawn one under the other ------------------------------------------------------------------------------------------------
        show(sheet, {{1, 7, true, false, "SDRplay RSPduo"}, {2, 8, false, false, "Mock RTL-SDR"}});
        CHECK(keys(sheet, "Keep waiting") == 2);
        CHECK(keys(sheet, kRestartLabel) == 1);
        CHECK(shot(sheet, shots / "banner-two.png"));

        // --- the restart follow-up --------------------------------------------------------------------------------------------------------------
        foxsdr::slintslow::RestartFollowUp follow;
        follow.asked(2);
        CHECK(follow.waiting(2));
        CHECK(follow.over(false).empty());
        CHECK(!follow.waiting(2));
        follow.asked(1);
        const auto after = follow.over(true);
        CHECK(after.size() == 1 && after[0].c.ival[0] == FOXAPP_RADIO_SLOW_SERVICE_RESTARTED && after[0].c.num[0] == 1.0);
    }
    ImGui::DestroyContext();
    fake.stopService();
    fs::remove_all(scratch, ec);
    return testSummary("test_slint_slow_radio");
}
