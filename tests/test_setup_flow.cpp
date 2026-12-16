// Tests for core/setup_flow.hpp: the first-run setup as a state machine (steps, no skip, the radio step's ways on, resume, existing profiles, who setup runs as, the answers).
// Scratch folders only (PID in the name). No radio, no network, no window, no sound: every outside thing is a stand-in object.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <set>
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
#include "core/setup_flow.hpp"
#include "core/street_maps.hpp"
#include "core/sys_first_run.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using nlohmann::json;
using namespace cascade::core;
using namespace cascade::core::setup;

namespace {

fs::path g_base;
fs::path root() { return fs::path(CASCADE_SOURCE_ROOT); }
std::string slurp(const fs::path& p) { std::ifstream f(p, std::ios::binary); return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()); }
void spit(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream f(p, std::ios::binary | std::ios::trunc); f << s; }
std::set<std::string> listing(const fs::path& dir) {
    std::set<std::string> out;
    std::error_code ec;
    if (!fs::exists(dir, ec)) { return out; }
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) { out.insert(fs::relative(it->path(), dir).generic_string()); }
    return out;
}
fs::path fresh(const char* name) { const fs::path p = g_base / name / "foxsdr"; fs::remove_all(g_base / name); return p; }

// ---- stand-ins ---------------------------------------------------------------------------------------------------------------------------------------------------
class FakeRadio : public RadioCheckPort {
public:
    std::vector<RadioStatus> checks, installs;
    int checkCalls = 0, installCalls = 0;
    RadioStatus check() override { ++checkCalls; return checks.empty() ? RadioStatus{} : checks[std::min<std::size_t>(static_cast<std::size_t>(checkCalls) - 1, checks.size() - 1)]; }
    RadioStatus installDriver() override { ++installCalls; return installs.empty() ? RadioStatus{} : installs[std::min<std::size_t>(static_cast<std::size_t>(installCalls) - 1, installs.size() - 1)]; }
};
RadioStatus status(RadioVerdict v) {
    RadioStatus s;
    s.verdict = v;
    if (v == RadioVerdict::Ready || v == RadioVerdict::NoSignal) {
        RadioCandidate c;
        c.id = "rtl-0";
        c.name = "RTL-SDR";
        c.driver = "rtlsdr";
        c.usable = true;
        c.profile = radioProfileForDriver("rtlsdr");
        s.radios.push_back(c);
        s.selectedId = c.id;
    }
    return s;
}

class FakeIdentity : public IdentityPort {
public:
    Identity proc, desk;
    Identity processIdentity() override { return proc; }
    Identity desktopOwner() override { return desk; }
};

class FakeInstaller : public PluginInstallPort {
public:
    bool offline = false;
    std::vector<std::pair<std::string, std::string>> calls;
    InstallResult install(const PluginCatalogEntry& e, const std::string& dir) override {
        calls.emplace_back(e.id, dir);
        InstallResult r;
        if (offline) { r.offline = true; return r; }
        r.ok = true;
        return r;
    }
};

SetupData& data() {
    static SetupData d;
    static bool loaded = false;
    if (!loaded) { std::string err; CHECK(d.loadDir((root() / "resources" / "setup").string(), err)); loaded = true; }
    return d;
}
std::vector<PluginCatalogEntry> catalogue() {
    std::vector<PluginCatalogEntry> out;
    const json j = json::parse(slurp(root() / "tests" / "fixtures" / "setup_catalogue_20261208.json"));
    for (const json& pj : j["plugins"]) {
        PluginCatalogEntry e;
        e.id = pj["id"].get<std::string>();
        e.name = pj["name"].get<std::string>();
        e.summary = pj["summary"].get<std::string>();
        e.category = pj["category"].get<std::string>();
        e.experimental = pj["experimental"].get<bool>();
        if (pj.contains("legalNotice")) { e.legalNotice = pj["legalNotice"].get<std::string>(); }
        out.push_back(e);
    }
    return out;
}

