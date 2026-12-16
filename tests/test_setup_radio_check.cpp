// Tests for core/setup_radio_check.hpp - the first-run setup's radio check (0.99.121, lane RK1).
//
// Every path of the owner's screens 2 to 8b runs here with NO radio, NO Windows prompt and NO real clock: the inventory, the open, the listen, the driver install and the clock are all
// stand-ins handed to the model (Hooks). Nothing is opened, installed, sent or shown.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_radio_check.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "core/driver_policy.hpp"
#include "core/radio_setup.hpp"
#include "core/sys_first_run.hpp"
#include "core/udev_rules.hpp"
#include "core/winusb_install.hpp"
#include "test_check.hpp"

namespace rs = cascade::core::radiosetup;
namespace sc = cascade::core::setupcheck;
namespace wu = cascade::core::winusb;
namespace fs = std::filesystem;

namespace {

bool has(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

// --- machines --------------------------------------------------------------------------
rs::UsbNode node(std::uint16_t vid, std::uint16_t pid, const char* deviceId, int iface, const char* service, unsigned problem = 0) {
    rs::UsbNode n;
    n.vid = vid;
    n.pid = pid;
    n.deviceId = deviceId;
    n.interfaceNumber = iface;
    n.isDeviceNode = iface < 0;
    n.service = service;
    n.problemCode = problem;
    if (iface == 0) { n.instanceId = std::string(deviceId) + "&MI_00"; }
    return n;
}

rs::Inventory bus() {
    rs::Inventory inv;
    inv.probed = true;
    inv.usbListed = true;
    inv.nativeChecked = true;
    return inv;
}

// A composite RTL2832U dongle. `winusb` false: the television driver on interface 0 (the one FoxSDR installs over).
void addRtl(rs::Inventory& inv, const char* deviceId, bool winusb) {
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, -1, "usbccgp"));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 0, winusb ? "WinUSB" : "RTL2832UUSB"));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 1, "", 28));
    if (winusb) {
        inv.visible.push_back("rtlsdr");
        inv.visibleCount += 1;
    }
}

void addRsp(rs::Inventory& inv, bool dll, bool serviceInstalled, bool running) {
    inv.usb.push_back(node(0x1df7, 0x3030, "USB\\VID_1DF7&PID_3030\\A", -1, "WinUSB"));
    inv.sdrplay.dllFound = dll;
    inv.sdrplay.servicePresent = serviceInstalled;
    inv.sdrplay.serviceRunning = running;
    if (dll && running) {
        inv.visible.push_back("sdrplay");
        inv.visibleCount += 1;
    }
}

void addUsrp(rs::Inventory& inv, bool uhd) {
    inv.usb.push_back(node(0x2500, 0x0020, "USB\\VID_2500&PID_0020\\B", -1, "WinUSB"));
    inv.uhdRuntime = uhd;
    inv.soapyChecked = true;
    if (uhd) {
        inv.visible.push_back("usrp");
        inv.visibleCount += 1;
    }
}

// --- the stand-in world --------------------------------------------------------------------
struct World {
    rs::Inventory inv = bus();
    sc::LinuxInventory lin;
    std::int64_t now = 1000;

    // what a radio does when opened / listened to (by family)
    sc::OpenResult openResult{sc::OpenStatus::Opened, "", "", 2.4e6};
    sc::ListenResult listenResult{true, sc::Level::Strong, ""};
    std::function<sc::ListenResult(int look)> listenByLook;
    int opens = 0;
    int listens = 0;
    std::vector<int> looks;
    int releases = 0;
    int inventoryReads = 0;

    // the driver install stand-in: what it returns and what it does to the machine
    wu::Result installResult{wu::Outcome::Installed, "stand-in", false};
    std::function<void(World&)> onInstall;
    int installs = 0;
    std::string installedOn;

    int persistCalls = 0;
    bool persisted = false;

    sc::Hooks hooks(sc::Platform p = sc::Platform::Windows) {
        sc::Hooks h;
        h.platform = p;
        h.inventory = [this] { ++inventoryReads; return inv; };
        h.linuxInventory = [this] { ++inventoryReads; return lin; };
        h.open = [this](const sc::Candidate&) { ++opens; return openResult; };
        h.listen = [this](const sc::Candidate&, int look) {
            ++listens;
            looks.push_back(look);
            return listenByLook ? listenByLook(look) : listenResult;
        };
        h.release = [this](const sc::Candidate&) { ++releases; };
        h.installDriver = [this](const std::string& id) {
            ++installs;
            installedOn = id;
            if (onInstall) { onInstall(*this); }
            return installResult;
        };
        h.nowMs = [this] { return now; };
        h.persistNotReady = [this](bool b) { ++persistCalls; persisted = b; };
        return h;
    }
};

// Runs the worker `n` times, the clock moving `dt` ms before each.
void run(sc::RadioCheck& rc, World& w, int n, std::int64_t dt = 100) {
    for (int i = 0; i < n; ++i) {
        w.now += dt;
        rc.step();
    }
}

bool offers(const sc::Snapshot& s, sc::Button b) {
    for (const sc::Offer& o : s.offers) {
        if (o.button == b) { return true; }
    }
    return false;
}
std::vector<sc::Button> offered(const sc::Snapshot& s) {
    std::vector<sc::Button> v;
    for (const sc::Offer& o : s.offers) { v.push_back(o.button); }
    return v;
}
using B = sc::Button;
using V = sc::Verdict;
using RS = sc::RowState;

// A check that has started and run once.
struct Rig {
    World w;
    sc::RadioCheck rc;
    explicit Rig(const World& base, sc::RadioCheck::Mode m = sc::RadioCheck::Mode::Setup, sc::Platform p = sc::Platform::Windows) : w(base), rc(w.hooks(p), m) {}
};

