// test_setup_pages.cpp - NO PAGE OF THE SETUP WITHOUT A WAY ON (0.99.122, the plugins pages).
//
// The plugins list with nothing ticked had only Back and a grey "Install 0 selected": nobody could go on without installing something. This walks the setup's pages
// for a new person and an existing one, with a radio, without one and with a failed radio check, and holds at EVERY page:
//   - an enabled key that leads on (unless the page is working by itself), and no key that installs nothing;
//   - Back leads to the page before it (the first step has no Back).
// Then the plugins pages themselves: nothing / something ticked, Back and forward, the list's headings, nothing to install, an unreadable data file
// and the street maps, which come whatever is chosen.
//
// NOTHING REAL: the stand-ins of setup_host_world.hpp. No radio, no window, no network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_host_world.hpp"
#include "core/street_maps.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <initializer_list>
#include <thread>

#include "test_check.hpp"

#ifdef _WIN32
#include <process.h>
#define PAGES_PID _getpid
#else
#include <unistd.h>
#define PAGES_PID getpid
#endif

using namespace shw;
using B = sc::Button;

namespace {

enum class Has { Radio, NoRadio, FailedCheck };
const char* word(Has h) { return h == Has::Radio ? "with a radio" : h == Has::NoRadio ? "without a radio" : "radio check failed"; }
const char* const kNeedsOwn = "Needs your own software or a recording";

struct Walk {
    World w;
    std::shared_ptr<SilentSoundPort> sound = std::make_shared<SilentSoundPort>(std::vector<std::string>{"Speakers", "Headphones"}, 0);
    std::shared_ptr<FakeStore> store = std::make_shared<FakeStore>();
    std::unique_ptr<SetupHost> host;
    bool existing;
    Has radio;
    std::string name;
    fs::path dir;   // the settings folder

    Walk(const std::string& tag, bool existingPerson, Has has, std::vector<PluginCatalogEntry> cat = catalogue(), bool catalogueAvailable = true,
         RunGuard guard = RunGuard::Ok, SetupHost::Mode mode = SetupHost::Mode::Setup, int radios = 1, const SetupData* bands = &data())
        : existing(existingPerson), radio(has) {
        name = tag + " (" + (existing ? "existing, " : "new, ") + word(has) + ")";
        dir = freshDir((tag + std::to_string(existing) + std::to_string(static_cast<int>(has))).c_str());
        fs::create_directories(dir);
        if (has != Has::NoRadio) {
            addRtl(w.inv, "USB\\A", true);
            if (radios > 1) { addRtl(w.inv, "USB\\B", true); }
        }
        if (has == Has::FailedCheck) { w.openResult = {sc::OpenStatus::Busy, "", "", 0.0}; }
        HostPorts p;
        p.settingsDir = dir;
        p.origin = existing ? Origin::Update : Origin::NewProfile;
        if (existing) {
            std::ofstream(dir / "config.json", std::ios::binary) << R"({"sourceKind":"rtlsdr"})";
            CurrentSettings now;
            now.sourceKind = "rtlsdr";
            now.radioName = "RTL-SDR";
            p.current = now;
        }
        p.guard = guard;
        p.radioHooks = w.hooks();
        p.sound = sound;
        p.plugins = store;
        p.pluginsDir = (dir / "plugins").string();
        p.data = bands;
        p.catalogue = std::move(cat);
        p.catalogueAvailable = catalogueAvailable;
        p.finish.configPath = (dir / "config.json").string();
        p.finish.saveViewChoice = [](Look) { return true; };
        p.openUrl = [](const std::string&) { return true; };
        p.today = 20000;
        host = std::make_unique<SetupHost>(std::move(p), mode);
    }

    void pump(int n = 6) {
        for (int i = 0; i < n; ++i) { w.now += 100; host->step(); host->poll(); }
    }
    SetupView view() { return host->view(); }
    Screen screen() { return view().screen; }
    const ViewButton* find(const SetupView& v, const std::string& id) {
        for (const ViewButton& b : v.buttons) { if (b.id == id) { return &b; } }
        return nullptr;
    }
    bool act(const std::string& id, int arg = 0, const std::string& text = std::string()) {
        const bool ok = host->act(id, arg, text);
        pump();
        return ok;
    }
    bool radioKey(B b) { return find(view(), "radio:" + std::to_string(static_cast<int>(b))) != nullptr && act("radio:" + std::to_string(static_cast<int>(b))); }