// Drives a flow through the radio step to Sound with a working radio.
void passRadio(SetupFlow& f, FakeRadio& radio) {
    radio.checks = {status(RadioVerdict::Ready)};
    f.runRadioCheck(radio);
    CHECK(f.next());
}
void passSound(SetupFlow& f) {
    f.setSoundOutputs({"Speakers", "Headphones", "Monitor"});
    CHECK(f.soundYes());
    CHECK(f.next());
}
void passAntennas(SetupFlow& f) { f.toggleAntenna(Antenna::TelescopicRods); f.toggleAntenna(Antenna::LongWire); CHECK(f.next()); }
void passLocation(SetupFlow& f) { CHECK(f.setCountry("GB")); f.setTown("Manchester"); CHECK(f.next()); }

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
void testStepsAndBack() {
    const fs::path dir = fresh("steps");
    SetupFlow f(dir, Origin::NewProfile);
    FakeRadio radio;
    CHECK(f.step() == Step::Radio && f.stepNumber() == 1 && kStepCount == 7);
    CHECK(!f.canNext() && !f.next());                              // nothing answered: no Next
    CHECK(!f.back());                                              // nothing before the first step
    passRadio(f, radio);
    CHECK(f.step() == Step::Sound && !f.canNext());
    passSound(f);
    CHECK(f.step() == Step::Antennas && !f.canNext() && !f.next());
    f.toggleAntenna(Antenna::BoxWhip);
    CHECK(f.canNext() && f.next() && f.step() == Step::Location);
    CHECK(!f.canNext() && !f.next());
    // BACK never loses an answer
    CHECK(f.back() && f.step() == Step::Antennas && f.antennas().has(Antenna::BoxWhip));
    CHECK(f.back() && f.step() == Step::Sound && f.soundHeard() && f.soundOutput() == "Speakers");
    CHECK(f.back() && f.step() == Step::Radio && f.radioOutcome() == RadioOutcome::Working);
    CHECK(f.next() && f.next() && f.next() && f.step() == Step::Location);   // everything answered: Next is allowed again, with no new answer
    passLocation(f);
    CHECK(f.step() == Step::Plugins && !f.canNext());
    f.setPluginData(&data(), catalogue());
    CHECK(f.chooseNoPlugins() && f.canNext() && f.next() && f.step() == Step::Look);
    CHECK(f.canNext() && f.look() == Look::Simple);                // the pre-selected look is an answer
    f.chooseLook(Look::Classic);
    CHECK(f.next() && f.step() == Step::Privacy && !f.canNext() && !f.finish());
    f.choosePrivacy(true);
    CHECK(f.canNext() && f.finish() && f.finished() && f.step() == Step::Done);
    CHECK(!f.next() && !f.back() && !f.canNext());                 // nothing after Done
    CHECK(fs::exists(dir / sys::kFirstRunMarker));                      // the old marker is written too: every older reader sees "done"
}

void testNoStepCanBeSkippedAndWaysOn() {
    struct Case { RadioVerdict v; int firstWayAfter; RadioWay way; bool again; };
    // After how many completed checks the way on appears, and which. Ready: Next at once. NoSignal: carry on at once (not a driver fault). NoRadio: after one check.
    // NeedsMakerSoftware, Busy, OpenFailed: after two in a row (the first may be the software still installing). DriverMissing: never by checking: only after the install was tried and failed.
    const Case cases[] = {
        {RadioVerdict::Ready, 1, RadioWay::Next, false},
        {RadioVerdict::NoSignal, 1, RadioWay::CarryOnAnyway, false},
        {RadioVerdict::NoRadio, 1, RadioWay::WithoutRadio, false},
        {RadioVerdict::NeedsMakerSoftware, 2, RadioWay::WithoutRadio, true},
        {RadioVerdict::Busy, 2, RadioWay::WithoutRadio, true},
        {RadioVerdict::OpenFailed, 2, RadioWay::WithoutRadio, true},
    };
    for (const Case& c : cases) {
        const fs::path dir = fresh("ways");
        SetupFlow f(dir, Origin::NewProfile);
        FakeRadio radio;
        radio.checks = {status(c.v)};
        CHECK(f.radioWay() == RadioWay::None && !f.canNext() && !f.next());                 // before ANY check there is no way on at all
        CHECK(!f.takeWayOn(RadioWay::WithoutRadio) && !f.takeWayOn(RadioWay::CarryOnAnyway) && f.step() == Step::Radio);
        for (int n = 1; n < c.firstWayAfter; ++n) {
            f.runRadioCheck(radio);
            CHECK(f.radioWay() == RadioWay::None);                                           // really tried once, not yet enough
            CHECK(!f.takeWayOn(RadioWay::WithoutRadio) && f.step() == Step::Radio);
        }
        f.runRadioCheck(radio);
        CHECK(f.radioWay() == c.way);
        if (c.way == RadioWay::Next) {
            CHECK(f.canNext() && !f.takeWayOn(RadioWay::WithoutRadio) && f.next() && f.step() == Step::Sound && f.radioOutcome() == RadioOutcome::Working);
        } else {
            CHECK(!f.next() && !f.canNext());                                                // Next never moves on a failed radio
            const RadioWay other = c.way == RadioWay::CarryOnAnyway ? RadioWay::WithoutRadio : RadioWay::CarryOnAnyway;
            CHECK(!f.takeWayOn(other) && f.step() == Step::Radio);                           // only the way on that is OFFERED can be taken
            CHECK(f.takeWayOn(c.way) && f.step() == Step::Sound);
            CHECK(f.radioOutcome() == (c.way == RadioWay::CarryOnAnyway ? RadioOutcome::WorkingNoSignal : RadioOutcome::None));
            CHECK(f.outcome().askAboutRadioAtEveryStart == c.again);
        }
    }
    {   // a good check in between resets the count of failures in a row
        SetupFlow f(fresh("ways2"), Origin::NewProfile);
        FakeRadio radio;
        radio.checks = {status(RadioVerdict::Busy), status(RadioVerdict::Ready), status(RadioVerdict::Busy)};
        f.runRadioCheck(radio);
        f.runRadioCheck(radio);
        f.runRadioCheck(radio);
        CHECK(f.radioWay() == RadioWay::None && f.failedChecksInARow() == 1);
    }
}

