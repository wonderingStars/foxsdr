// Tests for THE SETUP A PERSON WHO UPDATES SEES (0.99.122, lane EX1): a profile that already has settings is offered the setup once, every step starts from what is there, and leaving it
// changes nothing.
//
// WHY: 0.99.121 showed its new setup to brand-new profiles only. The owner updated from 0.99.120 and never saw it (he pulled the release on 15 Dec 2026).
//
// NOTHING REAL: the stand-in world of setup_host_world.hpp (no radio, no driver, no sound, no window, no network) over a scratch profile written the way 0.99.120 wrote one.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_host.hpp"
#include "core/street_maps.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "core/plugin_repo.hpp"
#include "core/sys_first_run.hpp"
#include "core/window_handover.hpp"
#include "setup_host_world.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace sc = cascade::core::setupcheck;
namespace handover = cascade::core::handover;
using nlohmann::json;
using namespace cascade::core::setup;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using namespace shw;

namespace {

void spit(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << s;
}

// every file under the profile, by relative path: what "byte for byte as it was" compares
std::map<std::string, std::string> snapshot(const fs::path& dir) {
    std::map<std::string, std::string> out;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (e.is_regular_file()) { out[fs::relative(e.path(), dir).generic_string()] = slurp(e.path()); }
    }
    return out;
}
std::map<std::string, std::string> withoutMarker(std::map<std::string, std::string> m) {
    m.erase(kSetupOfferedFile);
    return m;
}

bool simpleViewOn(const std::string& view3d) { return view3d.find("simpleview=1") != std::string::npos; }

struct Person {
    std::string source = "rtlsdr";
    bool usage = false;
    bool simple = false;
    bool legacy = false;
    bool position = true;
};

// A long-time user's folder, in 0.99.120's own format: ConfigStore's file without the one key 0.99.121 added (uiLook), the old first-run marker, bookmarks, two installed plugins.
fs::path profileOf(const char* name, const Person& who) {
    const fs::path dir = freshDir(name);
    fs::create_directories(dir / "plugins");
    AppConfig cfg;
    cfg.sourceKind = who.source;
    cfg.nativeArgs = "0";
    cfg.sampleRateHz = 2400000.0;
    cfg.telemetryEnabled = who.usage;
    cfg.rxPositionSet = who.position;
    cfg.rxLatDeg = who.position ? 52.5 : 0.0;
    cfg.rxLonDeg = who.position ? -1.5 : 0.0;
    cfg.view3d = who.simple ? "simpleview=1" : "";
    std::string err;
    CHECK(ConfigStore::save((dir / "config.json").string(), cfg, err));
    json j = json::parse(slurp(dir / "config.json"));
    j.erase("uiLook");
    spit(dir / "config.json", j.dump(2));
    spit(dir / cascade::core::sys::kFirstRunMarker, "1\n");
    spit(dir / "bookmarks.json", "[]");
    const std::vector<PluginCatalogEntry> cat = catalogue();
    json manifest = {{"schemaVersion", 1}, {"plugins", json::array()}};
    for (const char* id : {"cw-decoder", "rtty-decoder"}) {
        const std::string file = std::string(id) + ".dll";
        spit(dir / "plugins" / file, "not a real module");
        manifest["plugins"].push_back({{"id", id}, {"version", "1.0.0"}, {"file", file}});
    }
    spit(dir / "plugins" / "installed.json", manifest.dump(2));
    if (who.legacy) { CHECK(handover::writeChoice((dir / "config.json").string(), handover::Window::Legacy)); }
    return dir;
}

CurrentSettings readOf(const fs::path& dir, bool handedFromLegacy = false) {
    CurrentSettings now;
    CHECK(readCurrentSettings((dir / "config.json").string(), (dir / "plugins").string(), simpleViewOn, handedFromLegacy, now));
    return now;
}

// One host over an existing profile: the program's way (the settings read first, the running engine stands in as `applied`).
struct Existing {
    World w;
    std::shared_ptr<SilentSoundPort> sound = std::make_shared<SilentSoundPort>(std::vector<std::string>{"Speakers", "Headphones"}, 0);
    std::shared_ptr<FakeStore> store = std::make_shared<FakeStore>();
    fs::path dir;
    std::unique_ptr<SetupHost> host;
    std::vector<SetupOutcome> applied;
    std::vector<Look> viewChoices;

