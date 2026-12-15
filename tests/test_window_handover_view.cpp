// test_window_handover_view.cpp - THE MODE CONTROL'S HAND-OVERS (0.99.121, lane MS1; core/window_mode.hpp over core/window_handover.hpp, which keeps every rule it had).
//
// Nothing here starts a program: a stand-in starter records what would be started (setStarterForTest) and the record seam is exercised as a drive script would. What is held:
//
//   V1  THE WORDS: a view is named "simple" / "standard", and "Keep" has no word
//   V2  THE MARK carries the view: parsed once with the rest, every unknown form is "no view", the note a failed hand-over leaves is read as before
//   V3  LEGACY -> SIMPLE and LEGACY -> STANDARD: the started window's mark carries the face that was chosen; no view is carried to Legacy, by a hand-over that asked for none, or back
//       to this window by the one that failed
//   V4  THE RECORD SEAM names the face; a hand-over that asks for none records the line it always did
//   V5  THE NEW WINDOW'S START applies the face the mark carries and nothing else
//   V6  THE CONTROL'S PRESS through the real HandoverHost: Standard/Simple -> Legacy goes through the existing hand-over (asks while a recording or a patch runs, stays with its sentence
//       when the other program is missing), and the face in front is unchanged by a hand-over that did not happen
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/config_lock.hpp"
#include "core/window_handover.hpp"
#include "core/window_mode.hpp"
#include "slint/handover_host.hpp"
#include "slint/mode_switch_host.hpp"
#include "test_check.hpp"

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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

struct Call {
    std::string exe, args, marker;
};
std::vector<Call> g_calls;
std::vector<bool> g_answers;
unsigned long g_error = 0;

bool fakeStarter(const std::string& exe, const std::string& args, const std::string& marker, unsigned long& error) {
    g_calls.push_back(Call{exe, args, marker});
    const std::size_t i = g_calls.size() - 1;
    const bool ok = i < g_answers.size() ? g_answers[i] : true;
    if (!ok) { error = g_error; }
    return ok;
}

fs::path g_dir, g_exeNew, g_exeLegacy;

void reset(bool withExes = true) {
    g_calls.clear();
    g_answers.clear();
    g_error = 0;
    setEnv(h::kRecordEnv, "");
    setEnv(h::kChildArgsEnv, "");
    setEnv(h::kFromEnv, "");
    setEnv(h::kNewExeEnv, withExes ? g_exeNew.string() : (g_dir / "no-such-new.exe").string());
    setEnv(h::kLegacyExeEnv, withExes ? g_exeLegacy.string() : (g_dir / "no-such-legacy.exe").string());
}

h::Request request(h::Window from, h::Window target, const std::string& cfg, h::View view = h::View::Keep) {
    h::Request r;
    r.from = from;
    r.target = target;
    r.configPath = cfg;
    r.view = view;
    return r;
}

// What the Legacy window does when its control is pressed: the plan for the face chosen, handed to the object main() declares first.
h::Request legacyRequestFor(wm::Face chosen, const std::string& cfg) {
    const wm::Plan p = wm::planFor(wm::Face::Legacy, chosen);
    h::Request r;
    r.from = p.from;
    r.target = p.target;
    r.configPath = cfg;
    r.view = p.view;
    return r;
}

void testWords() {
    std::printf("[V1] the words\n");
    CHECK(std::string(h::viewWord(h::View::Keep)).empty());
    CHECK(std::string(h::viewWord(h::View::Simple)) == "simple");
    CHECK(std::string(h::viewWord(h::View::Standard)) == "standard");
}

void testMarker() {
    std::printf("[V2] the mark carries the view\n");
    reset(true);
    setEnv(h::kFromEnv, "77:legacy:|view=simple");
    h::Marker m = h::takeMarker();
    CHECK(m.present && m.parentPid == 77 && m.from == h::Window::Legacy && m.note.empty() && m.view == h::View::Simple);
    CHECK(std::getenv(h::kFromEnv) == nullptr || std::string(std::getenv(h::kFromEnv)).empty());   // removed, as before
    setEnv(h::kFromEnv, "77:legacy:|view=standard");
    m = h::takeMarker();
    CHECK(m.present && m.note.empty() && m.view == h::View::Standard);
    // the mark of a hand-over that carries no view: as it always was
    setEnv(h::kFromEnv, "77:new:failed:193");
    m = h::takeMarker();
    CHECK(m.present && m.note == "failed:193" && m.view == h::View::Keep);
    setEnv(h::kFromEnv, "77:legacy:");
    m = h::takeMarker();
    CHECK(m.present && m.note.empty() && m.view == h::View::Keep);
    // a note and a view together, each read on its own
    setEnv(h::kFromEnv, "77:new:locked|view=standard");
    m = h::takeMarker();
    CHECK(m.present && m.note == "locked" && m.view == h::View::Standard);
    // anything else after the bar is no view at all, and does not spoil the mark
    for (const char* bad : {"77:legacy:|view=easy", "77:legacy:|view=", "77:legacy:|", "77:legacy:|VIEW=simple", "77:legacy:|view=simple|view=standard"}) {
        setEnv(h::kFromEnv, bad);
        m = h::takeMarker();
        CHECK(m.present && m.from == h::Window::Legacy && m.view == h::View::Keep);
        CHECK(h::noteSentence(m, h::Window::New).empty());   // never a sentence from a view
    }
    // a view with no process id is not a mark
    setEnv(h::kFromEnv, ":legacy:|view=simple");
    CHECK(!h::takeMarker().present);
    setEnv(h::kFromEnv, "");
}

