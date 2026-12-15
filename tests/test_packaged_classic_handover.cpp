// test_packaged_classic_handover.cpp - THE STORE COPY'S CLASSIC PROGRAM HANDS OVER TO THE NEW WINDOW WHEN THE PERSON CHOSE IT (0.99.121, lane ST1; docs installer/msix/README.md 14.4, finding F2).
//
// The Microsoft Store package holds both programs (cascade.exe and foxsdr-slint.exe) but its one tile, its pins and the `foxsdr` alias start cascade.exe, which is what every existing Store
// profile already opens. Without this a Store person who chose Simple or Standard in the setup would see Classic at every later start. cascade.exe therefore does what the new window's own
// start does for Legacy (src/slint/main.cpp): it reads the window-choice file and hands over - but ONLY when the file exists and says new, so a profile made before this version (no file) stays
// exactly as it was, and an installed copy (its "FoxSDR (Legacy)" entry means Legacy) never hands over from here.
//
// Nothing here starts a program: a stand-in starter records the call (core/window_handover.hpp setStarterForTest), and src/main.cpp - which no test can run, because a product start calls
// foxsdr.com and broadcasts on the network - is read as text for its wiring, as test_join_wiring does.
//
//   P1  THE FILE: choiceRecorded is true only when the one-word file exists (readChoice cannot tell "no file" from "new")
//   P2  THE DECISION TABLE: every row, including the motivating boundary (packaged, setup done, NO file -> stays Classic) and the loop guard
//   P3  THE WHOLE HAND-OVER through launch() with the stand-in starter: the new window's program is started once, marked as coming from Legacy, on the same settings file; nothing hands back
//   P4  THE WIRING in src/main.cpp: the decision is asked after the setup hand-over and before the engine exists, with the real package answer, and ends the process on a hand-over
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/window_handover.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace h = cascade::core::handover;

namespace {

fs::path g_root = CASCADE_SOURCE_DIR;   // the first argument names another tree to read (how a break-it run reads the files as they would be without the change)

void setEnv(const char* k, const std::string& v) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(k, v.empty() ? nullptr : v.c_str());
    _putenv_s(k, v.c_str());
#else
    if (v.empty()) { unsetenv(k); } else { setenv(k, v.c_str(), 1); }
#endif
}

