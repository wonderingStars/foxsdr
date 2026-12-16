// Tests for ui/setup_window.slint (0.99.121, lane SW1): the first-run setup window, drawn headless (the software renderer, no OS window, nothing on the owner's desktop) from the REAL host
// (core/setup_host) over stand-in radios, sound and plugin store. Every screen of the mock-up is rendered and saved as a PNG for the picture page; the window's presses are checked to reach the host.
//
// FOXSDR_SETUP_PICTURES=<folder> names where the PNGs go (default: the system temp folder). No radio, no driver, no sound, no network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <chrono>
#include <vector>

#include "setup_win_publish.hpp"
#include "core/i18n.hpp"
#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>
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
    // the smallest window it can be made (setup_window.slint's min size)
    const Frame small = foxsdr::slinttest::render(win->window(), 640, 560);
    CHECK(small.savePng((g_out / (std::string(name) + "-small.png")).string()));
    (void)foxsdr::slinttest::render(win->window(), kW, kH);
    return f;
}

// THE PERSON WHO UPDATES (0.99.122): the same window over their own settings. A long-time user: an RTL-SDR, a position, usage reports off, two plugins.
struct Updated {
    World w;
    std::shared_ptr<SilentSoundPort> sound = std::make_shared<SilentSoundPort>(std::vector<std::string>{"Speakers", "Headphones"}, 0);
    std::shared_ptr<FakeStore> store = std::make_shared<FakeStore>();
    std::unique_ptr<SetupHost> host;
    explicit Updated(const char* name, const char* found = "rtl") {
        if (std::string(found) == "rtl") { addRtl(w.inv, "USB\\A", true); }
        HostPorts p;
        p.settingsDir = freshDir(name);
        fs::create_directories(p.settingsDir);
        std::ofstream(p.settingsDir / "config.json") << "{}";   // the offer is for a profile that has settings
        p.origin = Origin::Update;
        p.radioHooks = w.hooks();
        p.sound = sound;
        p.plugins = store;
        p.pluginsDir = (p.settingsDir / "plugins").string();
        p.data = &data();
        p.catalogue = catalogue();
        CurrentSettings now;
        now.sourceKind = "rtlsdr";
        now.radioName = "RTL-SDR";
        now.positionSet = true;
        now.latDeg = 52.5;
        now.lonDeg = -1.5;
        now.usageReports = false;
        now.look = Look::Standard;
        now.installedIds = {"cw-decoder", "rtty-decoder"};
        p.current = now;
        p.today = 20000;
        host = std::make_unique<SetupHost>(std::move(p), SetupHost::Mode::Setup);
    }
    void pump(int n = 6) {
        for (int i = 0; i < n; ++i) {
            w.now += 100;
            host->step();
            host->poll();
        }
    }
};

// THE APPROVED PRIVACY TEXT IS ON SCREEN, ALL OF IT, AT THE SMALLEST WINDOW, with town matches showing (0.99.122). Its LAST words are changed and the window drawn
// again: if nothing changes above the foot, the person could not see them.
void privacyIsReadable(slint::ComponentHandle<SetupWindow>& win) {
    const slint::SharedString text = win->get_privacy_line();
    const std::string full(text.data(), text.size());
    CHECK(full.size() > 100);
    if (full.size() <= 100) { return; }
    const slint::SharedString town = win->get_town();
    const auto countries = win->get_countries();
    CHECK(countries->row_count() > 0);
    auto places = std::make_shared<slint::VectorModel<SetupItem>>();   // two town matches, as typing "Man" gives
    for (const char* n : {"Manchester Airport", "Manchester Barton Aerodrome"}) {
        SetupItem it{};
        it.title = n;
        places->push_back(it);
    }
    const auto items = win->get_items();
    win->set_items(places);
    const Frame a = foxsdr::slinttest::render(win->window(), 640, 560);
    win->set_privacy_line(slint::SharedString(full.substr(0, full.size() - 12) + "WWWWWWWWWWW."));
    const Frame b = foxsdr::slinttest::render(win->window(), 640, 560);
    bool seen = false;
    for (int y = 0; y < 560 - 70 && !seen; ++y) {
        for (int x = 0; x < 640 && !seen; ++x) { seen = !b.near(x, y, a.at(x, y), 0); }
    }
    CHECK(seen);
    win->set_privacy_line(text);
    win->set_items(items);
    (void)foxsdr::slinttest::render(win->window(), kW, kH);
}

// The country list opens where it is told to (0.99.122): the same page drawn at the top of the list and at a country far down it differs; the chosen mark stays none.
void listOpensAtTheCountry(slint::ComponentHandle<SetupWindow>& win) {
    const int was = win->get_country_show_at();
    const auto screen = win->get_screen();
    const auto reopen = [&](int at) {
        win->set_country_show_at(at);
        win->set_screen("privacy");   // the page is built anew when it is shown again
        (void)foxsdr::slinttest::render(win->window(), 640, 560);
        win->set_screen(screen);
        return foxsdr::slinttest::render(win->window(), 640, 560);
    };
    const Frame top = reopen(-1);
    const Frame far = reopen(100);
    bool differs = false;
    for (int y = 0; y < 560 - 70 && !differs; ++y) {
        for (int x = 0; x < 640 && !differs; ++x) { differs = !far.near(x, y, top.at(x, y), 0); }
    }
    CHECK(differs);
    (void)reopen(was);
}