void testCarried() {
    std::printf("[V3] Legacy -> Simple / Standard carry the face\n");
    fs::create_directories(g_dir / "v3");
    const std::string cfg = (g_dir / "v3" / "config.json").string();
    h::setStarterForTest(&fakeStarter);
    for (const wm::Face face : {wm::Face::Simple, wm::Face::Standard}) {
        reset(true);
        {
            h::HandoverAtExit atExit;
            atExit.set(legacyRequestFor(face, cfg));
            CHECK(g_calls.empty());   // asking starts nothing
        }
        CHECK(g_calls.size() == 1);
        if (g_calls.size() != 1) { continue; }
        CHECK(g_calls[0].exe == g_exeNew.string());   // the NEW window's program
        const std::string want = std::string(":legacy:|view=") + wm::faceWord(face);
        CHECK(has(g_calls[0].marker, want) && g_calls[0].marker.size() > want.size() && g_calls[0].marker.compare(g_calls[0].marker.size() - want.size(), want.size(), want) == 0);
        // the mark the new window reads, as main() reads it, names the face it opens in
        setEnv(h::kFromEnv, g_calls[0].marker);
        const h::Marker m = h::takeMarker();
        CHECK(m.present && m.from == h::Window::Legacy && m.note.empty());
        const std::optional<bool> up = wm::simpleOnArrival(m);
        CHECK(up.has_value() && *up == (face == wm::Face::Simple));
        CHECK(h::readChoice(cfg) == h::Window::New);   // the remembered window is the new one, as for any hand-over to it
    }
    // a hand-over that asked for no face carries none (the Layouts menu's way, the old button, the start-up choice)
    reset(true);
    (void)h::launch(request(h::Window::Legacy, h::Window::New, cfg));
    CHECK(g_calls.size() == 1 && !has(g_calls[0].marker, "|"));
    // ... and none goes to the Legacy window, even if one were asked for
    reset(true);
    (void)h::launch(request(h::Window::New, h::Window::Legacy, cfg, h::View::Simple));
    CHECK(g_calls.size() == 1 && g_calls[0].exe == g_exeLegacy.string() && !has(g_calls[0].marker, "|"));
    // A HAND-OVER THAT FAILS gives the person this window's own program back: marked with the failure, and with NO face (it has the saved one)
    reset(true);
    g_answers = {false, true};
    g_error = 193;
    {
        const h::Outcome o = h::launch(request(h::Window::Legacy, h::Window::New, cfg, h::View::Simple));
        CHECK(!o.started && o.returned);
        CHECK(g_calls.size() == 2);
        if (g_calls.size() == 2) {
            CHECK(g_calls[0].exe == g_exeNew.string() && has(g_calls[0].marker, "|view=simple"));
            CHECK(g_calls[1].exe == g_exeLegacy.string() && has(g_calls[1].marker, ":new:failed:193") && !has(g_calls[1].marker, "|"));
        }
    }
    // the settings lock still held by this process: nothing is started but this window's own program, again with no face
    reset(true);
    {
        cascade::core::ConfigLock lock;
        CHECK(lock.acquire(cfg, "test") == cascade::core::ConfigLock::State::Held);
        const h::Outcome o = h::launch(request(h::Window::Legacy, h::Window::New, cfg, h::View::Standard));
        CHECK(!o.started && o.returned && g_calls.size() == 1);
        if (g_calls.size() == 1) { CHECK(g_calls[0].exe == g_exeLegacy.string() && has(g_calls[0].marker, ":locked") && !has(g_calls[0].marker, "|")); }
    }
    h::setStarterForTest(nullptr);
}