void testDriverPath() {
    SetupFlow f(fresh("driver"), Origin::NewProfile);
    FakeRadio radio;
    radio.checks = {status(RadioVerdict::DriverMissing)};
    radio.installs = {status(RadioVerdict::DriverInstallFailed), status(RadioVerdict::Ready)};
    // the driver is missing: no number of checks gives a way on (no way round it) ...
    for (int i = 0; i < 6; ++i) { f.runRadioCheck(radio); CHECK(f.radioWay() == RadioWay::None); }
    CHECK(!f.takeWayOn(RadioWay::WithoutRadio));
    // ... the install is only run for a missing driver, and only when asked
    FakeRadio idle;
    idle.checks = {status(RadioVerdict::NoRadio)};
    SetupFlow g(fresh("driver2"), Origin::NewProfile);
    g.runRadioCheck(idle);
    g.runDriverInstall(idle);
    CHECK(idle.installCalls == 0);                                                          // a missing radio never gets a driver install
    FakeRadio busy;
    busy.checks = {status(RadioVerdict::Busy)};
    SetupFlow h(fresh("driver3"), Origin::NewProfile);
    h.runRadioCheck(busy);
    h.runDriverInstall(busy);
    CHECK(busy.installCalls == 0);                                                          // and a BUSY radio is never reported as a wrong driver
    // really tried and refused: "Try again" and "Open FoxSDR without a radio" appear, and FoxSDR asks again at every start
    f.runDriverInstall(radio);
    CHECK(f.driverInstallAttempts() == 1 && f.radioStatus().verdict == RadioVerdict::DriverInstallFailed && f.radioWay() == RadioWay::WithoutRadio);
    f.runDriverInstall(radio);                                                              // "Try again": this time the retest passes
    CHECK(f.driverInstallAttempts() == 2 && f.radioWay() == RadioWay::Next && f.canNext());
    CHECK(f.next() && f.radioOutcome() == RadioOutcome::Working && !f.outcome().askAboutRadioAtEveryStart);
    // the other end: refused, and the person opens FoxSDR without a radio
    SetupFlow k(fresh("driver4"), Origin::NewProfile);
    FakeRadio r2;
    r2.checks = {status(RadioVerdict::DriverMissing)};
    r2.installs = {status(RadioVerdict::DriverInstallFailed)};
    k.runRadioCheck(r2);
    k.runDriverInstall(r2);
    CHECK(k.takeWayOn(RadioWay::WithoutRadio) && k.step() == Step::Sound && k.outcome().askAboutRadioAtEveryStart && k.outcome().radio == RadioOutcome::None);
    CHECK(k.radioProfile().present == false);
}

void testSeveralRadios() {   // A3
    SetupFlow f(fresh("several"), Origin::NewProfile);
    FakeRadio radio;
    RadioStatus s = status(RadioVerdict::Ready);
    RadioCandidate second;
    second.id = "b200-0";
    second.name = "USRP B200";
    second.driver = "uhd";
    second.usable = true;
    second.profile.name = "USRP B200";
    second.profile.ranges = {{70.0e6, 6.0e9}};
    RadioCandidate broken;
    broken.id = "rsp-0";
    broken.name = "SDRplay RSP1";
    broken.driver = "sdrplay";
    broken.usable = false;
    s.radios.push_back(second);
    s.radios.push_back(broken);
    radio.checks = {s};
    f.runRadioCheck(radio);
    CHECK(f.radioWay() == RadioWay::Next);                           // a broken second radio never blocks a good one
    CHECK(f.radioProfile().name == "rtlsdr");                        // the pre-selected one
    CHECK(!f.chooseRadio("rsp-0") && !f.chooseRadio("nothing"));     // only a usable radio can be chosen
    CHECK(f.chooseRadio("b200-0") && f.radioProfile().ranges[0].hi == 6.0e9);
    CHECK(f.next() && f.outcome().radioId == "b200-0" && f.outcome().radioName == "USRP B200");
}

void testSound() {
    SetupFlow f(fresh("sound"), Origin::NewProfile);
    FakeRadio radio;
    passRadio(f, radio);
    f.setSoundOutputs({"Speakers", "Headphones", "Monitor"}, 1);     // Windows' default is the second
    CHECK(f.soundIndex() == 1 && f.soundOutput() == "Headphones" && !f.canNext());
    CHECK(f.soundNo() && f.soundIndex() == 2 && f.soundOutput() == "Monitor" && !f.canNext());   // "No": tries the next output by itself
    CHECK(f.soundNo() == false && f.soundExhausted() && f.canNext());                              // none left: not a trap
    CHECK(f.chooseSoundOutput(0) && !f.soundExhausted() && !f.canNext());                          // picking one by hand means hearing it again
    CHECK(!f.chooseSoundOutput(7) && !f.chooseSoundOutput(-1));
    CHECK(f.soundYes() && f.soundOutput() == "Speakers" && f.next());
    SetupFlow g(fresh("sound2"), Origin::NewProfile);
    FakeRadio r2;
    passRadio(g, r2);
    g.setSoundOutputs({});                                           // no sound device at all: not a trap either
    CHECK(g.soundExhausted() && g.canNext() && !g.soundYes());
    // THE OUTCOME SAYS WHETHER THE TUNE WAS HEARD (0.99.121 join): only an output the person heard the tune on is applied to the engine; one that was merely the last tried is not
    CHECK(!g.outcome().soundHeard);
}

