// test_vehicle_watchdog.cpp - VEHICLE MODE against the REAL engine (CV1c): src/slint/vehicle_drive.hpp, driven through the C table as the window drives it.
//
// What this holds: entering the mode holds the engine to receive and starts a stopped receiver; an INJECTED FAULT (the engine's test.fault hook: the receiver stops
// and reads FAULTED, as a radio pulled mid-stream does) is put right with no one asked; again for a second fault; STOP RECEIVE stays stopped through a fault; a stop
// made elsewhere is left alone; leaving the mode lifts the hold and restarts nothing; nothing keys while the mode is on. The receiver is the built-in signal
// generator: no radio, no device.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#include "check.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_api_serial.hpp"
#include "vehicle_drive.hpp"

using testing::cmd;
using testing::kAllGrants;
using foxsdr::slintvehicle::Driver;
using foxsdr::slintvehicle::WatchState;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

bool running(testing::Session& s) { return (s.state().flags & FOXAPI_RX_RUNNING) != 0u; }
bool faulted(testing::Session& s) { return (s.state().flags & FOXAPI_RX_FAULTED) != 0u; }

// The window's loop: a heartbeat, the driver's tick, a short sleep; until `done` or `seconds` pass. Answers whether `done` held.
bool drive(Driver& d, testing::Session& s, double seconds, const std::function<bool()>& done) {
    const double end = nowS() + seconds;
    while (nowS() < end) {
        s.beat();
        d.tick(nowS());
        if (done()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    return done();
}

void inject(testing::Session& s, const char* what) {
    CHECK_EQ(s.run(cmd(FOXAPI_OP_SETTING_SET, 0, 0, (std::string("test.fault=") + what).c_str())).status(), FOXAPI_OK);
}

void theWatchdogRestartsReceive() {
    engine_api_test::SerialEngine e(api(), "testHooks=1");
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    Driver d(api(), s.raw());

    // (the engine starts its receiver by itself; it is stopped first, so that the mode's own first start is what is seen)
    CHECK_EQ(s.run(cmd(FOXAPI_OP_RUN, 0, 0)).status(), FOXAPI_OK);
    CHECK(!running(s));
    d.enter("", false);
    CHECK(drive(d, s, 8.0, [&] { return running(s) && d.state() == WatchState::Receiving && d.holdConfirmed(); }));

    // THE INJECTED FAULT
    inject(s, "the radio stopped answering (injected)");
    CHECK(faulted(s));
    CHECK(!running(s));
    const double at = nowS();
    CHECK(drive(d, s, 12.0, [&] { return running(s) && !faulted(s) && d.state() == WatchState::Receiving; }));
    const double took = nowS() - at;
    CHECK(took >= 1.5);    // the first try waits its 2 s, so a fault that clears itself is left to
    CHECK(took < 12.0);
    CHECK(d.restarts() >= 2u);

    // AND AGAIN
    inject(s, "again");
    CHECK(drive(d, s, 20.0, [&] { return running(s) && !faulted(s); }));

    // STOP RECEIVE stays stopped, fault or no fault
    d.setReceive(false);
    CHECK(drive(d, s, 5.0, [&] { return !running(s); }));
    inject(s, "while stopped");
    (void)drive(d, s, 4.0, [] { return false; });
    CHECK(!running(s));
    CHECK(d.state() == WatchState::Stopped);
    CHECK(!d.receiveWanted());

    // START RECEIVE: at once
    d.setReceive(true);
    CHECK(drive(d, s, 8.0, [&] { return running(s) && !faulted(s); }));

    // a stop made elsewhere (no fault) is left alone
    (void)drive(d, s, 0.5, [] { return false; });
    CHECK_EQ(s.run(cmd(FOXAPI_OP_RUN, 0, 0)).status(), FOXAPI_OK);
    (void)drive(d, s, 5.0, [] { return false; });
    CHECK(!running(s));
    CHECK(!d.receiveWanted());   // the key offers START

    // LEAVING lifts the hold and restarts nothing
    d.setReceive(true);
    CHECK(drive(d, s, 8.0, [&] { return running(s); }));
    d.leave();
    CHECK(drive(d, s, 3.0, [&] { return !d.holdConfirmed(); }));
    inject(s, "after leaving");
    (void)drive(d, s, 5.0, [] { return false; });
    CHECK(!running(s));
}

void nothingKeysInTheMode() {
    engine_api_test::SerialEngine e(api(), "testHooks=1");
    testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
    Driver d(api(), s.raw());
    d.enter("", false);
    CHECK(drive(d, s, 8.0, [&] { return running(s) && d.holdConfirmed(); }));
    s.beat();
    CHECK_EQ(s.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_DENIED);
    CHECK((s.state().flags & FOXAPI_RX_TX_KEYED) == 0u);
    d.leave();
}

// NOTHING ABOUT THE NOTICE REACHES A REPORT (the behaviour; tests/test_slint_host_vehicle.cpp holds the sources). The mode is run from a profile whose vehicle.json
// carries an acceptance with a marked date and version. Everything a report is made from is then searched: the log ring both report families are cut from, and
// every file the run left in the profile except vehicle.json itself.
void nothingAboutTheNoticeIsLoggedOrQueued() {
    namespace fs = std::filesystem;
    const fs::path profile = fs::path(std::getenv("APPDATA") != nullptr ? std::getenv("APPDATA") : ".") / "private";
    fs::create_directories(profile);
    const std::string configPath = (profile / "config.json").string();
    {
        foxsdr::slintvehicle::SettingsStore store(foxsdr::slintvehicle::settingsPathFor(configPath));
        foxsdr::slintvehicle::Settings v;
        v.accepted = foxsdr::slintvehicle::Acceptance{foxsdr::slintvehicle::kNotice, foxsdr::slintvehicle::kNoticeLine, "1987-06-05", "7.7.7-marked"};
        CHECK(store.set(v));
    }
    {
        engine_api_test::SerialEngine e(api(), "testHooks=1");
        testing::Session s(api(), e.raw(), FOXAPI_SESSION_LOCAL, kAllGrants);
        foxsdr::slintvehicle::SettingsStore store(foxsdr::slintvehicle::settingsPathFor(configPath));
        foxsdr::slintvehicle::Gate gate(store);
        CHECK(gate.requestEnter() == foxsdr::slintvehicle::GateState::On);   // the marked acceptance is the one in force
        Driver d(api(), s.raw());
        d.enter("", false);
        CHECK(drive(d, s, 8.0, [&] { return running(s) && d.holdConfirmed(); }));
        inject(s, "a fault (injected)");
        CHECK(drive(d, s, 12.0, [&] { return running(s) && !faulted(s); }));
        s.beat();
        (void)s.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));   // a refusal too, in case its words are logged
        d.leave();
        (void)drive(d, s, 0.5, [] { return false; });
    }
    const std::vector<std::string> marks = {"1987-06-05", "7.7.7-marked", "certified", "vehicle", "Vehicle", "I understand"};
    std::size_t searched = 0;
    using Log = cascade::core::DiagLog;
    for (const auto family : {Log::ReportFamily::Usage, Log::ReportFamily::Diagnostics}) {
        for (const std::string& line : Log::instance().ringSnapshotFor(family)) {
            ++searched;
            for (const std::string& mark : marks) {
                CHECK(line.find(mark) == std::string::npos);
                if (line.find(mark) != std::string::npos) { std::printf("      log line carries '%s'\n      ", mark.c_str()); std::puts(line.c_str()); }
            }
        }
    }
    CHECK(searched > 0u);   // or the search proved nothing
    // the acceptance is in its own file and in no other
    std::error_code ec;
    int kept = 0;
    for (fs::recursive_directory_iterator it(profile.parent_path(), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec)) { continue; }
        std::ifstream in(it->path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (it->path().filename() == "vehicle.json") {
            ++kept;
            continue;
        }
        for (const char* mark : {"1987-06-05", "7.7.7-marked", "certified navigation"}) { CHECK(text.find(mark) == std::string::npos); }
    }
    CHECK_EQ(kept, 1);
}

}  // namespace

