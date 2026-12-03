// VEHICLE MODE's rules (src/slint/vehicle_logic.hpp, CV1c). No Slint, no engine, no registry.
//
// What this holds: the owner's notice word for word; no tick, no vehicle mode; the acceptance survives a restart (a second store on the same file); a change of
// either text asks again; a damaged file asks again; the watchdog restarts receive after a fault with no question, escalates to opening the radio again, never
// gives up, and leaves alone a receiver somebody stopped; the night tint is red alone; the "start with Windows" command and its 260-character limit.
// With an argument (the repository's src folder) it also scans: nothing that builds or sends a report, and no log line, touches the vehicle unit.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vehicle_logic.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace foxsdr::slintvehicle;
namespace fs = std::filesystem;

#define CHECK_EQ(a, b) CHECK((a) == (b))

namespace {

fs::path scratch(const char* name) {
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_vehicle_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" + name);
    fs::create_directories(dir);
    return dir;
}

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void theOwnersWords() {
    // OWNER-DELEGATIONS-2026-11-27.md, "Commercial vehicle notice": used exactly.
    CHECK(std::string(kNotice) ==
          "FoxSDR is not a certified navigation, collision-avoidance or distress-alerting system. Use it only beside the vessel's or aircraft's approved equipment, never instead of it.");
    CHECK(std::string(kNoticeLine) == "Not a certified system: use beside approved equipment.");
    CHECK(std::string(kNoticeTick) == "I understand.");
}

void notTickedMeansNoVehicleMode() {
    SettingsStore store("");
    Gate g(store);
    CHECK(g.state() == GateState::Off);
    CHECK(g.requestEnter() == GateState::AskingNotice);
    CHECK(!g.ticked());
    CHECK(g.confirm("2026-11-30", "0.99.117") == GateState::AskingNotice);   // START without the tick does nothing
    CHECK(!store.get().accepted.has_value());
    g.setTick(true);
    g.setTick(false);
    CHECK(g.confirm("2026-11-30", "0.99.117") == GateState::AskingNotice);
    g.cancel();
    CHECK(g.state() == GateState::Off);
    CHECK(g.confirm("2026-11-30", "0.99.117") == GateState::Off);            // no notice up: nothing to confirm
    g.setTick(true);                                                           // a tick with no notice up is not kept
    CHECK(g.requestEnter() == GateState::AskingNotice);
    CHECK(!g.ticked());                                                        // and every showing starts unticked
}

void tickedEntersAndSurvivesARestart() {
    const fs::path dir = scratch("restart");
    const std::string path = settingsPathFor((dir / "config.json").string());
    CHECK(fs::path(path).filename() == "vehicle.json");
    CHECK(fs::path(path).parent_path() == dir);
    {
        SettingsStore store(path);
        Gate g(store);
        CHECK(g.requestEnter() == GateState::AskingNotice);
        g.setTick(true);
        CHECK(g.confirm("2026-11-30", "0.99.117") == GateState::On);
        g.leave();
        CHECK(g.state() == GateState::Off);
        CHECK(g.requestEnter() == GateState::On);                             // asked once
    }
    {
        SettingsStore again(path);                                            // THE RESTART
        CHECK(again.get().accepted.has_value());
        if (again.get().accepted) {
            CHECK(again.get().accepted->date == "2026-11-30");
            CHECK(again.get().accepted->version == "0.99.117");
        }
        Gate g(again);
        CHECK(g.requestEnter() == GateState::On);
    }
    // THE TEXT CHANGES: either the notice or its one line
    {
        SettingsStore again(path);
        Gate g(again);
        CHECK(g.requestEnter("A different notice.", kNoticeLine) == GateState::AskingNotice);
        g.cancel();
        CHECK(g.requestEnter(kNotice, "A different line.") == GateState::AskingNotice);
        g.setTick(true);
        CHECK(g.confirm("2026-12-01", "0.99.118", kNotice, "A different line.") == GateState::On);
        SettingsStore third(path);
        CHECK(noticeAccepted(third.get(), kNotice, "A different line."));
        CHECK(!noticeAccepted(third.get()));                                  // the old text is no longer what was accepted
        CHECK(third.get().accepted && third.get().accepted->version == "0.99.118");
    }
    fs::remove_all(dir);
}

void damagedOrForeignFileAsksAgain() {
    for (const char* text : {"", "{", "[]", "null", "{\"accepted\":true}", "{\"accepted\":{}}",
                             "{\"accepted\":{\"notice\":7,\"line\":8,\"date\":9,\"version\":10}}",
                             "{\"accepted\":{\"notice\":\"x\",\"line\":\"y\",\"date\":\"\",\"version\":\"\"}}", "\xff\xfe\x00garbage"}) {
        CHECK(!noticeAccepted(parseSettings(text)));
    }
    // right texts but no date or no version: not an acceptance
    Settings s;
    s.accepted = Acceptance{kNotice, kNoticeLine, "", "0.99.117"};
    CHECK(!noticeAccepted(s));
    s.accepted = Acceptance{kNotice, kNoticeLine, "2026-11-30", ""};
    CHECK(!noticeAccepted(s));
    s.accepted = Acceptance{kNotice, kNoticeLine, "2026-11-30", "0.99.117"};
    s.night = false;
    s.radioId = "rtlsdr:serial=0001";
    const Settings back = parseSettings(serialiseSettings(s));
    CHECK(noticeAccepted(back));
    CHECK(!back.night);
    CHECK(back.radioId == "rtlsdr:serial=0001");
    CHECK(parseSettings("{}").night);                                          // night is the default
}

void noSettingsFileKeepsInMemory() {
    CHECK(settingsPathFor("").empty());
    SettingsStore store("");
    Settings s = store.get();
    s.night = false;
    CHECK(store.set(s));
    CHECK(!store.get().night);
}

// ---- the watchdog ----------------------------------------------------------------------------------------------------------
RadioLook healthyRadio() { return RadioLook{true, false, true, false, "rtlsdr:serial=0001"}; }
RadioLook stoppedRadio() { return RadioLook{false, false, true, false, "rtlsdr:serial=0001"}; }
RadioLook faultedRadio() { return RadioLook{false, true, true, false, "rtlsdr:serial=0001"}; }
RadioLook lostRadio() { return RadioLook{true, false, false, false, ""}; }   // the generator stands in

void startsAStoppedReceiverAtOnce() {
    ReceiveWatchdog w;
    CHECK(w.look(stoppedRadio(), 0.0).step == Step::None);                    // not wanted yet
    CHECK(w.state() == WatchState::Idle);
    w.want();
    const Order o = w.look(stoppedRadio(), 1.0);
    CHECK(o.step == Step::Start);
    CHECK(w.look(stoppedRadio(), 1.1).step == Step::None);                    // one order, then time to act on it
    CHECK(w.look(healthyRadio(), 1.5).step == Step::None);
    CHECK(w.state() == WatchState::Receiving);
}

void restartsAfterAFault() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    CHECK(w.look(faultedRadio(), 10.0).step == Step::None);                   // first seen: the delay starts
    CHECK(w.state() == WatchState::Fault);
    CHECK(w.look(faultedRadio(), 11.9).step == Step::None);
    const Order first = w.look(faultedRadio(), 12.0);
    CHECK(first.step == Step::Start);
    CHECK_EQ(first.attempt, 1);
    CHECK(w.look(faultedRadio(), 12.1).step == Step::None);
    // still faulted: the next try opens the radio again, after the longer delay
    CHECK(w.look(faultedRadio(), 16.9).step == Step::None);
    const Order second = w.look(faultedRadio(), 17.0);
    CHECK(second.step == Step::Reopen);
    CHECK(second.sourceId == "rtlsdr:serial=0001");
    // the reopens are numbered from 1 (review R3, engine 7, a23bd377: the plain Start above is the watchdog's own try 1 and the engine files a failed-open
    // report only for try 1 of a series, so the FIRST REOPEN carries 1); the watchdog has given two orders in all
    CHECK_EQ(second.attempt, 1);
    CHECK_EQ(w.attempts(), 2);
}