    void say(const char* what) { std::printf("    %s, page \"%s\": %s\n", name.c_str(), view().title.c_str(), what); }

    // THE RULE OF EVERY PAGE.
    void page() {
        const SetupView v = view();
        if (v.busy) { return; }
        bool enabled = false, nothing = false;
        for (const ViewButton& b : v.buttons) {
            enabled = enabled || b.enabled;
            nothing = nothing || b.label == "Install all 0" || b.label == "Install 0 selected";
        }
        if (!enabled) { say("no key leads on"); }
        CHECK(enabled);
        if (nothing) { say("a key that installs nothing"); }
        CHECK(!nothing);
        const bool zero = v.title.rfind("0 plugins", 0) == 0;
        if (zero) { say("the title reads as a fault"); }
        CHECK(!zero);
        // the plugins page lists, with a tick, what "Install all" would install - no more (weak ones stand apart, dimmed)
        if (v.screen == Screen::PluginsAsk) {
            int ticks = 0;
            for (const ViewItem& it : v.items) { ticks += it.dim || !it.state.empty() ? 0 : 1; }
            if (ticks != v.pluginCount) { std::printf("    %s: \"%s\" above %d ticks\n", name.c_str(), v.title.c_str(), ticks); }
            CHECK(ticks == v.pluginCount);
        }
    }
    // Back leads to one of `before`.
    void back(std::initializer_list<Screen> before) {
        if (!view().canBack) { say("no Back"); CHECK(view().canBack); return; }
        CHECK(act("back"));
        const Screen s = screen();
        const bool ok = std::find(before.begin(), before.end(), s) != before.end();
        if (!ok) { say("Back led here, not to the page before"); }
        CHECK(ok);
    }

    void passRadio() {
        // A busy radio: "Check again" first; when it has really failed, "open without a radio" appears.
        // AN EXISTING PERSON starts on "Your radio": Next keeps it; "Check or change radio" opens the check.
        if (find(view(), "radio.check") != nullptr) {
            if (radio == Has::Radio) { CHECK(act("next")); return; }
            CHECK(act("radio.check"));
        }
        const auto failed = [&] { return radioKey(B::OpenWithoutRadio) || (radioKey(B::CheckAgain) && radioKey(B::OpenWithoutRadio)); };
        const bool ok = radio == Has::Radio ? radioKey(B::Next) : radio == Has::NoRadio ? (radioKey(B::DontHaveRadio) || radioKey(B::OpenWithoutRadio)) : failed();
        if (!ok) { say("the radio page has no key for this case"); }
        CHECK(ok);
    }
    void passSound() { if (!act("sound.yes")) { CHECK(act("next")); } }
    void passAntennas() { CHECK(act("ant.toggle", 0)); CHECK(act("next")); }
    void passLocation() { CHECK(act("loc.decline")); CHECK(screen() != Screen::Location); }   // the key goes on by itself