// (Rig copies the World, then its hooks must point at the copy: build it in place.)
struct Fixture {
    World w;
    std::unique_ptr<sc::RadioCheck> rc;
    explicit Fixture(sc::RadioCheck::Mode m = sc::RadioCheck::Mode::Setup, sc::Platform p = sc::Platform::Windows) : rc(std::make_unique<sc::RadioCheck>(w.hooks(p), m)) {}
    void go(int steps = 3) { rc->start(); run(*rc, w, steps); }
    sc::Snapshot s() const { return rc->snapshot(); }
};

// ------------------------------------------------------------------------------------------------

void testReadyRadioGoesStraightThrough() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/true);
    f.rc->start();
    CHECK(f.s().verdict == V::Checking);          // before the worker has run: screen 2
    CHECK(f.s().rows.size() == 4);
    CHECK(offered(f.s()).empty());                // nothing to press while it checks
    run(*f.rc, f.w, 3);
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::Ready);
    CHECK(s.rows.size() == 4);
    for (const sc::Row& r : s.rows) { CHECK(r.state == RS::Good); CHECK(!r.label.empty()); }
    CHECK(has(s.rows[0].text, "RTL-SDR"));
    CHECK(has(s.rows[1].text, "WinUSB"));
    CHECK(has(s.rows[2].text, "2.4"));            // "2.4 million samples a second"
    CHECK(has(s.rows[3].text, "Strong"));
    CHECK(offered(s) == std::vector<B>{B::Next});
    CHECK(s.selected == 0);
    CHECK(s.radios.size() == 1 && s.radios[0].usable());
    CHECK(f.w.opens == 1);
    CHECK(f.w.releases == 1);                     // what was opened to test is closed again
    CHECK(f.w.installs == 0);
    f.rc->press(B::Next);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::Done);
}

void testNoRadioOffersCheckAgainAndTheWayOnAtOnce() {
    Fixture f;
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::NoRadio);
    CHECK(s.rows[0].state == RS::Failed);
    CHECK(s.rows[1].state == RS::Waiting && s.rows[2].state == RS::Waiting && s.rows[3].state == RS::Waiting);
    CHECK(offered(s) == (std::vector<B>{B::CheckAgain, B::DontHaveRadio}));
    CHECK(s.watching);                            // "the same check runs by itself whenever a radio is plugged in"
    CHECK(f.w.opens == 0);
    f.rc->press(B::DontHaveRadio);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::NoRadioYet);
    CHECK(f.w.persistCalls == 0 || !f.w.persisted); // "no radio yet" is a fact, not a fault: no "radio not ready" flag
}

// A RADIO PLUGGED IN LATER IS TESTED BY ITSELF: the arrival watcher's callback, no button.
void testAnArrivalIsTestedByItself() {
    Fixture f;
    f.go();
    CHECK(f.s().verdict == V::NoRadio);
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.rc->deviceChanged();
    run(*f.rc, f.w, 2, /*dt=*/10);                // far less than the watch interval: the arrival does not wait for it
    CHECK(f.s().verdict == V::Ready);
}

void testWithoutAnArrivalTheWatchStillNoticesBySlowPolling() {
    Fixture f;
    f.go();
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    run(*f.rc, f.w, 1, 10);
    CHECK(f.s().verdict == V::NoRadio);           // not yet: the interval has not passed
    run(*f.rc, f.w, 3, sc::RadioCheck::kWatchIntervalMs);
    CHECK(f.s().verdict == V::Ready);
}

// SCREENS 3 AND 4: FoxSDR installs the driver, and the radio is tested again BY ITSELF.
void testTheDriverInstallThenTheRetestRunsByItself() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/false);
    f.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\RTL\\1", true); };   // what the install does to the machine
    f.go();
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::DriverNeeded);
    CHECK(s.rows[0].state == RS::Good);
    CHECK(s.rows[1].state == RS::NeedsAction);
    CHECK(offered(s) == std::vector<B>{B::InstallDriver});   // one button, no way round it
    CHECK(!s.undoLine.empty());                   // A8: said before the install
    CHECK(f.w.installs == 0);                     // nothing is installed until the person presses
    CHECK(f.w.opens == 0);
    f.rc->press(B::InstallDriver);
    run(*f.rc, f.w, 1);
    CHECK(f.w.installs == 1);
    CHECK(!f.w.installedOn.empty());
    // ...and with NO further press it goes on to open and receive.
    run(*f.rc, f.w, 6, sc::RadioCheck::kRetestPollMs);
    s = f.s();
    CHECK(s.verdict == V::Ready);
    CHECK(f.w.installs == 1);
    CHECK(f.w.opens == 1);
    CHECK(f.w.listens >= 1);
}

void testWhileTheDriverGoesInTheRowsSayTesting() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", false);
    sc::Snapshot during;
    f.w.onInstall = [&f, &during](World&) { during = f.s(); };   // looked at from inside the install call
    f.go();
    f.rc->press(B::InstallDriver);
    run(*f.rc, f.w, 1);
    CHECK(during.verdict == V::Installing);
    CHECK(during.rows[1].state == RS::Testing);
    CHECK(offered(during).empty());               // no button while the Windows prompt is up
}

// SCREEN 6: THE WAY ON ONLY AFTER A REAL ATTEMPT FAILED.
void testARefusedInstallOffersTryAgainAndOpenWithoutARadio() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", false);
    f.w.installResult = {wu::Outcome::Cancelled, "the person said no", false};
    f.go();
    CHECK(!offers(f.s(), B::OpenWithoutRadio));   // no way round BEFORE an attempt has failed
    f.rc->press(B::OpenWithoutRadio);             // a press the snapshot did not offer is ignored
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::None);
    f.rc->press(B::InstallDriver);
    run(*f.rc, f.w, 2);
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::InstallFailed);
    CHECK(s.rows[1].state == RS::Failed);
    CHECK(offered(s) == (std::vector<B>{B::TryAgain, B::OpenWithoutRadio}));
    CHECK(has(s.panelText, "every time it starts") || has(s.panelText, "again"));
    // Try again runs the install again; this time it works.
    f.w.installResult = {wu::Outcome::Installed, "", false};
    f.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\RTL\\1", true); };
    f.rc->press(B::TryAgain);
    run(*f.rc, f.w, 6, sc::RadioCheck::kRetestPollMs);
    CHECK(f.w.installs == 2);
    CHECK(f.s().verdict == V::Ready);
}

