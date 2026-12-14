// test_window_mode_store.cpp - THE THREE STORES OF THE MODE NEVER DISAGREE (0.99.121, lane MS1; core/window_mode_store.hpp).
//
// The mode is remembered in AppConfig::uiLook, in lane SV1's "simpleview" entry and in the hand-over's window-choice file. The stores here are stand-ins for the first two (a settings word and a
// flag, written only through the ports) and the REAL file for the third (handover::writeChoice / readChoice), so the test sees what the hand-over really writes.
//
//   S1  THE WORDS the settings key holds
//   S2  EVERY START STATE x EVERY FACE: after setMode the three stores agree and say that face (4 words x 2 memories x 2 windows x 3 faces)
//   S3  THE RULE agree() applies, on triples that must and must not agree
//   S4  LEGACY LEAVES THE SIMPLE MEMORY; Simple and Standard set it; a port that is not there is skipped
//   S5  WHO ARRIVES: the face a program records when a hand-over that went well started it, and nothing otherwise
//   S6  THE WHOLE HAND-OVER with the real launch(): a failed start changes no store; a good one leaves the new program to record its face and then all three agree, both ways, with and without a face
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/window_handover.hpp"
#include "core/window_mode.hpp"
#include "core/window_mode_store.hpp"
#include "test_check.hpp"

// CHECK with a message that says which case failed (printed only on failure).
#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);             \
            std::printf("\n");                    \
        }                                         \
    } while (0)

namespace fs = std::filesystem;
namespace h = cascade::core::handover;
namespace wm = cascade::core::windowmode;

namespace {

void setEnv(const char* k, const std::string& v) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(k, v.empty() ? nullptr : v.c_str());
    _putenv_s(k, v.c_str());
#else
    if (v.empty()) { unsetenv(k); } else { setenv(k, v.c_str(), 1); }
#endif
}

fs::path g_dir;
std::string g_cfg;

// The world the ports write into. The window-choice store is the real file.
struct World {
    std::string uiLook;
    bool simple = false;
    int simpleCalls = 0, lookCalls = 0, choiceCalls = 0;
    wm::StorePorts ports() {
        wm::StorePorts p;
        p.setSimple = [this](bool s) { simple = s; ++simpleCalls; };
        p.setUiLook = [this](const std::string& w) { uiLook = w; ++lookCalls; };
        p.setWindowChoice = [this](h::Window w) { (void)h::writeChoice(g_cfg, w); ++choiceCalls; };
        return p;
    }
    wm::Stores stores() const { return wm::Stores{uiLook, simple, h::readChoice(g_cfg)}; }
};

const std::vector<wm::Face> kFaces = {wm::Face::Simple, wm::Face::Standard, wm::Face::Legacy};

void testWords() {
    std::printf("[S1] the words\n");
    CHECK(std::string(wm::lookWord(wm::Face::Simple)) == "simple");
    CHECK(std::string(wm::lookWord(wm::Face::Standard)) == "standard");
    CHECK(std::string(wm::lookWord(wm::Face::Legacy)) == "classic");
}

void testEveryState() {
    std::printf("[S2] every start state x every face\n");
    int combos = 0;
    for (const char* look : {"", "simple", "standard", "classic"}) {
        for (const bool memory : {false, true}) {
            for (const h::Window win : {h::Window::New, h::Window::Legacy}) {
                for (const wm::Face face : kFaces) {
                    World w;
                    w.uiLook = look;
                    w.simple = memory;
                    (void)h::writeChoice(g_cfg, win);
                    wm::setMode(face, w.ports());
                    const wm::Stores s = w.stores();
                    ++combos;
                    CHECKV(wm::agree(s), "from {%s,%d,%s} to %s the three stores agree (got {%s,%d,%s})", look, memory ? 1 : 0, h::windowWord(win), wm::faceWord(face), s.uiLook.c_str(), s.simple ? 1 : 0, h::windowWord(s.window));
                    CHECKV(s.uiLook == wm::lookWord(face), "from {%s,%d,%s} to %s the settings word says it: %s", look, memory ? 1 : 0, h::windowWord(win), wm::faceWord(face), s.uiLook.c_str());
                    CHECKV((s.window == h::Window::Legacy) == (face == wm::Face::Legacy), "to %s the remembered window is %s", wm::faceWord(face), h::windowWord(s.window));
                    if (face == wm::Face::Simple) { CHECK(s.simple); }
                    if (face == wm::Face::Standard) { CHECK(!s.simple); }
                    if (face == wm::Face::Legacy) { CHECKV(s.simple == memory, "to Legacy the Simple memory is left as it was (%d -> %d)", memory ? 1 : 0, s.simple ? 1 : 0); }
                }
            }
        }
    }
    CHECKV(combos == 48, "48 combinations were run: %d", combos);
}

