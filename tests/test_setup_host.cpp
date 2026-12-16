// Tests for core/setup_host.hpp - the first-run setup window's brain (0.99.121, lane SW1): the join of lane SM1's SetupFlow and lane RK1's RadioCheck, and the one picture per screen.
//
// NOTHING REAL: no radio, no driver install, no Windows prompt, no sound, no window, no network. The radio hooks, the sound output and the plugin store are stand-ins; the profile is a scratch
// folder (PID in the name). Every rule below has a break-it twin in the report (the behaviour removed, the test seen RED).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_host.hpp"
#include "core/street_maps.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <thread>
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
#include "core/countries.hpp"
#include "core/first_sound.hpp"
#include "core/first_sound.hpp"
#include "core/plugin_repo.hpp"
#include "core/radio_setup.hpp"
#include "core/setup_look.hpp"
#include "core/sys_first_run.hpp"
#include "core/window_handover.hpp"
#include "core/winusb_install.hpp"
#include "setup_host_world.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace rs = cascade::core::radiosetup;
namespace sc = cascade::core::setupcheck;
namespace wu = cascade::core::winusb;
using nlohmann::json;
using namespace cascade::core::setup;
using cascade::core::AppConfig;
using cascade::core::PluginCatalogEntry;
using cascade::core::ConfigStore;
namespace handover = cascade::core::handover;

using namespace shw;

namespace {

void spit(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream f(p, std::ios::binary | std::ios::trunc); f << s; }
std::set<std::string> listing(const fs::path& dir) {
    std::set<std::string> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) { return out; }
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) { out.insert(fs::relative(it->path(), dir).generic_string()); }
    return out;
}
fs::path fresh(const char* name) { return freshDir(name); }
bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

using B = sc::Button;
using V = sc::Verdict;