void neverGivesUp() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    int orders = 0;
    double last = 0.0, longest = 0.0;
    for (double t = 1.0; t < 3600.0; t += 0.25) {
        if (w.look(faultedRadio(), t).step != Step::None) {
            if (orders > 0) { longest = std::max(longest, t - last); }
            last = t;
            ++orders;
        }
    }
    CHECK(orders > 55);                  // an hour of a dead radio: still trying
    CHECK(orders < 75);                  // and not hammering it
    CHECK(longest <= 60.5);
    CHECK(last > 3500.0);
}

void aHealthySpellStartsTheCountAgain() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    (void)w.look(faultedRadio(), 1.0);
    (void)w.look(faultedRadio(), 3.0);                                        // try 1
    (void)w.look(healthyRadio(), 4.0);
    (void)w.look(healthyRadio(), 30.0);
    // a fault inside the healthy window is the same trouble: the second order comes next. It is the first REOPEN, so it carries 1 (review R3, engine 7, a23bd377);
    // that the count was NOT started again is shown by the step (a fresh count begins with a plain Start, below) and by the orders given so far
    (void)w.look(faultedRadio(), 31.0);
    const Order again = w.look(faultedRadio(), 37.0);
    CHECK(again.step == Step::Reopen);
    CHECK_EQ(again.attempt, 1);
    CHECK_EQ(w.attempts(), 2);
    (void)w.look(healthyRadio(), 38.0);
    (void)w.look(healthyRadio(), 99.0);                                       // 61 s of health
    CHECK_EQ(w.attempts(), 0);
    (void)w.look(faultedRadio(), 100.0);
    const Order fresh = w.look(faultedRadio(), 102.0);
    CHECK_EQ(fresh.attempt, 1);
    CHECK(fresh.step == Step::Start);
}

