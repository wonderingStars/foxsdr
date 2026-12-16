// CLOSING THE SETUP (0.99.122). A NEW person who closes the first-run setup with the window's X must be left with the look the setup's Look page offers (Simple), or the one they picked there, and
// the next start must resume the same page. A person who already has settings keeps every one of them.
//
// The real start-up call (setup_win_run.cpp runAtStart) on the real setup window, drawn headless (no OS window), over the real engine, the program's own settings writer (HostDuties and
// saveSetupViewChoice) and a settings folder of its own. What "the next start shows" is read back from the file the engine saved. The radio check is not run: the session the setup's worker
// thread asks for is refused, so no radio is looked for or opened. No sound, no network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>

#include "setup_win_run.hpp"
#include "host_duties.hpp"
#include "render_harness.hpp"
#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/countries.hpp"
#include "core/window_handover.hpp"
#include "engine/engine.hpp"
#include "engine/engine_service.hpp"
#include "gui/classic_first_start.hpp"
#include "engine/fox_engine_api.hpp"
#include "setup_host_world.hpp"
#include "test_check.hpp"

namespace {

namespace fs = std::filesystem;
using namespace shw;
namespace sw = foxsdr::setupwin;
using cascade::engine::EngineService;
using cascade::engine::ServiceOptions;

fs::path g_root;

void setEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

// A settings folder of this case's own, and the whole profile pointed at it: nothing of the computer's own FoxSDR is read or written.
fs::path newProfile(const char* name) {
    const fs::path base = g_root / name;
    fs::remove_all(base);
    const fs::path dir = base / "Roaming" / "foxsdr";
    fs::create_directories(dir);
    fs::create_directories(base / "Local");
    fs::create_directories(base / "soapy-empty");
    setEnv("APPDATA", (base / "Roaming").string());
    setEnv("LOCALAPPDATA", (base / "Local").string());
    setEnv("USERPROFILE", base.string());
    setEnv("SOAPY_SDR_PLUGIN_PATH", (base / "soapy-empty").string());
    return dir;
}

// The pages of a new person's setup, walked with the real flow over stand-in radios, up to where this case leaves off. Its answers file is what the program finds at the next start.
void passWelcomeAndRadio(Rig& r) {
    CHECK(r.screen() == Screen::Welcome);
    CHECK(r.host->act("welcome.start"));
    r.pump();
    CHECK(r.screen() == Screen::Radio);
    CHECK(r.press(sc::Button::Next));
    CHECK(r.screen() == Screen::Sound);
}
enum class Page { Antennas, Location, Look };
void halfDone(const fs::path& profile, const char* name, Page page) {
    Rig r(name);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(r.host->act("sound.yes"));
    if (page != Page::Antennas) {
        CHECK(r.host->act("ant.toggle", 0));
        CHECK(r.host->act("next"));
        CHECK(r.screen() == Screen::Location);
    }
    if (page == Page::Look) {
        CHECK(r.host->act("loc.decline"));
        if (r.screen() == Screen::Location) { CHECK(r.host->act("next")); }
        CHECK(r.screen() == Screen::PluginsAsk);
        CHECK(r.host->act("plug.none"));
        CHECK(r.screen() == Screen::Look);
    }
    fs::copy_file(r.dir / "first-run-setup.json", profile / "first-run-setup.json", fs::copy_options::overwrite_existing);
}

std::string readText(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream s;
    s << f.rdbuf();
    return s.str();
}
std::string stepOf(const fs::path& profile) {
    const std::string t = readText(profile / "first-run-setup.json");
    const std::size_t k = t.find("\"step\"");
    if (k == std::string::npos) { return {}; }
    const std::size_t a = t.find('"', t.find(':', k));
    return t.substr(a + 1, t.find('"', a + 1) - a - 1);
}

// The one radio the setup's worker would test is never looked for: its own session is refused.
const FoxEngineApi* g_api = nullptr;
int FOXAPI_CALL refuseTheSetupWorker(FoxEngine* engine, const FoxSessionParams* params, FoxSession** out) {
    if (params != nullptr && params->clientName != nullptr && std::strcmp(params->clientName, "FoxSDR first-run setup") == 0) {
        if (out != nullptr) { *out = nullptr; }
        return FOXAPI_DENIED;   // the worker then does nothing
    }
    return g_api->open_session(engine, params, out);
}

// Finishing asks the engine to fetch the street maps: that one request stays in the test (no download), and is counted.
int g_mapRequests = 0;
int32_t FOXAPI_CALL noMapDownload(FoxSession* session, const FoxCommand* commands, std::uint32_t count, FoxSubmitResult* results) {
    if (count == 1 && commands != nullptr && commands->op == FOXAPP_OP_STREET_MAPS) {
        ++g_mapRequests;
        return 1;
    }
    return g_api->submit(session, commands, count, results);
}

// The account question is answered here: this PC's own answer depends on where the test runs (a hidden desktop has no shell, so nobody owns it, and the setup rightly does nothing).
struct TestIdentity final : cascade::core::setup::IdentityPort {
    bool elevated = false;
    bool noOwner = false;      // a desktop with no shell: RunGuard::Unknown
    bool otherOwner = false;   // RunGuard::OtherAccount
    cascade::core::setup::Identity processIdentity() override { return {"S-1-5-21-1", "person", elevated}; }
    cascade::core::setup::Identity desktopOwner() override {
        if (noOwner) { return {}; }
        return {otherOwner ? "S-1-5-21-2" : "S-1-5-21-1", "person", false};
    }
};
TestIdentity g_identity;

const cascade::core::handover::Marker* g_mark = nullptr;   // the hand-over that started this start, when one did

struct Saved {
    std::string uiLook;      // AppConfig::uiLook
    bool simple = false;     // the Simple view's saved entry: what the window opens in
    bool standardEntry = false;
    bool legacy = false;     // the hand-over's remembered window
    bool ran = false;
    bool sentBack = false;   // runAtStart asks the program to hand the person back to Classic
};

// ONE START OF THE PROGRAM up to the main window: the engine's service and restore, the program's housekeeping, runAtStart with what main.cpp hands it - then the program saves its own
// settings again, as it does for any later change, and ends. `person` is what happens while the setup's loop runs.
Saved start(const fs::path& profile, const std::function<void(SetupWindow&)>& person) {
    Saved out;
    const std::string configPath = (profile / "config.json").string();
    {
        ServiceOptions o;
        o.configPath = configPath;
        o.asksNewProfile = true;   // as the window's own options say: a new person is noted before anything is written
        // AND ONE WHOLE PASS BEFORE THE FINAL SAVE, as the window's options say too (engine/window_service_options.cpp). The look is two commands, each a whole interface half: without this pass
        // the save can fall between them and hold the first one only, which no run of the program can do (it failed here about one start in six).
        o.finalPass = true;
        EngineService service(o);
        std::string why;
        CHECK(service.acquireConfig(why));
        const EngineService::Restored restored = service.restore();
        g_api = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
        static FoxEngineApi table;
        table = *g_api;
        table.open_session = &refuseTheSetupWorker;
        table.submit = &noMapDownload;
        FoxSessionParams sp{};
        sp.structSize = sizeof(sp);
        sp.flags = FOXAPI_SESSION_LOCAL;
        sp.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
        sp.clientName = "test";
        FoxSession* session = nullptr;
        CHECK(g_api->open_session(service.engine().apiHandle(), &sp, &session) == FOXAPI_OK);
        CHECK(service.start(why));
        {
            foxsdr::slinthost::LiveWorld world(g_api, session);
            foxsdr::slinthost::HostDuties duties(world, [] {});
            foxsdr::slinthost::DutyStart s;
            s.configPath = configPath;
            s.configLoaded = restored.loaded;
            s.version = "0.99.122";
            s.frames = 1000000;   // a scripted run: nobody is asked about updates
            duties.start(s);

            std::function<void(bool)> noLiveViewYet;
            std::optional<slint::ComponentHandle<SetupWindow>> handle;
            sw::RunInputs ri;
            ri.api = &table;
            ri.engine = service.engine().apiHandle();
            ri.session = session;
            ri.configPath = configPath;
            ri.identity = &g_identity;
            if (g_mark != nullptr) { sw::arrivedFrom(ri, *g_mark); }
            ri.createWindow = [&] {
                auto w = SetupWindow::create();
                handle = w;
                return w;
            };
            ri.saveViewChoice = [&](cascade::core::setup::Look look) { return sw::saveSetupViewChoice(duties, look, noLiveViewYet); };
            foxsdr::slinttest::setEventLoopScript([&] {
                if (handle && person) { person(**handle); }
                foxsdr::slinttest::pumpEvents();
            });
            const sw::RunOutcome r = sw::runAtStart(ri);
            foxsdr::slinttest::setEventLoopScript({});
            out.ran = r.shown;
            out.sentBack = r.backToLegacy;
            (void)duties.saveInterfaceHalf(duties.interfaceHalf());   // the program's next save: it must not put an older look back
            duties.finish();
        }
        service.stop();
        g_api->close_session(session);
    }
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load(configPath, cfg, err));
    out.uiLook = cfg.uiLook;
    out.simple = foxsdr::simpleview::withSimpleChoice(cfg.view3d, true) == cfg.view3d;
    out.standardEntry = !cfg.view3d.empty() && foxsdr::simpleview::withSimpleChoice(cfg.view3d, false) == cfg.view3d;
    out.legacy = cascade::core::handover::readChoice(configPath) == cascade::core::handover::Window::Legacy;
    return out;
}

