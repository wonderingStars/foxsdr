// Tests for ui/setup_window.slint (0.99.121, lane SW1): the first-run setup window, drawn headless (the software renderer, no OS window, nothing on the owner's desktop) from the REAL host
// (core/setup_host) over stand-in radios, sound and plugin store. Every screen of the mock-up is rendered and saved as a PNG for the picture page; the window's presses are checked to reach the host.
//
// FOXSDR_SETUP_PICTURES=<folder> names where the PNGs go (default: the system temp folder). No radio, no driver, no sound, no network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <chrono>
#include <vector>

#include "setup_win_publish.hpp"
#include "render_harness.hpp"
#include "core/countries.hpp"
#include "setup_host_world.hpp"
#include "test_check.hpp"

namespace {

namespace fs = std::filesystem;
using namespace shw;
using foxsdr::slinttest::Frame;
using B = sc::Button;

fs::path g_out;
const std::uint32_t kW = 760, kH = 680;

// Draws what the host says now, saves it as <folder>/<name>.png, and returns the frame.
Frame draw(Rig& r, slint::ComponentHandle<SetupWindow>& win, const char* name) {
    unsigned gen = ~0u;
    foxsdr::setupwin::publishView(*win, r.host->view(), gen, true);
    Frame f = foxsdr::slinttest::render(win->window(), kW, kH);
    const std::string path = (g_out / (std::string(name) + ".png")).string();
    CHECK(f.savePng(path));
    return f;
}

// Several of the screens are made by running the host through the stand-in world.
void pictures() {
    foxsdr::slinttest::installHeadlessPlatform();
    auto win = SetupWindow::create();
    std::vector<std::string> acts;
    foxsdr::setupwin::wireActions(*win, [&](const std::string& id, int n, const std::string& t) { acts.push_back(id + "|" + std::to_string(n) + "|" + t); });

    {   // 1 welcome
        Rig r("p01");
        const Frame f = draw(r, win, "01-welcome");
        CHECK(f.countInk(0, 0, kW, kH, foxsdr::slinttest::rgb(0x15171b), 12) > 1000);   // something was drawn
    }
    {   // 2 the radio check running
        Rig r("p02");
        addRtl(r.w.inv, "USB\\A", true);
        CHECK(r.host->act("welcome.start"));
        draw(r, win, "02-radio-check");
    }
    {   // 3 driver missing, 4 retest, 5 ready
        Rig r("p03");
        addRtl(r.w.inv, "USB\\A", false);
        r.w.onInstall = [](World& w) { (void)w; };   // the install changes nothing: the retest waits
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "03-driver-missing");
        CHECK(r.press(B::InstallDriver));
        r.pump(1);
        draw(r, win, "04-retest");
    }
    {
        Rig r("p05");
        addRtl(r.w.inv, "USB\\A", true);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "05-ready");
    }
    {   // 6 install failed
        Rig r("p06");
        addRtl(r.w.inv, "USB\\A", false);
        r.w.installResult = {wu::Outcome::Cancelled, "", true};
        CHECK(r.host->act("welcome.start"));
        r.pump();
        CHECK(r.press(B::InstallDriver));
        r.pump(4);
        draw(r, win, "06-install-failed");
    }
    {   // 7 the maker's own software
        Rig r("p07");
        addRsp(r.w.inv, false, false, false);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "07-maker-software");
    }
    {   // 8 no radio, 8a no signal, 8b busy
        Rig r("p08");
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "08-no-radio");
    }
    {
        Rig r("p08a");
        addRtl(r.w.inv, "USB\\A", true);
        r.w.listenResult = {true, sc::Level::None, ""};
        CHECK(r.host->act("welcome.start"));
        r.pump(8);
        draw(r, win, "08a-no-signal");
    }
    {
        Rig r("p08b");
        addRtl(r.w.inv, "USB\\A", true);
        r.w.openResult.status = sc::OpenStatus::Busy;
        r.w.openResult.holder = "SDR++";
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "08b-busy");
    }
    {   // 8c more than one radio: a good one, a driverless one, one that needs its maker's software
        Rig r("p08c");
        addRtl(r.w.inv, "USB\\A", true);
        addRtl(r.w.inv, "USB\\B", false);
        addRsp(r.w.inv, false, false, false);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        draw(r, win, "08c-more-than-one-radio");
        // a press on the second row's own button reaches the host
        acts.clear();
        win->invoke_act("radios.install:1", 0, "");
        CHECK(acts.size() == 1);
    }
    {   // 9 to 17: one run
        Rig r("p09");
        addRtl(r.w.inv, "USB\\A", true);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        CHECK(r.press(B::Next));
        draw(r, win, "09-sound");
        CHECK(r.host->act("sound.yes"));
        CHECK(r.host->act("ant.toggle", 0));
        CHECK(r.host->act("ant.toggle", 3));
        draw(r, win, "10-antennas");
        CHECK(r.host->act("next"));
        const auto cs = cascade::core::countries();
        int gb = -1;
        for (std::size_t i = 0; i < cs.size(); ++i) { if (std::string_view(cs[i].code) == "GB") { gb = static_cast<int>(i); } }
        CHECK(r.host->act("loc.country", gb));
        CHECK(r.host->act("loc.town", 0, "Man"));
        draw(r, win, "11-location");
        CHECK(r.host->act("loc.place", 0));
        CHECK(r.host->act("next"));
        draw(r, win, "12-plugins-ask");
        CHECK(r.host->act("plug.choose"));
        draw(r, win, "13-plugins-choose");
        r.store->hold = true;
        CHECK(r.host->act("plug.tickall"));
        CHECK(r.host->act("plug.install"));
        r.pump(1, 10);
        draw(r, win, "14-plugins-installing");
        r.store->hold = false;
        for (int i = 0; i < 2000 && !r.host->flow().pluginsInstalledDone(); ++i) { r.pump(1, 20); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }   // the installs run on their own thread: real time passes
        draw(r, win, "14b-plugins-installed");
        CHECK(r.host->act("next"));
        draw(r, win, "15-look");
        CHECK(r.host->act("look", 0, "standard"));
        CHECK(r.host->act("next"));
        draw(r, win, "16-privacy");
        CHECK(r.host->act("privacy", 1));
        CHECK(r.host->act("finish"));
        draw(r, win, "17-done");
    }
    {   // the stop screen, and the existing-user sheet
        Rig r("p-blocked", Origin::NewProfile, RunGuard::Elevated);
        draw(r, win, "A6-blocked");
    }
    {
        Rig r("p-sheet", Origin::Rerun, RunGuard::Ok, SetupHost::Mode::Sheet);
        draw(r, win, "A5-fix-sheet");
    }
}