void testOpeningWithoutARadioSetsTheNotReadyFlag() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", false);
    f.w.installResult = {wu::Outcome::Failed, "DiInstallDevice failed (Windows error 5)", false};
    f.go();
    f.rc->press(B::InstallDriver);
    run(*f.rc, f.w, 2);
    CHECK(f.s().verdict == V::InstallFailed);
    CHECK(!f.s().radioNotReady);
    f.rc->press(B::OpenWithoutRadio);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::WithoutRadio);
    CHECK(f.w.persisted);
    CHECK(f.s().radioNotReady);
}

// A RADIO THAT WORKS CLEARS THE FLAG a failed session left.
void testAWorkingRadioClearsTheFlag() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.persisted = true;
    f.go();
    CHECK(f.s().verdict == V::Ready);
    CHECK(!f.w.persisted);
    CHECK(!f.s().radioNotReady);
}

// WINDOWS INSTALLED THE DRIVER AND THE RADIO STILL DOES NOT SHOW IT: after the wait, a failure with plain words (and a restart said when Windows asked for one).
void testAnInstallThatNeverShowsIsAFailureAfterTheWait() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", false);
    f.w.installResult = {wu::Outcome::Installed, "", /*reboot=*/true};
    f.go();
    f.rc->press(B::InstallDriver);
    run(*f.rc, f.w, 1);
    CHECK(f.s().verdict == V::Retesting);
    CHECK(f.s().rows[2].state == RS::Testing);
    run(*f.rc, f.w, 4, sc::RadioCheck::kRetestPollMs);
    CHECK(f.s().verdict == V::Retesting);         // still inside the wait
    run(*f.rc, f.w, 30, sc::RadioCheck::kRetestPollMs);
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::InstallFailed);
    CHECK(has(s.panelText, "Restart the computer"));
    CHECK(offered(s) == (std::vector<B>{B::TryAgain, B::OpenWithoutRadio}));
}

// SCREEN 7: A MAKER'S SOFTWARE: say what, say where, open the page, and recheck by itself when it appears.
void testMakerSoftwareIsWatchedFor() {
    Fixture f;
    addRsp(f.w.inv, /*dll=*/false, /*svc=*/false, /*running=*/false);
    f.go();
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::MakerSoftware);
    CHECK(s.rows[1].state == RS::NeedsAction);
    CHECK(s.url == "https://www.sdrplay.com/api/");
    CHECK(has(s.panelTitle, "SDRplay"));
    CHECK(offered(s) == std::vector<B>{B::OpenDownloadPage});   // no way round, and nothing FoxSDR installs by itself
    CHECK(!s.waitingLine.empty());
    CHECK(s.watching);
    CHECK(f.w.installs == 0);
    f.rc->press(B::OpenDownloadPage);             // the window opened the page, then pressed
    run(*f.rc, f.w, 1);
    CHECK(offered(f.s()) == (std::vector<B>{B::OpenDownloadPage, B::CheckAgain}));
    // The software appears: no button.
    f.w.inv = bus();
    addRsp(f.w.inv, true, true, true);
    run(*f.rc, f.w, 3, sc::RadioCheck::kWatchIntervalMs);
    CHECK(f.s().verdict == V::Ready);
}

void testMakerSoftwareEscapeOnlyAfterAFailedCheck() {
    Fixture f;
    addRsp(f.w.inv, false, false, false);
    f.go();
    CHECK(!offers(f.s(), B::OpenWithoutRadio));
    f.rc->press(B::OpenDownloadPage);
    run(*f.rc, f.w, 1);
    CHECK(!offers(f.s(), B::OpenWithoutRadio));   // opening the page is not yet a failed attempt
    f.rc->press(B::CheckAgain);
    run(*f.rc, f.w, 2);
    CHECK(f.s().verdict == V::MakerSoftware);
    CHECK(offers(f.s(), B::OpenWithoutRadio));    // the check was really tried again and failed
    f.rc->press(B::OpenWithoutRadio);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::WithoutRadio);
    CHECK(f.w.persisted);
}

void testAStoppedSdrPlayServiceIsNotADownload() {
    Fixture f;
    addRsp(f.w.inv, /*dll=*/true, /*svc=*/true, /*running=*/false);
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::MakerSoftware);
    CHECK(s.url.empty());                         // installed already: the person is told to start the service
    CHECK(!offers(s, B::OpenDownloadPage));
    CHECK(offers(s, B::CheckAgain));
}

// USRP: no driver step FoxSDR can do. UHD missing is the maker's software; present, the test is "opens and gives samples", and a failure says what the open returned.
void testUsrpUhdMissingAndUsrpOpenFailure() {
    {
        Fixture f;
        addUsrp(f.w.inv, /*uhd=*/false);
        f.go();
        CHECK(f.s().verdict == V::MakerSoftware);
        CHECK(has(f.s().url, "ettus.com"));
        CHECK(!offers(f.s(), B::InstallDriver));
    }
    {
        Fixture f;
        addUsrp(f.w.inv, true);
        f.w.openResult = {sc::OpenStatus::Failed, "", "UHD found no device at that address", 0.0};
        f.go();
        const sc::Snapshot s = f.s();
        CHECK(s.verdict == V::OpenFailed);
        CHECK(has(s.panelText, "UHD found no device"));   // what the open returned, in plain words
        CHECK(s.rows[2].state == RS::Failed);
        CHECK(!offers(s, B::InstallDriver));
        CHECK(offered(s) == std::vector<B>{B::CheckAgain});
        f.rc->press(B::CheckAgain);
        run(*f.rc, f.w, 2);
        CHECK(offers(f.s(), B::OpenWithoutRadio));
    }
}