// A NAME WITH A BYTE THAT IS NOT TEXT (0.99.121 join, test_json_dump_policy): Windows hands over sound-output names in its own code page, and one stray byte in a name made
// nlohmann's dump() THROW (type_error 316) in save(), which the setup's next press then carried out of the window. Every dump() in this tree replaces such a byte (U+FFFD).
void testAnInvalidByteInAName() {
    SetupFlow f(fresh("badbyte"), Origin::NewProfile);
    FakeRadio radio;
    passRadio(f, radio);
    const std::string bad = std::string("Speakers ") + static_cast<char>(0xE9) + "cole";   // a lone Latin-1 byte: not UTF-8
    f.setSoundOutputs({bad}, 0);
    bool threw = false;
    try { CHECK(f.soundYes()); } catch (...) { threw = true; }                             // soundYes() saves the answers
    CHECK(!threw);
    const std::string text = slurp(f.answersPath());
    CHECK(!text.empty());
    json saved;
    try { saved = json::parse(text); } catch (...) { CHECK(false); }
    CHECK(saved.value("sound", json::object()).value("output", std::string()).find("\xEF\xBF\xBD") != std::string::npos);   // the stray byte became U+FFFD; the rest of the name is kept
    CHECK(saved["sound"]["output"].get<std::string>().rfind("Speakers ", 0) == 0);
}

void testLocation() {
    SetupFlow f(fresh("loc"), Origin::NewProfile);
    FakeRadio radio;
    passRadio(f, radio);
    passSound(f);
    passAntennas(f);
    CHECK(f.step() == Step::Location && !f.canNext());
    CHECK(!f.setCountry("ZZ") && !f.setCountry("") && f.location().countryCode.empty());
    CHECK(f.setCountry("GB") && !f.canNext());                       // a country alone is not enough
    f.setTown("Manchester");
    CHECK(f.canNext());
    f.setTown("");
    CHECK(!f.canNext() && f.setPosition(53.48, -2.24) && f.canNext());   // or a typed position instead of a town
    CHECK(!f.setPosition(91.0, 0.0) && !f.setPosition(0.0, 181.0) && !f.setPosition(std::nan(""), 0.0) && !f.setPosition(0.0, std::numeric_limits<double>::infinity()));
    CHECK(f.location().latDeg == 53.48 && f.location().lonDeg == -2.24);   // a refused position changes nothing
    // places the tree ships: the airports of the country, by name; there is no town list
    const std::vector<Place> gb = placesForCountry("GB");
    CHECK(gb.size() > 50 && std::is_sorted(gb.begin(), gb.end(), [](const Place& a, const Place& b) { return a.name < b.name; }));
    CHECK(placesForCountry("ZZ").empty());
    Place near;
    CHECK(nearestPlace("GB", 53.35, -2.27, near) && near.name.find("Manchester") != std::string::npos);
    CHECK(!nearestPlace("ZZ", 0, 0, near));
    CHECK(f.pickPlace(near) && f.location().town == near.name && f.location().positionSet && f.location().latDeg == near.latDeg);
    // "I'd rather not say": nothing about the place is kept, and the person can go on
    f.declineLocation();
    CHECK(f.location().declined && f.location().countryCode.empty() && f.location().town.empty() && !f.location().positionSet && f.canNext());
    const json saved = json::parse(slurp(f.answersPath()));
    CHECK(saved["location"]["declined"] == true && saved["location"]["country"] == "" && saved["location"]["town"] == "" && saved["location"]["positionSet"] == false);
    CHECK(f.setCountry("GB") && !f.location().declined);             // typing again takes the decline back
    f.clearLocation();
    CHECK(!f.canNext());
    // The owner approved this wording on 16 Dec 2026, word for word. The old line ("never sends it anywhere") stopped being the whole truth when the
    // setup began installing street maps.
    CHECK(std::string(kLocationPrivacyDraft) == "FoxSDR keeps your position on your computer. Street maps come from OpenStreetMap, whose server sees your internet address and which area the map shows, down to about a street when you zoom right in. You can turn street maps off in Standard view, under Plugins.");
}