void aLostRadioIsOpenedAgain() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    CHECK(w.look(lostRadio(), 1.0).step == Step::None);                       // the generator "running" is not the radio running
    CHECK(w.state() == WatchState::Fault);
    const Order first = w.look(lostRadio(), 3.0);
    CHECK(first.step == Step::Reopen);
    CHECK(first.sourceId == "rtlsdr:serial=0001");
    const Order second = w.look(lostRadio(), 8.0);
    CHECK(second.step == Step::Rescan);                                       // the list may not have it yet: look again
    const Order third = w.look(lostRadio(), 18.0);
    CHECK(third.step == Step::Reopen);
    // an open in flight is waited for, however long it takes
    RadioLook opening = lostRadio();
    opening.opening = true;
    for (double t = 19.0; t < 100.0; t += 1.0) { CHECK(w.look(opening, t).step == Step::None); }
    CHECK(w.look(lostRadio(), 100.5).step == Step::None);                     // and the delay runs again from its end
}

// A radio pulled out mid-stream can stay installed and FAULTED. One put back may not be in the engine's list until it looks again, so the tries must look too.
void aRadioThatStaysFaultedIsLookedForAgain() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    std::vector<Step> steps;
    for (double t = 1.0; t < 600.0 && steps.size() < 6; t += 0.25) {
        const Order o = w.look(faultedRadio(), t);
        if (o.step != Step::None) { steps.push_back(o.step); }
    }
    CHECK((steps == std::vector<Step>{Step::Start, Step::Reopen, Step::Rescan, Step::Reopen, Step::Rescan, Step::Reopen}));
}

void aStartWithTheRadioNotReady() {
    // start with Windows: the saved radio was not there yet when the program started; vehicle.json's radio is what is held to
    ReceiveWatchdog w;
    w.want("airspy:serial=ABCD");
    const Order start = w.look(lostRadio(), 0.0);
    CHECK(start.step == Step::None);
    const Order o = w.look(lostRadio(), 2.0);
    CHECK(o.step == Step::Reopen);
    CHECK(o.sourceId == "airspy:serial=ABCD");
}