void testRecord() {
    std::printf("[V4] the record seam names the face\n");
    fs::create_directories(g_dir / "v4");
    const std::string cfg = (g_dir / "v4" / "config.json").string();
    const std::string rec = (g_dir / "v4" / "record.txt").string();
    h::setStarterForTest(&fakeStarter);
    for (const wm::Face face : {wm::Face::Simple, wm::Face::Standard}) {
        reset(true);
        setEnv(h::kRecordEnv, rec);
        fs::remove(rec);
        const h::Outcome o = h::launch(legacyRequestFor(face, cfg));
        CHECK(o.started && o.recorded && g_calls.empty());   // nothing was started
        const std::string text = readFile(rec);
        CHECK(has(text, std::string("launch target=new program=") + h::programName(h::Window::New) + " from=legacy lock=free parent="));
        const std::string tail = std::string(" view=") + wm::faceWord(face) + "\n";
        CHECK(text.size() > tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0);
    }
    // no face asked for: the line it always had (no view word anywhere)
    reset(true);
    setEnv(h::kRecordEnv, rec);
    fs::remove(rec);
    (void)h::launch(request(h::Window::Legacy, h::Window::New, cfg));
    CHECK(has(readFile(rec), "launch target=new") && !has(readFile(rec), "view="));
    fs::remove(rec);
    (void)h::launch(request(h::Window::New, h::Window::Legacy, cfg));
    CHECK(has(readFile(rec), "launch target=legacy") && !has(readFile(rec), "view="));
    // a refusal says nothing of a face
    fs::remove(rec);
    reset(false);
    setEnv(h::kRecordEnv, rec);
    (void)h::launch(legacyRequestFor(wm::Face::Simple, cfg));
    CHECK(has(readFile(rec), "refused target=new reason=missing") && !has(readFile(rec), "view="));
    setEnv(h::kRecordEnv, "");
    h::setStarterForTest(nullptr);
}

void testArrival() {
    std::printf("[V5] the new window's start applies the face and nothing else\n");
    h::Marker none;
    CHECK(!wm::simpleOnArrival(none).has_value());
    h::Marker m;
    m.present = true;
    m.from = h::Window::Legacy;
    m.view = h::View::Keep;
    CHECK(!wm::simpleOnArrival(m).has_value());   // a mark with no face: the saved choice stays
    m.view = h::View::Simple;
    CHECK(wm::simpleOnArrival(m).has_value() && *wm::simpleOnArrival(m));
    m.view = h::View::Standard;
    CHECK(wm::simpleOnArrival(m).has_value() && !*wm::simpleOnArrival(m));
    m.present = false;   // no mark, whatever the view field says
    CHECK(!wm::simpleOnArrival(m).has_value());
}