// The mark as the new program reads it, through the real reader: `text` is what Classic put in the environment.
cascade::core::handover::Marker markOf(const char* text) {
#ifdef _WIN32
    _putenv_s(cascade::core::handover::kFromEnv, text);
#else
    setenv(cascade::core::handover::kFromEnv, text, 1);
#endif
    return cascade::core::handover::takeMarker();
}

void pressX(SetupWindow& w) { w.window().dispatch_close_requested_event(); }
void say(const char* what, const Saved& s) {
    std::printf("  %-52s window shown %d, uiLook \"%s\", opens in %s%s\n", what, s.ran, s.uiLook.c_str(), s.simple ? "Simple" : "Standard", s.legacy ? " (Legacy remembered)" : "");
}

void testNewPersonFirstPage() {
    const fs::path p = newProfile("first");
    const Saved s = start(p, [](SetupWindow& w) { pressX(w); });
    say("new person, X on the first page", s);
    CHECK(s.ran);
    CHECK(s.simple);
    CHECK(s.uiLook == "simple");
    CHECK(!s.legacy);
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::Resume);
}

void testNewPersonMiddlePage() {
    const fs::path p = newProfile("middle");
    halfDone(p, "walk-middle", Page::Antennas);
    CHECK(stepOf(p) == "antennas");
    const Saved s = start(p, [](SetupWindow& w) { pressX(w); });
    say("new person, X on the Antennas page", s);
    CHECK(s.ran);
    CHECK(s.simple);
    CHECK(s.uiLook == "simple");
    CHECK(stepOf(p) == "antennas");   // the next start resumes the same page
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::Resume);

    // ...and Standard chosen afterwards with the window's own mode key is not undone by closing the setup again at the next start
    {
        cascade::core::AppConfig cfg;
        std::string err;
        CHECK(cascade::core::ConfigStore::load((p / "config.json").string(), cfg, err));
        cfg.uiLook = "standard";
        cfg.view3d = foxsdr::simpleview::withSimpleChoice(cfg.view3d, false);
        CHECK(cascade::core::ConfigStore::save((p / "config.json").string(), cfg, err));
    }
    const Saved again = start(p, [](SetupWindow& w) { pressX(w); });
    say("... Standard chosen in the window, then X again", again);
    CHECK(again.ran);
    CHECK(!again.simple);
    CHECK(again.uiLook == "standard");
    CHECK(stepOf(p) == "antennas");
}