void testPluginsStep() {
    const fs::path dir = fresh("plug");
    SetupFlow f(dir, Origin::NewProfile);
    FakeRadio radio;
    passRadio(f, radio);
    passSound(f);
    passAntennas(f);
    passLocation(f);
    f.setPluginData(&data(), catalogue());
    CHECK(f.step() == Step::Plugins && f.pluginChoice() == PluginChoice::Unset && !f.canNext());
    CHECK(f.fit().installAllCount() > 0);
    // "Install all N" needs the installing to finish before Next; setup then goes on
    FakeInstaller port;
    CHECK(f.chooseInstallAll() && !f.canNext());
    const std::string pluginsDir = (g_base / "plug" / "user" / "plugins").string();
    const InstallReport rep = f.installChosen(port, pluginsDir);
    CHECK(rep.installed.size() == f.fit().installAllCount() && port.calls.size() == rep.installed.size() && port.calls[0].second == pluginsDir);
    for (const auto& c : port.calls) { CHECK(!f.fit().find(c.first)->experimental && f.fit().find(c.first)->group == Group::Works); }   // only the ticked Works rows
    CHECK(f.pluginsInstalledDone() && f.canNext());
    CHECK(f.outcome().pluginChoice == PluginChoice::InstallAll && f.outcome().pluginsInstalled == rep.installed);
    // NO INTERNET: one line, and setup goes on
    SetupFlow g(fresh("plug2"), Origin::NewProfile);
    FakeRadio r2;
    passRadio(g, r2);
    passSound(g);
    passAntennas(g);
    passLocation(g);
    g.setPluginData(&data(), catalogue());
    FakeInstaller off;
    off.offline = true;
    CHECK(g.chooseInstallAll());
    const InstallReport offRep = g.installChosen(off, pluginsDir);
    CHECK(offRep.offline && !offRep.line.empty() && g.canNext() && g.next() && g.step() == Step::Look);
    // THE CATALOGUE ITSELF could not be fetched: the same, and the plugin store offers them later
    SetupFlow h(fresh("plug3"), Origin::NewProfile);
    FakeRadio r3;
    passRadio(h, r3);
    passSound(h);
    passAntennas(h);
    passLocation(h);
    h.setPluginData(&data(), {}, false);
    CHECK(h.pluginChoice() == PluginChoice::Unavailable && h.canNext() && !h.chooseInstallAll());
    // "Let me choose": starts from the default ticks, and the held, unknown and no-longer-offered ids are refused
    SetupFlow k(fresh("plug4"), Origin::NewProfile);
    FakeRadio r4;
    passRadio(k, r4);
    passSound(k);
    passAntennas(k);
    passLocation(k);
    k.setPluginData(&data(), catalogue());
    CHECK(k.chooseCustom() && k.tickedPlugins() == k.fit().installAllIds());
    CHECK(!k.tickPlugin("fpv-detector", true) && !k.tickPlugin("ble-advertising", true) && !k.tickPlugin("tetra-decoder", true) && !k.tickPlugin("no-such", true));
    const std::string exp = "dtmf-decoder";                            // experimental: never ticked to start, but the person may tick it
    CHECK(std::find(k.tickedPlugins().begin(), k.tickedPlugins().end(), exp) == k.tickedPlugins().end());
    CHECK(k.tickPlugin(exp, true) && std::find(k.tickedPlugins().begin(), k.tickedPlugins().end(), exp) != k.tickedPlugins().end());
    CHECK(k.tickPlugin(exp, false) && std::find(k.tickedPlugins().begin(), k.tickedPlugins().end(), exp) == k.tickedPlugins().end());
    FakeInstaller p2;
    const InstallReport r = k.installChosen(p2, pluginsDir);
    CHECK(r.installed == k.fit().installAllIds() && k.canNext());
    // NONE: nothing installed, Next at once
    SetupFlow m(fresh("plug5"), Origin::NewProfile);
    FakeRadio r5;
    passRadio(m, r5);
    passSound(m);
    passAntennas(m);
    passLocation(m);
    m.setPluginData(&data(), catalogue());
    FakeInstaller none;
    CHECK(m.chooseNoPlugins() && m.canNext() && m.installChosen(none, pluginsDir).installed.empty() && none.calls.empty());
    // the fit follows the answers: other antennas, other numbers
    SetupFlow n(fresh("plug6"), Origin::NewProfile);
    FakeRadio r6;
    passRadio(n, r6);
    passSound(n);
    n.toggleAntenna(Antenna::AircraftStick);
    CHECK(n.fit().rows.empty());   // no plugin data yet
    n.setPluginData(&data(), catalogue());
    CHECK(n.fit().find("adsb-decoder") == nullptr);   // comes by itself (core/own_plugins.hpp): never a row, whatever the antennas
    std::set<std::string> withStick;
    for (const FitRow& row : n.fit().rows) { if (row.group == Group::Works) { withStick.insert(row.id); } }
    n.toggleAntenna(Antenna::AircraftStick);
    n.toggleAntenna(Antenna::LongWire);
    CHECK(n.fit().find("adsb-decoder") == nullptr);
    std::size_t moved = 0;
    for (const FitRow& row : n.fit().rows) { moved += row.group == Group::Needs && withStick.count(row.id) == 1 ? 1 : 0; }
    CHECK(moved > 0);
}

void testLocationDeclinedStillGivesPlugins() {   // A4: both answers
    const std::string pluginsDir = (g_base / "a4" / "plugins").string();
    for (bool declined : {true, false}) {
        SetupFlow f(fresh("a4"), Origin::NewProfile);
        FakeRadio radio;
        passRadio(f, radio);
        passSound(f);
        f.toggleAntenna(Antenna::RoofScanner);
        f.toggleAntenna(Antenna::AircraftStick);
        CHECK(f.next() && f.step() == Step::Location);
        if (declined) { f.declineLocation(); } else { CHECK(f.setCountry("GB") && f.setPosition(53.48, -2.24)); }
        CHECK(f.next());
        f.setPluginData(&data(), catalogue());
        CHECK(f.chooseInstallAll());
        FakeInstaller port;
        const InstallReport rep = f.installChosen(port, pluginsDir);
        // the plugins that need a position are installed whatever the answer ...
        const std::set<std::string> got(rep.installed.begin(), rep.installed.end());
        CHECK(got.count("adsb-decoder") == 0 && got.count("satellites") == 1);   // (the aircraft decoder is the program's to fetch, not the setup's)
        const SetupOutcome o = f.outcome();
        // ... and flagged: the Simple view asks for the position at the moment it is needed, only when none was given
        CHECK(std::find(o.pluginsNeedingLocation.begin(), o.pluginsNeedingLocation.end(), "satellites") != o.pluginsNeedingLocation.end());
        CHECK(o.locationNeededButMissing() == declined);
        CHECK(o.location.declined == declined && o.location.positionSet == !declined);
    }
}