// A tile's name takes a second line rather than losing its end ("Small antenna from the box" at the smallest window).
void antennaNamesAreWhole(slint::ComponentHandle<SetupWindow>& win) {
    const auto items = win->get_items();
    CHECK(items->row_count() > 0);
    const auto with = [&](const char* name) {
        auto one = std::make_shared<slint::VectorModel<SetupItem>>();
        SetupItem it = *items->row_data(0);
        it.title = name;
        one->push_back(it);
        win->set_items(one);
        return foxsdr::slinttest::render(win->window(), 640, 560);
    };
    const Frame a = with("Small antenna from the box");
    const Frame b = with("Small antenna from the WWW");
    bool seen = false;
    for (int y = 0; y < 560 - 70 && !seen; ++y) {
        for (int x = 0; x < 640 && !seen; ++x) { seen = !b.near(x, y, a.at(x, y), 0); }
    }
    CHECK(seen);
    win->set_items(items);
}

void updatedPictures(slint::ComponentHandle<SetupWindow>& win) {
    Updated u("u01");
    const auto shot = [&](const char* name) {
        Rig view("u-draw");   // only to reuse draw(): the host drawn is swapped in
        view.host.swap(u.host);
        draw(view, win, name);
        view.host.swap(u.host);
    };
    const auto next = [&] {
        CHECK(u.host->act("next"));
        u.pump();
    };
    shot("U01-welcome");
    CHECK(u.host->act("welcome.start"));
    u.pump();
    shot("U02-radio-kept");
    CHECK(u.host->act("radio.check"));
    u.pump();
    shot("U03-radio-checked");
    CHECK(u.host->act("radio.keep"));
    u.pump();
    shot("U09-sound");
    CHECK(u.host->act("sound.play"));
    shot("U09b-sound-played");
    CHECK(u.host->act("sound.yes"));
    u.pump();
    shot("U10-antennas");
    antennaNamesAreWhole(win);
    next();
    shot("U11-location");
    privacyIsReadable(win);
    listOpensAtTheCountry(win);
    next();
    shot("U12-plugins");
    CHECK(u.host->act("plug.choose"));
    shot("U13-plugins-choose");
    next();
    shot("U15-look");
    next();
    shot("U16-privacy");
    CHECK(u.host->act("finish"));
    shot("U17-done");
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
        CHECK(std::string(win->get_included_line()) == "Street maps: included\nAircraft decoder: included");   // what comes by itself, said on the page
        CHECK(r.host->act("plug.choose"));
        draw(r, win, "13-plugins-choose");
        CHECK(std::string(win->get_included_line()) == "Street maps: included\nAircraft decoder: included");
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
    updatedPictures(win);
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

// 0.99.122: "COUNTRY" AND "FIND" in the chosen language, on the page and to a screen reader. The first start's setup opens before the window's own translations are chosen, so the words
// come from the host like every other text on these pages: an @tr in this window would stay English there.
void locationWords() {
    const struct { const char* lang; const char* country; const char* find; } want[] = {{"en", "Country", "Find"}, {"de", "Land", "Suchen"}, {"fr", "Pays", "Rechercher"},
        {"ru", "\xD0\xA1\xD1\x82\xD1\x80\xD0\xB0\xD0\xBD\xD0\xB0", "\xD0\x9D\xD0\xB0\xD0\xB9\xD1\x82\xD0\xB8"}};
    for (const auto& w : want) {
        cascade::i18n::setLanguage(w.lang);
        auto win = SetupWindow::create();
        Rig r("words");
        unsigned gen = ~0u;
        foxsdr::setupwin::publishView(*win, r.host->view(), gen, true);
        win->set_screen("location");
        (void)foxsdr::slinttest::render(win->window(), kW, kH);
        const auto shown = [&](const char* label) {
            int n = 0;
            for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(win, label)) { (void)e; ++n; }
            return n;
        };
        CHECK(shown(w.country) >= 1);
        CHECK(shown(w.find) >= 1);
        if (shown(w.country) < 1 || shown(w.find) < 1) { std::printf("      %s: \"%s\" %d, \"%s\" %d\n", w.lang, w.country, shown(w.country), w.find, shown(w.find)); }
    }
    cascade::i18n::setLanguage("en");
    // the hint in the empty field is the same word, and no word is left for the window to translate itself
    std::ifstream in(std::string(CASCADE_SOURCE_ROOT) + "/src/slint/ui/setup_window.slint", std::ios::binary);
    const std::string ui((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(ui.size() > 1000);
    CHECK(ui.find("@tr(") == std::string::npos);
    CHECK(ui.find("height: parent.height; text: root.find-label;") != std::string::npos);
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
    locationWords();
    std::error_code ec;
    fs::remove_all(baseDir(), ec);
    std::printf("pictures in %s\n", g_out.string().c_str());
    return testSummary("test_slint_setup_window");
}