// SCREEN 8A: WORKS, HEARS NOTHING. Two looks, then the way on at once (not a driver fault, no trap).
void testNoSignalAfterTwoLooksOffersCarryOnAtOnce() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenResult = {true, sc::Level::None, ""};
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::NoSignal);
    CHECK(f.w.listens == sc::RadioCheck::kLooks);
    CHECK(f.w.looks == (std::vector<int>{0, 1}));
    CHECK(s.rows[2].state == RS::Good);
    CHECK(s.rows[3].state == RS::NeedsAction);
    CHECK(has(s.rows[3].text, "Nothing heard"));
    CHECK(has(s.subtitle, "antenna"));
    CHECK(offered(s) == (std::vector<B>{B::CheckAgain, B::CarryOn}));
    f.rc->press(B::CarryOn);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::CarryOn);
    CHECK(!f.w.persisted);                        // the radio works: nothing "not ready" to remember
}

// NS1's THIRD ANSWER: a look cut short by time is "could not tell yet", never "nothing heard" (and not a driver fault: the way on is shown at once, Check again beside it).
void testAnUndecidedLookIsNotNoSignal() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenResult = {true, sc::Level::None, ""};
    f.w.listenResult.undecided = true;
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::NoSignal);
    CHECK(s.undecided);
    CHECK(f.w.listens == sc::RadioCheck::kLooks);                 // looked again, as for any no-answer
    CHECK(has(s.rows[3].text, "Could not tell yet"));
    CHECK(!has(s.rows[3].text, "Nothing heard"));
    CHECK(!has(s.title, "hears nothing"));
    CHECK(!has(s.subtitle, "antenna"));                           // no accusation of the antenna
    CHECK(offered(s) == (std::vector<B>{B::CheckAgain, B::CarryOn}));
}

void testAnUndecidedFirstLookThenAHeardSecondIsReady() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenByLook = [](int look) {
        sc::ListenResult r{true, look == 0 ? sc::Level::None : sc::Level::Weak, ""};
        r.undecided = look == 0;
        return r;
    };
    f.go();
    CHECK(f.s().verdict == V::Ready);
    CHECK(!f.s().undecided);
}

void testAnUndecidedAfterAPlainNoSignalIsStillUndecided() {
    // look 0 heard nothing after a whole look, look 1 ran out of time: the LAST word is not a claim of "no signal" either way, so the screen must not say the antenna is at fault
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenByLook = [](int look) {
        sc::ListenResult r{true, sc::Level::None, ""};
        r.undecided = look == 1;
        return r;
    };
    f.go();
    CHECK(f.s().verdict == V::NoSignal);
    CHECK(f.s().undecided);
}

void testASignalOnTheSecondLookIsEnough() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenByLook = [](int look) { return look == 0 ? sc::ListenResult{true, sc::Level::None, ""} : sc::ListenResult{true, sc::Level::Weak, ""}; };
    f.go();
    CHECK(f.s().verdict == V::Ready);
    CHECK(f.w.listens == 2);
    CHECK(has(f.s().rows[3].text, "Weak"));
}

void testAFirstLookThatHearsStopsThere() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.go();
    CHECK(f.w.listens == 1);
}

void testAnOpenedRadioThatSendsNoSamplesIsNotNoSignal() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.listenResult = {false, sc::Level::None, "no samples"};
    f.go();
    CHECK(f.s().verdict == V::OpenFailed);         // it opened and gave nothing at all: that is not "check the antenna"
}

// SCREEN 8B (A2): ANOTHER PROGRAM HAS THE RADIO. Never a driver install, never a wrong-driver finding.
void testABusyRadioIsNeverAWrongDriver() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.openResult = {sc::OpenStatus::Busy, "", "", 0.0};
    f.go();
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::Busy);
    CHECK(s.rows[0].state == RS::Good && s.rows[1].state == RS::Good);   // found, and the driver is right
    CHECK(s.rows[2].state == RS::Failed);
    CHECK(!offers(s, B::InstallDriver) && !offers(s, B::TryAgain) && !offers(s, B::OpenDownloadPage));
    CHECK(offered(s) == std::vector<B>{B::CheckAgain});
    CHECK(f.w.installs == 0);
    CHECK(has(s.panelText, "Close it"));
    // The no-trap rule: after a recheck that fails again, the way on appears.
    f.rc->press(B::CheckAgain);
    run(*f.rc, f.w, 2);
    s = f.s();
    CHECK(s.verdict == V::Busy);
    CHECK(offered(s) == (std::vector<B>{B::CheckAgain, B::OpenWithoutRadio}));
    CHECK(f.w.installs == 0);
}

void testTheHolderIsNamedWhenTheTreeCanTell() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    f.w.openResult = {sc::OpenStatus::Busy, "SDR-Console", "", 0.0};
    f.go();
    CHECK(has(f.s().panelTitle, "SDR-Console"));
}

void testAVmwareHoldIsBusyNotNoRadio() {
    Fixture f;
    f.w.inv.vmware.devices = 1;                    // the placeholder is on the bus: VMware holds a USB device, and no radio of ours is visible
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::Busy);
    CHECK(has(s.panelTitle, "VMware"));
    CHECK(!offers(s, B::InstallDriver));
    CHECK(offers(s, B::CheckAgain));
}

// A3: MORE THAN ONE RADIO.
void testSeveralRadiosAreListedTestedAndTheFirstUsableIsPreselected() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/false);   // broken: the television driver
    addRtl(f.w.inv, "USB\\RTL\\2", /*winusb=*/true);    // good
    addUsrp(f.w.inv, true);                              // good
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.radios.size() == 3);
    CHECK(s.radios[0].status == sc::EntryStatus::NeedsFoxSdrDriver);
    CHECK(s.radios[1].status == sc::EntryStatus::Ready);
    CHECK(s.radios[2].status == sc::EntryStatus::Ready);
    CHECK(s.selected == 1);                              // the first usable one
    CHECK(s.verdict == V::Ready);                        // a broken radio never blocks setup when one is good
    CHECK(offered(s) == std::vector<B>{B::Next});
    CHECK(f.w.opens == 2);                               // each good radio was tested; the broken one was not opened
    CHECK(!f.rc->selectRadio(0));                        // not usable: refused
    CHECK(f.rc->selectRadio(2));
    CHECK(f.s().selected == 2);
    run(*f.rc, f.w, 1);
    CHECK(f.s().selected == 2);
}