    // From the start to the plugins page; every page on the way is held to the rule, gone back from, and passed again.
    void toPlugins() {
        pump();
        if (screen() == Screen::Welcome) { page(); CHECK(act("welcome.start")); }
        CHECK(screen() == Screen::Radio);
        page();
        passRadio();
        CHECK(screen() == Screen::Sound);
        page();
        back({Screen::Radio, Screen::Radios});
        passRadio();
        passSound();
        CHECK(screen() == Screen::Antennas);
        // a new person's Next waits for a tick: the tick is the way on
        if (existing) { page(); }
        back({Screen::Sound});
        passSound();
        CHECK(act("ant.toggle", 0));
        page();
        CHECK(act("next"));
        CHECK(screen() == Screen::Location);
        back({Screen::Antennas});
        CHECK(act("next"));
        CHECK(act("loc.decline"));
        back({Screen::Location});
        page();
        CHECK(act("next"));
        CHECK(screen() == Screen::PluginsAsk);
    }
    void untickAll() {
        (void)act("plug.clear");
        for (const ViewItem& it : view().items) { if (it.enabled && it.ticked) { (void)act("plug.tick", 0, it.id); } }
        for (const ViewItem& it : view().items) { CHECK(!it.enabled || !it.ticked); }
    }
    std::string tickOne() {
        for (const ViewItem& it : view().items) {
            if (it.enabled) { const std::string id = it.id; CHECK(act("plug.tick", 1, id)); return id; }
        }
        return std::string();
    }
    bool ticked(const std::string& id) {
        for (const ViewItem& it : view().items) { if (it.id == id) { return it.ticked; } }
        return false;
    }
    // The last key of the footer is the main one.
    void mainKeyWithNothingTicked() {
        const SetupView v = view();
        CHECK(!v.buttons.empty());
        if (v.buttons.empty()) { return; }
        const ViewButton& m = v.buttons.back();
        const bool ok = m.enabled && m.kind == 0 && m.id == (existing ? "next" : "plug.none") && m.label == (existing ? "Next" : "No plugins");
        if (!ok) { std::printf("    %s: main key with nothing ticked is \"%s\"%s\n", name.c_str(), m.label.c_str(), m.enabled ? "" : " (grey)"); }
        CHECK(ok);
    }
    void restOfSetup() {
        CHECK(screen() == Screen::Look);
        page();
        CHECK(act("next"));
        CHECK(screen() == Screen::Privacy);
        page();
        back({Screen::Look});
        CHECK(act("next"));
        CHECK(act("finish"));
        CHECK(screen() == Screen::Done);
        page();
    }
    void waitInstalled() {
        for (int i = 0; i < 600 && !host->flow().pluginsInstalledDone(); ++i) { pump(1); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        CHECK(host->flow().pluginsInstalledDone());
    }
};

void walkThePluginsPages(bool existing, Has has) {
    Walk k("walk", existing, has);
    std::printf("  %s\n", k.name.c_str());
    k.toPlugins();

    // the plugins page
    k.page();
    std::printf("    plugins page: \"%s\", %d to install\n", k.view().title.c_str(), static_cast<int>(k.host->flow().fit().installAllCount()));
    k.back({Screen::Location});
    CHECK(k.act("next"));
    CHECK(k.screen() == Screen::PluginsAsk);

    // the list, nothing ticked
    CHECK(k.act("plug.choose"));
    CHECK(k.screen() == Screen::PluginsChoose);
    k.untickAll();
    k.page();
    k.mainKeyWithNothingTicked();
    k.back({Screen::PluginsAsk});
    CHECK(k.find(k.view(), "plug.choose") != nullptr);
    CHECK(k.find(k.view(), "plug.all") != nullptr);
    CHECK(k.find(k.view(), existing ? "next" : "plug.none") != nullptr);
    k.back({Screen::Location});
    CHECK(k.act("next"));
    CHECK(k.screen() == Screen::PluginsAsk);          // going forward again: the plugins page, not the list
    CHECK(k.act("plug.choose"));
    for (const ViewItem& it : k.view().items) { CHECK(!it.enabled || !it.ticked); }   // nothing stays nothing

    // the list, something ticked: kept over Back
    const std::string one = k.tickOne();
    CHECK(!one.empty());
    k.page();
    CHECK(k.find(k.view(), "plug.install") != nullptr);
    k.back({Screen::PluginsAsk});
    CHECK(k.act("plug.choose"));
    CHECK(k.ticked(one));

    // the main key with nothing ticked leads on, and Back from there is the plugins page
    k.untickAll();
    CHECK(k.act(existing ? "next" : "plug.none"));
    CHECK(k.screen() == Screen::Look);
    k.page();
    k.back({Screen::PluginsAsk});

    // the plugins page's own way past
    CHECK(k.act(existing ? "next" : "plug.none"));
    CHECK(k.screen() == Screen::Look);
    k.back({Screen::PluginsAsk});

    // something installed
    CHECK(k.act("plug.choose"));
    k.untickAll();
    CHECK(!k.tickOne().empty());
    CHECK(k.act("plug.install"));
    CHECK(k.screen() == Screen::PluginsInstall);
    k.waitInstalled();
    k.page();
    k.back({Screen::Location});
    CHECK(k.act("next"));
    CHECK(k.screen() == Screen::PluginsInstall);
    CHECK(k.act("next"));
    CHECK(k.screen() == Screen::Look);
    k.back({Screen::PluginsInstall});
    CHECK(k.act("next"));
    k.restOfSetup();
}

// THE LIST, WITH THE DATA FILE READ: a heading is true of every row under it. Only what needs the person's own software or a recording stands under that heading.
void theListTellsTheTruth() {
    std::printf("  the list, without a radio and with one\n");
    for (const Has has : {Has::NoRadio, Has::Radio}) {
        Walk k("list", false, has);
        k.toPlugins();
        CHECK(k.act("plug.choose"));
        std::size_t own = 0;
        bool adsb = false;
        for (const ViewItem& it : k.view().items) {
            const BandRow* r = data().band(it.id);
            const bool needsOwn = r != nullptr && r->kind == BandKind::ChooseOnly;
            if (needsOwn != (it.group == kNeedsOwn)) { std::printf("    %s under \"%s\"\n", it.id.c_str(), it.group.c_str()); }
            CHECK(needsOwn == (it.group == kNeedsOwn));
            own += needsOwn ? 1 : 0;
            adsb = adsb || it.id == "adsb-decoder";   // comes by itself (core/own_plugins.hpp): never a row
        }
        CHECK(own > 5 && !adsb);
    }
}

// THE DATA FILE CANNOT BE READ: nothing is known, so one neutral heading and no reasons, and nothing that reads as a fault.
void theDataCannotBeRead() {
    std::printf("  the data file cannot be read\n");
    static const SetupData unread;
    for (const bool existing : {false, true}) {
        for (const Has has : {Has::NoRadio, Has::Radio}) {
            Walk k("unread", existing, has, catalogue(), true, RunGuard::Ok, SetupHost::Mode::Setup, 1, &unread);
            k.toPlugins();
            k.page();
            if (!existing) { CHECK(k.view().title == "Choose your plugins"); }
            CHECK(k.act("plug.choose"));
            CHECK(!k.view().items.empty());
            for (const ViewItem& it : k.view().items) {
                const bool neutral = it.group == "Plugins" && (it.tag.empty() || it.tag == "Notice" || it.tag == "Experimental" || it.tag == "Needs your location");
                if (!neutral) { std::printf("    %s: heading \"%s\", tag \"%s\"\n", it.id.c_str(), it.group.c_str(), it.tag.c_str()); }
                CHECK(neutral);
                if (!neutral) { break; }
            }
        }
    }
}

// THE BUILD PUTS THE DATA FILE BESIDE THE NEW WINDOW: a copy of that folder is what gets tried, and without the file every plugin looked unusable.
void theBuildStagesTheData() {
    std::ifstream in(sourceRoot() / "src" / "slint" / "CMakeLists.txt", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(text.find("$<TARGET_FILE_DIR:foxsdr-slint>/resources/setup") != std::string::npos);
}

// NOTHING TO INSTALL: no "Install all", "No plugins" is the main key beside "Let me choose".
void nothingToInstall() {
    std::printf("  nothing to install\n");
    std::vector<PluginCatalogEntry> onlyOwn;
    for (const PluginCatalogEntry& e : catalogue()) {
        const BandRow* r = data().band(e.id);
        if (r != nullptr && (r->kind == BandKind::ChooseOnly || r->kind == BandKind::Unknown)) { onlyOwn.push_back(e); }
    }
    CHECK(!onlyOwn.empty());
    for (const bool existing : {false, true}) {
        for (const Has has : {Has::Radio, Has::NoRadio, Has::FailedCheck}) {
            Walk k("nothing", existing, has, onlyOwn);
            k.toPlugins();
            k.page();
            const SetupView v = k.view();
            CHECK(k.find(v, "plug.all") == nullptr);
            CHECK(k.find(v, "plug.choose") != nullptr);
            k.mainKeyWithNothingTicked();
            if (!existing) {
                if (v.title != "Choose your plugins") { k.say("the title reads as a fault"); }
                CHECK(v.title == "Choose your plugins");
            }
        }
    }
}

// THE OWNER'S RULE (15 Dec 2026): the street maps are installed whatever is chosen, "No plugins" included. They are never a row, never counted; FINISHING asks for them.
void theMapsComeWhateverIsChosen() {
    std::printf("  the street maps come whatever is chosen\n");
    const std::string maps = cascade::core::kStreetMapsId;
    const char* const chosen[] = {"nopage", "nolist", "one", "all"};   // "No plugins" on the page, "No plugins" on the list, one ticked, "Install all"
    for (const bool existing : {false, true}) {
        for (const Has has : {Has::Radio, Has::NoRadio, Has::FailedCheck}) {
            for (int c = 0; c < 4; ++c) {
                Walk k(std::string("maps-") + chosen[c], existing, has);
                k.toPlugins();
                const auto saysMaps = [&] {
                    const SetupView v = k.view();
                    CHECK(v.includedLine == "Street maps: included\nAircraft decoder: included");
                    for (const ViewItem& it : v.items) { CHECK(it.id != maps && it.id != "adsb-decoder"); }
                    for (const std::string& id : k.host->flow().fit().installAllIds()) { CHECK(id != maps && id != "adsb-decoder"); }
                };
                saysMaps();
                if (c == 1 || c == 2) {
                    CHECK(k.act("plug.choose"));
                    saysMaps();
                    k.untickAll();
                }
                if (c == 2) { CHECK(!k.tickOne().empty()); }
                CHECK(k.act(c == 2 ? "plug.install" : c == 3 ? "plug.all" : existing ? "next" : "plug.none"));
                if (c >= 2) {
                    k.waitInstalled();
                    CHECK(k.act("next"));
                }
                CHECK(k.screen() == Screen::Look);
                CHECK(!cascade::core::streetMapsWanted(k.dir));   // nothing before it is finished
                CHECK(k.act("next"));
                CHECK(k.screen() == Screen::Privacy);
                CHECK(k.act("finish"));
                if (!cascade::core::streetMapsWanted(k.dir)) { std::printf("    %s: finished without asking for the maps\n", k.name.c_str()); }
                CHECK(cascade::core::streetMapsWanted(k.dir));
            }
        }
    }
}

// CLOSED EARLY IS KNOWN (the Classic window's Radio Setup box asks, core/setup_flow.hpp setupWasShown): the record the setup writes by itself counts, also when it was
// closed on its first page; the record a start writes before anything is shown does not.
void closingIsRemembered() {
    std::printf("  closing is remembered\n");
    for (const bool existing : {false, true}) {
        Walk k("closed", existing, Has::NoRadio);
        CHECK(!setupWasShown(k.dir));
        if (!existing) {
            CHECK(markNewProfile(k.dir));
            CHECK(!setupWasShown(k.dir));
        }
        k.pump();
        k.host->noteClosed();                             // closed on the first page, no key pressed
        CHECK(setupWasShown(k.dir));
    }
}

// THE OTHER PAGES: no store, two radios, the stop screen, the sheet and the place window.
void theOtherPages() {
    std::printf("  no store, two radios, the stop screen, the sheet, the place\n");
    for (const bool existing : {false, true}) {
        Walk k("nostore", existing, Has::Radio, catalogue(), false);
        k.toPlugins();
        k.page();
        k.back({Screen::Location});
        CHECK(k.act("next"));
        CHECK(k.act("next"));
        CHECK(k.screen() == Screen::Look);
        k.back({Screen::PluginsAsk});
    }
    {
        Walk k("two", false, Has::Radio, catalogue(), true, RunGuard::Ok, SetupHost::Mode::Setup, 2);
        k.pump();
        (void)k.act("welcome.start");
        CHECK(k.screen() == Screen::Radios);
        k.page();
    }
    {
        Walk k("blocked", false, Has::Radio, catalogue(), true, RunGuard::Elevated);
        k.pump();
        k.page();
    }
    {
        Walk k("sheet", true, Has::Radio, catalogue(), true, RunGuard::Ok, SetupHost::Mode::Sheet);
        k.pump();
        k.page();
    }
    {
        Walk k("place", true, Has::Radio, catalogue(), true, RunGuard::Ok, SetupHost::Mode::Place);
        k.pump();
        CHECK(k.find(k.view(), "place.cancel") != nullptr);
        k.page();
    }
}

}  // namespace

int main() {
    std::printf("test_setup_pages\n");
    baseDir() = fs::temp_directory_path() / ("setup_pages_" + std::to_string(PAGES_PID()));
    fs::remove_all(baseDir());
    fs::create_directories(baseDir());
    for (const bool existing : {false, true}) {
        for (const Has has : {Has::Radio, Has::NoRadio, Has::FailedCheck}) { walkThePluginsPages(existing, has); }
    }
    theListTellsTheTruth();
    theDataCannotBeRead();
    theBuildStagesTheData();
    nothingToInstall();
    theMapsComeWhateverIsChosen();
    theOtherPages();
    closingIsRemembered();
    std::error_code ec;
    fs::remove_all(baseDir(), ec);
    return testSummary("test_setup_pages");
}