void testAgreeRule() {
    std::printf("[S3] the rule\n");
    CHECK(wm::agree({"simple", true, h::Window::New}));
    CHECK(wm::agree({"standard", false, h::Window::New}));
    CHECK(wm::agree({"", false, h::Window::New}));        // an old profile: no word yet
    CHECK(wm::agree({"", true, h::Window::New}));
    CHECK(wm::agree({"classic", false, h::Window::Legacy}));
    CHECK(wm::agree({"classic", true, h::Window::Legacy}));   // Legacy leaves the memory free
    CHECK(!wm::agree({"simple", false, h::Window::New}));     // the word says Simple, the memory says Standard
    CHECK(!wm::agree({"standard", true, h::Window::New}));
    CHECK(!wm::agree({"classic", true, h::Window::New}));     // the word says Legacy, the window is the new one
    CHECK(!wm::agree({"simple", true, h::Window::Legacy}));   // the window is Legacy, the word is not
    CHECK(!wm::agree({"", true, h::Window::Legacy}));
    CHECK(!wm::agree({"standard", false, h::Window::Legacy}));
}

void testMemoryAndPorts() {
    std::printf("[S4] the Simple memory, and ports that are not there\n");
    World w;
    (void)h::writeChoice(g_cfg, h::Window::New);
    wm::setMode(wm::Face::Simple, w.ports());
    CHECK(w.simple && w.simpleCalls == 1 && w.lookCalls == 1 && w.choiceCalls == 1);
    wm::setMode(wm::Face::Legacy, w.ports());
    CHECK(w.simple && w.simpleCalls == 1);                    // Legacy did not tell the Simple view anything
    CHECK(w.uiLook == "classic" && h::readChoice(g_cfg) == h::Window::Legacy);
    wm::setMode(wm::Face::Standard, w.ports());
    CHECK(!w.simple && w.simpleCalls == 2 && w.uiLook == "standard" && h::readChoice(g_cfg) == h::Window::New);
    // the Legacy window holds no Simple view: its port set has no setSimple, and the other two are still written
    World l;
    wm::StorePorts p = l.ports();
    p.setSimple = nullptr;
    wm::setMode(wm::Face::Legacy, p);
    CHECK(l.uiLook == "classic" && l.simpleCalls == 0 && h::readChoice(g_cfg) == h::Window::Legacy);
    wm::setMode(wm::Face::Simple, wm::StorePorts{});          // no ports at all: nothing happens, nothing crashes
}

h::Marker markerOf(bool present, h::Window from, const std::string& note, h::View view) {
    h::Marker m;
    m.present = present;
    m.from = from;
    m.note = note;
    m.view = view;
    return m;
}

void testArrival() {
    std::printf("[S5] who arrives\n");
    using W = h::Window;
    using V = h::View;
    // not started by a hand-over, or by one that failed, or by itself: nothing to record
    CHECK(!wm::arrivalFace(markerOf(false, W::Legacy, "", V::Simple), W::New, true).has_value());
    CHECK(!wm::arrivalFace(markerOf(true, W::Legacy, "missing", V::Simple), W::New, true).has_value());
    CHECK(!wm::arrivalFace(markerOf(true, W::Legacy, "failed:5", V::Keep), W::New, false).has_value());
    CHECK(!wm::arrivalFace(markerOf(true, W::New, "", V::Keep), W::New, false).has_value());
    CHECK(!wm::arrivalFace(markerOf(true, W::Legacy, "", V::Keep), W::Legacy, false).has_value());
    // the Legacy window opening after the new one: Legacy, whatever the memory says
    CHECK(wm::arrivalFace(markerOf(true, W::New, "", V::Keep), W::Legacy, true) == wm::Face::Legacy);
    CHECK(wm::arrivalFace(markerOf(true, W::New, "", V::Keep), W::Legacy, false) == wm::Face::Legacy);
    // the new window opening after Legacy: the face the mark carries, else the saved one
    CHECK(wm::arrivalFace(markerOf(true, W::Legacy, "", V::Simple), W::New, false) == wm::Face::Simple);
    CHECK(wm::arrivalFace(markerOf(true, W::Legacy, "", V::Standard), W::New, true) == wm::Face::Standard);
    CHECK(wm::arrivalFace(markerOf(true, W::Legacy, "", V::Keep), W::New, true) == wm::Face::Simple);
    CHECK(wm::arrivalFace(markerOf(true, W::Legacy, "", V::Keep), W::New, false) == wm::Face::Standard);
}

// ---- the whole hand-over with the real launch() ---------------------------------------------------------------------------------------------------------------------------
struct Call { std::string marker; };
std::vector<Call> g_calls;
bool g_startOk = true;
bool fakeStarter(const std::string&, const std::string&, const std::string& marker, unsigned long& error) {
    g_calls.push_back(Call{marker});
    if (!g_startOk && g_calls.size() == 1) { error = 5; return false; }
    return true;
}

void resetEnv(const fs::path& exeNew, const fs::path& exeLegacy) {
    g_calls.clear();
    g_startOk = true;
    setEnv(h::kRecordEnv, "");
    setEnv(h::kChildArgsEnv, "");
    setEnv(h::kFromEnv, "");
    setEnv(h::kNewExeEnv, exeNew.string());
    setEnv(h::kLegacyExeEnv, exeLegacy.string());
}