void testNewPersonPickedStandard() {
    const fs::path p = newProfile("standard");
    halfDone(p, "walk-standard", Page::Look);
    CHECK(stepOf(p) == "look");
    const Saved s = start(p, [](SetupWindow& w) {
        w.invoke_act("look", 0, "standard");
        pressX(w);
    });
    say("new person, Standard picked on the Look page, then X", s);
    CHECK(s.ran);
    CHECK(!s.simple);   // (Standard is saved as no entry at all: the window's own default)
    CHECK(s.uiLook == "standard");
    CHECK(stepOf(p) == "look");
}

// Classic is another program's window: writing it on an X would open that window at the next start, and the setup (which only this window shows) would never resume. Nothing is written.
void testNewPersonPickedClassic() {
    const fs::path p = newProfile("classic");
    halfDone(p, "walk-classic", Page::Look);
    const Saved s = start(p, [](SetupWindow& w) {
        w.invoke_act("look", 0, "classic");
        pressX(w);
    });
    say("new person, Classic picked, then X", s);
    CHECK(s.ran);
    CHECK(s.uiLook.empty());
    CHECK(!s.legacy);
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::Resume);
}

// THE SETUP FINISHED, and the program then saves its own settings again: the look chosen is still the saved one.
void testFinishedKeepsTheLook(const char* word) {
    const fs::path p = newProfile((std::string("done-") + word).c_str());
    halfDone(p, (std::string("walk-done-") + word).c_str(), Page::Look);
    const Saved s = start(p, [word](SetupWindow& w) {
        w.invoke_act("look", 0, word);
        w.invoke_act("next", 0, "");
        w.invoke_act("privacy", 0, "");   // usage reports off
        w.invoke_act("finish", 0, "");
        w.invoke_act("done.open", 0, "");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    });
    say((std::string("setup finished with ") + word).c_str(), s);
    CHECK(s.ran);
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::NotNeeded);
    CHECK(s.uiLook == word);
    CHECK(s.simple == (std::string(word) == "simple"));
    CHECK(s.legacy == (std::string(word) == "classic"));
}