// 0.99.121, SW1: ONE radio's own "Install driver" button on the "more than one radio" screen. A good radio stays selected and the list stays; a refused install leaves the list intact with a note.
// 0.99.122: two RTL-SDR sticks read "RTL-SDR (RTL2832U)" twice. A known one is listed by its own name; the product text sits on the device node.
void testTwoSticksAreToldApartInTheList() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/true);
    addRtl(f.w.inv, "USB\\RTL\\2", /*winusb=*/false);
    f.w.inv.usb[0].description = "Blog V4L";
    f.w.inv.usb[3].description = "RTL2838UHIDIR";
    f.go(6);
    const sc::Snapshot s = f.s();
    CHECK(s.radios.size() == 2);
    if (s.radios.size() != 2) { return; }
    CHECK(s.radios[0].radio.name == "RTL-SDR Blog V4L (RTL2832U)");
    CHECK(s.radios[1].radio.name == "RTL-SDR (RTL2832U)");
}

// 0.99.122: the radio the person picked is remembered by its device, so it stays picked when another of the same model is pulled out.
void testThePickStaysWithItsDevice() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/true);
    addRtl(f.w.inv, "USB\\RTL\\2", /*winusb=*/true);
    addRtl(f.w.inv, "USB\\RTL\\3", /*winusb=*/true);
    f.w.inv.usb[3].description = "Blog V4L";   // the second stick
    f.go(8);
    CHECK(f.s().radios.size() == 3);
    CHECK(f.rc->selectRadio(1));
    f.w.inv.usb.erase(f.w.inv.usb.begin(), f.w.inv.usb.begin() + 3);   // the first is pulled out
    f.rc->deviceChanged();
    run(*f.rc, f.w, 60, 500);
    const sc::Snapshot s = f.s();
    CHECK(s.radios.size() == 2);
    CHECK(s.selected >= 0 && s.selected < static_cast<int>(s.radios.size()));
    if (s.radios.size() == 2 && s.selected >= 0) { CHECK(s.radios[static_cast<std::size_t>(s.selected)].radio.name == "RTL-SDR Blog V4L (RTL2832U)"); }
}

void testInstallForOneRowOfSeveral() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", /*winusb=*/true);    // good
    addRtl(f.w.inv, "USB\\RTL\\2", /*winusb=*/false);   // broken: the television driver
    f.w.onInstall = [](World& w) { w.inv = bus(); addRtl(w.inv, "USB\\RTL\\1", true); addRtl(w.inv, "USB\\RTL\\2", true); };
    f.go();
    sc::Snapshot s = f.s();
    CHECK(s.radios.size() == 2);
    CHECK(s.radios[0].status == sc::EntryStatus::Ready);
    CHECK(s.radios[1].status == sc::EntryStatus::NeedsFoxSdrDriver);
    CHECK(s.selected == 0);
    CHECK(!f.rc->installFor(0));                        // a Ready radio has nothing to install
    CHECK(f.w.installs == 0);
    CHECK(f.rc->installFor(1));
    run(*f.rc, f.w, 1);
    CHECK(f.w.installs == 1);
    CHECK(f.s().radios.size() == 2);                    // the list is kept while it installs
    run(*f.rc, f.w, 8, sc::RadioCheck::kRetestPollMs);
    s = f.s();
    CHECK(s.radios[0].status == sc::EntryStatus::Ready && s.radios[1].status == sc::EntryStatus::Ready);
    CHECK(s.verdict == V::Ready);
    CHECK(s.installNote.empty());
    CHECK(s.settledRuns >= 2);                          // the install's own settle counts: the window's flow is told again
}

void testInstallForRefusedKeepsTheListAndSaysSo() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    addRtl(f.w.inv, "USB\\RTL\\2", false);
    f.w.installResult = {wu::Outcome::Cancelled, "", true};
    f.go();
    const unsigned before = f.s().settledRuns;
    CHECK(f.rc->installFor(1));
    run(*f.rc, f.w, 3);
    const sc::Snapshot s = f.s();
    CHECK(f.w.installs == 1);
    CHECK(s.radios.size() == 2);                        // the good radio is still listed and selected
    CHECK(s.radios[0].status == sc::EntryStatus::Ready);
    CHECK(s.selected == 0);
    CHECK(s.verdict == V::Ready);                       // a broken second radio never blocks a good first one
    CHECK(!s.installNote.empty());
    CHECK(s.settledRuns > before);
    f.rc->press(B::Next);                               // the person goes on with the good one
    run(*f.rc, f.w, 1);
}

void testTheChoiceSurvivesARecheck() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", true);
    addUsrp(f.w.inv, true);
    f.go();
    CHECK(f.rc->selectRadio(1));
    f.rc->deviceChanged();
    run(*f.rc, f.w, 3);
    CHECK(f.s().selected == 1);
}

void testWhenNoRadioIsGoodTheClosestToWorkingIsShown() {
    Fixture f;
    addRtl(f.w.inv, "USB\\RTL\\1", false);              // needs a driver
    addUsrp(f.w.inv, true);
    f.w.openResult = {sc::OpenStatus::Failed, "", "no device", 0.0};   // ...and the USRP opens badly: further along than the driver step
    f.go();
    CHECK(f.s().verdict == V::OpenFailed);               // the radio furthest along
    CHECK(f.s().radios.size() == 2);
}

void testTheBusCouldNotBeRead() {
    Fixture f;
    f.w.inv.probed = false;
    f.w.inv.note = "not probed";
    f.go();
    CHECK(f.s().verdict == V::CannotCheck);
    CHECK(offered(f.s()) == std::vector<B>{B::CheckAgain});
    f.rc->press(B::CheckAgain);
    run(*f.rc, f.w, 2);
    CHECK(offers(f.s(), B::OpenWithoutRadio));
}

