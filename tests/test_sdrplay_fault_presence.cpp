// "SDRplay API Service - not installed" is a fault only on a computer that has something of SDRplay's.
//
// THE FIELD DATA (the radio journal, read 2026-11-27 and again 2026-11-30): 42 session_fault rows saying the service is "not installed", from 10
// installs that never showed an SDRplay radio. An sdrplay_api library that loads on such a computer makes the driver ask the service, the service is
// not there, and FoxSDR reported that as a fault of the person's.
//
// THE RULE. A service that is not running is reported when the computer has the service itself (installed, whatever state it is in), SDRplay's API
// library where SDRplay's installer puts it, or an RSP on the USB bus. With none of the three it is logged and not reported. So a computer with an
// SDRplay and a stopped service still reports.
//
// Real reporter, stand-in server (tests/radio_report_rig.hpp). The service's state and what the computer has are the two test seams: no SDRplay
// software and no radio is needed, and Windows is not asked to change anything.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/sdrplay_service.hpp"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "radio_report_rig.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"

namespace src = cascade::source;
using src::SdrPlayPresence;
using src::SdrPlayServiceState;
using src::SdrPlayServiceStatus;

namespace {

SdrPlayServiceStatus notInstalled() {
    SdrPlayServiceStatus s;
    s.state = SdrPlayServiceState::NotInstalled;
    return s;
}
SdrPlayServiceStatus found(SdrPlayServiceState state) {
    SdrPlayServiceStatus s;
    s.state = state;
    s.startType = src::SdrPlayServiceStart::Manual;
    s.serviceName = "SDRplayAPIService";
    return s;
}
SdrPlayServiceStatus queryFailed() {
    SdrPlayServiceStatus s;
    s.state = SdrPlayServiceState::QueryFailed;
    s.win32Error = 5;
    return s;
}

const SdrPlayPresence kNothing{false, false};
const SdrPlayPresence kRadioOnly{true, false};
const SdrPlayPresence kLibraryOnly{false, true};

void computerHas(const SdrPlayPresence& p) {
    src::setSdrPlayPresenceQueryForTest([p] { return p; });
}

int logLines(const std::string& needle, bool warningsOnly = false) {
    int n = 0;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(needle) != std::string::npos && (!warningsOnly || l.find("warn") != std::string::npos)) { ++n; }
    }
    return n;
}

// The reporter folds a second service fault of the same kind within ten seconds of REAL time into the first (core/radio_events.cpp admitCall), so a
// case that must see its own message come out of the reporter waits that out. Only two cases need to; the others are told apart by the warning line,
// which is written by the same branch that reports.
void waitOutTheReportersFold() { std::this_thread::sleep_for(std::chrono::milliseconds(10200)); }

// One note of `status` on a computer that has `presence`, through the call the driver makes where an Open has failed; the session_fault messages it
// raised.
std::vector<nlohmann::json> faultsFor(const SdrPlayServiceStatus& status, const SdrPlayPresence& presence) {
    rrrig::Rig rig;
    cascade::core::DiagLog::instance().resetForTest();
    src::sdrPlayServiceResetNoteForTest();
    computerHas(presence);
    src::setSdrPlayServiceQueryForTest([status] { return status; });
    (void)src::querySdrPlayServiceAndNote();
    return rrrig::ofKind(rig.flush(), "session_fault");
}

void testNoSdrPlayAtAllReportsNothing() {
    std::printf("-- no service, no library, no radio\n");
    const std::vector<nlohmann::json> sf = faultsFor(notInstalled(), kNothing);
    CHECK(sf.empty());
    // It is still written down for a diagnostics bundle - as information, not as a warning.
    CHECK(logLines("SDRplay API Service - not installed") == 1);
    CHECK(logLines("SDRplay API Service - not installed", true) == 0);

    // The same when Windows could not be asked about the service at all.
    CHECK(faultsFor(queryFailed(), kNothing).empty());
}

void testAComputerWithAnSdrPlayStillReports() {
    std::printf("-- a radio, a library or the service itself: reported\n");
    // The radio is plugged in and there is no service: that owner needs telling, and so do we.
    std::vector<nlohmann::json> sf = faultsFor(notInstalled(), kRadioOnly);
    CHECK(sf.size() == 1);
    if (sf.size() == 1) {
        CHECK(sf[0]["body"]["service"] == "sdrplay");
        CHECK(sf[0]["body"]["reason"] == "not installed");
        CHECK(sf[0]["body"]["phase"] == "gave-up");
    }
    CHECK(logLines("SDRplay API Service - not installed", true) == 1);

    // SDRplay's API is installed (its library where its installer puts it) and the service is missing.
    (void)faultsFor(notInstalled(), kLibraryOnly);
    CHECK(logLines("SDRplay API Service - not installed", true) == 1);

    // The service is installed and stopped, with no radio in sight: a PC with an SDRplay and a stopped service still reports.
    waitOutTheReportersFold();
    sf = faultsFor(found(SdrPlayServiceState::Stopped), kNothing);
    CHECK(sf.size() == 1);
    if (sf.size() == 1) { CHECK(sf[0]["body"]["reason"] == "stopped, manual start (SDRplayAPIService)"); }
    CHECK(logLines("SDRplay API Service - stopped", true) == 1);

    (void)faultsFor(queryFailed(), kRadioOnly);
    CHECK(logLines("SDRplay API Service - query failed", true) == 1);
}