// A person who already has settings: the one offer after an update, closed with the X or skipped. Nothing of theirs is changed.
void testExistingPerson(const char* name, bool skip) {
    const fs::path p = newProfile(name);
    {
        cascade::core::AppConfig cfg;
        std::string err;
        CHECK(cascade::core::ConfigStore::save((p / "config.json").string(), cfg, err));
    }
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::Update);
    {   // started as administrator: no window, nothing written, and the one offer is kept for the next ordinary start
        g_identity.elevated = true;
        const Saved e = start(p, {});
        g_identity.elevated = false;
        CHECK(!e.ran);
        CHECK(e.uiLook.empty());
        CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::Update);
    }
    const Saved s = start(p, [skip](SetupWindow& w) {
        if (skip) {
            w.invoke_act("skip", 0, "");
            std::this_thread::sleep_for(std::chrono::milliseconds(60));   // the window's own tick (33 ms) sees that the setup has ended
        } else {
            pressX(w);
        }
    });
    say(skip ? "existing person, Skip" : "existing person, X", s);
    CHECK(s.ran);
    CHECK(s.uiLook.empty());
    CHECK(!s.simple);
    CHECK(!s.standardEntry);
    CHECK(!s.legacy);
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::NotNeeded);   // offered once
}

// "I'd rather not say" is a key at the foot of the Location page: one press goes on, as Next does, and nothing about a position is kept.
void testRatherNotSayGoesOn() {
    const fs::path p = newProfile("decline");
    halfDone(p, "walk-decline", Page::Location);
    CHECK(stepOf(p) == "location");
    const Saved s = start(p, [](SetupWindow& w) {
        w.invoke_act("loc.decline", 0, "");
        pressX(w);
    });
    std::printf("  one press of \"I'd rather not say\": the next start is at the %s page\n", stepOf(p).c_str());
    CHECK(s.ran);
    CHECK(stepOf(p) == "plugins");
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load((p / "config.json").string(), cfg, err));
    CHECK(!cfg.rxPositionSet);
    CHECK(readText(p / "first-run-setup.json").find("\"positionSet\": false") != std::string::npos ||
          readText(p / "first-run-setup.json").find("\"positionSet\":false") != std::string::npos);
}

// A setup that writes nothing by rule (started elevated or as another account): the core host, since runAtStart reads the real account.
void testBlockedSetupWritesNothing() {
    Rig r("blocked", Origin::NewProfile, RunGuard::Elevated);
    r.host->noteClosed();
    CHECK(r.viewChoices.empty());
    CHECK(!fs::exists(r.dir / "config.json"));
}

// WHAT CLASSIC OPENS ON (0.99.122). A person whose profile began as new opens it on the receiver the first time, whichever way it is reached; after that where they left it. A
// person who already had settings opens it as before. This is cascade.exe's own start as far as the page: the engine's restore, and gui/app_window.cpp's two lines (the face the
// settings name, then opensOnPatchPage).
bool classicOnPatch(const fs::path& profile) {
    ServiceOptions o;
    o.configPath = (profile / "config.json").string();
    o.label = "cascade";
    bool newProfile = false;
    cascade::core::AppConfig cfg;
    {
        EngineService service(o);
        std::string why;
        CHECK(service.acquireConfig(why));
        newProfile = service.restore().newProfile;
        CHECK(service.start(why));
        service.stop();
    }
    std::string err;
    CHECK(cascade::core::ConfigStore::load(o.configPath, cfg, err));
    return cascade::gui::firststart::opensOnPatchPage(newProfile, cfg.mainView != "receiver");
}
void classicIs(const char* what, const fs::path& profile, bool patch) {
    const bool on = classicOnPatch(profile);
    std::printf("  %-52s Classic opens on the %s page\n", what, on ? "PATCH" : "receiver");
    CHECK(on == patch);
}