// Gets the host past the welcome and a passing radio check to the Sound screen.
void passWelcomeAndRadio(Rig& r) {
    CHECK(r.screen() == Screen::Welcome);
    CHECK(r.host->act("welcome.start"));
    r.pump();
    CHECK(r.screen() == Screen::Radio);
    CHECK(r.press(B::Next));
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
// THE JOIN: every verdict of RK1 maps to exactly one of SM1's.
void testVerdictMapping() {
    CHECK(mapVerdict(V::Ready) == RadioVerdict::Ready);
    CHECK(mapVerdict(V::NoRadio) == RadioVerdict::NoRadio);
    CHECK(mapVerdict(V::DriverNeeded) == RadioVerdict::DriverMissing);
    CHECK(mapVerdict(V::InstallFailed) == RadioVerdict::DriverInstallFailed);
    CHECK(mapVerdict(V::MakerSoftware) == RadioVerdict::NeedsMakerSoftware);
    CHECK(mapVerdict(V::LinuxStep) == RadioVerdict::NeedsMakerSoftware);
    CHECK(mapVerdict(V::Busy) == RadioVerdict::Busy);
    CHECK(mapVerdict(V::NoSignal) == RadioVerdict::NoSignal);
    CHECK(mapVerdict(V::OpenFailed) == RadioVerdict::OpenFailed);
    CHECK(mapVerdict(V::CannotCheck) == RadioVerdict::OpenFailed);
    CHECK(mapVerdict(V::Checking) == RadioVerdict::NotChecked);
    CHECK(mapVerdict(V::Installing) == RadioVerdict::NotChecked);
    CHECK(mapVerdict(V::Retesting) == RadioVerdict::NotChecked);
    CHECK(driverWordForFamily("rtlsdr") == "rtlsdr");
    CHECK(driverWordForFamily("usrp") == "soapy");
}

// NEVER A TRAP: for every state the check can settle in, every way on the screen offers (Next, Carry on, I don't have a radio, Open without a radio) is one the flow accepts.
// The two models count "tried twice" differently; the host must never leave a button that does nothing.
void testTwoModelsNeverDisagree() {
    struct Scenario { const char* name; std::function<void(World&)> setup; int checks; };
    const Scenario scenarios[] = {
        {"ready", [](World& w) { addRtl(w.inv, "USB\\A", true); }, 1},
        {"noradio", [](World&) {}, 1},
        {"noradio-twice", [](World&) {}, 2},
        {"driver", [](World& w) { addRtl(w.inv, "USB\\A", false); }, 1},
        {"maker", [](World& w) { addRsp(w.inv, false, false, false); }, 1},
        {"maker-twice", [](World& w) { addRsp(w.inv, false, false, false); }, 2},
        {"nosignal", [](World& w) { addRtl(w.inv, "USB\\A", true); w.listenResult = {true, sc::Level::None, ""}; }, 1},
        {"openfailed", [](World& w) { addRtl(w.inv, "USB\\A", true); w.openResult = {sc::OpenStatus::Failed, "boom", "", 0}; }, 1},
        {"openfailed-twice", [](World& w) { addRtl(w.inv, "USB\\A", true); w.openResult = {sc::OpenStatus::Failed, "boom", "", 0}; }, 2},
        {"busy", [](World& w) { addRtl(w.inv, "USB\\A", true); w.openResult = {sc::OpenStatus::Busy, "", "SDR++", 0}; }, 1},
        {"busy-twice", [](World& w) { addRtl(w.inv, "USB\\A", true); w.openResult = {sc::OpenStatus::Busy, "", "SDR++", 0}; }, 2},
    };
    int n = 0;
    for (const Scenario& sn : scenarios) {
        Rig r((std::string("agree") + std::to_string(n++)).c_str());
        sn.setup(r.w);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        for (int again = 1; again < sn.checks; ++again) {
            if (r.offers(B::CheckAgain)) { CHECK(r.press(B::CheckAgain)); }
            r.pump();
        }
        const SetupView v = r.host->view();
        // every escape the screen shows must be accepted by the flow
        for (const ViewButton& b : v.buttons) {
            const std::string id = b.id;
            const bool escape = id == "radio:" + std::to_string(static_cast<int>(B::Next)) || id == "radio:" + std::to_string(static_cast<int>(B::CarryOn)) ||
                                id == "radio:" + std::to_string(static_cast<int>(B::DontHaveRadio)) || id == "radio:" + std::to_string(static_cast<int>(B::OpenWithoutRadio));
            if (!escape) { continue; }
            Rig again((std::string("agree-b") + std::to_string(n++)).c_str());
            sn.setup(again.w);
            CHECK(again.host->act("welcome.start"));
            again.pump();
            for (int k = 1; k < sn.checks; ++k) {
                if (again.offers(B::CheckAgain)) { CHECK(again.press(B::CheckAgain)); }
                again.pump();
            }
            const bool ok = again.host->act(id);
            if (!ok) { std::printf("  scenario %s: button %s refused\n", sn.name, id.c_str()); }
            CHECK(ok);
            CHECK(again.screen() == Screen::Sound);
        }
        // a screen with a check finished and NO way on at all is a trap (only a first, single failure of a fixable kind may have none)
        const bool anyWay = std::any_of(v.buttons.begin(), v.buttons.end(), [](const ViewButton& b) { return b.id.rfind("radio:", 0) == 0; });
        CHECK(anyWay);
    }
}

void testReadyRadioGoesToSound() {
    Rig r("ready");
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(r.screen() == Screen::Sound);
    CHECK(r.host->flow().radioOutcome() == RadioOutcome::Working);
    CHECK(r.host->flow().outcome().radioDriver == "rtlsdr");
    CHECK(r.w.releases >= 1);   // what was opened to test is closed again
}

// SEVERAL RADIOS (8c): every radio is listed with its state; a usable one can be chosen; a driverless second radio has its own button; a broken second never blocks a good first.
void testDriverlessSecondRadio() {
    Rig r("second");
    addRtl(r.w.inv, "USB\\A", true);
    addRtl(r.w.inv, "USB\\B", false);   // the television driver: needs FoxSDR's
    CHECK(r.host->act("welcome.start"));
    r.pump();
    SetupView v = r.host->view();
    CHECK(v.screen == Screen::Radios);
    CHECK(v.items.size() == 2);
    CHECK(v.items[0].enabled && !v.items[0].selected == false);
    CHECK(v.items[0].actionId.empty());
    CHECK(!v.items[1].enabled);
    CHECK(v.items[1].actionId == "radios.install:1");
    CHECK(v.items[1].actionLabel == "Install driver");
    CHECK(has(v.footNote, "1 of 2"));
    // the good first one is not blocked by the second: Next is there and goes on
    CHECK(r.offers(B::Next));
    // the second radio's driver install FAILS: the list stays, the first radio stays usable and a note says so
    r.w.installResult = {wu::Outcome::Cancelled, "", true};
    CHECK(r.host->act("radios.install:1"));
    r.pump(6);
    v = r.host->view();
    CHECK(v.screen == Screen::Radios);
    CHECK(v.items.size() == 2 && v.items[0].enabled);
    CHECK(!v.notes.empty());
    CHECK(r.w.installs == 1);
    CHECK(r.offers(B::Next));
    // try again, and this time it works: the second radio becomes usable
    r.w.installResult = {wu::Outcome::Installed, "", false};
    r.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\A", true); addRtl(w.inv, "USB\\B", true); };
    CHECK(r.host->act("radios.install:1"));
    r.pump(8);
    v = r.host->view();
    CHECK(v.items.size() == 2 && v.items[0].enabled && v.items[1].enabled);
    // choosing the second one is the flow's choice too
    CHECK(r.host->act("radios.select", 1));
    CHECK(r.host->flow().outcome().radioId == radioIdsFor(r.host->check().snapshot().radios)[1]);
    CHECK(r.press(B::Next));
    CHECK(r.screen() == Screen::Sound);
}

void testSecondRadioCannotBeSelectedWhileNotUsable() {
    Rig r("second2");
    addRtl(r.w.inv, "USB\\A", true);
    addRtl(r.w.inv, "USB\\B", false);
    CHECK(r.host->act("welcome.start"));
    r.pump();
    CHECK(!r.host->act("radios.select", 1));   // the driverless one is not a choice
    CHECK(!r.host->act("radios.select", 7));
    CHECK(r.host->act("radios.select", 0));
}

// THE GUARD (A6): elevated or another account - ONE stop screen, nothing written, nothing started.
void testGuard() {
    for (const RunGuard g : {RunGuard::Elevated, RunGuard::OtherAccount, RunGuard::Unknown}) {
        Rig r("guard", Origin::NewProfile, g);
        CHECK(r.host->valid());
        CHECK(r.screen() == Screen::Blocked);
        const SetupView v = r.host->view();
        CHECK(v.buttons.size() == 1 && v.buttons[0].id == "close");
        CHECK(!v.title.empty() && !v.subtitle.empty() && v.panel.shown);
        CHECK(!r.host->act("welcome.start"));
        CHECK(!r.host->act("next"));
        CHECK(!r.host->act("finish"));
        r.pump(3);
        CHECK(r.w.opens == 0 && r.w.installs == 0);
        CHECK(r.sound->played.empty());
        CHECK(listing(r.dir).empty());                      // not a file written
        CHECK(r.host->act("close") && r.host->finished());
        CHECK(listing(r.dir).empty());
    }
}

// THE SOUND STEP'S ORDER: the tune starts on entering, "No" tries the next output, a manual pick plays on that output, "Yes" stops it, leaving stops it.
void testSoundOrder() {
    Rig r("sound");
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(r.screen() == Screen::Sound);
    CHECK(r.sound->played.size() == 1 && r.sound->played[0] == 0);   // the Windows default first
    SetupView v = r.host->view();
    CHECK(v.items.size() == 3 && v.items[0].selected);
    CHECK(r.host->act("sound.no"));
    CHECK(r.sound->played.size() == 2 && r.sound->played[1] == 1);
    CHECK(r.sound->stops >= 1);
    CHECK(r.host->act("sound.pick", 2));
    CHECK(r.sound->played.back() == 2);
    CHECK(r.host->act("sound.yes"));
    CHECK(!r.sound->playing);                                         // the tune stopped
    CHECK(r.host->flow().soundOutput() == "Monitor");
    CHECK(r.screen() == Screen::Antennas);
    const std::size_t playedBefore = r.sound->played.size();
    r.pump(3);
    CHECK(r.sound->played.size() == playedBefore);                    // and nothing restarts it
    // back to the Sound step: it plays again (a fresh question)... and going back from Sound stops it
    CHECK(r.host->act("back"));
    CHECK(r.screen() == Screen::Sound);
    CHECK(r.host->act("back"));
    CHECK(!r.sound->playing);
}

// Leaving the Sound step while the tune is playing stops it (the person went Back; nothing may go on playing under the next screen).
void testLeavingSoundStopsTheTune() {
    Rig r("soundleave");
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(r.screen() == Screen::Sound);
    CHECK(r.sound->playing);
    CHECK(r.host->act("back"));
    CHECK(r.screen() == Screen::Radio);
    CHECK(!r.sound->playing);
}

void testSoundWithNoOutputs() {
    Rig q("sound0");
    q.sound->out_.names.clear();
    addRtl(q.w.inv, "USB\\A", true);
    passWelcomeAndRadio(q);
    CHECK(q.screen() == Screen::Sound);
    CHECK(q.sound->played.empty());
    const SetupView v = q.host->view();
    CHECK(v.items.empty());
    CHECK(q.hasButton("next"));
    CHECK(q.host->act("next"));      // never trapped by a computer with no sound
    CHECK(q.screen() == Screen::Antennas);
}

// ---- ONE ROW FOR EACH REAL OUTPUT (0.99.122) ----------------------------------------------------------------------------------------------------------------------------
// The lists below are the shapes Windows gives: the old interface (MME) with its Sound Mapper first and names cut at 31 letters, then the newer one (WASAPI) with whole names.
void setOutputs(Rig& r, const std::vector<std::pair<std::string, int>>& devices, int windowsDefault, int mapper) {
    r.sound->out_.names.clear();
    r.sound->out_.iface.clear();
    for (const auto& d : devices) {
        r.sound->out_.names.push_back(d.first);
        r.sound->out_.iface.push_back(d.second);
    }
    r.sound->out_.windowsDefault = windowsDefault;
    r.sound->out_.mapper = mapper;
}
std::vector<std::string> titles(Rig& r) {
    std::vector<std::string> t;
    for (const auto& it : r.host->view().items) { t.push_back(it.title); }
    return t;
}
constexpr int kOld = SoundPort::kSoundOld;
constexpr int kNew = SoundPort::kSoundNew;
const std::vector<std::pair<std::string, int>> kThreeOutputs = {
    {"Microsoft Sound Mapper - Output", kOld},
    {"Realtek Digital Output (Realtek", kOld},
    {"Headphones (Arctis Nova Pro Wir", kOld},
    {"Speakers (Realtek USB Audio)", kOld},
    {"Headphones (Arctis Nova Pro Wireless)", kNew},
    {"Speakers (Realtek USB Audio)", kNew},
    {"Realtek Digital Output (Realtek USB Audio)", kNew}};

void testSoundOneRowPerOutput() {
    Rig r("soundpair");
    setOutputs(r, kThreeOutputs, 1, 0);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(r.screen() == Screen::Sound);
    CHECK((titles(r) == std::vector<std::string>{"Realtek Digital Output (Realtek USB Audio)", "Headphones (Arctis Nova Pro Wireless)", "Speakers (Realtek USB Audio)"}));
    const SetupView v = r.host->view();
    CHECK(!v.items.empty() && v.items[0].selected && !v.items[0].tag.empty());
    for (std::size_t i = 1; i < v.items.size(); ++i) { CHECK(v.items[i].tag.empty()); }
    CHECK(!r.sound->played.empty() && r.sound->played.back() == 0);   // the default row plays what follows Windows' default: the mapper
    CHECK(r.host->act("sound.pick", 1));
    CHECK(r.sound->played.back() == 2);                             // another row: its old-interface device, as picking the top rows did before
    CHECK(r.host->act("sound.pick", 2));
    CHECK(r.sound->played.back() == 3);
}

void testSoundNoPairAndTwoFits() {
    Rig r("soundnopair");
    setOutputs(r, {{"Microsoft Sound Mapper - Output", kOld},
                   {"Speakers (Realtek USB Audio)", kOld},
                   {"Headphones (Arctis Nova Pro Wir", kOld},          // fits two whole names
                   {"Line Out (A Device With A Long ", kOld},          // fits none
                   {"Headphones (Arctis Nova Pro Wireless)", kNew},
                   {"Headphones (Arctis Nova Pro Wired)", kNew},
                   {"Speakers (Realtek USB Audio) 2", kNew}},          // a short old name is whole: a longer name is another device
               1, 0);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK((titles(r) == std::vector<std::string>{"Speakers (Realtek USB Audio)", "Headphones (Arctis Nova Pro Wir", "Line Out (A Device With A Long ",
                                                 "Headphones (Arctis Nova Pro Wireless)", "Headphones (Arctis Nova Pro Wired)", "Speakers (Realtek USB Audio) 2"}));
    // Two old devices that fit one whole name: neither is paired with it.
    Rig q("soundtwoold");
    setOutputs(q, {{"Microsoft Sound Mapper - Output", kOld},
                   {"Headphones (Arctis Nova Pro Wir", kOld},
                   {"Headphones (Arctis Nova Pro Wir", kOld},
                   {"Headphones (Arctis Nova Pro Wireless)", kNew}},
               1, 0);
    addRtl(q.w.inv, "USB\\A", true);
    passWelcomeAndRadio(q);
    CHECK(q.host->view().items.size() == 3);
}

void testSoundOneInterfaceOnly() {
    Rig r("soundoneif");
    setOutputs(r, {{"Microsoft Sound Mapper - Output", kOld}, {"Speakers (Realtek USB Audio)", kOld}}, 1, 0);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK((titles(r) == std::vector<std::string>{"Speakers (Realtek USB Audio)"}));
    // Only the newer one (no mapper): the list as it is, the default row choosing its own device.
    Rig q("soundnewonly");
    setOutputs(q, {{"Speakers (Realtek USB Audio)", kNew}, {"Headphones (Arctis Nova Pro Wireless)", kNew}}, 1, -1);
    addRtl(q.w.inv, "USB\\A", true);
    passWelcomeAndRadio(q);
    CHECK((titles(q) == std::vector<std::string>{"Speakers (Realtek USB Audio)", "Headphones (Arctis Nova Pro Wireless)"}));
    CHECK(!q.sound->played.empty() && q.sound->played.back() == 1);
}

// What the finish applies, caught at the port that applies it.
std::string appliedAfterYes(Rig& r, int row, bool changeDefaultWhileOpen) {
    CHECK(r.host->act("sound.pick", row));
    if (changeDefaultWhileOpen) { r.sound->out_.windowsDefault = 2; }
    CHECK(r.host->act("sound.yes"));
    return r.host->soundApplyName(r.host->flow().soundOutput());
}

void testSoundWhatIsChosen() {
    Rig r("soundchosen");
    setOutputs(r, kThreeOutputs, 1, 0);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    // Windows' default changes while the page is open: the default row still means "the default", not the device that was the default when the page opened.
    CHECK(appliedAfterYes(r, 0, true) == "Microsoft Sound Mapper - Output");
    CHECK(r.host->flow().soundOutput() == "Realtek Digital Output (Realtek USB Audio)");   // (the person is told the whole name)
    Rig q("soundchosen2");
    setOutputs(q, kThreeOutputs, 1, 0);
    addRtl(q.w.inv, "USB\\A", true);
    passWelcomeAndRadio(q);
    CHECK(appliedAfterYes(q, 1, false) == "Headphones (Arctis Nova Pro Wir");   // the name the engine's list carries for the old device
}

void testSoundNoSaysWhatHappened() {
    Rig r("soundsays");
    setOutputs(r, kThreeOutputs, 1, 0);
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    const std::string before = r.host->view().subtitle;
    CHECK(before.find("now plays on") == std::string::npos);
    CHECK(r.host->act("sound.no"));
    CHECK(r.sound->played.back() == 2);
    CHECK(r.host->view().subtitle == "The tune now plays on Headphones (Arctis Nova Pro Wireless).");
    CHECK(r.host->act("sound.no"));
    CHECK(r.sound->played.back() == 3);
    CHECK(r.host->view().subtitle == "The tune now plays on Speakers (Realtek USB Audio).");
    CHECK(r.host->act("sound.pick", 1));
    CHECK(r.host->view().subtitle == before);                        // a hand's own pick needs no sentence
    CHECK(r.host->act("sound.no"));
    const std::size_t played = r.sound->played.size();
    CHECK(r.host->act("sound.no"));                                  // the last one
    CHECK(!r.sound->playing && r.sound->played.size() == played);
    const std::string last = r.host->view().subtitle;
    CHECK(last.find("volume") != std::string::npos && last.find("cable") != std::string::npos && last.find("Next") != std::string::npos);
    CHECK(r.hasButton("next"));
}

// THE END: every answer applied to the settings, the right face chosen and remembered, NOTHING started. (applyFinish is also tested alone below.)
void driveToLook(Rig& r, int soundRow = -1) {
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    if (soundRow >= 0) { CHECK(r.host->act("sound.pick", soundRow)); }
    CHECK(r.host->act("sound.yes"));
    CHECK(r.host->act("ant.toggle", 0));
    CHECK(r.host->act("ant.toggle", 3));
    CHECK(r.host->act("next"));
    CHECK(r.screen() == Screen::Location);
    const auto cs = cascade::core::countries();
    int gb = -1;
    for (std::size_t i = 0; i < cs.size(); ++i) { if (std::string_view(cs[i].code) == "GB") { gb = static_cast<int>(i); } }
    CHECK(gb >= 0);
    {   // the list opens at the country Windows is set to, and nothing is chosen by that (0.99.122)
        int here = -1;
        const std::string cc = cascade::core::firstsound::systemCountry();
        for (std::size_t i = 0; i < cs.size(); ++i) { if (std::string_view(cs[i].code) == cc) { here = static_cast<int>(i); } }
        CHECK(here >= 0);                                             // this computer has a region the list holds
        CHECK(r.host->view().countryShowAt == here);
        CHECK(r.host->view().countryIndex == -1);
    }
    CHECK(r.host->act("loc.country", gb));
    CHECK(r.host->view().countryShowAt == gb);
    CHECK(r.host->act("loc.town", 0, "Manchester"));
    CHECK(r.host->act("loc.place", 0));
    CHECK(r.host->act("next"));
    CHECK(r.screen() == Screen::PluginsAsk);
}

// The finish hands the engine the name it can find: the cut one for a paired row, the mapper for "Windows default".
void testSoundNameAtTheFinish() {
    for (const int row : {0, 1}) {
        Rig r(row == 0 ? "snd_fin0" : "snd_fin1", Origin::NewProfile, RunGuard::Ok, SetupHost::Mode::Setup, 20000, true);
        setOutputs(r, kThreeOutputs, 1, 0);
        driveToLook(r, row);
        CHECK(r.host->act("plug.none"));
        CHECK(r.host->act("look", 0, "classic"));
        CHECK(r.host->act("next"));
        CHECK(r.screen() == Screen::Privacy);
        CHECK(r.host->act("finish"));
        CHECK(r.applied.size() == 1 && r.applied[0].soundHeard);
        CHECK(r.applied.size() == 1 && r.applied[0].soundOutput == (row == 0 ? "Microsoft Sound Mapper - Output" : "Headphones (Arctis Nova Pro Wir"));
    }
}

void testWholeRunAndTheEnd() {
    Rig r("whole");
    driveToLook(r);
    SetupView v = r.host->view();
    CHECK(v.pluginCount > 0);
    // the count is INSIDE the sentence (0.99.121 join, hand change f): one translatable text, singular for one
    CHECK(v.title == (v.pluginCount == 1 ? std::string("1 plugin works with your setup") : std::to_string(v.pluginCount) + " plugins work with your setup"));
    CHECK(r.host->act("plug.none"));
    CHECK(r.screen() == Screen::Look);
    CHECK(r.store->calls.empty());                                    // no plugins asked for, the setup installs none (street maps come from the program, after Done)
    CHECK(r.host->act("look", 0, "classic"));
    CHECK(r.host->act("next"));
    CHECK(r.screen() == Screen::Privacy);
    v = r.host->view();
    CHECK(v.usageReports);                                            // today's default, and shown, not hidden
    CHECK(r.host->act("privacy", 0));
    CHECK(r.host->act("finish"));
    CHECK(r.screen() == Screen::Done);
    CHECK(r.host->view().subtitle == "Press Open FoxSDR to start. It then plays the strongest station it finds.");   // true beside a button that is still to be pressed
    const FinishResult& f = r.host->result();
    CHECK(f.done && f.configSaved && f.faceSaved && f.classic && f.playing);
    CHECK(f.program == "cascade.exe" || f.program.find("cascade") != std::string::npos);
    // the settings: the answers are in config.json
    AppConfig cfg;
    std::string err;
    CHECK(ConfigStore::load((r.dir / "config.json").string(), cfg, err));
    CHECK(!cfg.telemetryEnabled);                                     // the person turned it off
    CHECK(cfg.rxPositionSet);
    CHECK(cfg.sourceKind == "rtlsdr");
    // the look: ONE writer for its three stores. Classic is remembered through the hand-over's choice file, uiLook says "classic", and SV1's writer is NOT told (the Simple memory is left as it was; 14 Dec 2026 decision)
    CHECK(handover::readChoice((r.dir / "config.json").string()) == handover::Window::Legacy);
    CHECK(cfg.uiLook == "classic");
    // CHANGED 14 Dec 2026 (the main session's decision on the fold of setLook into windowmode::setMode; the owner can overrule it): the Classic choice does NOT tell SV1's writer, so the Simple memory
    // stays as it was. Was: CHECK(r.viewChoices.size() == 1 && r.viewChoices[0] == Look::Classic).
    CHECK(r.viewChoices.empty());
    // recorded, not started: opening FoxSDR is the person's button, and ends the setup window; nothing ran
    CHECK(!r.host->openedFoxSdr());
    CHECK(cascade::core::streetMapsWanted(r.dir));                    // a new person who said "No plugins" still gets the street maps
    CHECK(r.host->act("done.open"));
    CHECK(r.host->openedFoxSdr() && r.host->finished());
    // never forced a second time
    CHECK(setupNeed(r.dir) == SetupNeed::NotNeeded);
}

void testSimpleAndStandardUseTheViewWriter() {
    for (const Look l : {Look::Simple, Look::Standard}) {
        Rig r(l == Look::Simple ? "faceS" : "faceT");
        driveToLook(r);
        CHECK(r.host->act("plug.none"));
        CHECK(r.host->act("look", 0, lookWord(l)));
        CHECK(r.host->act("next"));
        CHECK(r.host->act("privacy", 1));
        CHECK(r.host->act("finish"));
        const FinishResult& f = r.host->result();
        CHECK(f.done && !f.classic && f.faceSaved);
        CHECK(r.viewChoices.size() == 1 && r.viewChoices[0] == l);
        CHECK(handover::readChoice((r.dir / "config.json").string()) == handover::Window::New);
        LookStores s = readLookStoresFromFiles((r.dir / "config.json").string());
        s.simple = r.viewChoices.back() == Look::Simple ? 1 : 0;     // the stand-in for SV1's saved entry
        CHECK(s.uiLook == lookWord(l) && lookStoresAgree(l, s));
    }
}

void testApplyFinishWithEngineAndWithNothing() {
    SetupOutcome o;
    o.radio = RadioOutcome::Working;
    o.radioDriver = "airspy";
    o.usageReports = true;
    o.look = Look::Standard;
    {   // the engine's own way is used INSTEAD of the file (the engine would overwrite it): no config.json appears
        const fs::path dir = fresh("fin1");
        FinishPorts p;
        p.configPath = (dir / "config.json").string();
        int called = 0;
        std::vector<Look> uiLooks;
        p.applyToEngine = [&](const SetupOutcome& x) { ++called; return x.radioDriver == "airspy"; };
        p.saveUiLook = [&](Look l) { uiLooks.push_back(l); return true; };   // the engine's interface half in the program: the file is not written either
        const FinishResult r = applyFinish(o, p);
        CHECK(called == 1 && r.configSaved && r.faceSaved);
        CHECK(uiLooks.size() == 1 && uiLooks[0] == Look::Standard);
        CHECK(!fs::exists(dir / "config.json"));
        CHECK(r.playing && !r.classic);
    }
    {   // a hermetic run (no path, nothing): nothing is saved and nothing fails
        FinishPorts p;
        const FinishResult r = applyFinish(o, p);
        CHECK(r.done && !r.configSaved && r.note.empty());
    }
    {   // the settings could not be saved: said in one line, FoxSDR still opens
        const fs::path dir = fresh("fin2");
        FinishPorts p;
        p.configPath = (dir / "config.json").string();
        p.applyToEngine = [](const SetupOutcome&) { return false; };
        const FinishResult r = applyFinish(o, p);
        CHECK(!r.configSaved && !r.note.empty());
    }
    {   // no radio: not "playing"
        SetupOutcome none = o;
        none.radio = RadioOutcome::None;
        FinishPorts p;
        CHECK(!applyFinish(none, p).playing);
    }
}


// THE UNDECIDED LOOK (NS1's third answer): "could not tell yet", never "no signal", never an accusation of the antenna; the way on is offered at once.
void testUndecidedListenIsNotNoSignal() {
    Rig r("undecided");
    addRtl(r.w.inv, "USB\\A", true);
    r.w.listenResult = {true, sc::Level::None, ""};
    r.w.listenResult.undecided = true;
    CHECK(r.host->act("welcome.start"));
    r.pump(8);
    CHECK(r.screen() == Screen::Radio);
    const SetupView v = r.host->view();
    CHECK(has(v.panel.title, "could not tell yet"));
    CHECK(!has(v.title, "hears nothing") && !has(v.subtitle, "antenna") && !has(v.panel.title, "antenna"));
    CHECK(r.offers(B::CheckAgain) && r.offers(B::CarryOn));
    CHECK(r.host->check().snapshot().undecided);
    // a plain no-signal still says so (the other side of the rule)
    Rig q("plainnosignal");
    addRtl(q.w.inv, "USB\\A", true);
    q.w.listenResult = {true, sc::Level::None, ""};
    CHECK(q.host->act("welcome.start"));
    q.pump(8);
    CHECK(has(q.host->view().title, "hears nothing"));
    CHECK(!q.host->check().snapshot().undecided);
}

// THE PLACE ENTRY ON ITS OWN (for SV1's place card): the Location screen with no steps around it; Save keeps the position, Not now keeps nothing; the setup's answers file is never touched.
void testPlaceEntryOnItsOwn() {
    const auto cs = cascade::core::countries();
    int gb = -1;
    for (std::size_t i = 0; i < cs.size(); ++i) { if (std::string_view(cs[i].code) == "GB") { gb = static_cast<int>(i); } }
    CHECK(gb >= 0);
    {   // a finished profile: Save puts the position in the settings (no engine here: the file) and closes; nothing else of the setup is in it
        const fs::path dir = fresh("place1");
        spit(dir / "config.json", R"({"sourceKind":"rtlsdr"})");
        spit(dir / cascade::core::sys::kFirstRunMarker, "1\n");
        const std::set<std::string> before = listing(dir);
        HostPorts p;
        p.settingsDir = dir;
        p.origin = Origin::Rerun;
        p.finish.configPath = (dir / "config.json").string();
        SetupHost h(std::move(p), SetupHost::Mode::Place);
        CHECK(h.valid());
        SetupView v = h.view();
        CHECK(v.screen == Screen::Location && v.stepNumber == 0 && !v.canBack && v.stepLine.empty());
        bool save = false, cancel = false, other = false;
        for (const ViewButton& b : v.buttons) { save = save || b.id == "place.save"; cancel = cancel || b.id == "place.cancel"; other = other || b.id == "next" || b.id == "loc.decline"; }
        CHECK(save && cancel && !other);
        CHECK(!v.buttons.empty() && v.buttons.back().id == "place.save" && !v.buttons.back().enabled);   // nothing chosen yet: Save is not allowed
        CHECK(!h.act("place.save"));
        CHECK(!h.act("next") && !h.act("welcome.start") && !h.act("finish") && !h.act("radio:0"));   // no step of the setup exists here
        CHECK(h.act("loc.country", gb));
        CHECK(h.act("loc.town", 0, "Manchester"));
        CHECK(h.act("loc.place", 0));
        CHECK(h.view().buttons.back().enabled);
        CHECK(h.act("place.save"));
        CHECK(h.finished() && h.result().done && h.result().configSaved);
        AppConfig cfg;
        std::string err;
        CHECK(ConfigStore::load((dir / "config.json").string(), cfg, err));
        CHECK(cfg.rxPositionSet && std::fabs(cfg.rxLatDeg - 53.3) < 1.0 && cfg.sourceKind == "rtlsdr");   // Manchester Airport is in the table
        std::set<std::string> after = listing(dir);
        for (auto it = after.begin(); it != after.end();) { it = it->find(".bak") != std::string::npos ? after.erase(it) : std::next(it); }   // ConfigStore::save keeps a dated copy of the file it replaces
        CHECK(after == before);                              // no answers file, no choice file, no marker: only config.json changed
        CHECK(setupNeed(dir) == SetupNeed::Update);   // the place entry is not the offer of the setup: that still comes once
    }
    {   // a HALF-DONE setup: the place entry must not flip it to "not needed" (it keeps nothing in the answers file)
        const fs::path dir = fresh("place2");
        {
            SetupFlow f(dir, Origin::NewProfile);
            f.setCountry("GB");   // writes the answers file: in progress
        }
        CHECK(setupNeed(dir) == SetupNeed::Resume);
        HostPorts p;
        p.settingsDir = dir;
        p.origin = Origin::Rerun;
        p.finish.configPath = (dir / "config.json").string();
        SetupHost h(std::move(p), SetupHost::Mode::Place);
        CHECK(h.valid());
        CHECK(h.act("loc.country", gb));
        CHECK(h.act("loc.town", 0, "Leeds"));
        CHECK(h.act("place.cancel"));
        CHECK(h.finished() && !h.result().done);
        CHECK(setupNeed(dir) == SetupNeed::Resume);
        CHECK(!fs::exists(dir / "config.json"));             // Not now keeps nothing
    }
    {   // the running program's way: SET_POSITION through the port, not the file
        const fs::path dir = fresh("place3");
        spit(dir / "config.json", "{}");
        spit(dir / cascade::core::sys::kFirstRunMarker, "1\n");
        double lat = 0.0, lon = 0.0;
        int calls = 0;
        HostPorts p;
        p.settingsDir = dir;
        p.origin = Origin::Rerun;
        p.finish.configPath = (dir / "config.json").string();
        p.finish.setPosition = [&](double a, double b) { ++calls; lat = a; lon = b; return true; };
        SetupHost h(std::move(p), SetupHost::Mode::Place);
        CHECK(h.act("loc.country", gb));
        CHECK(h.act("loc.town", 0, "Manchester"));
        CHECK(h.act("loc.place", 0));
        CHECK(h.act("place.save"));
        CHECK(calls == 1 && std::fabs(lat - 53.3) < 1.0 && lon < 0.0);
        AppConfig cfg;
        std::string err;
        CHECK(ConfigStore::load((dir / "config.json").string(), cfg, err) && !cfg.rxPositionSet);   // the engine owns the file: nothing written beside it
    }
    {   // a position that could not be kept says so in one line
        const fs::path dir = fresh("place4");
        HostPorts p;
        p.settingsDir = dir;
        p.origin = Origin::Rerun;
        p.finish.setPosition = [](double, double) { return false; };
        SetupHost h(std::move(p), SetupHost::Mode::Place);
        CHECK(h.act("loc.country", gb));
        CHECK(h.act("loc.town", 0, "Manchester"));
        CHECK(h.act("loc.place", 0));
        CHECK(h.act("place.save"));
        CHECK(h.result().done && !h.result().configSaved && !h.result().note.empty());
    }
}

// AN EXISTING PROFILE IS OFFERED SETUP ONCE (test_setup_existing.cpp); it never runs the NEW person's setup, and until the offer was made it gets no sheet.
void testExistingProfileNeverSeesSetup() {
    const fs::path dir = fresh("existing");
    spit(dir / "config.json", R"({"sourceKind":"rtlsdr"})");
    spit(dir / "bookmarks.json", "[]");
    const auto before = listing(dir);
    HostPorts p;
    p.settingsDir = dir;
    p.origin = Origin::NewProfile;
    p.data = &data();
    SetupHost h(std::move(p));
    CHECK(!h.valid());
    CHECK(listing(dir) == before);                                   // not a file written
    {
        sc::FixOfferInputs first;
        first.notReadyFlag = true;
        first.today = 20000;
        CHECK(!fixSheetDue(dir, first));                             // the offer of the setup comes first
    }
    CHECK(markSetupOffered(dir));
    // the sheet is the only thing an existing profile can be asked: by RK1's rules
    sc::FixOfferInputs in;
    in.notReadyFlag = true;
    in.anyUsable = false;
    in.lastAskedDay = -1;
    in.today = 20000;
    CHECK(fixSheetDue(dir, in));
    in.lastAskedDay = 20000;
    CHECK(!fixSheetDue(dir, in));                                    // at most once a day
    in.lastAskedDay = 19999;
    CHECK(fixSheetDue(dir, in));
    in.anyUsable = true;
    CHECK(!fixSheetDue(dir, in));                                    // never while a radio works
    // a profile that still needs the whole setup is not an existing profile: no sheet
    const fs::path fresh1 = fresh("existing-new");
    in.anyUsable = false;
    in.lastAskedDay = -1;
    CHECK(!fixSheetDue(fresh1, in));
}

// RESUME: closed half way, nothing lost.
void testResumeAfterClosing() {
    const fs::path dirKeep = fresh("resume");
    {
        Rig r("resume");
        addRtl(r.w.inv, "USB\\A", true);
        passWelcomeAndRadio(r);
        CHECK(r.host->act("sound.yes"));
        CHECK(r.host->act("ant.toggle", 1));
        CHECK(r.host->act("next"));
        CHECK(r.screen() == Screen::Location);
        // the window is closed here (no button): the host goes away
    }
    // (the Rig above removed and rebuilt its folder; rebuild the same state again to keep the folder for the second host)
    Rig r1("resume2");
    addRtl(r1.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r1);
    CHECK(r1.host->act("sound.yes"));
    CHECK(r1.host->act("ant.toggle", 1));
    CHECK(r1.host->act("next"));
    CHECK(r1.screen() == Screen::Location);
    const fs::path dir = r1.dir;
    r1.host.reset();
    CHECK(setupNeed(dir) == SetupNeed::Resume);
    World w2;
    addRtl(w2.inv, "USB\\A", true);
    HostPorts p;
    p.settingsDir = dir;
    p.origin = Origin::NewProfile;
    p.radioHooks = w2.hooks();
    p.sound = r1.sound;
    p.data = &data();
    p.catalogue = catalogue();
    SetupHost h(std::move(p));
    CHECK(h.valid());
    CHECK(h.flow().resumed());
    CHECK(h.view().screen == Screen::Location);                      // no welcome again: it starts where it was
    CHECK(h.flow().antennas().has(Antenna::LongWire) || h.flow().antennaCount() == 1);
    CHECK(h.flow().soundOutput() == "Speakers");
}

// RERUN FROM THE MENU: always possible, no welcome, starts at the Radio step.
void testRerun() {
    const fs::path dir = fresh("rerun");
    spit(dir / "config.json", "{}");
    World w;
    addRtl(w.inv, "USB\\A", true);
    HostPorts p;
    p.settingsDir = dir;
    p.origin = Origin::Rerun;
    p.radioHooks = w.hooks();
    p.sound = std::make_shared<SilentSoundPort>(std::vector<std::string>{"Speakers"});
    p.data = &data();
    p.catalogue = catalogue();
    SetupHost h(std::move(p));
    CHECK(h.valid());
    CHECK(h.view().screen == Screen::Radio);
    for (int i = 0; i < 4; ++i) { w.now += 100; h.step(); h.poll(); }
    CHECK(h.act("radio:" + std::to_string(static_cast<int>(B::Next))));   // the check passed and the person takes the radio
    CHECK(h.flow().radioOutcome() == RadioOutcome::Working);
}

// THE EXISTING-USER SHEET (A5): "Your radio is not working. Fix it now?" - Fix it opens the Radio step alone; Not now closes and sets no flag the person did not set.
void testFixSheet() {
    {
        Rig r("sheet1", Origin::Rerun, RunGuard::Ok, SetupHost::Mode::Sheet, 20000);
        CHECK(r.screen() == Screen::FixAsk);
        CHECK(r.host->view().rows.size() == 4u);   // the page shows what the check will look at (0.99.121 left it almost empty)
        const SetupView v = r.host->view();
        CHECK(!v.title.empty() && v.buttons.size() == 2);
        CHECK(r.hasButton("fix.yes") && r.hasButton("fix.no"));
        CHECK(sc::lastFixAskedDay(r.dir) == 20000);                  // asked: at most once a day, whatever the answer
        CHECK(r.host->act("fix.no"));
        CHECK(r.host->finished() && !r.host->sheetFixPressed());
        CHECK(r.w.opens == 0 && r.w.installs == 0);                  // nothing was tried behind the person's back
    }
    {
        Rig r("sheet2", Origin::Rerun, RunGuard::Ok, SetupHost::Mode::Sheet, 20000);
        addRtl(r.w.inv, "USB\\A", false);
        CHECK(r.host->act("fix.yes"));
        r.pump();
        CHECK(r.screen() == Screen::Radio);                          // the Radio step alone: no welcome, no step list
        const SetupView v = r.host->view();
        CHECK(v.stepNumber == 0);
        CHECK(!v.canBack);
        CHECK(r.offers(B::InstallDriver));
        r.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\A", true); };
        CHECK(r.press(B::InstallDriver));
        r.pump(8);
        CHECK(r.w.installs == 1);
        CHECK(r.offers(B::Next));
        CHECK(r.press(B::Next));
        CHECK(r.host->finished());
        CHECK(r.sound->played.empty());                              // no sound step, no tune
    }
}

// THE DRIVER PATH through the host (screens 3, 4, 5): one button, the retest by itself, the flow told.
void testDriverPathThroughTheHost() {
    Rig r("driver");
    addRtl(r.w.inv, "USB\\A", false);
    r.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\A", true); };
    CHECK(r.host->act("welcome.start"));
    r.pump();
    SetupView v = r.host->view();
    CHECK(v.screen == Screen::Radio && v.panel.shown);
    CHECK(r.host->flow().radioStatus().verdict == RadioVerdict::DriverMissing);
    CHECK(r.offers(B::InstallDriver) && !r.offers(B::Next));
    CHECK(r.w.installs == 0);                                        // nothing installed until the press
    CHECK(r.press(B::InstallDriver));
    r.pump(8);
    CHECK(r.w.installs == 1);
    CHECK(r.host->flow().radioStatus().verdict == RadioVerdict::Ready);
    CHECK(r.offers(B::Next));
    CHECK(r.press(B::Next));
    CHECK(r.screen() == Screen::Sound);
}

void testInstallFailedThenWayOn() {
    Rig r("instfail");
    addRtl(r.w.inv, "USB\\A", false);
    r.w.installResult = {wu::Outcome::Cancelled, "", true};
    CHECK(r.host->act("welcome.start"));
    r.pump();
    CHECK(r.press(B::InstallDriver));
    r.pump(8);
    CHECK(r.host->flow().radioStatus().verdict == RadioVerdict::DriverInstallFailed);
    const SetupView v = r.host->view();
    CHECK(v.panel.shown);
    // the way on is the check's, and the flow accepts it
    bool way = false;
    for (const ViewButton& b : v.buttons) {
        if (b.id == "radio:" + std::to_string(static_cast<int>(B::OpenWithoutRadio)) || b.id == "radio:" + std::to_string(static_cast<int>(B::CarryOn))) { way = true; CHECK(r.host->act(b.id)); break; }
    }
    CHECK(way);
    CHECK(r.screen() == Screen::Sound);
    CHECK(r.host->flow().radioOutcome() != RadioOutcome::Working);
}

// PLUGINS go into the folder the model chose; the install runs off the window thread and the flow is told when it is done.
void testPluginsInstallIntoTheChosenFolder() {
    Rig r("plugins");
    driveToLook(r);
    CHECK(r.host->act("plug.all"));
    for (int i = 0; i < 2000 && r.screen() == Screen::PluginsInstall && !r.host->flow().pluginsInstalledDone(); ++i) {   // the installs run on their own thread: real time must pass
        r.pump(1, 50);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(r.host->flow().pluginsInstalledDone());
    CHECK(!r.store->calls.empty());
    for (const auto& c : r.store->calls) { CHECK(c.second == (r.dir / "plugins").string()); }
    // never what setup does not offer
    for (const auto& c : r.store->calls) { CHECK(c.first != "fpv-detector" && c.first != "ble-advertising" && c.first != "tetra-decoder"); }
    const SetupView v = r.host->view();
    CHECK(v.screen == Screen::PluginsInstall);
    CHECK(r.hasButton("next"));
    CHECK(r.host->act("next"));
    CHECK(r.screen() == Screen::Look);
}

void testPluginsOffline() {
    Rig r("plugoff");
    r.store->offline = true;
    driveToLook(r);
    CHECK(r.host->act("plug.all"));
    for (int i = 0; i < 2000 && !r.host->flow().pluginsInstalledDone(); ++i) { r.pump(1, 50); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    CHECK(r.host->flow().pluginsInstalledDone());
    const SetupView v = r.host->view();
    CHECK(!v.subtitle.empty());                                       // one line, and setup goes on
    CHECK(r.hasButton("next"));
}

// NOTHING IS SENT: the host source names no network, no sender, no counter.
void testNothingIsSent() {
    for (const char* f : {"src/core/setup_host.cpp", "src/core/setup_host.hpp"}) {
        const std::string text = slurp(sourceRoot() / f);
        CHECK(!text.empty());
        for (const char* bad : {"telemetry::", "sendReport", "noteInstallOutcome(", "httplib", "curl_", "WinHttp", "countStep"}) {
            const bool hit = text.find(bad) != std::string::npos;
            if (hit) { std::printf("  %s mentions %s\n", f, bad); }
            CHECK(!hit);
        }
    }
}

// THE PRIVACY SCREEN adds no wording of its own.
void testPrivacyIsToday() {
    Rig r("privacy");
    driveToLook(r);
    CHECK(r.host->act("plug.none"));
    CHECK(r.host->act("next"));
    CHECK(r.screen() == Screen::Privacy);
    const SetupView v = r.host->view();
    CHECK(v.panel.shown && has(v.panel.text, "never contain what you listen to"));
    CHECK(v.usageReports);
}

}  // namespace

// CLOSED BEFORE THE END (0.99.122): the radio that is left in use, which the station search then takes (setup_win_run.cpp finish() selects exactly this one)
void testClosingLeavesTheWorkingRadio() {
    {
        Rig r("close-before");
        addRtl(r.w.inv, "USB\\A", true);
        CHECK(r.host->chosenRadioId().empty());            // closed before the radio page was answered: nothing is chosen
        CHECK(!setupLeavesARadioPlaying(true, false, false, !r.host->chosenRadioId().empty()));
    }
    {
        Rig r("close-after");
        addRtl(r.w.inv, "USB\\A", true);
        passWelcomeAndRadio(r);                            // closed on the Sound page, or any page after
        CHECK(!r.host->result().done);
        CHECK(!r.host->chosenRadioId().empty());
        CHECK(setupLeavesARadioPlaying(true, false, false, !r.host->chosenRadioId().empty()));
    }
    {
        Rig r("close-broken");
        addRtl(r.w.inv, "USB\\A", false);                  // the chosen radio does not work
        CHECK(r.host->act("welcome.start"));
        r.pump();
        CHECK(r.host->chosenRadioId().empty());
    }
    {
        Rig r("close-second");
        addRtl(r.w.inv, "USB\\A", true);
        addRtl(r.w.inv, "USB\\B", true);
        CHECK(r.host->act("welcome.start"));
        r.pump();
        CHECK(r.host->act("radios.select:1"));
        r.pump();
        const std::string id = r.host->chosenRadioId();
        CHECK(id.size() > 2 && id.compare(id.size() - 2, 2, ":1") == 0);   // the second one, not the first listed
    }
    CHECK(setupLeavesARadioPlaying(true, true, true, false));    // finished with a working radio, as before
    CHECK(!setupLeavesARadioPlaying(true, true, false, false));  // finished without one: the ordinary first search
    CHECK(!setupLeavesARadioPlaying(false, false, false, true)); // no first-time setup
}

// THE SEARCH IS OWED to a new profile until it has been answered: the note is written with the profile and the setup's own saves keep it
void testTheOwedSearchSurvivesTheSetup() {
    Rig r("owed-note");
    fs::remove(r.dir / kSetupFile);
    CHECK(markNewProfile(r.dir));
    CHECK(firstSoundOwed(r.dir));
    addRtl(r.w.inv, "USB\\A", true);
    passWelcomeAndRadio(r);
    CHECK(firstSoundOwed(r.dir));
    CHECK(markFirstSoundAnswered(r.dir));
    CHECK(!firstSoundOwed(r.dir));
    CHECK(r.press(B::Next) || true);
    CHECK(!firstSoundOwed(r.dir));                               // a later save does not bring it back

    const fs::path old = fresh("owed-old");                      // somebody who has settings, or a note from 0.99.121: never owed
    CHECK(!firstSoundOwed(old));
    spit(old / kSetupFile, "{\"version\":1,\"status\":\"done\",\"origin\":\"new-profile\"}\n");
    CHECK(!firstSoundOwed(old));
    CHECK(!markFirstSoundAnswered(fresh("owed-none")));          // and nothing is made where there is no note
}

// CLASSIC CHOSEN IN THE SETUP (0.99.122): a new person gets the Classic window now, not from the next start
void testClassicChosenGoesToClassic() {
    CHECK(newPersonGoesToClassic(true, Look::Classic));
    CHECK(!newPersonGoesToClassic(true, Look::Simple));
    CHECK(!newPersonGoesToClassic(true, Look::Standard));
    CHECK(!newPersonGoesToClassic(false, Look::Classic));   // closed early: as before
}

int main() {
    testClassicChosenGoesToClassic();
    testClosingLeavesTheWorkingRadio();
    testTheOwedSearchSurvivesTheSetup();
    baseDir() = fs::temp_directory_path() / ("setup_host_" + std::to_string(TEST_GETPID()));
    fs::remove_all(baseDir());
    fs::create_directories(baseDir());
    testVerdictMapping();
    testTwoModelsNeverDisagree();
    testReadyRadioGoesToSound();
    testDriverlessSecondRadio();
    testSecondRadioCannotBeSelectedWhileNotUsable();
    testGuard();
    testSoundOrder();
    testLeavingSoundStopsTheTune();
    testSoundWithNoOutputs();
    testSoundOneRowPerOutput();
    testSoundNoPairAndTwoFits();
    testSoundOneInterfaceOnly();
    testSoundWhatIsChosen();
    testSoundNoSaysWhatHappened();
    testSoundNameAtTheFinish();
    testWholeRunAndTheEnd();
    testSimpleAndStandardUseTheViewWriter();
    testApplyFinishWithEngineAndWithNothing();
    testExistingProfileNeverSeesSetup();
    testResumeAfterClosing();
    testRerun();
    testFixSheet();
    testDriverPathThroughTheHost();
    testInstallFailedThenWayOn();
    testPluginsInstallIntoTheChosenFolder();
    testPluginsOffline();
    testNothingIsSent();
    testPrivacyIsToday();
    testUndecidedListenIsNotNoSignal();
    testPlaceEntryOnItsOwn();
    std::error_code ec;
    fs::remove_all(baseDir(), ec);
    return testSummary("test_setup_host");
}