void testARunningServiceIsNeverAFault() {
    std::printf("-- running\n");
    CHECK(faultsFor(found(SdrPlayServiceState::Running), SdrPlayPresence{true, true}).empty());
    SdrPlayServiceStatus notWindows;
    CHECK(faultsFor(notWindows, SdrPlayPresence{true, true}).empty());
}

// A radio plugged in AFTER the state was first seen: the state has not changed, but it is now a fault - and it is said once.
void testARadioPluggedInLaterIsReportedOnce() {
    std::printf("-- the radio arrives after the first look\n");
    waitOutTheReportersFold();
    rrrig::Rig rig;
    cascade::core::DiagLog::instance().resetForTest();
    src::sdrPlayServiceResetNoteForTest();
    computerHas(kNothing);
    CHECK(src::noteSdrPlayServiceStatus(notInstalled()));
    CHECK(!src::noteSdrPlayServiceStatus(notInstalled()));      // once per state, not once per scan
    CHECK(rrrig::ofKind(rig.flush(), "session_fault").empty());

    computerHas(kRadioOnly);
    CHECK(src::noteSdrPlayServiceStatus(notInstalled()));
    CHECK(rrrig::ofKind(rig.flush(), "session_fault").size() == 1);
    CHECK(!src::noteSdrPlayServiceStatus(notInstalled()));      // said: not said again
    computerHas(kNothing);                                      // ...nor does unplugging it unsay or repeat anything
    CHECK(!src::noteSdrPlayServiceStatus(notInstalled()));
    CHECK(logLines("SDRplay API Service - not installed", true) == 1);
}

void testTheRuleByItself() {
    using src::sdrPlayServiceFaultWorthReporting;
    CHECK(!sdrPlayServiceFaultWorthReporting(notInstalled(), kNothing));
    CHECK(sdrPlayServiceFaultWorthReporting(notInstalled(), kRadioOnly));
    CHECK(sdrPlayServiceFaultWorthReporting(notInstalled(), kLibraryOnly));
    CHECK(sdrPlayServiceFaultWorthReporting(found(SdrPlayServiceState::Stopped), kNothing));
    CHECK(sdrPlayServiceFaultWorthReporting(found(SdrPlayServiceState::Paused), kNothing));
    CHECK(!sdrPlayServiceFaultWorthReporting(found(SdrPlayServiceState::Running), kRadioOnly));
    CHECK(!sdrPlayServiceFaultWorthReporting(SdrPlayServiceStatus{}, kRadioOnly));   // not Windows: nothing was asked
    CHECK(!sdrPlayServiceFaultWorthReporting(queryFailed(), kNothing));
    CHECK(sdrPlayServiceFaultWorthReporting(queryFailed(), kLibraryOnly));
}

// The ids the USB question asks for: SDRplay's, as core/radio_setup.cpp's table has them.
void testTheRealQuestion() {
    std::printf("-- this computer\n");
    src::setSdrPlayPresenceQueryForTest({});
    const auto t0 = std::chrono::steady_clock::now();
    const SdrPlayPresence p = src::querySdrPlayPresence();
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    std::printf("this computer: RSP on the bus=%d, SDRplay's library installed=%d (asked in %lld ms)\n", p.radio ? 1 : 0, p.apiLibrary ? 1 : 0, ms);
#ifdef _WIN32
    std::error_code ec;
    CHECK(p.apiLibrary == std::filesystem::is_regular_file(src::sdrPlayApiDllPath(), ec));
#else
    CHECK(!p.apiLibrary);
#endif
    const std::vector<cascade::usb::UsbId>& ids = src::sdrPlayUsbIds();
    CHECK(ids.size() == 7);
    for (const cascade::usb::UsbId& id : ids) { CHECK(id.vid == 0x1df7); }
}

}  // namespace

int main() {
    testTheRuleByItself();
    testNoSdrPlayAtAllReportsNothing();
    testAComputerWithAnSdrPlayStillReports();
    testARunningServiceIsNeverAFault();
    testARadioPluggedInLaterIsReportedOnce();
    testTheRealQuestion();
    src::setSdrPlayServiceQueryForTest({});
    src::setSdrPlayPresenceQueryForTest({});
    src::sdrPlayServiceResetNoteForTest();
    return testSummary("test_sdrplay_fault_presence");
}