std::string readText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::string t((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::string out;
    out.reserve(t.size());
    for (const char c : t) { if (c != '\r') { out += c; } }
    return out;
}

void putChoice(const fs::path& cfg, const std::string& word) { std::ofstream(h::choicePath(cfg.string()), std::ios::binary | std::ios::trunc) << word; }

struct Call { std::string exe, args, marker; };
std::vector<Call> g_calls;
bool fakeStarter(const std::string& exe, const std::string& args, const std::string& marker, unsigned long&) {
    g_calls.push_back({exe, args, marker});
    return true;
}

void testFile(const fs::path& dir) {
    std::printf("[P1] the file\n");
    const fs::path cfg = dir / "p1" / "config.json";
    fs::create_directories(dir / "p1");
    CHECK(!h::choiceRecorded(cfg.string()));   // no file
    CHECK(h::readChoice(cfg.string()) == h::Window::New);   // ... which readChoice cannot tell from "new": the reason this function exists
    putChoice(cfg, "new\n");
    CHECK(h::choiceRecorded(cfg.string()));
    putChoice(cfg, "legacy\n");
    CHECK(h::choiceRecorded(cfg.string()));
    CHECK(!h::choiceRecorded(""));   // a run with no settings file keeps nothing
    CHECK(!h::choiceRecorded((dir / "p1-no-folder" / "config.json").string()));
}

void testTable() {
    std::printf("[P2] the decision table\n");
    //                                          packaged setupDone handoverPresent recorded choice
    CHECK( h::packagedClassicShouldHandOver(true,  true,  false, true,  h::Window::New));      // a Store person who chose Simple or Standard: later starts open the new window
    CHECK(!h::packagedClassicShouldHandOver(true,  true,  false, false, h::Window::New));      // THE BOUNDARY: a Store profile from before this version has no file; it stays Classic
    CHECK(!h::packagedClassicShouldHandOver(true,  true,  false, true,  h::Window::Legacy));   // chose Classic: stays
    CHECK(!h::packagedClassicShouldHandOver(true,  true,  false, false, h::Window::Legacy));   // (no file reads as New, so this row cannot happen; held anyway)
    CHECK(!h::packagedClassicShouldHandOver(true,  true,  true,  true,  h::Window::New));      // started by a hand-over: never hands back (no loop)
    CHECK(!h::packagedClassicShouldHandOver(true,  false, false, true,  h::Window::New));      // setup not done: the setup hand-over decides, not this
    CHECK(!h::packagedClassicShouldHandOver(false, true,  false, true,  h::Window::New));      // an installed copy: "FoxSDR (Legacy)" means Legacy
    CHECK(!h::packagedClassicShouldHandOver(false, true,  false, false, h::Window::New));
    int yes = 0;   // only the first row says yes: no other combination of the five answers does
    for (int bits = 0; bits < 32; ++bits) {
        if (h::packagedClassicShouldHandOver((bits & 1) != 0, (bits & 2) != 0, (bits & 4) != 0, (bits & 8) != 0, (bits & 16) != 0 ? h::Window::New : h::Window::Legacy)) { ++yes; }
    }
    CHECK(yes == 1);
}

void testWholeHandover(const fs::path& dir) {
    std::printf("[P3] the whole hand-over\n");
    const fs::path d = dir / "p3";
    fs::create_directories(d);
    const fs::path cfg = d / "config.json";
    { std::ofstream(cfg) << "{}"; }
    putChoice(cfg, "new\n");
    { std::ofstream(d / "foxsdr-slint.exe") << "stand-in"; std::ofstream(d / "cascade.exe") << "stand-in"; }
    setEnv(h::kNewExeEnv, (d / "foxsdr-slint.exe").string());
    setEnv(h::kLegacyExeEnv, (d / "cascade.exe").string());
    setEnv(h::kFromEnv, "");
    setEnv(h::kRecordEnv, "");
    setEnv(h::kChildArgsEnv, "");
    h::setStarterForTest(&fakeStarter);
    g_calls.clear();

    // what src/main.cpp does for the packaged Classic program when the decision says yes
    CHECK(h::packagedClassicShouldHandOver(true, true, false, h::choiceRecorded(cfg.string()), h::readChoice(cfg.string())));
    CHECK(h::preflight(h::Window::New).empty());
    h::Request r;
    r.from = h::Window::Legacy;
    r.target = h::Window::New;
    r.configPath = cfg.string();
    const h::Outcome o = h::launch(r);
    CHECK(o.started && !o.returned && o.sentence.empty());
    CHECK(g_calls.size() == 1);
    if (g_calls.size() == 1) {
        CHECK(fs::path(g_calls[0].exe).filename() == "foxsdr-slint.exe");
        CHECK(g_calls[0].marker.find("legacy") != std::string::npos);   // marked as coming from the Legacy program: the new window does not hand back
    }
    // the program that was started, started by a hand-over, is not handed over again
    setEnv(h::kFromEnv, g_calls.empty() ? "" : g_calls[0].marker);
    const h::Marker m = h::takeMarker();
    CHECK(m.present && m.from == h::Window::Legacy);
    CHECK(!h::packagedClassicShouldHandOver(true, true, m.present, true, h::Window::New));

    // the new program is not there (a package built without it): the check before closing says so and the Classic window stays
    setEnv(h::kNewExeEnv, (d / "no-such-new.exe").string());
    CHECK(!h::preflight(h::Window::New).empty());
    h::setStarterForTest(nullptr);
}

void testWiring() {
    std::printf("[P4] the wiring in src/main.cpp\n");
    const std::string m = readText(g_root / "src/main.cpp");
    CHECK(m.size() > 1000);
    const std::size_t setup = m.find("handOverToSetupIfNeeded(boot.frames >= 0");
    const std::size_t exitObj = m.find("HandoverAtExit handoverExit;");
    const std::size_t ask = m.find("packagedClassicShouldHandOver(");
    const std::size_t engine = m.find("WindowServiceRun serviceRun;");
    CHECK(setup != std::string::npos && exitObj != std::string::npos && engine != std::string::npos);
    CHECK(ask != std::string::npos);
    CHECK(ask != std::string::npos && ask > exitObj && ask < engine);       // after the object that starts the program at the end, before the engine, the settings lock or the window exist
    if (ask == std::string::npos) { return; }
    const std::size_t stop = m.find("return 0;", ask);
    CHECK(stop != std::string::npos && stop < engine);                      // a hand-over ends the process here
    const std::string stmt = m.substr(ask, (stop == std::string::npos ? ask : stop) - ask);
    CHECK(stmt.find("runningInPackage()") != std::string::npos);            // the real answer: a bare "true" would hand every installed copy over
    CHECK(stmt.find("choiceRecorded(") != std::string::npos);
    CHECK(stmt.find("boot.handover.present") != std::string::npos);         // the loop guard
    CHECK(m.substr(ask > 90 ? ask - 90 : 0, 90).find("boot.frames < 0") != std::string::npos);   // a bounded (--frames) test or tool run never starts another program
    CHECK(stmt.find("preflight(") != std::string::npos);                    // the new program is checked before this window closes
    CHECK(stmt.find("handoverExit.set(") != std::string::npos);
    CHECK(stmt.find("sentinelSetEnabled(false)") != std::string::npos);     // a clean end, as the new window's own hand-over does
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) { g_root = argv[1]; }
    const fs::path dir = fs::temp_directory_path() / ("st1-packaged-classic-" + std::to_string(
#if defined(_WIN32)
        ::GetCurrentProcessId()
#else
        0
#endif
        ));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    testFile(dir);
    testTable();
    testWholeHandover(dir);
    testWiring();
    fs::remove_all(dir, ec);
    return testSummary("test_packaged_classic_handover");
}