// A truly empty folder; the setup closed at its first page.
fs::path closedEarly(const char* name) {
    const fs::path p = newProfile(name);
    const Saved s = start(p, [](SetupWindow& w) { pressX(w); });
    CHECK(s.ran);
    return p;
}
// ...and, at a later start, the setup finished with this look.
void finishWith(const fs::path& p, const char* name, const char* word) {
    halfDone(p, name, Page::Look);
    const Saved s = start(p, [word](SetupWindow& w) {
        w.invoke_act("look", 0, word);
        w.invoke_act("next", 0, "");
        w.invoke_act("privacy", 0, "");
        w.invoke_act("finish", 0, "");
        w.invoke_act("done.open", 0, "");
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
    });
    CHECK(s.ran);
    CHECK(cascade::core::setup::setupNeed(p) == cascade::core::setup::SetupNeed::NotNeeded);
}

void testClassicFirstPageNewPerson() {
    classicIs("new: setup closed early, then Classic", closedEarly("view-early"), false);

    const fs::path picked = closedEarly("view-picked");
    finishWith(picked, "walk-view-picked", "classic");
    classicIs("new: Classic picked in the setup", picked, false);

    for (const char* word : {"simple", "standard"}) {
        const fs::path p = closedEarly((std::string("view-") + word).c_str());
        finishWith(p, (std::string("walk-view-") + word).c_str(), word);
        (void)start(p, [](SetupWindow&) {});   // a start days later, in the new window: it saves the settings again
        classicIs((std::string("new: began in ") + word + ", later Classic").c_str(), p, false);
    }

    // after that, where the person left it: they changed to the Patch page and closed
    const fs::path left = closedEarly("view-left");
    classicIs("new: first time", left, false);
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load((left / "config.json").string(), cfg, err));
    cfg.mainView = "patch";
    CHECK(cascade::core::ConfigStore::save((left / "config.json").string(), cfg, err));
    classicIs("new: left on Patch, second start", left, true);
}

// A person who already had settings, before and after the one offer of the setup.
void testClassicFirstPageExistingPerson() {
    for (const char* kind : {"silent", "patch", "receiver"}) {
        const fs::path p = newProfile((std::string("view-old-") + kind).c_str());
        const std::string path = (p / "config.json").string();
        cascade::core::AppConfig cfg;
        std::string err;
        if (std::string(kind) != "silent") { cfg.mainView = kind; }
        CHECK(cascade::core::ConfigStore::save(path, cfg, err));
        if (std::string(kind) == "silent") {   // a file written before the word existed
            std::string text = readText(path);
            const std::size_t k = text.find("\"mainView\"");
            CHECK(k != std::string::npos);
            if (k != std::string::npos) { text.replace(k, 10, "\"unknownKey\""); }
            std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        }
        const bool patch = std::string(kind) != "receiver";
        const Saved s = start(p, [](SetupWindow& w) {
            w.invoke_act("skip", 0, "");
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
        });
        CHECK(s.ran);
        classicIs((std::string("existing (") + kind + "), Skip, keep my settings").c_str(), p, patch);
    }
}

}  // namespace