// A radio the program lists and the table does not know (a network radio, an RX888) is a radio.
void testARadioOnlyTheProgramListsIsStillTested() {
    Fixture f;
    f.w.inv.visibleCount = 1;                            // listed, of no family the table knows
    f.go();
    const sc::Snapshot s = f.s();
    CHECK(s.verdict == V::Ready);
    CHECK(s.radios.size() == 1 && !s.radios[0].radio.onUsb);
    CHECK(f.w.opens == 1);
}

// THE SHEET (A5): the same check for an existing profile; never forced.
void testTheSheetIsNeverATrap() {
    Fixture f(sc::RadioCheck::Mode::Sheet);
    addRtl(f.w.inv, "USB\\RTL\\1", false);
    f.go();
    CHECK(f.s().verdict == V::DriverNeeded);
    CHECK(offers(f.s(), B::InstallDriver));
    CHECK(offers(f.s(), B::NotNow));
    CHECK(!offers(f.s(), B::DontHaveRadio) && !offers(f.s(), B::OpenWithoutRadio));
    f.w.persisted = true;
    f.rc->press(B::NotNow);
    run(*f.rc, f.w, 1);
    CHECK(f.s().exit == sc::Exit::NotNow);
    CHECK(f.w.persisted);                                // "Not now" leaves the flag as it was
}

// LINUX (A7): FoxSDR installs nothing; it shows the exact file and lines, and rechecks by itself.
void testLinuxShowsTheRuleAndRechecks() {
    Fixture f(sc::RadioCheck::Mode::Setup, sc::Platform::Linux);
    f.w.lin.probed = true;
    f.w.lin.radios.push_back({0x0bda, 0x2838, "rtlsdr", "RTL-SDR (RTL2832U)"});
    f.w.lin.rulesInstalled = false;
    f.go();
    sc::Snapshot s = f.s();
    CHECK(s.verdict == V::LinuxStep);
    CHECK(offered(s) == std::vector<B>{B::Copy});
    CHECK(has(s.copyText, cascade::core::udev::kRulesPath));
    CHECK(has(s.copyText, "udevadm control --reload-rules"));
    CHECK(has(s.copyText, "udevadm trigger"));
    CHECK(has(s.copyText, "ATTRS{idVendor}==\"0bda\"") || has(s.copyText, "0bda"));
    CHECK(f.w.installs == 0 && f.w.opens == 0);
    f.rc->press(B::Copy);
    run(*f.rc, f.w, 1);
    CHECK(offered(f.s()) == (std::vector<B>{B::Copy, B::CheckAgain}));
    f.w.lin.rulesInstalled = true;                       // the person pasted it
    run(*f.rc, f.w, 3, sc::RadioCheck::kWatchIntervalMs);
    CHECK(f.s().verdict == V::Ready);
}

void testLinuxVendorSoftwareAndNothingForTheDvbDriver() {
    sc::LinuxInventory inv;
    inv.probed = true;
    inv.rulesInstalled = true;
    // An RTL-SDR with the rule installed needs nothing: FoxSDR detaches the kernel's DVB-T driver itself (installer/linux/README.md).
    CHECK(sc::linuxStepFor({0x0bda, 0x2838, "rtlsdr", "RTL-SDR"}, inv).what.empty());
    inv.rulesInstalled = false;
    const sc::LinuxStep rule = sc::linuxStepFor({0x0bda, 0x2838, "rtlsdr", "RTL-SDR"}, inv);
    CHECK(!rule.what.empty() && !rule.copyText.empty());
    // An RSP needs the maker's API, not a rule of ours: a page, no copy text.
    const sc::LinuxStep api = sc::linuxStepFor({0x1df7, 0x3030, "sdrplay", "SDRplay RSPdx"}, inv);
    CHECK(!api.what.empty() && api.copyText.empty() && api.url.rfind("https://", 0) == 0);
    inv.sdrplayApi = true;
    CHECK(sc::linuxStepFor({0x1df7, 0x3030, "sdrplay", "SDRplay RSPdx"}, inv).what.empty());
    // A USRP needs UHD.
    CHECK(!sc::linuxStepFor({0x2500, 0x0020, "usrp", "USRP B200/B210"}, inv).what.empty());
    inv.uhd = true;
    CHECK(sc::linuxStepFor({0x2500, 0x0020, "usrp", "USRP B200/B210"}, inv).what.empty());
    // The rules text is the tree's own, byte for byte.
    CHECK(has(sc::linuxUdevInstallText(), cascade::core::udev::generateRulesText().c_str()));
}

// THE FAMILY TABLE: a row for every value of sys::RadioFamily and every family radio_setup knows.
void testEveryFamilyHasAnAnswer() {
    using RF = cascade::core::sys::RadioFamily;
    const RF all[] = {RF::NoneYet, RF::RtlSdr, RF::Airspy, RF::AirspyHf, RF::Sdrplay, RF::HackRf, RF::Rx888, RF::MiriSdr, RF::Pluto, RF::IqFile, RF::SoundCard};
    std::set<std::string> names;
    for (const RF f : all) {
        const sc::FamilyPlan& p = sc::planForWizardFamily(f);
        CHECK(p.wizardName != nullptr && std::string(p.wizardName) != "");
        CHECK(p.needs != nullptr && std::string(p.needs) != "");
        CHECK(p.source != nullptr && std::string(p.source) != "");
        names.insert(p.wizardName);
    }
    CHECK(names.size() == 11);                           // no two wizard families share a row
    for (const char* fam : {rs::kFamilyRtl, rs::kFamilyAirspy, rs::kFamilyAirspyHf, rs::kFamilyHackRf, rs::kFamilySdrPlay, rs::kFamilyUsrp, rs::kFamilyLime,
                            rs::kFamilyHydra, rs::kFamilyAor, rs::kFamilyIcr8600, rs::kFamilyMirics}) {
        const sc::FamilyPlan* p = sc::planForFamily(fam);
        CHECK(p != nullptr);
        if (p == nullptr) { continue; }
        CHECK(std::string(p->needs) != "");
        // The one thing FoxSDR installs itself is the one the reviewed driver policy allows (core/driver_policy.hpp).
        const cascade::core::driverpolicy::PolicyRow* pol = cascade::core::driverpolicy::findPolicy(fam);
        CHECK(pol != nullptr);
        if (pol != nullptr) {
            CHECK((pol->action == cascade::core::driverpolicy::Action::InstallWinUsb) == (p->windows == sc::Fix::FoxSdrInstalls));
        }
    }
    CHECK(sc::planForFamily("not-a-family") == nullptr);
    CHECK(sc::planForWizardFamily(RF::RtlSdr).windows == sc::Fix::FoxSdrInstalls);
    CHECK(sc::planForWizardFamily(RF::Sdrplay).windows == sc::Fix::MakerSoftware);
    CHECK(sc::planForWizardFamily(RF::IqFile).windows == sc::Fix::NotARadioCheck);
    CHECK(sc::planForWizardFamily(RF::SoundCard).windows == sc::Fix::NotARadioCheck);
    CHECK(sc::planForWizardFamily(RF::NoneYet).windows == sc::Fix::NotARadioCheck);
}