// A program started with the mark `marker`: what it reads at boot.
h::Marker bootWith(const std::string& marker) {
    setEnv(h::kFromEnv, marker);
    return h::takeMarker();
}

void testWholeHandover() {
    std::printf("[S6] the whole hand-over\n");
    const fs::path exeNew = g_dir / "foxsdr-slint.exe", exeLegacy = g_dir / "cascade.exe";
    { std::ofstream(exeNew) << "stand-in"; }
    { std::ofstream(exeLegacy) << "stand-in"; }
    h::setStarterForTest(&fakeStarter);

    for (const wm::Face start : {wm::Face::Simple, wm::Face::Standard}) {
        // ---- New window (in `start`) -> Legacy ----
        resetEnv(exeNew, exeLegacy);
        World w;
        (void)h::writeChoice(g_cfg, h::Window::New);
        wm::setMode(start, w.ports());
        CHECK(wm::agree(w.stores()));
        // a start that FAILS: the window is started again with a sentence, and no store has changed
        g_startOk = false;
        h::Request r;
        r.from = h::Window::New;
        r.target = h::Window::Legacy;
        r.configPath = g_cfg;
        const h::Outcome failed = h::launch(r);
        CHECK(!failed.started && failed.returned);
        CHECK(g_calls.size() == 2);
        CHECKV(wm::agree(w.stores()) && w.stores().window == h::Window::New && w.uiLook == wm::lookWord(start), "[%s -> Legacy] a failed start leaves the three stores as they were", wm::faceWord(start));
        const h::Marker again = bootWith(g_calls.back().marker);
        CHECK(!wm::arrivalFace(again, h::Window::New, w.simple).has_value());   // the window started again records nothing
        // a start that WORKS: the hand-over writes window-choice; the Legacy window records its face as it opens
        resetEnv(exeNew, exeLegacy);
        const h::Outcome ok = h::launch(r);
        CHECK(ok.started);
        CHECK(h::readChoice(g_cfg) == h::Window::Legacy);
        const h::Marker legacyBoot = bootWith(g_calls.back().marker);
        const auto face = wm::arrivalFace(legacyBoot, h::Window::Legacy, w.simple);
        CHECK(face == wm::Face::Legacy);
        wm::StorePorts lp = w.ports();
        lp.setSimple = nullptr;   // the Legacy window has no Simple view
        if (face) { wm::setMode(*face, lp); }
        CHECKV(wm::agree(w.stores()) && w.uiLook == "classic", "[%s -> Legacy] after the Legacy window opens the three stores agree", wm::faceWord(start));
        CHECKV(w.simple == (start == wm::Face::Simple), "[%s -> Legacy] the Simple memory is as it was", wm::faceWord(start));

        // ---- Legacy -> each face of the new window, by the control (a face) and by the plain switch (no face) ----
        for (const bool byFace : {true, false}) {
            for (const wm::Face chosen : {wm::Face::Simple, wm::Face::Standard}) {
                resetEnv(exeNew, exeLegacy);
                World v = w;   // the Legacy window is open: window-choice says legacy and the word says classic
                (void)h::writeChoice(g_cfg, h::Window::Legacy);
                h::Request q;
                q.from = h::Window::Legacy;
                q.target = h::Window::New;
                q.configPath = g_cfg;
                if (byFace) { q.view = wm::planFor(wm::Face::Legacy, chosen).view; }
                const h::Outcome o = h::launch(q);
                CHECK(o.started);
                const h::Marker nb = bootWith(g_calls.back().marker);
                const auto nf = wm::arrivalFace(nb, h::Window::New, v.simple);
                CHECK(nf.has_value());
                if (nf) { wm::setMode(*nf, v.ports()); }
                const wm::Face expect = byFace ? chosen : (v.simple ? wm::Face::Simple : wm::Face::Standard);
                CHECKV(nf == expect, "[Legacy -> %s%s] the new window opens in %s", wm::faceWord(chosen), byFace ? "" : " (no face)", wm::faceWord(expect));
                CHECKV(wm::agree(v.stores()) && v.stores().window == h::Window::New && v.uiLook == wm::lookWord(expect), "[Legacy -> %s%s] after the new window opens the three stores agree", wm::faceWord(chosen), byFace ? "" : " (no face)");
            }
        }
    }
    h::setStarterForTest(nullptr);
    setEnv(h::kFromEnv, "");
}

}  // namespace

int main() {
    std::printf("test_window_mode_store\n");
    g_dir = fs::temp_directory_path() / ("cascade-mode-store-" + std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    g_cfg = (g_dir / "config.json").string();
    testWords();
    testEveryState();
    testAgreeRule();
    testMemoryAndPorts();
    testArrival();
    testWholeHandover();
    fs::remove_all(g_dir, ec);
    return testSummary("test_window_mode_store");
}