void testLookAndLaunch() {
    CHECK(std::string(lookWord(Look::Simple)) == "simple" && std::string(lookWord(Look::Standard)) == "standard" && std::string(lookWord(Look::Classic)) == "classic");
    Look l;
    CHECK(lookFromWord("classic", l) && l == Look::Classic && !lookFromWord("fancy", l) && !lookFromWord("", l));
    CHECK(launchTargetFor(Look::Simple, false).program == "foxsdr-slint.exe" && launchTargetFor(Look::Standard, false).program == "foxsdr-slint.exe");
    CHECK(launchTargetFor(Look::Classic, false).program == "cascade.exe");
    for (Look k : {Look::Simple, Look::Standard, Look::Classic}) { CHECK(launchTargetFor(k, false).lookHonoured); }
    // 2026-12-15, lane ST1: THE STORE PACKAGE NOW HOLDS BOTH PROGRAMS (installer/msix/build-msix.ps1 stages foxsdr-slint.exe and slint_cpp.dll beside cascade.exe). Until the join these three
    // lines pinned the old answer ("the package ships only the classic window program": Simple and Standard answered cascade.exe with lookHonoured=false and the finish screen said "This
    // version of FoxSDR opens in the classic window."). A person who chooses Simple or Standard in a package gets that look, exactly as in an installed copy; Classic is still cascade.exe.
    CHECK(launchTargetFor(Look::Classic, true).program == "cascade.exe" && launchTargetFor(Look::Classic, true).lookHonoured);
    for (Look k : {Look::Simple, Look::Standard}) {
        CHECK(launchTargetFor(k, true).program == "foxsdr-slint.exe");
        CHECK(launchTargetFor(k, true).lookHonoured);
    }
    for (Look k : {Look::Simple, Look::Standard, Look::Classic}) { CHECK(launchTargetFor(k, true).program == launchTargetFor(k, false).program); }   // a package answers as an install does
}

void testPrivacyAndFinish() {
    const fs::path dir = fresh("priv");
    SetupFlow f(dir, Origin::NewProfile);
    FakeRadio radio;
    passRadio(f, radio);
    passSound(f);
    passAntennas(f);
    passLocation(f);
    f.setPluginData(&data(), catalogue());
    f.chooseNoPlugins();
    CHECK(f.next());
    f.chooseLook(Look::Standard);
    CHECK(f.next() && f.step() == Step::Privacy);
    CHECK(f.usageReports() && !f.privacySeen() && !f.canNext());     // today's default is ON, and the person must see the switch
    f.choosePrivacy(false);
    CHECK(!f.usageReports() && f.privacySeen() && f.canNext());
    CHECK(f.finish());
    const SetupOutcome o = f.outcome();
    CHECK(o.radio == RadioOutcome::Working && o.radioDriver == "rtlsdr" && !o.usageReports && o.look == Look::Standard && o.soundOutput == "Speakers");
    CHECK(o.soundHeard);   // passSound said yes to the tune: that output is the person's choice
    CHECK((o.antennas == std::vector<std::string>{"telescopic-rods", "long-wire"}) && o.location.countryCode == "GB" && o.location.town == "Manchester");
    // the answers are in the settings folder and say nothing but the answers
    const json saved = json::parse(slurp(f.answersPath()));
    CHECK(saved["status"] == "done" && saved["look"] == "standard" && saved["privacy"]["usageReports"] == false);
    CHECK(listing(dir) == std::set<std::string>({kSetupFile, sys::kFirstRunMarker, kSetupOfferedFile, cascade::core::kStreetMapsFile}));   // (the street maps' note) nothing else was written: no config, no plugins folder, no bookmarks
}