void aStopIsNotAFault() {
    ReceiveWatchdog w;
    w.want();
    (void)w.look(healthyRadio(), 0.0);
    // vehicle mode's own STOP
    w.userStop();
    for (double t = 1.0; t < 200.0; t += 1.0) { CHECK(w.look(faultedRadio(), t).step == Step::None); }
    CHECK(w.state() == WatchState::Stopped);
    // START again: at once
    w.want();
    CHECK(w.look(stoppedRadio(), 201.0).step == Step::Start);
    (void)w.look(healthyRadio(), 202.0);
    // stopped by somebody else, cleanly, with its radio still there: left stopped
    for (double t = 203.0; t < 300.0; t += 1.0) { CHECK(w.look(stoppedRadio(), t).step == Step::None); }
    CHECK(w.state() == WatchState::Stopped);
    CHECK(!w.wanted());
    // ...even just after a fault was put right: the count of tries is still held, and the stop is still somebody's
    w.want();
    (void)w.look(healthyRadio(), 300.0);
    (void)w.look(faultedRadio(), 300.5);
    CHECK(w.look(faultedRadio(), 302.5).step == Step::Start);
    (void)w.look(healthyRadio(), 303.0);
    CHECK(w.attempts() > 0);
    for (double t = 304.0; t < 400.0; t += 1.0) { CHECK(w.look(stoppedRadio(), t).step == Step::None); }
    CHECK(!w.wanted());
    // and leaving vehicle mode ends everything
    w.want();
    (void)w.look(healthyRadio(), 401.0);
    w.disarm();
    for (double t = 402.0; t < 500.0; t += 1.0) { CHECK(w.look(faultedRadio(), t).step == Step::None); }
    CHECK(w.state() == WatchState::Idle);
}

void theGeneratorNeedsNoRadio() {
    ReceiveWatchdog w;
    w.want();
    const RadioLook gen{true, false, false, false, ""};
    (void)w.look(gen, 0.0);
    CHECK(w.state() == WatchState::Receiving);
    RadioLook dead = gen;
    dead.faulted = true;
    (void)w.look(dead, 1.0);
    for (double t = 3.0; t < 200.0; t += 1.0) {
        const Order o = w.look(dead, t);
        CHECK(o.step == Step::None || o.step == Step::Start);
    }
}

// ---- night -------------------------------------------------------------------------------------------------------------------------
void nightIsRedAlone() {
    // a dark picture keeps its shape: brighter stays brighter, in red alone
    std::vector<std::uint8_t> dark{10, 10, 10, 255, 20, 30, 60, 255, 200, 200, 200, 128, 0, 0, 0, 255};
    nightTint(dark.data(), 4);
    for (std::size_t i = 0; i < 4; ++i) {
        CHECK_EQ(static_cast<int>(dark[i * 4 + 1]), 0);
        CHECK_EQ(static_cast<int>(dark[i * 4 + 2]), 0);
    }
    CHECK(dark[8] > dark[4] && dark[4] >= dark[0]);
    // a dark basemap's land and sea (greys about 32 and 15) stay apart enough to be seen
    std::vector<std::uint8_t> landSea{29, 32, 38, 255, 14, 15, 18, 255};
    nightTint(landSea.data(), 2);
    CHECK(landSea[0] >= landSea[4] + 24);
    CHECK(dark[8] <= 180);
    CHECK_EQ(static_cast<int>(dark[11]), 128);                                // alpha is left alone
    // a light picture (most basemaps) is turned dark: white land must not light up the cab
    std::vector<std::uint8_t> light;
    for (int i = 0; i < 90; ++i) { light.insert(light.end(), {240, 238, 232, 255}); }
    for (int i = 0; i < 10; ++i) { light.insert(light.end(), {40, 40, 40, 255}); }
    nightTint(light.data(), 100);
    CHECK(light[0] <= 30);                       // the land is nearly black
    CHECK(light[95 * 4] > light[0] + 80);        // the dark lettering is now the bright part
    nightTint(nullptr, 0);                       // nothing, safely
}