// EVERY FAMILY, THROUGH THE MODEL: on the wrong driver or without its software, the verdict is the plan's, and only the RTL-SDR is ever offered an install.
void testEveryFamilyOnTheBusGetsTheOfferItsPlanSays() {
    struct Case { const char* family; std::uint16_t vid, pid; };
    const Case cases[] = {
        {rs::kFamilyRtl, 0x0bda, 0x2838}, {rs::kFamilyAirspy, 0x1d50, 0x60a1}, {rs::kFamilyAirspyHf, 0x03eb, 0x800c}, {rs::kFamilyHackRf, 0x1d50, 0x6089},
        {rs::kFamilySdrPlay, 0x1df7, 0x3030}, {rs::kFamilyUsrp, 0x2500, 0x0020}, {rs::kFamilyLime, 0x1d50, 0x6108},
        {rs::kFamilyHydra, 0, 0}, {rs::kFamilyAor, 0, 0}, {rs::kFamilyIcr8600, 0, 0}, {rs::kFamilyMirics, 0x2040, 0xd300},
    };
    for (const Case& c : cases) {
        std::uint16_t vid = c.vid, pid = c.pid;
        if (vid == 0) {   // ids from the table itself
            for (const rs::KnownDevice& k : rs::knownDevices()) { if (std::string(k.family) == c.family) { vid = k.vid; pid = k.pid; break; } }
        }
        Fixture f;
        f.w.inv.usb.push_back(node(vid, pid, "USB\\X\\1", 0, "", 28));   // no driver at all (one devnode, no working sibling): wrong for every family
        f.go();
        const sc::Snapshot s = f.s();
        const sc::FamilyPlan* p = sc::planForFamily(c.family);
        CHECK(p != nullptr);
        if (p == nullptr) { continue; }
        std::printf("      %-9s %04x:%04x -> %s offers %d\n", c.family, vid, pid, sc::verdictName(s.verdict), static_cast<int>(s.offers.size()));
        if (p->windows == sc::Fix::FoxSdrInstalls) {
            CHECK(s.verdict == V::DriverNeeded);
            CHECK(offers(s, B::InstallDriver));
        } else {
            CHECK(!offers(s, B::InstallDriver));
            CHECK(s.verdict == V::MakerSoftware);
            CHECK(s.url.rfind("https://", 0) == 0);   // every one of them gets a page
            CHECK(offered(s) == std::vector<B>{B::OpenDownloadPage});
        }
    }
}

// THE PERSISTED FLAG AND THE ONCE-A-DAY MARK
void testTheFlagAndTheDayAreOnDisk() {
    const fs::path dir = fs::temp_directory_path() / "foxsdr-rk1-flags";
    std::error_code ec;
    fs::remove_all(dir, ec);
    CHECK(!sc::radioNotReady(dir));                     // nothing there: not flagged (and no folder made by asking)
    CHECK(!fs::exists(dir));
    CHECK(sc::setRadioNotReady(dir, true));
    CHECK(sc::radioNotReady(dir));
    CHECK(sc::setRadioNotReady(dir, false));
    CHECK(!sc::radioNotReady(dir));
    CHECK(sc::setRadioNotReady(dir, false));            // clearing what is not there is fine
    CHECK(sc::lastFixAskedDay(dir) == -1);
    CHECK(sc::markFixAsked(dir, 20800));
    CHECK(sc::lastFixAskedDay(dir) == 20800);
    {   // a damaged mark is "never asked", not a crash
        std::ofstream(dir / sc::kFixAskedFile, std::ios::trunc) << "not a number";
    }
    CHECK(sc::lastFixAskedDay(dir) == -1);
    CHECK(sc::dayNumber(0) == 0 && sc::dayNumber(86399) == 0 && sc::dayNumber(86400) == 1);
    fs::remove_all(dir, ec);
}

rs::Findings findingsFor(const World& w) { return rs::assess(w.inv); }