// The window's presses reach the host, and a press of the primary key is where the mock-up puts it: the right of the foot.
void pressesReach() {
    auto win = SetupWindow::create();
    Rig r("click");
    addRtl(r.w.inv, "USB\\A", true);
    foxsdr::setupwin::wireActions(*win, [&](const std::string& id, int n, const std::string& t) { (void)r.host->act(id, n, t); });
    unsigned gen = ~0u;
    foxsdr::setupwin::publishView(*win, r.host->view(), gen, true);
    (void)foxsdr::slinttest::render(win->window(), kW, kH);
    CHECK(r.screen() == Screen::Welcome);
    foxsdr::slinttest::click(win->window(), static_cast<float>(kW) - 90.0f, static_cast<float>(kH) - 35.0f);   // "Get started"
    CHECK(r.screen() == Screen::Radio);
}

// 0.99.122: THE FOOT'S DIVIDING LINE is the first row of the foot band. It had no y of its own, so Slint centred it in the band and drew it through "Not now" and "Save".
void footLine() {
    auto win = SetupWindow::create();
    Rig r("foot");
    addRtl(r.w.inv, "USB\\A", true);
    unsigned gen = ~0u;
    foxsdr::setupwin::publishView(*win, r.host->view(), gen, true);
    const Frame f = foxsdr::slinttest::render(win->window(), kW, kH);
    const auto strip = f.at(5, kH - 10);
    CHECK(!f.near(5, kH - 70, strip, 1));   // the line
    int stray = 0, at = -1;
    for (int y = kH - 69; y < kH; ++y) {
        if (!f.near(5, y, strip, 1)) { ++stray; at = y; }
    }
    CHECK(stray == 0);
    if (stray != 0) { std::printf("      %d rows below the foot's top are not the foot's ground (the last at y=%d of %d)\n", stray, at, kH); }
}

}  // namespace

int main() {
    const char* dir = std::getenv("FOXSDR_SETUP_PICTURES");
    g_out = dir != nullptr && dir[0] != '\0' ? fs::path(dir) : fs::temp_directory_path() / "foxsdr_setup_pictures";
    fs::create_directories(g_out);
    baseDir() = fs::temp_directory_path() / ("setup_window_" + std::to_string(std::rand()));
    fs::remove_all(baseDir());
    fs::create_directories(baseDir());
    pictures();
    pressesReach();
    footLine();
    std::error_code ec;
    fs::remove_all(baseDir(), ec);
    std::printf("pictures in %s\n", g_out.string().c_str());
    return testSummary("test_slint_setup_window");
}