void testApplyToConfig() {
    SetupOutcome o;
    o.radio = RadioOutcome::Working;
    o.radioDriver = "airspy";
    o.usageReports = false;
    o.location.countryCode = "GB";
    o.location.positionSet = true;
    o.location.latDeg = 53.48;
    o.location.lonDeg = -2.24;
    AppConfig cfg;
    CHECK(applyOutcomeToConfig(o, &cfg));
    CHECK(cfg.uiLook.empty());               // the look is setLook's alone (core/setup_look.hpp): this function leaves it as it was
    CHECK(cfg.rxPositionSet && cfg.rxLatDeg == 53.48 && cfg.rxLonDeg == -2.24 && !cfg.telemetryEnabled && cfg.sourceKind == "airspy");
    AppConfig declined;
    o.location = LocationAnswer{};
    o.location.declined = true;
    o.radio = RadioOutcome::None;
    o.radioDriver.clear();
    declined.sourceKind = "rtlsdr";
    CHECK(applyOutcomeToConfig(o, &declined));
    CHECK(!declined.rxPositionSet && declined.sourceKind == "rtlsdr");   // no position given, none written; no working radio, the source kind is left alone
    CHECK(!applyOutcomeToConfig(o, nullptr));
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
void testResumeAndExisting() {
    {   // A NEW PROFILE: setup is needed; closed half way it starts again at the step it was on, with every answer
        const fs::path dir = fresh("resume");
        CHECK(setupNeed(dir) == SetupNeed::Fresh);
        {
            SetupFlow f(dir, Origin::NewProfile);
            FakeRadio radio;
            passRadio(f, radio);
            passSound(f);
            passAntennas(f);
            CHECK(f.step() == Step::Location);
            f.setCountry("GB");
            f.setTown("Leeds");                                     // typed, Next not yet pressed: the window is closed here
        }
        CHECK(setupNeed(dir) == SetupNeed::Resume);
        SetupFlow g(dir, Origin::NewProfile);
        CHECK(SetupFlow::open(dir, Origin::NewProfile, RunGuard::Ok, g));
        CHECK(g.resumed() && g.step() == Step::Location);
        CHECK(g.antennas().has(Antenna::LongWire) && g.antennas().has(Antenna::TelescopicRods) && g.soundOutput() == "Speakers" && g.radioOutcome() == RadioOutcome::Working);
        CHECK(g.location().countryCode == "GB" && g.location().town == "Leeds" && g.canNext());
        CHECK(g.radioProfile().name == "rtlsdr" && g.radioProfile().present);   // the saved radio's range comes back, so the Plugins step can be judged without a new check
        // a profile in the middle of setup that ALSO has a config.json (the host wrote one) still resumes: only a finished or never-new profile is left alone
        spit(dir / "config.json", "{}");
        CHECK(setupNeed(dir) == SetupNeed::Resume);
        // finish it: needed no more, ever
        CHECK(g.next());
        g.setPluginData(&data(), catalogue());
        g.chooseNoPlugins();
        CHECK(g.next() && g.next());
        g.choosePrivacy(true);
        CHECK(g.finish() && setupNeed(dir) == SetupNeed::NotNeeded);
        SetupFlow again(dir, Origin::NewProfile);
        CHECK(!SetupFlow::open(dir, Origin::NewProfile, RunGuard::Ok, again));   // never forced a second time
    }
    {   // EXISTING PROFILES ARE OFFERED SETUP ONCE (0.99.122; 0.99.121 never showed it to them, and the owner rejected that): a 0.99.120 profile has config.json, or at least the old marker
        const fs::path withConfig = fresh("existing1");
        spit(withConfig / "config.json", R"({"sourceKind":"rtlsdr"})");
        spit(withConfig / "bookmarks.json", "[]");
        CHECK(setupNeed(withConfig) == SetupNeed::Update);
        const fs::path withMarker = fresh("existing2");
        spit(withMarker / sys::kFirstRunMarker, "1\n");
        CHECK(setupNeed(withMarker) == SetupNeed::Update);
        const fs::path both = fresh("existing3");
        spit(both / "config.json", "{}");
        spit(both / sys::kFirstRunMarker, "1\n");
        CHECK(setupNeed(both) == SetupNeed::Update);
        CHECK(!sys::firstRunNeeded(withConfig) && !sys::firstRunNeeded(withMarker));                       // and the old rule agrees, for its other callers
        SetupFlow f(withConfig, Origin::NewProfile);
        CHECK(!SetupFlow::open(withConfig, Origin::NewProfile, RunGuard::Ok, f));              // not forced on an existing profile ...
        CHECK(listing(withConfig) == std::set<std::string>({"config.json", "bookmarks.json"}));   // ... and not a file was written
        // asking again changes nothing: the offer stands until it was made (the marker), whatever the program writes into config.json meanwhile
        spit(withConfig / "config.json", R"({"sourceKind":"rtlsdr","pluginMenus":"expert"})");
        CHECK(setupNeed(withConfig) == SetupNeed::Update);
        // a damaged answers file does not take the offer from an existing person, and never hides setup from a new one
        spit(withConfig / kSetupFile, "{ this is not json");
        CHECK(setupNeed(withConfig) == SetupNeed::Update);
        CHECK(markSetupOffered(withConfig) && setupNeed(withConfig) == SetupNeed::NotNeeded);
        const fs::path newDamaged = fresh("damaged");
        spit(newDamaged / kSetupFile, "{ this is not json");
        CHECK(setupNeed(newDamaged) == SetupNeed::Fresh);
    }
    {   // RUN AGAIN FROM THE MENU: always possible, starts at the Radio step with the last answers filled in, and closing it half way does not force it at the next start
        const fs::path dir = fresh("rerun");
        {
            SetupFlow f(dir, Origin::NewProfile);
            FakeRadio radio;
            passRadio(f, radio);
            passSound(f);
            passAntennas(f);
            passLocation(f);
            f.setPluginData(&data(), catalogue());
            f.chooseNoPlugins();
            CHECK(f.next());
            f.chooseLook(Look::Classic);
            CHECK(f.next());
            f.choosePrivacy(true);
            CHECK(f.finish());
        }
        spit(dir / "config.json", "{}");
        SetupFlow r(dir, Origin::Rerun);
        CHECK(SetupFlow::open(dir, Origin::Rerun, RunGuard::Ok, r) && r.step() == Step::Radio && !r.resumed());
        CHECK(r.antennas().has(Antenna::LongWire) && r.look() == Look::Classic && r.location().town == "Manchester");
        CHECK(!r.canNext());                                                                      // the radio is checked again
        FakeRadio radio;
        radio.checks = {status(RadioVerdict::Ready)};
        r.runRadioCheck(radio);
        r.chooseLook(Look::Simple);                                                               // a change made during the rerun ...
        CHECK(setupNeed(dir) == SetupNeed::NotNeeded);                                            // ... closed half way: NOT forced at the next start
        CHECK(json::parse(slurp(dir / kSetupFile))["origin"] == "rerun");
        // a rerun closed half way on a folder with neither config.json nor marker is still never forced
        const fs::path bare = fresh("rerun-bare");
        spit(bare / kSetupFile, R"({"status":"in-progress","origin":"rerun","step":"sound"})");
        CHECK(setupNeed(bare) == SetupNeed::NotNeeded);
    }
}

void testRunIdentity() {   // A6
    FakeIdentity id;
    id.proc = {"S-1-5-21-111", "alice", false};
    id.desk = {"S-1-5-21-111", "alice", false};
    CHECK(checkRunIdentity(id) == RunGuard::Ok && std::string(runGuardLine(RunGuard::Ok)).empty());
    id.proc = {"S-1-5-21-111", "alice", true};                                // elevated, same user
    CHECK(checkRunIdentity(id) == RunGuard::Elevated);
    id.proc = {"S-1-5-21-222", "admin", true};                                // an administrator from ANOTHER account (the installer asked for one)
    CHECK(checkRunIdentity(id) == RunGuard::Elevated);
    id.proc = {"S-1-5-21-222", "bob", false};                                 // another account, not elevated
    CHECK(checkRunIdentity(id) == RunGuard::OtherAccount);
    id.proc = {"", "", false};
    CHECK(checkRunIdentity(id) == RunGuard::Unknown);
    id.proc = {"S-1-5-21-111", "alice", false};
    id.desk = {"", "", false};
    CHECK(checkRunIdentity(id) == RunGuard::Unknown);
    for (RunGuard g : {RunGuard::Elevated, RunGuard::OtherAccount, RunGuard::Unknown}) { CHECK(std::string(runGuardLine(g)).size() > 20); }
    // THE STOP: it says so and writes NOTHING (no answers, no marker, no config, no plugin)
    for (RunGuard g : {RunGuard::Elevated, RunGuard::OtherAccount, RunGuard::Unknown}) {
        const fs::path dir = fresh("blocked");
        SetupFlow f(dir, Origin::NewProfile, g);
        CHECK(f.blocked() && !f.blockedLine().empty());
        FakeRadio radio;
        radio.checks = {status(RadioVerdict::Ready)};
        f.runRadioCheck(radio);
        CHECK(radio.checkCalls == 0 && !f.next());                              // it does not even run the radio check
        f.toggleAntenna(Antenna::LongWire);
        f.setCountry("GB");
        f.setSoundOutputs({"Speakers"});
        f.setPluginData(&data(), catalogue());
        FakeInstaller port;
        CHECK(!f.chooseInstallAll());
        CHECK(f.installChosen(port, (g_base / "blocked" / "plugins").string()).installed.empty() && port.calls.empty());
        CHECK(!f.finish());
        CHECK(listing(g_base / "blocked").empty());                             // the scratch tree holds not one file: no settings folder, no plugin folder
        SetupFlow o(dir, Origin::NewProfile);
        CHECK(!SetupFlow::open(dir, Origin::NewProfile, g, o) || o.blocked());
    }
    // the real identities of this machine (reads only): this process is somebody, and the desktop's owner, when it can be told, is the same account the tests run as
    Identity p = systemIdentityPort().processIdentity();
    Identity d = systemIdentityPort().desktopOwner();
    CHECK(!p.accountId.empty());
    if (!d.accountId.empty()) { CHECK(p.accountId == d.accountId); } else { std::printf("  (no desktop owner can be told on this machine: skipped)\n"); }
}

void testNothingIsSent() {
    // NOTHING NEW IS SENT: the two setup models include no network, report or telemetry code and mention none
    for (const char* f : {"src/core/setup_flow.cpp", "src/core/setup_fit.cpp", "src/core/setup_flow.hpp", "src/core/setup_fit.hpp"}) {
        const std::string text = slurp(root() / f);
        CHECK(!text.empty());
        for (const char* bad : {"httplib", "winhttp", "WinHttp", "curl", "socket", "telemetry.hpp", "health.hpp", "noteSetup", "Analytics", "report_queue", "https://", "http://"}) {
            const bool hit = text.find(bad) != std::string::npos;
            if (hit) { std::printf("  %s mentions %s\n", f, bad); }
            CHECK(!hit);
        }
    }
}

}  // namespace

int main() {
    g_base = fs::temp_directory_path() / ("setup_flow_" + std::to_string(TEST_GETPID()));
    fs::remove_all(g_base);
    fs::create_directories(g_base);
    testStepsAndBack();
    testNoStepCanBeSkippedAndWaysOn();
    testDriverPath();
    testSeveralRadios();
    testSound();
    testAnInvalidByteInAName();
    testLocation();
    testPluginsStep();
    testLocationDeclinedStillGivesPlugins();
    testLookAndLaunch();
    testPrivacyAndFinish();
    testApplyToConfig();
    testResumeAndExisting();
    testRunIdentity();
    testNothingIsSent();
    std::error_code ec;
    fs::remove_all(g_base, ec);
    return testSummary("test_setup_flow");
}