    explicit Existing(const fs::path& profile, Origin origin = Origin::Update, bool engine = true) : dir(profile) {
        addRtl(w.inv, "USB\\VID_0BDA&PID_2838\\A", true);
        HostPorts p;
        p.settingsDir = dir;
        p.origin = origin;
        p.radioHooks = w.hooks();
        p.sound = sound;
        p.plugins = store;
        p.pluginsDir = (dir / "plugins").string();
        p.data = &data();
        p.catalogue = catalogue();
        p.current = readOf(dir);
        p.finish.configPath = (dir / "config.json").string();
        p.finish.saveViewChoice = [this](Look l) { viewChoices.push_back(l); return true; };
        if (engine) { p.finish.applyToEngine = [this](const SetupOutcome& o) { applied.push_back(o); return true; }; }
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
    SetupView view() { return host->view(); }
    Screen screen() { return host->view().screen; }
    const ViewButton* button(const std::string& id) {
        last = host->view();
        for (const ViewButton& b : last.buttons) { if (b.id == id) { return &b; } }
        return nullptr;
    }
    SetupView last;
    bool next() {
        const bool ok = host->act("next");
        pump();
        return ok;
    }
    // to the screen with this name, pressing only "Next" (never changing anything)
    bool walkTo(Screen want) {
        if (screen() == want) { return true; }
        if (screen() == Screen::Welcome) { CHECK(host->act("welcome.start")); pump(); }
        for (int i = 0; i < 12 && screen() != want; ++i) {
            if (!next()) { return false; }
        }
        return screen() == want;
    }
};

const Screen kSteps[] = {Screen::Welcome, Screen::Radio, Screen::Sound, Screen::Antennas, Screen::Location, Screen::PluginsAsk, Screen::Look, Screen::Privacy};

void testWhoIsOffered() {
    const fs::path config = freshDir("need-config");
    spit(config / "config.json", R"({"sourceKind":"rtlsdr"})");
    CHECK(setupNeed(config) == SetupNeed::Update);
    const fs::path marker = freshDir("need-marker");
    spit(marker / cascade::core::sys::kFirstRunMarker, "1\n");
    CHECK(setupNeed(marker) == SetupNeed::Update);
    CHECK(markSetupOffered(marker));
    CHECK(fs::is_regular_file(marker / kSetupOfferedFile));
    CHECK(setupNeed(marker) == SetupNeed::NotNeeded);                       // once, never again by itself
    const fs::path done = freshDir("need-done");
    spit(done / "config.json", "{}");
    spit(done / kSetupFile, R"({"status":"done","origin":"new-profile"})");   // a 0.99.121 person who ran the setup has had it
    CHECK(setupNeed(done) == SetupNeed::NotNeeded);
    const fs::path half = freshDir("need-half");
    spit(half / "config.json", "{}");
    spit(half / kSetupFile, R"({"status":"in-progress","origin":"new-profile","step":"sound"})");
    CHECK(setupNeed(half) == SetupNeed::Resume);                             // unchanged: a new profile closed half way resumes
    const fs::path damaged = freshDir("need-damaged");
    spit(damaged / "config.json", "{}");
    spit(damaged / kSetupFile, "{ this is not json");
    CHECK(setupNeed(damaged) == SetupNeed::Update);
    const fs::path empty = freshDir("need-fresh");
    fs::create_directories(empty);
    CHECK(setupNeed(empty) == SetupNeed::Fresh);                             // unchanged
}

void testWhatTheyHaveIsRead() {
    const fs::path dir = profileOf("read", Person{});
    const auto before = snapshot(dir);
    const CurrentSettings now = readOf(dir);
    CHECK(now.sourceKind == "rtlsdr" && now.hasRadio() && now.radioName == "RTL-SDR");
    CHECK(now.positionSet && now.latDeg == 52.5 && now.lonDeg == -1.5);
    CHECK(!now.usageReports);
    CHECK(now.look == Look::Standard);
    CHECK(now.installedCount() == 2);
    CHECK(snapshot(dir) == before);                                          // reading writes nothing
    Person p;
    p.simple = true;
    p.usage = true;
    const CurrentSettings simple = readOf(profileOf("read-simple", p));
    CHECK(simple.look == Look::Simple && simple.usageReports);
    Person l;
    l.legacy = true;
    l.simple = true;
    CHECK(readOf(profileOf("read-legacy", l)).look == Look::Classic);        // the Classic window was the last one chosen
    CHECK(readOf(profileOf("read-handed", Person{}), true).look == Look::Classic);   // started from the Classic window
    Person s;
    s.source = "siggen";
    CHECK(!readOf(profileOf("read-noradio", s)).hasRadio());
}

void testSkipOnTheFirstPage() {
    for (const bool usage : {false, true}) {
        Person p;
        p.usage = usage;
        const fs::path dir = profileOf(usage ? "skip-on" : "skip-off", p);
        const auto before = snapshot(dir);
        Existing e(dir);
        CHECK(e.host->valid());
        const SetupView v = e.view();
        CHECK(v.screen == Screen::Welcome);
        CHECK(v.items.size() == 7);
        CHECK(e.button("skip") != nullptr && e.button("welcome.start") != nullptr);
        CHECK(e.button("skip") != nullptr && e.button("skip")->label == "Skip, keep my settings");
        CHECK(e.host->act("skip"));
        CHECK(e.host->finished() && e.host->openedFoxSdr() && !e.host->result().done);
        CHECK(fs::is_regular_file(dir / kSetupOfferedFile));
        CHECK(withoutMarker(snapshot(dir)) == before);
        CHECK(e.applied.empty() && e.viewChoices.empty() && !e.host->radioToRestore());
        CHECK(e.w.opens == 0 && e.sound->played.empty() && e.store->calls.empty());
        CHECK(setupNeed(dir) == SetupNeed::NotNeeded);
    }
}

void testClosedAtAnyStepChangesNothing() {
    int n = 0;
    for (const Screen at : kSteps) {
        const std::string name = "close-" + std::to_string(n++);
        Person p;
        p.usage = (n % 2) == 0;
        const fs::path dir = profileOf(name.c_str(), p);
        const auto before = snapshot(dir);
        {
            Existing e(dir);
            CHECK(e.walkTo(at));
            e.host->noteClosed();
            CHECK(e.applied.empty() && e.viewChoices.empty());
        }
        CHECK(fs::is_regular_file(dir / kSetupOfferedFile));
        CHECK(withoutMarker(snapshot(dir)) == before);
        CHECK(setupNeed(dir) == SetupNeed::NotNeeded);
    }
}

void testACrashLeavesEverythingAndAsksAgain() {
    const fs::path dir = profileOf("crash", Person{});
    const auto before = snapshot(dir);
    {
        Existing e(dir);
        CHECK(e.walkTo(Screen::Look));
        CHECK(e.host->act("look", 0, "simple"));
        // the process dies here: nothing tells the host
    }
    CHECK(snapshot(dir) == before);
    CHECK(setupNeed(dir) == SetupNeed::Update);
}

void testEveryStepStartsFromWhatTheyHave() {
    const fs::path dir = profileOf("walk", Person{});
    const auto before = snapshot(dir);
    Existing e(dir);
    CHECK(e.host->act("welcome.start"));
    e.pump();
    // the radio: kept, not touched, no check
    CHECK(e.screen() == Screen::Radio);
    CHECK(e.w.opens == 0);
    CHECK(e.view().rows.empty() && e.view().panel.title == "RTL-SDR");
    CHECK(e.button("radio.check") != nullptr && e.button("next") != nullptr && e.button("next")->enabled);
    CHECK(e.next());
    // the sound: no tune by itself, Next is allowed
    CHECK(e.screen() == Screen::Sound);
    CHECK(e.sound->played.empty());
    CHECK(e.button("next") != nullptr && e.button("next")->enabled && e.button("sound.play") != nullptr);
    CHECK(e.next());
    // antennas: unknown, so nothing is ticked, and that is allowed
    CHECK(e.screen() == Screen::Antennas);
    for (const ViewItem& it : e.view().items) { CHECK(!it.ticked); }
    CHECK(e.button("next") != nullptr && e.button("next")->enabled);
    CHECK(e.view().footNote != "Tick at least one");
    CHECK(e.next());
    // location: they have one, Next is allowed, "I'd rather not say" is not offered
    CHECK(e.screen() == Screen::Location);
    CHECK(e.button("next") != nullptr && e.button("next")->enabled && e.button("loc.decline") == nullptr);
    CHECK(!e.view().notes.empty() && e.view().notes[0].find("52.50") != std::string::npos);
    CHECK(e.next());
    // plugins: the installed two are shown as installed, Next installs nothing
    CHECK(e.screen() == Screen::PluginsAsk);
    int installed = 0;
    for (const ViewItem& it : e.view().items) { if (it.state == "Installed") { ++installed; CHECK(it.id == "cw-decoder" || it.id == "rtty-decoder"); } }
    CHECK(installed == 2);
    CHECK(e.button("next") != nullptr && e.button("next")->enabled);
    CHECK(e.next());
    CHECK(e.store->calls.empty());
    // look: what they have now is selected, not Simple
    CHECK(e.screen() == Screen::Look);
    for (const ViewItem& it : e.view().items) { CHECK(it.selected == (it.id == "standard")); }
    CHECK(e.next());
    // privacy: their choice is showing, and Done can be pressed
    CHECK(e.screen() == Screen::Privacy);
    CHECK(!e.view().usageReports);
    CHECK(e.button("finish") != nullptr && e.button("finish")->enabled);
    CHECK(e.host->act("finish"));
    CHECK(e.applied.size() == 1u);
    if (e.applied.size() == 1u) {
        CHECK(!e.applied[0].usageReports && !e.applied[0].applyUsageReports);
        CHECK(!e.applied[0].applyRadio && !e.applied[0].applyLook);
        CHECK(!e.applied[0].location.positionSet && !e.applied[0].soundHeard);
    }
    CHECK(e.viewChoices.empty());
    CHECK(!e.host->radioToRestore());
    CHECK(e.screen() == Screen::Done);
    CHECK(e.host->view().subtitle == "Press Open FoxSDR to start.");
    for (const ViewItem& it : e.view().items) {
        if (it.title == "Radio") { CHECK(it.sub == "RTL-SDR"); }
        if (it.title == "Plugins") { CHECK(it.sub == "2 installed"); }
        if (it.title == "Look") { CHECK(it.sub == "Standard"); }
    }
    auto after = snapshot(dir);
    CHECK(after.count(kSetupOfferedFile) == 1 && after.count(kSetupFile) == 1);
    after.erase(kSetupOfferedFile);
    after.erase(kSetupFile);
    CHECK(after.count(cascade::core::kStreetMapsFile) == 1);                  // finished: the one new thing is the note that the street maps are wanted
    after.erase(cascade::core::kStreetMapsFile);
    CHECK(after == before);                                                   // nothing was changed, so nothing else was written
    CHECK(setupNeed(dir) == SetupNeed::NotNeeded);
}

// The engine's own path is the program's; with no engine the settings file is written, and the same rules hold.
void testFinishedIntoTheFileKeepsWhatWasNotChanged() {
    for (const bool usage : {false, true}) {
        Person p;
        p.usage = usage;
        const fs::path dir = profileOf(usage ? "file-on" : "file-off", p);
        const std::string config = slurp(dir / "config.json");
        Existing e(dir, Origin::Update, false);
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(slurp(dir / "config.json") == config);
        CHECK(!handover::choiceRecorded((dir / "config.json").string()));
    }
}

void testWhatTheyChangeIsKept() {
    const fs::path dir = profileOf("change", Person{});
    Existing e(dir);
    CHECK(e.walkTo(Screen::Sound));
    CHECK(e.host->act("sound.pick", 1));
    CHECK(e.button("next") == nullptr);                                        // a new output must be heard
    CHECK(e.host->act("sound.yes"));
    e.pump();
    CHECK(e.screen() == Screen::Antennas);
    CHECK(e.host->act("ant.toggle", 0));
    CHECK(e.walkTo(Screen::Look));
    CHECK(e.host->act("look", 0, "simple"));
    CHECK(e.next());
    CHECK(e.host->act("privacy", 1));
    CHECK(e.host->act("finish"));
    CHECK(e.applied.size() == 1u);
    if (e.applied.size() == 1u) {
        CHECK(e.applied[0].applyUsageReports && e.applied[0].usageReports);
        CHECK(e.applied[0].applyLook && e.applied[0].look == Look::Simple);
        CHECK(e.applied[0].soundHeard && e.applied[0].soundOutput == "Headphones");
        CHECK(!e.applied[0].applyRadio);
    }
    CHECK(e.viewChoices == std::vector<Look>{Look::Simple});
    CHECK(json::parse(slurp(dir / kSetupFile))["antennas"].size() == 1u);
}

void testSwitchedBackIsNoChange() {
    const fs::path dir = profileOf("toggle-twice", Person{});
    Existing e(dir);
    CHECK(e.walkTo(Screen::Privacy));
    CHECK(e.host->act("privacy", 1));
    CHECK(e.host->act("privacy", 0));
    CHECK(e.host->act("finish"));
    CHECK(e.applied.size() == 1u && !e.applied[0].applyUsageReports && !e.applied[0].usageReports);
}

void testApplyOutcomeRespectsTheFlags() {
    AppConfig cfg;
    cfg.telemetryEnabled = false;
    cfg.sourceKind = "airspy";
    SetupOutcome o;
    o.usageReports = true;
    o.applyUsageReports = false;
    o.radio = RadioOutcome::Working;
    o.radioDriver = "rtlsdr";
    o.applyRadio = false;
    CHECK(applyOutcomeToConfig(o, &cfg));
    CHECK(!cfg.telemetryEnabled && cfg.sourceKind == "airspy");
    o.applyUsageReports = true;
    o.applyRadio = true;
    CHECK(applyOutcomeToConfig(o, &cfg));
    CHECK(cfg.telemetryEnabled && cfg.sourceKind == "rtlsdr");
}

void testTheRadioCheckOnlyWhenAsked() {
    {   // the same radio is found: it stays the saved one, nothing about it is written
        const fs::path dir = profileOf("check-same", Person{});
        Existing e(dir);
        CHECK(e.walkTo(Screen::Radio));
        CHECK(e.host->act("radio.check"));
        e.pump(10);
        CHECK(e.w.opens > 0);
        CHECK(e.host->radioToRestore());                                        // the check let go of the radio: the program selects the saved one again
        CHECK(e.button("radio.keep") != nullptr);
        CHECK(e.next());
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(e.applied.size() == 1u && !e.applied[0].applyRadio);
        CHECK(e.host->radioToRestore());
    }
    Person p;
    p.source = "airspy";
    {   // another radio is found: taking it is said on the button
        const fs::path dir = profileOf("check-other", p);
        Existing e(dir);
        CHECK(e.walkTo(Screen::Radio));
        CHECK(e.host->act("radio.check"));
        e.pump(10);
        const ViewButton* use = e.button("radio:" + std::to_string(static_cast<int>(sc::Button::Next)));
        CHECK(use != nullptr && use->label == "Use this radio");
        CHECK(e.host->act("radio:" + std::to_string(static_cast<int>(sc::Button::Next))));
        e.pump();
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(e.applied.size() == 1u && e.applied[0].applyRadio && e.applied[0].radioDriver == "rtlsdr");
        CHECK(!e.host->radioToRestore());
    }
    {   // another radio is found and they keep their own
        const fs::path dir = profileOf("check-keep", p);
        const auto before = snapshot(dir);
        Existing e(dir);
        CHECK(e.walkTo(Screen::Radio));
        CHECK(e.host->act("radio.check"));
        e.pump(10);
        CHECK(e.host->act("radio.keep"));
        e.pump();
        CHECK(e.screen() == Screen::Sound);
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(e.applied.size() == 1u && !e.applied[0].applyRadio);
        CHECK(e.host->radioToRestore());
        CHECK(snapshot(dir).at("config.json") == before.at("config.json"));
    }
    {   // closed with the check running: the saved radio comes back, the not-ready flag is not written
        const fs::path dir = profileOf("check-closed", Person{});
        const auto before = snapshot(dir);
        Existing e(dir);
        e.w.openResult = sc::OpenResult{sc::OpenStatus::Busy, "", "", 0.0};
        CHECK(e.walkTo(Screen::Radio));
        CHECK(e.host->act("radio.check"));
        e.pump(10);
        e.host->noteClosed();
        CHECK(e.host->radioToRestore());
        CHECK(withoutMarker(snapshot(dir)) == before);
        CHECK(!e.w.persisted);
    }
}

void testNoSavedRadioIsCheckedAndNotForced() {
    Person p;
    p.source = "siggen";
    const fs::path dir = profileOf("noradio", p);
    const auto before = snapshot(dir);
    Existing e(dir);
    CHECK(e.walkTo(Screen::Radio));
    e.pump(10);
    CHECK(e.w.opens > 0);                                                        // there is nothing to keep: the check runs as for anyone
    e.host->noteClosed();
    CHECK(e.host->radioToRestore());
    CHECK(withoutMarker(snapshot(dir)) == before);
}

void testInstalledPluginsAreNeverDownloadedAgain() {
    const fs::path dir = profileOf("plugins", Person{});
    Existing e(dir);
    CHECK(e.walkTo(Screen::Antennas));
    CHECK(e.host->act("ant.toggle", 0));
    CHECK(e.walkTo(Screen::PluginsAsk));
    CHECK(e.button("plug.all") != nullptr);
    CHECK(e.host->act("plug.all"));
    for (int i = 0; i < 400 && !e.host->flow().pluginsInstalledDone(); ++i) {
        e.host->poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(!e.store->calls.empty());
    for (const auto& call : e.store->calls) { CHECK(call.first != "cw-decoder" && call.first != "rtty-decoder"); }
    // ...AND ONE THAT IS AMONG "INSTALL ALL"'S OWN (the two above are not, so they proved nothing about the download list itself): neither way of installing fetches it.
    std::string mine;
    {
        Existing probe(profileOf("plugins-probe", Person{}));
        CHECK(probe.walkTo(Screen::Antennas));
        CHECK(probe.host->act("ant.toggle", 0));
        CHECK(probe.walkTo(Screen::PluginsAsk));
        const std::vector<std::string> all = probe.host->flow().fit().installAllIds();
        CHECK(all.size() > 1);
        if (all.size() > 1) { mine = all.front(); }
    }
    for (const bool choose : {false, true}) {
        const fs::path with = profileOf(choose ? "plugins-pick" : "plugins-all", Person{});
        const fs::path listed = with / "plugins" / "installed.json";
        json manifest;
        { std::ifstream in(listed, std::ios::binary); in >> manifest; }
        spit(with / "plugins" / (mine + ".dll"), "not a real module");
        manifest["plugins"].push_back({{"id", mine}, {"version", "1.0.0"}, {"file", mine + ".dll"}});
        spit(listed, manifest.dump(2));
        Existing has(with);
        CHECK(has.walkTo(Screen::Antennas));
        CHECK(has.host->act("ant.toggle", 0));
        CHECK(has.walkTo(Screen::PluginsAsk));
        if (choose) {
            CHECK(has.host->act("plug.choose"));
            CHECK(has.host->act("plug.tickall"));
            CHECK(has.host->act("plug.install"));
        } else {
            CHECK(has.host->act("plug.all"));
        }
        for (int i = 0; i < 400 && !has.host->flow().pluginsInstalledDone(); ++i) {
            has.host->poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(!has.store->calls.empty());
        for (const auto& call : has.store->calls) { CHECK(call.first != mine); }
    }
}

// "Run the first-time setup again" from the menu has the same danger: with no answers file it would start from the NEW person's defaults.
void testRerunStartsFromTheSettings() {
    const fs::path dir = profileOf("rerun", Person{});
    CHECK(markSetupOffered(dir));
    const auto before = snapshot(dir);
    Existing e(dir, Origin::Rerun);
    CHECK(e.screen() == Screen::Radio);
    CHECK(e.walkTo(Screen::Privacy));
    CHECK(!e.view().usageReports);
    CHECK(e.host->act("finish"));
    CHECK(e.applied.size() == 1u && !e.applied[0].applyUsageReports && !e.applied[0].applyLook && !e.applied[0].applyRadio);
    CHECK(snapshot(dir).at("config.json") == before.at("config.json"));
}

void testANewPersonIsAsBefore() {
    Rig r("new-person");
    const SetupView v = r.host->view();
    CHECK(v.screen == Screen::Welcome);
    CHECK(v.items.size() == 7);                                                   // every step is listed
    CHECK(!r.hasButton("skip"));
    CHECK(r.hasButton("welcome.start"));
    r.host->noteClosed();
    CHECK(!fs::exists(r.dir / kSetupOfferedFile));                                // a half-done new setup still resumes
    SetupOutcome o = r.host->flow().outcome();
    CHECK(o.applyUsageReports && o.applyRadio && o.applyLook);
}

// THE ONE PLUGIN NOBODY TICKS (street maps). Finishing asks for it; skipping and closing ask for nothing; the plugins page says so in one line.
void testStreetMaps() {
    using cascade::core::kStreetMapsFile;
    using cascade::core::kStreetMapsId;
    using cascade::core::streetMapsSettled;
    using cascade::core::streetMapsWanted;
    const std::string id = kStreetMapsId;
    const std::string line = "Street maps: included";
    {   // the plugins page: one plain line, no tick box, never "Install all"'s, and the heading counts what is listed
        const fs::path dir = profileOf("maps-page", Person{});
        Existing e(dir);
        CHECK(e.walkTo(Screen::Antennas));
        CHECK(e.host->act("ant.toggle", 0));
        CHECK(e.walkTo(Screen::PluginsAsk));
        SetupView v = e.view();
        CHECK(v.includedLine.find(line) != std::string::npos);
        for (const ViewItem& it : v.items) { CHECK(it.id != id); }
        const std::vector<std::string> all = e.host->flow().fit().installAllIds();
        for (const std::string& i : all) { CHECK(i != id); }
        CHECK(v.pluginCount == static_cast<int>(all.size()));
        CHECK(v.title == std::to_string(v.pluginCount) + " plugins work with your setup");
        CHECK(e.host->act("plug.choose"));
        v = e.view();
        CHECK(v.includedLine.find(line) != std::string::npos);
        for (const ViewItem& it : v.items) { CHECK(it.id != id); }
    }
    {   // finished without touching the plugins page: asked for, not yet there
        const fs::path dir = profileOf("maps-finish", Person{});
        Existing e(dir);
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(!fs::exists(dir / kStreetMapsFile));                       // nothing before it is finished
        CHECK(e.host->act("finish"));
        CHECK(streetMapsWanted(dir) && !streetMapsSettled(dir));
        CHECK(e.store->calls.empty());                                    // the program fetches it, not the setup's own install step
    }
    {   // skip, and closing at the last page, ask for nothing
        const fs::path skipped = profileOf("maps-skip", Person{});
        Existing a(skipped);
        CHECK(a.host->act("skip"));
        CHECK(!fs::exists(skipped / kStreetMapsFile));
        const fs::path closed = profileOf("maps-close", Person{});
        Existing b(closed);
        CHECK(b.walkTo(Screen::Privacy));
        b.host->noteClosed();
        CHECK(!fs::exists(closed / kStreetMapsFile));
    }
    {   // no internet while the setup installs: the setup still finishes, and the maps are still to come
        const fs::path dir = profileOf("maps-offline", Person{});
        Existing e(dir);
        e.store->offline = true;
        CHECK(e.walkTo(Screen::Antennas));
        CHECK(e.host->act("ant.toggle", 0));
        CHECK(e.walkTo(Screen::PluginsAsk));
        CHECK(e.host->act("plug.all"));
        for (int i = 0; i < 400 && !e.host->flow().pluginsInstalledDone(); ++i) {
            e.host->poll();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(e.host->result().done);
        CHECK(streetMapsWanted(dir));
    }
    {   // they have it: nothing to fetch, and removing it later does not bring it back
        const fs::path dir = profileOf("maps-had", Person{});
        const std::string file = id + ".dll";
        spit(dir / "plugins" / file, "not a real module");
        json manifest = json::parse(slurp(dir / "plugins" / "installed.json"));
        manifest["plugins"].push_back({{"id", id}, {"version", "1.0.0"}, {"file", file}});
        spit(dir / "plugins" / "installed.json", manifest.dump(2));
        {
            Existing e(dir);
            CHECK(e.walkTo(Screen::PluginsAsk));
            CHECK(e.view().includedLine.find(line) != std::string::npos);
            for (const ViewItem& it : e.view().items) { CHECK(it.id != id); }
            CHECK(e.walkTo(Screen::Privacy));
            CHECK(e.host->act("finish"));
        }
        CHECK(!streetMapsWanted(dir) && streetMapsSettled(dir));
        manifest["plugins"].erase(manifest["plugins"].size() - 1);        // they remove it
        spit(dir / "plugins" / "installed.json", manifest.dump(2));
        fs::remove(dir / "plugins" / file);
        Existing again(dir, Origin::Rerun);
        CHECK(again.walkTo(Screen::PluginsAsk));
        CHECK(again.view().includedLine.find(line) == std::string::npos);  // not promised: it is not coming back
        CHECK(again.walkTo(Screen::Privacy));
        CHECK(again.host->act("finish"));
        CHECK(!streetMapsWanted(dir) && streetMapsSettled(dir));
    }
    {   // a store with no build for this machine promises nothing; a store that cannot be reached still does (it is asked again at a later start)
        std::vector<PluginCatalogEntry> other = catalogue();
        for (PluginCatalogEntry& c : other) { c.platforms.clear(); }
        SetupFlow f(freshDir("maps-platform"), Origin::NewProfile);
        f.setPluginData(&data(), other, true);
        CHECK(!f.streetMapsIncluded());
        f.setPluginData(&data(), {}, false);
        CHECK(f.streetMapsIncluded());
    }
}

// THE AIRCRAFT DECODER (core/own_plugins.hpp): never a tick box, never "Install all"'s; its own note, which the setup does not write (the program does, once the setup is off screen).
void testTheAircraftDecoder() {
    using cascade::core::kAircraftPlugin;
    const std::string id = kAircraftPlugin.id;
    const std::string line = "Aircraft decoder: included";
    {
        const fs::path dir = profileOf("air-page", Person{});
        Existing e(dir);
        CHECK(e.walkTo(Screen::Antennas));
        CHECK(e.host->act("ant.toggle", 0));
        CHECK(e.walkTo(Screen::PluginsAsk));
        SetupView v = e.view();
        CHECK(v.includedLine.find(line) != std::string::npos);
        CHECK(v.includedLine.find("Street maps: included") != std::string::npos);
        for (const ViewItem& it : v.items) { CHECK(it.id != id); }
        for (const std::string& i : e.host->flow().fit().installAllIds()) { CHECK(i != id); }
        CHECK(e.host->act("plug.choose"));
        v = e.view();
        CHECK(v.includedLine.find(line) != std::string::npos);
        for (const ViewItem& it : v.items) { CHECK(it.id != id); }
        CHECK(e.walkTo(Screen::Privacy));
        CHECK(e.host->act("finish"));
        CHECK(!fs::exists(dir / kAircraftPlugin.note));   // the program's to write, not the setup's
    }
    {   // no antenna chosen and no radio: still included
        const fs::path dir = profileOf("air-noradio", Person{});
        Existing e(dir);
        CHECK(e.walkTo(Screen::PluginsAsk));
        CHECK(e.view().includedLine.find(line) != std::string::npos);
    }
    {   // an older settings folder (settings, no notes at all): asked for once; the older setup's answer about that folder does not change
        const fs::path dir = freshDir("air-older");
        fs::create_directories(dir);
        spit(dir / "config.json", "{}");
        const auto before = setupNeed(dir);
        CHECK(cascade::core::requestOwnPlugin(dir, kAircraftPlugin, false));
        CHECK(setupNeed(dir) == before);
        CHECK(cascade::core::ownPluginWanted(dir, kAircraftPlugin));
        CHECK(!fs::exists(dir / cascade::core::kStreetMapsFile));   // one note says nothing about the other
        CHECK(!cascade::core::streetMapsWanted(dir));
        cascade::core::markOwnPluginDone(dir, kAircraftPlugin);
        CHECK(!cascade::core::requestOwnPlugin(dir, kAircraftPlugin, false));
        CHECK(cascade::core::ownPluginSettled(dir, kAircraftPlugin));
    }
    {   // they removed it: the page promises nothing
        const fs::path dir = profileOf("air-removed", Person{});
        cascade::core::markOwnPluginDone(dir, kAircraftPlugin);
        Existing e(dir);
        CHECK(e.walkTo(Screen::PluginsAsk));
        CHECK(e.view().includedLine.find(line) == std::string::npos);
        for (const ViewItem& it : e.view().items) { CHECK(it.id != id); }
    }
}

// A NEW person, decided once at the start: the settings file the program writes a moment later does not turn them into an existing one (0.99.121 did).
void testANewProfileStaysNewOnceNoted() {
    const fs::path dir = freshDir("noted");
    fs::create_directories(dir);
    CHECK(markNewProfile(dir));
    spit(dir / "config.json", "{}");
    spit(dir / cascade::core::sys::kFirstRunMarker, "1\n");
    CHECK(setupNeed(dir) == SetupNeed::Resume);
    const std::string record = slurp(dir / kSetupFile);
    CHECK(markNewProfile(dir));                                   // never over what is there
    CHECK(slurp(dir / kSetupFile) == record);
    for (int start = 0; start < 2; ++start) {   // closed on the first page, twice: the first page again, not a resumed step and not an existing person's page
        SetupFlow f(dir, Origin::NewProfile, RunGuard::Ok);
        CHECK(SetupFlow::open(dir, Origin::NewProfile, RunGuard::Ok, f));
        CHECK(!f.resumed() && f.current() == nullptr);
        CHECK(setupNeed(dir) == SetupNeed::Resume);
    }
    AppConfig cfg;
    cfg.telemetryEnabled = false;
    cfg.telemetryChoiceUnread = true;
    SetupOutcome o;
    o.usageReports = false;
    o.applyUsageReports = true;
    CHECK(applyOutcomeToConfig(o, &cfg));
    CHECK(!cfg.telemetryEnabled && !cfg.telemetryChoiceUnread);   // answered: no longer "not asked"
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    baseDir() = fs::temp_directory_path() / ("foxsdr-setup-existing-" + std::to_string(TEST_GETPID()));
    fs::remove_all(baseDir());
    std::printf("# %s\n", "testWhoIsOffered");
    testWhoIsOffered();
    std::printf("# %s\n", "testWhatTheyHaveIsRead");
    testWhatTheyHaveIsRead();
    std::printf("# %s\n", "testSkipOnTheFirstPage");
    testSkipOnTheFirstPage();
    std::printf("# %s\n", "testClosedAtAnyStepChangesNothing");
    testClosedAtAnyStepChangesNothing();
    std::printf("# %s\n", "testACrashLeavesEverythingAndAsksAgain");
    testACrashLeavesEverythingAndAsksAgain();
    std::printf("# %s\n", "testEveryStepStartsFromWhatTheyHave");
    testEveryStepStartsFromWhatTheyHave();
    std::printf("# %s\n", "testFinishedIntoTheFileKeepsWhatWasNotChanged");
    testFinishedIntoTheFileKeepsWhatWasNotChanged();
    std::printf("# %s\n", "testWhatTheyChangeIsKept");
    testWhatTheyChangeIsKept();
    std::printf("# %s\n", "testSwitchedBackIsNoChange");
    testSwitchedBackIsNoChange();
    std::printf("# %s\n", "testApplyOutcomeRespectsTheFlags");
    testApplyOutcomeRespectsTheFlags();
    std::printf("# %s\n", "testTheRadioCheckOnlyWhenAsked");
    testTheRadioCheckOnlyWhenAsked();
    std::printf("# %s\n", "testNoSavedRadioIsCheckedAndNotForced");
    testNoSavedRadioIsCheckedAndNotForced();
    std::printf("# %s\n", "testInstalledPluginsAreNeverDownloadedAgain");
    testInstalledPluginsAreNeverDownloadedAgain();
    std::printf("# %s\n", "testRerunStartsFromTheSettings");
    testRerunStartsFromTheSettings();
    std::printf("# %s\n", "testANewPersonIsAsBefore");
    testANewPersonIsAsBefore();
    std::printf("# %s\n", "testStreetMaps");
    testStreetMaps();
    testTheAircraftDecoder();
    std::printf("# %s\n", "testANewProfileStaysNewOnceNoted");
    testANewProfileStaysNewOnceNoted();
    std::error_code ec;
    fs::remove_all(baseDir(), ec);
    return testSummary("test_setup_existing");
}
