// Tests for core/setup_look.hpp: THE ONE WRITER OF THE CHOSEN LOOK (0.99.121, lane SW1). The look lives in three stores (AppConfig::uiLook, SV1's saved Simple choice, the window hand-over's remembered
// window); setLook() writes all three, and after it runs they must never disagree. SV1's store is a stand-in object here (its real writer binds at the merge); the other two are the REAL files in a
// scratch folder (ConfigStore and handover::writeChoice). No radio, no window, no network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_look.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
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

#include "core/config.hpp"
#include "core/window_handover.hpp"
#include "core/window_mode_store.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using namespace cascade::core::setup;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
namespace handover = cascade::core::handover;
using WFace = cascade::core::windowmode::Face;

namespace {

fs::path g_base;
fs::path fresh(const char* name) {
    const fs::path p = g_base / name;
    fs::remove_all(p);
    fs::create_directories(p);
    return p;
}

// SV1's saved Simple choice, as a stand-in: on or off, and how many times it was told.
struct FakeSimple {
    int on = -1;   // -1 never written
    int calls = 0;
    std::vector<Look> told;
    bool fail = false;
    std::function<bool(Look)> writer() {
        return [this](Look l) {
            ++calls;
            told.push_back(l);
            if (fail) { return false; }
            on = l == Look::Simple ? 1 : 0;
            return true;
        };
    }
};

LookStores readAll(const std::string& cfgPath, const FakeSimple& sv1) {
    LookStores s = readLookStoresFromFiles(cfgPath);
    s.simple = sv1.on;
    return s;
}

const Look kAll[] = {Look::Simple, Look::Standard, Look::Classic};

// THE POINT: after setLook, from ANY look to ANY look, the three stores say the same thing.
void testThreeStoresNeverDisagree() {
    for (const Look from : kAll) {
        for (const Look to : kAll) {
            const fs::path dir = fresh("agree");
            const std::string cfg = (dir / "config.json").string();
            FakeSimple sv1;
            LookPorts p;
            p.configPath = cfg;
            p.saveViewChoice = sv1.writer();
            const LookResult a = setLook(from, p);
            const int memoryBefore = sv1.on;   // what the Simple memory held after the first look (-1: never written)
            CHECK(a.ok() && a.viewBound && a.uiLookSaved && a.windowSaved && a.viewSaved);
            CHECK(lookStoresAgree(from, readAll(cfg, sv1)));
            const LookResult b = setLook(to, p);
            CHECK(b.ok());
            const LookStores s = readAll(cfg, sv1);
            CHECK(s.uiLook == lookWord(to));
            // CHANGED 14 Dec 2026 (the main session's decision on the fold of setLook into windowmode::setMode; the owner can overrule it): the Classic (Legacy) choice leaves the Simple memory
            // as it was; Simple still turns it on and Standard still turns it off. Was: CHECK(s.simple == (to == Look::Simple ? 1 : 0)) for every look.
            CHECK(s.simple == (to == Look::Classic ? memoryBefore : (to == Look::Simple ? 1 : 0)));
            CHECK(s.legacy == (to == Look::Classic));
            CHECK(lookStoresAgree(to, s));
            CHECK(b.look == to && b.classic == (to == Look::Classic));
        }
    }
}

// SV1's writer is told Simple (on) and Standard (off): that is how its saved Simple choice goes OFF when the person leaves Simple for Standard. CHANGED 14 Dec 2026 (the main session's decision on the
// fold of setLook into windowmode::setMode; the owner can overrule it): it is NOT told Classic, which leaves the Simple memory as it was. (The old rule was "every look told, Classic turns it off".)
void testViewWriterIsToldEveryLook() {
    const fs::path dir = fresh("viewall");
    FakeSimple sv1;
    LookPorts p;
    p.configPath = (dir / "config.json").string();
    p.saveViewChoice = sv1.writer();
    for (const Look l : kAll) { CHECK(setLook(l, p).ok()); }
    CHECK(sv1.calls == 2 && sv1.told == std::vector<Look>({Look::Simple, Look::Standard}));   // was: calls == 3, told Simple, Standard, Classic (14 Dec 2026 decision, above)
    CHECK(sv1.on == 0);   // Standard turned it off; Classic left it so
}

// The settings key is written ALONE: every other setting in the file is kept.
void testOtherSettingsAreKept() {
    const fs::path dir = fresh("keep");
    const std::string cfgPath = (dir / "config.json").string();
    AppConfig c;
    c.rxPositionSet = true;
    c.rxLatDeg = 51.5;
    c.rxLonDeg = -0.12;
    c.sourceKind = "airspy";
    c.telemetryEnabled = false;
    std::string err;
    CHECK(ConfigStore::save(cfgPath, c, err));
    LookPorts p;
    p.configPath = cfgPath;
    CHECK(setLook(Look::Classic, p).ok());
    AppConfig back;
    CHECK(ConfigStore::load(cfgPath, back, err));
    CHECK(back.uiLook == "classic" && back.rxPositionSet && back.rxLatDeg == 51.5 && back.sourceKind == "airspy" && !back.telemetryEnabled);
}

// One store failing is REPORTED (which one), the others are still written, and the read-back check says "they disagree" (so a caller can tell).
void testAFailedStoreIsReportedNeverHidden() {
    {   // the window choice cannot be kept
        const fs::path dir = fresh("failwin");
        const std::string cfg = (dir / "config.json").string();
        FakeSimple sv1;
        LookPorts p;
        p.configPath = cfg;
        p.saveViewChoice = sv1.writer();
        CHECK(setLook(Look::Standard, p).ok());
        p.saveWindowChoice = [](const std::string&, bool) { return false; };
        const LookResult r = setLook(Look::Classic, p);
        CHECK(!r.ok() && !r.windowSaved && r.uiLookSaved && r.viewSaved);
        const LookStores s = readAll(cfg, sv1);
        CHECK(s.uiLook == "classic" && s.simple == 0 && !s.legacy);       // the window choice stayed as it was
        CHECK(!lookStoresAgree(Look::Classic, s));                         // and the read-back shows the disagreement
    }
    {   // SV1's writer refuses
        const fs::path dir = fresh("failview");
        FakeSimple sv1;
        sv1.fail = true;
        LookPorts p;
        p.configPath = (dir / "config.json").string();
        p.saveViewChoice = sv1.writer();
        const LookResult r = setLook(Look::Simple, p);
        CHECK(!r.ok() && r.viewBound && !r.viewSaved && r.uiLookSaved && r.windowSaved);
    }
    {   // the uiLook port (the engine's interface half) refuses
        const fs::path dir = fresh("failui");
        LookPorts p;
        p.configPath = (dir / "config.json").string();
        p.saveUiLook = [](Look) { return false; };
        const LookResult r = setLook(Look::Standard, p);
        CHECK(!r.ok() && !r.uiLookSaved && r.windowSaved);
        CHECK(!fs::exists(dir / "config.json") || readLookStoresFromFiles(p.configPath).uiLook.empty());   // the file was NOT used behind the port's back
    }
}

// store 1 goes through the port when there is one (the running engine), not the file; the file is the default only.
void testPortIsUsedInsteadOfTheFile() {
    const fs::path dir = fresh("port");
    std::vector<Look> got;
    LookPorts p;
    p.configPath = (dir / "config.json").string();
    p.saveUiLook = [&](Look l) { got.push_back(l); return true; };
    const LookResult r = setLook(Look::Standard, p);
    CHECK(r.ok() && got.size() == 1 && got[0] == Look::Standard);
    CHECK(!fs::exists(dir / "config.json"));                              // only the hand-over's choice file exists
    CHECK(handover::readChoice(p.configPath) == handover::Window::New);
}

// Not bound is not a failure: a build with no Simple view (store 2 absent) is ok when the other two are written.
void testUnboundViewWriterIsNotAFailure() {
    const fs::path dir = fresh("unbound");
    LookPorts p;
    p.configPath = (dir / "config.json").string();
    const LookResult r = setLook(Look::Simple, p);
    CHECK(r.ok() && !r.viewBound);
    CHECK(lookStoresAgree(Look::Simple, readLookStoresFromFiles(p.configPath)));   // simple = -1: not read
}

// A hermetic call keeps nothing and creates nothing.
void testHermeticKeepsNothing() {
    const fs::path dir = fresh("hermetic");
    LookPorts p;
    const LookResult r = setLook(Look::Classic, p);
    CHECK(!r.ok() && !r.uiLookSaved && !r.windowSaved);
    CHECK(fs::is_empty(dir));
}

// The read-back check itself: every wrong combination is a disagreement (so it cannot pass by accident).
void testAgreementCheckBites() {
    for (const Look want : kAll) {
        LookStores good;
        good.uiLook = lookWord(want);
        good.simple = want == Look::Simple ? 1 : 0;
        good.legacy = want == Look::Classic;
        CHECK(lookStoresAgree(want, good));
        LookStores a = good;
        a.uiLook = lookWord(want == Look::Simple ? Look::Standard : Look::Simple);
        CHECK(!lookStoresAgree(want, a));
        LookStores b = good;
        b.simple = 1 - good.simple;
        // CHANGED 14 Dec 2026 (main session's decision, the owner can overrule it): with Classic chosen the Simple memory is free, so Classic + memory on IS consistent. Was: CHECK(!lookStoresAgree(want, b)) for all three.
        if (want == Look::Classic) { CHECK(lookStoresAgree(want, b)); } else { CHECK(!lookStoresAgree(want, b)); }
        LookStores c = good;
        c.legacy = !good.legacy;
        CHECK(!lookStoresAgree(want, c));
        LookStores d = good;
        d.uiLook.clear();
        CHECK(!lookStoresAgree(want, d));
    }
    // the pairs that are REALLY inconsistent stay so, memory or no memory
    {
        LookStores s;
        s.uiLook = "classic"; s.simple = 1; s.legacy = false;       // Classic word but the new window remembered
        CHECK(!lookStoresAgree(Look::Classic, s));
        s.uiLook = "simple"; s.simple = 1; s.legacy = true;         // Simple word but Legacy remembered
        CHECK(!lookStoresAgree(Look::Simple, s));
        s.uiLook = "standard"; s.simple = 1; s.legacy = false;      // Standard word but the Simple memory on
        CHECK(!lookStoresAgree(Look::Standard, s));
        s.uiLook = "classic"; s.simple = 1; s.legacy = true;        // Legacy chosen + Simple memory on: CONSISTENT (the new rule)
        CHECK(lookStoresAgree(Look::Classic, s));
        s.simple = 0;
        CHECK(lookStoresAgree(Look::Classic, s));
    }
}

// THE NEW RULE THROUGH THE SETUP'S CALLER (14 Dec 2026, the main session's decision; the owner can overrule it): the setup run again and Classic picked leaves what the new window remembers.
// "A return to the new window" is the real rule (windowmode::arrivalFace) over the real files, as the new window reads it when a hand-over from Legacy opens it with no face chosen.
WFace returnToNewWindowOpens(const std::string& cfg, const FakeSimple& sv1) {
    namespace wm = cascade::core::windowmode;
    handover::Marker m;
    m.present = true;
    m.from = handover::Window::Legacy;
    m.view = handover::View::Keep;                                  // the plain "switch to the new window": no face chosen, the saved one stands
    const std::optional<wm::Face> f = wm::arrivalFace(m, handover::Window::New, sv1.on == 1);
    CHECK(f.has_value());
    CHECK(handover::readChoice(cfg) == handover::Window::Legacy);   // and the remembered window is Legacy until the new one starts
    return f.value_or(WFace::Standard);
}

void testClassicLeavesTheSimpleMemoryThroughTheSetup() {
    {   // a profile with Simple on, setup run again, Classic picked: the return opens Simple
        const fs::path dir = fresh("classic-simple");
        const std::string cfg = (dir / "config.json").string();
        FakeSimple sv1;
        LookPorts p;
        p.configPath = cfg;
        p.saveViewChoice = sv1.writer();
        CHECK(setLook(Look::Simple, p).ok() && sv1.on == 1);
        CHECK(setLook(Look::Classic, p).ok());
        CHECK(sv1.on == 1 && sv1.calls == 1);                         // Classic did not touch it
        CHECK(readLookStoresFromFiles(cfg).uiLook == "classic");
        CHECK(returnToNewWindowOpens(cfg, sv1) == WFace::Simple);
    }
    {   // the same with Standard picked: the return opens Standard (Standard still turns Simple off)
        const fs::path dir = fresh("standard-simple");
        const std::string cfg = (dir / "config.json").string();
        FakeSimple sv1;
        LookPorts p;
        p.configPath = cfg;
        p.saveViewChoice = sv1.writer();
        CHECK(setLook(Look::Simple, p).ok());
        CHECK(setLook(Look::Standard, p).ok() && sv1.on == 0);
        CHECK(readLookStoresFromFiles(cfg).uiLook == "standard");
        handover::Marker m;
        m.present = true;
        m.from = handover::Window::Legacy;
        const auto f = cascade::core::windowmode::arrivalFace(m, handover::Window::New, sv1.on == 1);
        CHECK(f.has_value() && *f == cascade::core::windowmode::Face::Standard);
    }
    {   // a NEW profile picking Classic has no Simple memory at all, and a later return opens Standard
        const fs::path dir = fresh("classic-new");
        const std::string cfg = (dir / "config.json").string();
        FakeSimple sv1;
        LookPorts p;
        p.configPath = cfg;
        p.saveViewChoice = sv1.writer();
        const LookResult r = setLook(Look::Classic, p);
        CHECK(r.ok() && r.viewBound && r.viewSaved && r.classic);
        CHECK(sv1.on == -1 && sv1.calls == 0);                        // never written
        CHECK(returnToNewWindowOpens(cfg, sv1) == WFace::Standard);
    }
}

}  // namespace

int main() {
    g_base = fs::temp_directory_path() / ("setup_look_" + std::to_string(TEST_GETPID()));
    fs::remove_all(g_base);
    fs::create_directories(g_base);
    testThreeStoresNeverDisagree();
    testViewWriterIsToldEveryLook();
    testOtherSettingsAreKept();
    testAFailedStoreIsReportedNeverHidden();
    testPortIsUsedInsteadOfTheFile();
    testUnboundViewWriterIsNotAFailure();
    testHermeticKeepsNothing();
    testAgreementCheckBites();
    testClassicLeavesTheSimpleMemoryThroughTheSetup();
    std::error_code ec;
    fs::remove_all(g_base, ec);
    return testSummary("test_setup_look");
}