void testControlPress() {
    std::printf("[V6] a press of the control, through the real hand-over host\n");
    fs::create_directories(g_dir / "v6");
    const std::string cfg = (g_dir / "v6" / "config.json").string();
    h::setStarterForTest(&fakeStarter);
    reset(true);
    struct Seen {
        int quits = 0, shows = 0, hides = 0, setCalls = 0;
        foxsdr::slinthost::HandoverHost::Sheet last;
        h::Busy busy;
        bool simple = false;
    } seen;
    // the new window's wiring, as main.cpp makes it: the control over the view switch and over HandoverHost::choose()
    const auto run = [&](bool simpleUp, wm::Face press, bool expectPending, const char* what) {
        seen.simple = simpleUp;
        h::HandoverAtExit ex;
        foxsdr::slinthost::HandoverHost::Hooks hk;
        hk.busy = [&] { return seen.busy; };
        hk.quit = [&] { ++seen.quits; };
        hk.show = [&](const foxsdr::slinthost::HandoverHost::Sheet& sh) { ++seen.shows; seen.last = sh; };
        hk.hide = [&] { ++seen.hides; };
        foxsdr::slinthost::HandoverHost handover(hk, ex, cfg, false);
        foxsdr::slinthost::ModeSwitchHost mode({[&] { return seen.simple; }, [&](wm::Face f) { ++seen.setCalls; seen.simple = f == wm::Face::Simple; }, [&] { handover.choose(); }});
        mode.choose(press);
        CHECK(ex.pending() == expectPending);
        if (!what) { return; }
        (void)what;
    };
    // (a) Standard -> Legacy and Simple -> Legacy: nothing running, it goes at once through the hand-over
    for (const bool simpleUp : {false, true}) {
        reset(true);
        seen = Seen{};
        run(simpleUp, wm::Face::Legacy, true, "to legacy");
        CHECK(seen.quits == 1 && seen.shows == 0 && seen.setCalls == 0);
        CHECK(seen.simple == simpleUp);   // the face in front (and so the saved choice) is left as it was
        CHECK(g_calls.size() == 1 && g_calls[0].exe == g_exeLegacy.string() && !has(g_calls[0].marker, "|"));
    }
    // (b) the same face again: nothing at all
    reset(true);
    seen = Seen{};
    run(false, wm::Face::Standard, false, "same");
    CHECK(seen.quits == 0 && seen.shows == 0 && seen.setCalls == 0 && g_calls.empty());
    // (c) Simple <-> Standard: in place, no hand-over
    reset(true);
    seen = Seen{};
    run(false, wm::Face::Simple, false, "in place");
    CHECK(seen.setCalls == 1 && seen.simple && seen.quits == 0 && seen.shows == 0 && g_calls.empty());
    run(true, wm::Face::Standard, false, "in place back");
    CHECK(seen.setCalls == 2 && !seen.simple && seen.quits == 0 && g_calls.empty());
    // (d) A RECORDING IS RUNNING: the existing question comes first, in its own words, and nothing is handed over until it is answered
    reset(true);
    seen = Seen{};
    seen.busy.recording = true;
    {
        seen.simple = false;
        h::HandoverAtExit ex;
        foxsdr::slinthost::HandoverHost::Hooks hk;
        hk.busy = [&] { return seen.busy; };
        hk.quit = [&] { ++seen.quits; };
        hk.show = [&](const foxsdr::slinthost::HandoverHost::Sheet& sh) { ++seen.shows; seen.last = sh; };
        hk.hide = [&] { ++seen.hides; };
        foxsdr::slinthost::HandoverHost handover(hk, ex, cfg, false);
        foxsdr::slinthost::ModeSwitchHost mode({[&] { return seen.simple; }, [&](wm::Face f) { seen.simple = f == wm::Face::Simple; }, [&] { handover.choose(); }});
        mode.choose(wm::Face::Legacy);
        CHECK(seen.shows == 1 && seen.quits == 0 && !ex.pending());
        CHECK(seen.last.text == "A recording is running. Switching to the Classic window finishes and saves it first.");
        CHECK(seen.last.goLabel == "Switch" && seen.last.stayLabel == "Stay here");
        CHECK(mode.inFront() == wm::Face::Standard);   // still the face in front while the question is open
        handover.cancel();                              // "Stay here"
        CHECK(!ex.pending() && seen.quits == 0 && mode.inFront() == wm::Face::Standard);
        mode.choose(wm::Face::Legacy);
        handover.confirm();                             // "Switch"
        CHECK(ex.pending() && seen.quits == 1);
    }
    CHECK(g_calls.size() == 1 && g_calls[0].exe == g_exeLegacy.string());
    // (e) THE LEGACY PROGRAM IS NOT THERE: the window stays, with the sentence; the control still shows the face really in front
    reset(false);
    setEnv(h::kNewExeEnv, g_exeNew.string());
    g_calls.clear();
    seen = Seen{};
    {
        seen.simple = true;
        h::HandoverAtExit ex;
        foxsdr::slinthost::HandoverHost::Hooks hk;
        hk.busy = [&] { return seen.busy; };
        hk.quit = [&] { ++seen.quits; };
        hk.show = [&](const foxsdr::slinthost::HandoverHost::Sheet& sh) { ++seen.shows; seen.last = sh; };
        hk.hide = [&] { ++seen.hides; };
        foxsdr::slinthost::HandoverHost handover(hk, ex, cfg, false);
        foxsdr::slinthost::ModeSwitchHost mode({[&] { return seen.simple; }, [&](wm::Face f) { seen.simple = f == wm::Face::Simple; }, [&] { handover.choose(); }});
        mode.choose(wm::Face::Legacy);
        CHECK(!ex.pending() && seen.quits == 0 && seen.shows == 1);
        CHECK(has(seen.last.text, "could not be opened") && seen.last.goLabel.empty());
        CHECK(mode.inFront() == wm::Face::Simple);
        CHECK(mode.rows().size() == 3 && mode.rows()[0].current);
    }
    CHECK(g_calls.empty());
    h::setStarterForTest(nullptr);
}

}  // namespace

int main() {
    std::printf("test_window_handover_view\n");
    g_dir = fs::temp_directory_path() / ("cascade-handover-view-" + std::to_string(static_cast<unsigned long long>(std::chrono::steady_clock::now().time_since_epoch().count())));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir, ec);
    g_exeNew = g_dir / "foxsdr-slint.exe";
    g_exeLegacy = g_dir / "cascade.exe";
    { std::ofstream(g_exeNew) << "stand-in"; }
    { std::ofstream(g_exeLegacy) << "stand-in"; }
    testWords();
    testMarker();
    testCarried();
    testRecord();
    testArrival();
    testControlPress();
    reset(true);
    fs::remove_all(g_dir, ec);
    return testSummary("test_window_handover_view");
}