void testTheSheetIsOfferedOncePerDayAndNeverToAWorkingRadio() {
    // A saved RTL-SDR on the television driver: on USB, not usable.
    World broken;
    addRtl(broken.inv, "USB\\RTL\\1", false);
    sc::FixOfferInputs in = sc::fixOfferInputsFrom(findingsFor(broken), "rtlsdr", false, -1, 20800);
    CHECK(in.savedOnUsb && !in.savedUsable);
    CHECK(sc::shouldOfferFix(in));
    in.lastAskedDay = 20800;                             // asked today
    CHECK(!sc::shouldOfferFix(in));
    in.lastAskedDay = 20799;                             // asked yesterday
    CHECK(sc::shouldOfferFix(in));
    in.lastAskedDay = 20900;                             // the clock was set back: the mark is from the future and does not silence a fault
    CHECK(sc::shouldOfferFix(in));
    in.lastAskedDay = -1;
    in.setupRunning = true;                              // the whole setup is running: the sheet is not its business
    CHECK(!sc::shouldOfferFix(in));

    // A profile with a working radio never sees it, flag or no flag.
    World good;
    addRtl(good.inv, "USB\\RTL\\1", true);
    in = sc::fixOfferInputsFrom(findingsFor(good), "rtlsdr", /*flag=*/true, -1, 20800);
    CHECK(in.savedUsable && in.anyUsable);
    CHECK(!sc::shouldOfferFix(in));

    // No saved radio, nothing wrong, no flag: nothing to say.
    World none;
    in = sc::fixOfferInputsFrom(findingsFor(none), "", false, -1, 20800);
    CHECK(!sc::shouldOfferFix(in));
    // The flag left by a session that ended with "radio not ready", and still no working radio: asked.
    in = sc::fixOfferInputsFrom(findingsFor(none), "", true, -1, 20800);
    CHECK(sc::shouldOfferFix(in));
    // A saved radio that is not plugged in at all is not a fault of the radio: not asked (it may be on another desk).
    in = sc::fixOfferInputsFrom(findingsFor(none), "rtlsdr", false, -1, 20800);
    CHECK(!sc::shouldOfferFix(in));
    // A saved radio of another family on USB and fine, a different one broken: the saved one decides.
    World mixed;
    addRtl(mixed.inv, "USB\\RTL\\1", true);
    addUsrp(mixed.inv, false);
    in = sc::fixOfferInputsFrom(findingsFor(mixed), "usrp", false, -1, 20800);
    CHECK(in.savedOnUsb && !in.savedUsable);
    CHECK(sc::shouldOfferFix(in));
    CHECK(!sc::fixOfferQuestion().empty() && !sc::fixOfferYes().empty() && !sc::fixOfferNo().empty());
    CHECK(sc::fixOfferQuestion() == "Your radio is not working. Fix it now?");
    CHECK(sc::fixOfferYes() == "Fix it");
    CHECK(sc::fixOfferNo() == "Not now");
}

void testTheUndoWordsExist() {
    CHECK(!sc::driverUndoLine().empty());
    CHECK(has(sc::driverUndoSteps(), "Device Manager"));
}

}  // namespace

// A MICROSOFT STORE COPY CANNOT INSTALL A DRIVER (the host sets canInstallDriver=false): the RTL-SDR is then treated like a radio whose driver is the maker's / Zadig's job.
// No "Install driver" button is offered (it could only fail), a page is, and nothing is ever started.
void testAStoreCopyNeverOffersTheDriverInstall() {
    World w;
    addRtl(w.inv, "USB\\RTL\\1", /*winusb=*/false);
    sc::Hooks h = w.hooks();
    h.canInstallDriver = false;
    sc::RadioCheck rc(h, sc::RadioCheck::Mode::Setup);
    rc.start();
    run(rc, w, 3);
    const sc::Snapshot s = rc.snapshot();
    CHECK(s.verdict == V::MakerSoftware);
    CHECK(!offers(s, B::InstallDriver));
    CHECK(offers(s, B::OpenDownloadPage));
    CHECK(s.url.rfind("https://", 0) == 0);
    rc.press(B::InstallDriver);                    // a press that is not on offer does nothing
    run(rc, w, 3);
    CHECK(w.installs == 0);
}

int main() {
    testReadyRadioGoesStraightThrough();
    testNoRadioOffersCheckAgainAndTheWayOnAtOnce();
    testAnArrivalIsTestedByItself();
    testWithoutAnArrivalTheWatchStillNoticesBySlowPolling();
    testTheDriverInstallThenTheRetestRunsByItself();
    testWhileTheDriverGoesInTheRowsSayTesting();
    testARefusedInstallOffersTryAgainAndOpenWithoutARadio();
    testOpeningWithoutARadioSetsTheNotReadyFlag();
    testAWorkingRadioClearsTheFlag();
    testAnInstallThatNeverShowsIsAFailureAfterTheWait();
    testAStoreCopyNeverOffersTheDriverInstall();
    testMakerSoftwareIsWatchedFor();
    testMakerSoftwareEscapeOnlyAfterAFailedCheck();
    testAStoppedSdrPlayServiceIsNotADownload();
    testUsrpUhdMissingAndUsrpOpenFailure();
    testNoSignalAfterTwoLooksOffersCarryOnAtOnce();
    testAnUndecidedLookIsNotNoSignal();
    testAnUndecidedFirstLookThenAHeardSecondIsReady();
    testAnUndecidedAfterAPlainNoSignalIsStillUndecided();
    testASignalOnTheSecondLookIsEnough();
    testAFirstLookThatHearsStopsThere();
    testAnOpenedRadioThatSendsNoSamplesIsNotNoSignal();
    testABusyRadioIsNeverAWrongDriver();
    testTheHolderIsNamedWhenTheTreeCanTell();
    testAVmwareHoldIsBusyNotNoRadio();
    testSeveralRadiosAreListedTestedAndTheFirstUsableIsPreselected();
    testInstallForOneRowOfSeveral();
    testTwoSticksAreToldApartInTheList();
    testThePickStaysWithItsDevice();
    testInstallForRefusedKeepsTheListAndSaysSo();
    testTheChoiceSurvivesARecheck();
    testWhenNoRadioIsGoodTheClosestToWorkingIsShown();
    testTheBusCouldNotBeRead();
    testARadioOnlyTheProgramListsIsStillTested();
    testTheSheetIsNeverATrap();
    testLinuxShowsTheRuleAndRechecks();
    testLinuxVendorSoftwareAndNothingForTheDvbDriver();
    testEveryFamilyHasAnAnswer();
    testEveryFamilyOnTheBusGetsTheOfferItsPlanSays();
    testTheFlagAndTheDayAreOnDisk();
    testTheSheetIsOfferedOncePerDayAndNeverToAWorkingRadio();
    testTheUndoWordsExist();
    return testSummary("test_setup_radio_check");
}