// REVIEW R3 (engine 7): the engine files a failed-open report only for try number 1 of an unattended series (the tries after it are counted, not sent). For a radio that
// faulted but is still installed the watchdog's try 1 is a plain START, so its first REOPEN carried number 2 and a vehicle whose reopens all fail filed no failed-open report at
// all. The REOPEN orders are numbered from 1 now; the pure watchdog is driven by hand, no engine.
void theFirstReopenOfAFaultedRadioIsTryOne() {
    using foxsdr::slintvehicle::Order;
    using foxsdr::slintvehicle::RadioLook;
    using foxsdr::slintvehicle::ReceiveWatchdog;
    using foxsdr::slintvehicle::Step;
    const auto reopens = [](bool lost) {
        ReceiveWatchdog w;
        w.want("rtlsdr:serial=00000001");
        RadioLook good;
        good.running = true;
        good.deviceOpen = true;
        good.sourceId = "rtlsdr:serial=00000001";
        double t = 0.0;
        (void)w.look(good, t);                    // healthy once: the radio is the one to hold to
        RadioLook bad;
        bad.running = false;
        bad.faulted = !lost;                      // faulted but still installed, or gone from the bus
        bad.deviceOpen = !lost;
        bad.sourceId = good.sourceId;
        std::vector<Order> reopen;
        std::vector<Step> steps;
        for (int i = 0; i < 12; ++i) {
            t += 100.0;                           // far past every delay: each look is due
            const Order o = w.look(bad, t);
            if (o.step != Step::None) { steps.push_back(o.step); }
            if (o.step == Step::Reopen) { reopen.push_back(o); }
        }
        return std::make_pair(reopen, steps);
    };
    // a faulted radio that is still installed: Start, then Reopen, Rescan, Reopen...
    {
        const auto [reopen, steps] = reopens(false);
        CHECK(steps.size() >= 4u);
        CHECK(steps[0] == Step::Start);
        CHECK(steps[1] == Step::Reopen);
        CHECK(reopen.size() >= 2u);
        if (reopen.size() >= 2u) {
            CHECK_EQ(reopen[0].attempt, 1);       // RED today: 2
            CHECK_EQ(reopen[1].attempt, 2);
            CHECK(reopen[0].sourceId == "rtlsdr:serial=00000001");
        }
    }
    // a radio gone from the bus: the first order is a Reopen, as it always was
    {
        const auto [reopen, steps] = reopens(true);
        CHECK(steps[0] == Step::Reopen);
        CHECK(reopen.size() >= 2u);
        if (reopen.size() >= 2u) {
            CHECK_EQ(reopen[0].attempt, 1);
            CHECK_EQ(reopen[1].attempt, 2);
        }
    }
}

int main() {
    engine_api_test::hermetic("vehicle_watchdog");
    theFirstReopenOfAFaultedRadioIsTryOne();
    theWatchdogRestartsReceive();
    nothingKeysInTheMode();
    nothingAboutTheNoticeIsLoggedOrQueued();
    return check::finish("test_vehicle_watchdog");
}