// ---- start with Windows ------------------------------------------------------------------------------------------------------------
void startWithWindows() {
    const auto c = autostartCommand("C:\\Program Files\\FoxSDR\\foxsdr-slint.exe");
    CHECK(c.has_value());
    CHECK(c && *c == "\"C:\\Program Files\\FoxSDR\\foxsdr-slint.exe\" --vehicle");
    CHECK(!autostartCommand("").has_value());
    CHECK(!autostartCommand("C:\\a\"b\\x.exe").has_value());
    // the 260-character limit of a Run value: the quotes, the space and the argument are 12 of them
    CHECK(autostartCommand(std::string(248, 'a')).has_value());
    CHECK(!autostartCommand(std::string(249, 'a')).has_value());

    MemoryAutostart m;
    const std::string exe = "C:\\x\\foxsdr-slint.exe";
    CHECK(!autostartOn(m, exe));
    CHECK(setAutostart(m, exe, true));
    CHECK(m.value && *m.value == "\"C:\\x\\foxsdr-slint.exe\" --vehicle");
    CHECK(autostartOn(m, exe));
    CHECK(!autostartOn(m, "D:\\other\\foxsdr-slint.exe"));                    // another copy's entry reads as off here
    CHECK(setAutostart(m, exe, false));
    CHECK(!m.value.has_value());
    CHECK(!setAutostart(m, std::string(300, 'a'), true));
    CHECK(!m.value.has_value());
}

// ---- NOTHING ABOUT THE NOTICE LEAVES THE COMPUTER (a source scan; tests/test_vehicle_private.cpp holds the behaviour) ----------
void nothingReportsIt(const fs::path& src) {
    int scanned = 0;
    for (const char* rel : {"core/telemetry.cpp", "core/telemetry.hpp", "core/diag_report.cpp", "core/diag_log.cpp", "core/crash_upload.cpp", "core/issue_report.cpp",
                            "core/feature_request.cpp", "core/health_events.cpp", "slint/tester_host.cpp", "slint/diag_copy.cpp"}) {
        const std::string text = slurp(src / rel);
        if (text.empty()) { continue; }
        ++scanned;
        for (const char* word : {"vehicle.json", "slintvehicle", "vehicle_logic", "noticeAccepted"}) { CHECK(text.find(word) == std::string::npos); }
    }
    CHECK(scanned >= 8);
    // and the vehicle units write no log line at all, so no log tail can carry the notice, its date or the fact of it
    for (const char* rel : {"slint/vehicle_logic.cpp", "slint/vehicle_publish.cpp", "slint/vehicle_win.cpp"}) {
        const std::string text = slurp(src / rel);
        CHECK(!text.empty());
        for (const char* word : {"diagLog", "diagWarn", "diagLogf", "diagWarnf", "std::fprintf(stderr", "std::printf"}) { CHECK(text.find(word) == std::string::npos); }
    }
}

}  // namespace

int main(int argc, char** argv) {
    theOwnersWords();
    notTickedMeansNoVehicleMode();
    tickedEntersAndSurvivesARestart();
    damagedOrForeignFileAsksAgain();
    noSettingsFileKeepsInMemory();
    startsAStoppedReceiverAtOnce();
    restartsAfterAFault();
    neverGivesUp();
    aHealthySpellStartsTheCountAgain();
    aLostRadioIsOpenedAgain();
    aRadioThatStaysFaultedIsLookedForAgain();
    aStartWithTheRadioNotReady();
    aStopIsNotAFault();
    theGeneratorNeedsNoRadio();
    nightIsRedAlone();
    startWithWindows();
    if (argc > 1) { nothingReportsIt(fs::path(argv[1])); }
    return testSummary("test_slint_host_vehicle");
}