// AN EXISTING PERSON ON CLASSIC WHO IS NOT AN ORDINARY START (administrator, another account, no desktop owner), never offered the setup, which cannot be shown to them. A window they have just
// chosen there must be the window they get; only Classic's own setup hand-over sends them back, and Classic, started that way, does not hand over again.
void testElevatedChoiceFromClassic() {
    namespace h = cascade::core::handover;
    namespace st = cascade::core::setup;
    const auto prepare = [](const char* name, h::Window remembered) {
        const fs::path p = newProfile(name);
        const std::string configPath = (p / "config.json").string();
        cascade::core::AppConfig cfg;
        std::string err;
        CHECK(cascade::core::ConfigStore::save(configPath, cfg, err));
        CHECK(h::writeChoice(configPath, remembered));   // a person's hand-over writes "new" before the program starts; the setup's own leaves the choice as it was
        return p;
    };
    const auto startWith = [](const fs::path& p, const char* markText, const std::function<void(SetupWindow&)>& person) {
        if (markText == nullptr) { return start(p, person); }
        const h::Marker mark = markOf(markText);
        g_mark = &mark;
        const Saved s = start(p, person);
        g_mark = nullptr;
        return s;
    };
    const struct { const char* name; const char* mark; const char* what; } chosen[] = {
        {"admin-key", "1234:legacy:|view=simple", "administrator, mode key: Simple"},
        {"admin-std", "1234:legacy:|view=standard", "administrator, mode key: Standard"},
        {"admin-switch", "1234:legacy:", "administrator, Switch (or an older program's mark)"},
    };
    for (const auto& c : chosen) {
        const fs::path p = prepare(c.name, h::Window::New);
        g_identity.elevated = true;
        const Saved first = startWith(p, c.mark, {});
        const Saved next = startWith(p, nullptr, {});   // the next start, as the shortcut makes it
        g_identity.elevated = false;
        std::printf("  %-52s sent back %d, next start sent back %d\n", c.what, first.sentBack, next.sentBack);
        CHECK(!first.ran);
        CHECK(!first.sentBack);
        CHECK(!next.ran);
        CHECK(!next.sentBack);
        CHECK(!next.legacy);                                                  // remembered
        CHECK(st::setupNeed(p) == st::SetupNeed::Update);                     // still owed
        const Saved ordinary = startWith(p, nullptr, [](SetupWindow& w) { pressX(w); });
        const Saved after = startWith(p, nullptr, {});
        CHECK(ordinary.ran);                                                  // offered at the next ordinary start...
        CHECK(!ordinary.sentBack);
        CHECK(!after.ran);                                                    // ...once
        CHECK(st::setupNeed(p) == st::SetupNeed::NotNeeded);
    }
    // CLASSIC'S OWN SETUP HAND-OVER: back to Classic, whichever of the three reasons, and Classic (started by that) does not hand over again
    const struct { const char* name; bool elevated, noOwner, otherOwner; const char* what; } guards[] = {
        {"setup-admin", true, false, false, "setup hand-over, administrator"},
        {"setup-unknown", false, true, false, "setup hand-over, no desktop owner"},
        {"setup-other", false, false, true, "setup hand-over, another account"},
    };
    for (const auto& g : guards) {
        const fs::path p = prepare(g.name, h::Window::Legacy);
        g_identity.elevated = g.elevated;
        g_identity.noOwner = g.noOwner;
        g_identity.otherOwner = g.otherOwner;
        const Saved s = startWith(p, "1234:legacy:|setup", {});
        g_identity.elevated = g_identity.noOwner = g_identity.otherOwner = false;
        std::printf("  %-52s sent back %d\n", g.what, s.sentBack);
        CHECK(!s.ran);
        CHECK(s.sentBack);
        CHECK(s.legacy);
        CHECK(st::setupNeed(p) == st::SetupNeed::Update);
    }
    {
        const h::Marker back = markOf("1234:new:");   // what the new window sends Classic back with
        cascade::gui::firststart::SetupHooks hooks;
        int runs = 0;
        hooks.setupDone = [] { return false; };
        hooks.runSetup = [&runs] { ++runs; return cascade::gui::firststart::SetupRun::HandedOver; };
        CHECK(cascade::gui::firststart::handOverToSetupIfNeeded(false, hooks, back.present) == cascade::gui::firststart::HandOver::NotNeeded);
        CHECK(runs == 0);
        const h::Marker setup = markOf("1234:legacy:|setup");   // an older reader takes the part before '|' as before: no note, no view
        CHECK(setup.present && setup.forSetup && setup.note.empty() && setup.view == h::View::Keep);
    }
}

int main() {
    g_root = fs::temp_directory_path() / ("foxsdr-setup-close-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count() % 1000000000));
    fs::create_directories(g_root);
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9/");
    setEnv("FOXSDR_NET_RADIO_TARGET", "127.0.0.1:9");
    foxsdr::slinttest::installHeadlessPlatform();

    testNewPersonFirstPage();
    testNewPersonMiddlePage();
    testNewPersonPickedStandard();
    testNewPersonPickedClassic();
    testExistingPerson("existing-x", false);
    testExistingPerson("existing-skip", true);
    testElevatedChoiceFromClassic();
    testRatherNotSayGoesOn();
    testFinishedKeepsTheLook("simple");
    testFinishedKeepsTheLook("standard");
    testFinishedKeepsTheLook("classic");
    testBlockedSetupWritesNothing();
    testClassicFirstPageNewPerson();
    testClassicFirstPageExistingPerson();

    std::error_code ec;
    fs::remove_all(g_root, ec);
    return testSummary("test_slint_setup_close");
}
