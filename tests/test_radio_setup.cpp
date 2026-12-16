// Tests for core/radio_setup.hpp - the first-run radio setup check.
//
// The report behind it: 578 of 813 installs in a month reported no radio at
// all, and the few reasons a radio is invisible each have one fix (an RTL-SDR
// on the DVB-T driver, an RSP with no SDRplay API, a USRP with no UHD, no radio
// plugged in). assess() is pure, so every machine below is an Inventory built
// by hand - the shapes a real bus produces, including the one that fooled the
// first reading of the bench: a WORKING RTL-SDR whose second interface shows
// problem code 28 in Device Manager.
//
// Four questions are asked of each machine: which kind each radio gets, whether
// the page would open by itself, that every finding carries something to
// install and a link, and (for the probe thread) that a probe which never
// returns costs a state and not a frozen caller.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/radio_setup.hpp"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include "core/health_events.hpp"
#include "core/radio_reporter.hpp"
#include "core/telemetry.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "test_check.hpp"

namespace rs = cascade::core::radiosetup;
using rs::Findings;
using rs::Inventory;
using rs::Kind;
using rs::UsbNode;

namespace {

// --- machines ------------------------------------------------------------------

UsbNode node(std::uint16_t vid, std::uint16_t pid, const char* deviceId, int interfaceNumber,
             const char* service, const char* provider, unsigned problem = 0) {
    UsbNode n;
    n.vid = vid;
    n.pid = pid;
    n.deviceId = deviceId;
    n.interfaceNumber = interfaceNumber;
    n.isDeviceNode = interfaceNumber < 0;
    n.service = service;
    n.provider = provider;
    n.problemCode = problem;
    return n;
}

Inventory machine() {
    Inventory inv;
    inv.probed = true;
    inv.usbListed = true;
    inv.nativeChecked = true;
    return inv;
}

// A composite RTL2832U dongle: usbccgp on the device node, the SDR half as
// interface 0 under `service`, and the remote-control half as interface 1
// with no driver (problem code 28 - which the bench RTL-SDR shows while
// streaming perfectly).
void addRtl(Inventory& inv, const char* deviceId, const char* service, const char* provider,
            unsigned problem = 0) {
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, -1, "usbccgp", "Microsoft"));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 0, service, provider, problem));
    inv.usb.push_back(node(0x0bda, 0x2838, deviceId, 1, "", "", 28));
}

void listedAs(Inventory& inv, const char* family) {
    inv.visible.push_back(family);
    inv.visibleCount += 1;
}

void addRsp(Inventory& inv, bool dll, bool running, bool present) {
    inv.usb.push_back(
        node(0x1df7, 0x3030, "USB\\VID_1DF7&PID_3030\\A", -1, "WinUSB", "SDRplay"));
    inv.sdrplay.dllFound = dll;
    inv.sdrplay.servicePresent = present;
    inv.sdrplay.serviceRunning = running;
}

void addUsrp(Inventory& inv, const char* service) {
    inv.usb.push_back(
        node(0x2500, 0x0020, "USB\\VID_2500&PID_0020\\B", -1, service, "Ettus Research"));
}

bool contains(const std::string& hay, const char* needle) {
    return hay.find(needle) != std::string::npos;
}

// EVERY FINDING, whatever its kind, says what to install and where to read
// more: an empty line on the page is a person with nothing to do.
void checkComplete(const Findings& f) {
    CHECK(!f.items.empty());
    for (const rs::Finding& x : f.items) {
        CHECK(!x.title.empty());
        CHECK(!x.explanation.empty());
        CHECK(!x.install.empty());
        CHECK(!x.url.empty());
        CHECK(x.url.rfind("https://", 0) == 0);
    }
}

// --- the machines the report is about --------------------------------------------

void testEmptyBus() {
    Inventory inv = machine();
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::NoDevice);
    CHECK(f.showPage);
    CHECK(!f.anyUsable);
    // It says what FoxSDR supports, so "plug in a radio" is actionable.
    CHECK(contains(f.items[0].explanation, "RTL-SDR"));
    CHECK(contains(f.items[0].explanation, "HackRF"));
    CHECK(contains(f.items[0].install, "Plug in"));
}

void testRtlOnTheTelevisionDriverNamesZadig() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "RTL2832UUSB", "Realtek");
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);  // three devnodes, one radio
    const rs::Finding& x = f.items[0];
    CHECK(x.kind == Kind::WrongDriver);
    CHECK(x.family == rs::kFamilyRtl);
    // THE DRIVER WINDOWS REPORTS, by name, in the log's words and on the page.
    CHECK(x.installed == "RTL2832UUSB (Realtek)");
    CHECK(contains(x.explanation, "RTL2832UUSB"));
    CHECK(contains(x.install, "Zadig"));
    CHECK(contains(x.install, "Bulk-In, Interface (Interface 0)"));
    CHECK(contains(x.install, "WinUSB"));
    CHECK(x.url == "https://zadig.akeo.ie/");
    CHECK(f.showPage);
}

// THE ONE-CLICK INSTALL'S TARGET (0.99.88): interface 0's own instance id, on
// an RTL-SDR with the television driver or none - and never in the log, which
// is read by people a dongle's serial (in the parent's id) is no business of.
void testWrongDriverRtlOffersInterfaceZeroForTheOneClickInstall() {
    for (const char* service : {"RTL2832UUSB", ""}) {
        Inventory inv = machine();
        const bool tv = service[0] != '\0';
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\00000001", service, tv ? "Realtek" : "", tv ? 0u : 28u);
        inv.usb[0].instanceId = "USB\\VID_0BDA&PID_2838\\00000001";
        inv.usb[1].instanceId = "USB\\VID_0BDA&PID_2838&MI_00\\7&38A180A5&0&0000";
        inv.usb[2].instanceId = "USB\\VID_0BDA&PID_2838&MI_01\\7&38A180A5&0&0001";
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 1);
        CHECK(f.items[0].kind == Kind::WrongDriver);
        CHECK(f.items[0].installTarget == "USB\\VID_0BDA&PID_2838&MI_00\\7&38A180A5&0&0000");
        CHECK(contains(f.items[0].install, "Zadig"));  // the by-hand way stays on the page
        for (const std::string& line : rs::summaryLines(inv, f)) {
            CHECK(!contains(line, "38A180A5"));
            CHECK(!contains(line, "00000001"));
            CHECK(!contains(line, "MI_0"));
        }
    }
    // A working RTL-SDR: nothing to install.
    {
        Inventory inv = machine();
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
        inv.usb[1].instanceId = "USB\\VID_0BDA&PID_2838&MI_00\\7&1&0&0000";
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 1);
        CHECK(f.items[0].installTarget.empty());
    }
    // Interface 0 not seen (its instance id unknown): the Zadig text alone.
    {
        Inventory inv = machine();
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "RTL2832UUSB", "Realtek");
        const Findings f = rs::assess(inv);
        CHECK(f.items[0].kind == Kind::WrongDriver);
        CHECK(f.items[0].installTarget.empty());
    }
    // Not an RTL-SDR: a USRP with no driver gets no one-click install.
    {
        Inventory inv = machine();
        UsbNode u = node(0x2500, 0x0020, "USB\\VID_2500&PID_0020\\B", -1, "", "", 28);
        u.instanceId = "USB\\VID_2500&PID_0020\\B";
        inv.usb.push_back(u);
        const Findings f = rs::assess(inv);
        CHECK(f.items[0].installTarget.empty());
    }
    // The synthetic machines a GUI test raises the page with carry a target,
    // shaped like Windows' own, so the key can be seen and pressed there.
    Inventory fake;
    CHECK(rs::fakeInventory("rtl-dvbt", fake));
    const Findings ff = rs::assess(fake);
    CHECK(contains(ff.items[0].installTarget, "&MI_00\\"));
}

void testRtlWithNoDriverAtAll() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "", "", 28);
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::WrongDriver);
    CHECK(f.items[0].installed == "no driver (problem code 28)");
    CHECK(contains(f.items[0].explanation, "no working driver"));
    CHECK(contains(f.items[0].install, "Zadig"));
    CHECK(f.showPage);
}

// THE BENCH'S OWN DONGLE: WinUSB on interface 0 (libwdi), problem code 28 on
// interface 1. Reading the second interface as "wrong driver" would have told
// a working owner to run Zadig.
void testRtlOnWinUsbWithTheIrInterfaceInTrouble() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
    listedAs(inv, rs::kFamilyRtl);
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::Usable);
    CHECK(f.anyUsable);
    CHECK(!f.showPage);
}

void testRtlBoundCorrectlyButNotListed() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
    // The application's own enumeration ran and listed nothing.
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::NotVisible);
    CHECK(contains(f.items[0].explanation, "WinUSB driver bound"));
    CHECK(contains(f.items[0].explanation, "did not list it"));
    // WHAT TO TRY, since there is nothing to install.
    CHECK(contains(f.items[0].install, "plug it back in"));
    CHECK(contains(f.items[0].install, "CHECK AGAIN"));
    CHECK(f.showPage);

    // ...but a scan that never RAN proves nothing: unchecked is not unlisted.
    inv.nativeChecked = false;
    const Findings g = rs::assess(inv);
    CHECK(g.items.size() == 1);
    CHECK(g.items[0].kind == Kind::Usable);
    CHECK(!g.showPage);
}

void testRspWithNoApi() {
    Inventory inv = machine();
    addRsp(inv, /*dll*/ false, /*running*/ false, /*present*/ false);
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::VendorMissing);
    CHECK(f.items[0].family == rs::kFamilySdrPlay);
    CHECK(contains(f.items[0].install, "SDRplay API"));
    CHECK(contains(f.items[0].url, "sdrplay.com"));
    CHECK(f.showPage);
}

// 0.99.119: the scan's "not bound to WinUSB" list leaves every SDRplay id to this check, so this check must have the one right instruction for each id the Mirics
// driver also matches - never Zadig, which would replace SDRplay's driver.
void testRspIdsAreNeverSentToZadig() {
    for (const std::uint16_t pid : {std::uint16_t{0x2500}, std::uint16_t{0x3000}, std::uint16_t{0x3010}}) {
        Inventory none = machine();  // nothing of SDRplay's, and Windows has no driver for it
        none.usb.push_back(node(0x1df7, pid, "USB\\VID_1DF7\\A", -1, "", "", 28));
        const Findings f = rs::assess(none);
        CHECK(f.items.size() == 1);
        CHECK(f.items[0].kind == Kind::VendorMissing);
        CHECK(contains(f.items[0].install, "SDRplay API"));
        CHECK(!contains(f.items[0].install, "Zadig"));

        Inventory installed = none;  // the software is there and the radio still has no driver
        installed.sdrplay.dllFound = true;
        installed.sdrplay.servicePresent = true;
        installed.sdrplay.serviceRunning = true;
        const Findings g = rs::assess(installed);
        CHECK(g.items.size() == 1);
        CHECK(g.items[0].kind == Kind::WrongDriver);
        CHECK(contains(g.items[0].install, "SDRplay API"));
        CHECK(!contains(g.items[0].install, "Zadig"));
    }
}

void testRspWithTheApiButTheServiceStopped() {
    Inventory inv = machine();
    addRsp(inv, /*dll*/ true, /*running*/ false, /*present*/ true);
    const Findings f = rs::assess(inv);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::VendorMissing);
    // The DLL alone is not enough either way round.
    Inventory two = machine();
    addRsp(two, /*dll*/ false, /*running*/ true, /*present*/ true);
    CHECK(rs::assess(two).items[0].kind == Kind::VendorMissing);
    // Both present: usable, and not judged by a listing the API makes later.
    Inventory ok = machine();
    addRsp(ok, true, true, true);
    const Findings g = rs::assess(ok);
    CHECK(g.items[0].kind == Kind::Usable);
    CHECK(!g.showPage);
}

void testUsrpWithUhdAndListedIsUsable() {
    Inventory inv = machine();
    addUsrp(inv, "WINUSB");  // Windows reports the service in capitals
    inv.uhdRuntime = true;
    inv.soapyChecked = true;
    listedAs(inv, rs::kFamilyUsrp);
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::Usable);
    CHECK(f.anyUsable);
    CHECK(!f.showPage);
}

void testUsrpWithoutUhd() {
    Inventory inv = machine();
    addUsrp(inv, "WINUSB");
    inv.uhdRuntime = false;
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::VendorMissing);
    CHECK(contains(f.items[0].explanation, "UHD"));
    CHECK(contains(f.items[0].url, "ettus.com"));
    CHECK(f.showPage);
}

void testUsrpBoundToTheWrongDriverNamesUhd() {
    Inventory inv = machine();
    inv.usb.push_back(node(0x2500, 0x0020, "USB\\VID_2500&PID_0020\\B", -1, "", "", 28));
    inv.uhdRuntime = true;
    const Findings f = rs::assess(inv);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::WrongDriver);
    CHECK(contains(f.items[0].install, "UHD"));
    CHECK(contains(f.items[0].url, "ettus.com"));
}

void testUsrpTheScanNeverRanAndTheScanThatFoundNothing() {
    Inventory inv = machine();
    addUsrp(inv, "WinUSB");
    inv.uhdRuntime = true;
    // The Soapy scan is lazy: until it ran, a USRP is not declared unlisted.
    inv.soapyChecked = false;
    CHECK(rs::assess(inv).items[0].kind == Kind::Usable);
    // After it ran and listed nothing, the vendor module is what to install.
    inv.soapyChecked = true;
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items[0].kind == Kind::NotVisible);
    CHECK(contains(f.items[0].install, "PothosSDR"));
    CHECK(contains(f.items[0].url, "myriadrf.org"));
    CHECK(f.showPage);
}

// THE RADIOCONDA MACHINE (2026-10-21): driver bound, uhd.dll found, the scan
// ran and listed nothing - because UHD itself warned it has no firmware
// images (Inventory::uhdImagesMissing, off EnumResult::uhdImagesMissing). The
// generic "not listed" advice sends this user to install radioconda, which is
// what they already did; the finding must name the images instead.
void testUsrpWithUhdButNoFirmwareImages() {
    Inventory inv = machine();
    addUsrp(inv, "WinUSB");
    inv.uhdRuntime = true;
    inv.soapyChecked = true;
    inv.uhdImagesMissing = true;
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::VendorMissing);
    CHECK(contains(f.items[0].explanation, "firmware images"));
    CHECK(contains(f.items[0].install, "uhd_images_downloader"));
    CHECK(contains(f.items[0].install, "UHD_IMAGES_DIR"));
    CHECK(f.showPage);
    // The log line carries the fact too.
    bool said = false;
    for (const std::string& l : rs::summaryLines(inv, f)) {
        if (contains(l, "uhd found (no firmware images)")) { said = true; }
    }
    CHECK(said);
    // A USRP the scan DID list is usable, images warning or not: a second
    // radio's UHD grumble must not condemn one that works (and a stale warning
    // must not outrank the list itself).
    listedAs(inv, rs::kFamilyUsrp);
    CHECK(rs::assess(inv).items[0].kind == Kind::Usable);
    // Until the scan ran, the warning cannot have come from it: not judged.
    Inventory unscanned = machine();
    addUsrp(unscanned, "WinUSB");
    unscanned.uhdRuntime = true;
    unscanned.soapyChecked = false;
    unscanned.uhdImagesMissing = true;
    CHECK(rs::assess(unscanned).items[0].kind == Kind::Usable);
}

void testLimeNeedsOnlyAWorkingDriver() {
    Inventory inv = machine();
    inv.usb.push_back(node(0x1d50, 0x6108, "USB\\VID_1D50&PID_6108\\C", -1, "CyUsb3", "Cypress"));
    const Findings ok = rs::assess(inv);
    CHECK(ok.items.size() == 1);
    CHECK(ok.items[0].family == rs::kFamilyLime);
    CHECK(ok.items[0].kind == Kind::Usable);
    Inventory bad = machine();
    bad.usb.push_back(node(0x1d50, 0x6108, "USB\\VID_1D50&PID_6108\\C", -1, "", "", 28));
    const Findings f = rs::assess(bad);
    checkComplete(f);
    CHECK(f.items[0].kind == Kind::WrongDriver);
    CHECK(contains(f.items[0].install, "Lime Suite"));
}

// A HackRF Pro has the One's USB id: the page names it from what the device announces on the bus, and says "HackRF" where that says neither.
void testAHackRfProIsNamedFromWhatItAnnounces() {
    const struct { const char* product; const char* name; } rows[] = {
        {"HackRF Pro", "HackRF Pro"}, {"HackRF One", "HackRF One"}, {"", "HackRF"}};
    for (const auto& r : rows) {
        Inventory inv = machine();
        UsbNode n = node(0x1d50, 0x6089, "USB\\X\\1", -1, "usbccgp", "Microsoft");
        n.description = r.product;
        inv.usb.push_back(n);
        const Findings f = rs::assess(inv);
        checkComplete(f);
        CHECK(f.items.size() == 1);
        CHECK(f.items[0].deviceName == r.name);
        CHECK(f.items[0].title == std::string(r.name) + ": wrong driver");
    }
}

void testTheOtherNativeFamiliesNeedWinUsb() {
    struct Row {
        std::uint16_t vid, pid;
        const char* family;
        const char* urlPart;
    };
    const Row rows[] = {
        {0x1d50, 0x60a1, rs::kFamilyAirspy, "airspy.com"},
        {0x03eb, 0x800c, rs::kFamilyAirspyHf, "airspy.com"},
        {0x1d50, 0x6089, rs::kFamilyHackRf, "zadig.akeo.ie"},
    };
    for (const Row& r : rows) {
        Inventory inv = machine();
        inv.usb.push_back(node(r.vid, r.pid, "USB\\X\\1", -1, "usbccgp", "Microsoft"));
        const Findings f = rs::assess(inv);
        checkComplete(f);
        CHECK(f.items.size() == 1);
        CHECK(f.items[0].kind == Kind::WrongDriver);
        CHECK(f.items[0].family == r.family);
        CHECK(contains(f.items[0].url, r.urlPart));
        CHECK(contains(f.items[0].install, "WinUSB"));
        // usbccgp is Windows' own composite driver, not a driver FOR the radio:
        // the page must not call it "the usbccgp driver".
        CHECK(!contains(f.items[0].explanation, "usbccgp"));

        Inventory ok = machine();
        ok.usb.push_back(node(r.vid, r.pid, "USB\\X\\1", -1, "WinUSB", "libwdi"));
        listedAs(ok, r.family);
        CHECK(rs::assess(ok).items[0].kind == Kind::Usable);
    }
}

// TWO RADIOS, one of them fine: no page, the problem still listed - a user with
// a working dongle and a second one on the wrong driver is told about the second
// in the page they open themselves, never interrupted for it.
void testTwoRadiosOneFine() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "RTL2832UUSB", "Realtek");
    addUsrp(inv, "WINUSB");
    inv.uhdRuntime = true;
    inv.soapyChecked = true;
    listedAs(inv, rs::kFamilyUsrp);
    const Findings f = rs::assess(inv);
    checkComplete(f);
    CHECK(f.items.size() == 2);
    CHECK(f.items[0].kind == Kind::WrongDriver);
    CHECK(f.items[1].kind == Kind::Usable);
    CHECK(f.anyUsable);
    CHECK(!f.showPage);

    // Two dongles of one model are two radios: one bound, one not.
    Inventory two = machine();
    addRtl(two, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
    addRtl(two, "USB\\VID_0BDA&PID_2838\\2", "RTL2832UUSB", "Realtek");
    listedAs(two, rs::kFamilyRtl);
    const Findings g = rs::assess(two);
    CHECK(g.items.size() == 2);
    CHECK(g.items[0].kind == Kind::Usable);
    CHECK(g.items[1].kind == Kind::WrongDriver);
    CHECK(!g.showPage);
}

// A radio the application listed that is on no USB bus this check knows (a
// network radio, a family not in the table) is still a radio: no page.
void testAnEnumeratedRadioOfNoKnownFamilySuppressesThePage() {
    Inventory inv = machine();
    inv.visibleCount = 1;  // no family named
    const Findings f = rs::assess(inv);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::NoDevice);
    CHECK(!f.showPage);
}

void testNothingProbedRaisesNothing() {
    Inventory off;  // probed == false: not Windows, or the probe could not run
    off.note = "not probed on this platform";
    const Findings f = rs::assess(off);
    checkComplete(f);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::NotChecked);
    CHECK(!f.showPage);
    CHECK(f.items[0].installed == "not probed on this platform");

    Inventory unreadable = machine();
    unreadable.usbListed = false;  // SetupAPI refused: empty means UNKNOWN
    const Findings g = rs::assess(unreadable);
    checkComplete(g);
    CHECK(g.items.size() == 1);
    CHECK(g.items[0].kind == Kind::NotChecked);
    CHECK(!g.showPage);
    CHECK(g.items[0].explanation != f.items[0].explanation);
}

// Devnodes of a radio this table does not know are none of its business.
void testUnknownDevicesAreIgnored() {
    Inventory inv = machine();
    inv.usb.push_back(node(0x046d, 0xc52b, "USB\\VID_046D&PID_C52B\\1", -1, "usbhub3", "Microsoft"));
    const Findings f = rs::assess(inv);
    CHECK(f.items.size() == 1);
    CHECK(f.items[0].kind == Kind::NoDevice);
}

// --- the tables -----------------------------------------------------------------------

void testTheIdTable() {
    struct Want {
        std::uint16_t vid, pid;
        const char* family;
    };
    // The ids the task named, each read from the vendor's own file (the table in
    // radio_setup.cpp says where).
    const Want want[] = {
        {0x0bda, 0x2838, rs::kFamilyRtl},     {0x0bda, 0x2832, rs::kFamilyRtl},
        {0x1d50, 0x60a1, rs::kFamilyAirspy},  {0x03eb, 0x800c, rs::kFamilyAirspyHf},
        {0x1d50, 0x6089, rs::kFamilyHackRf},  {0x1df7, 0x2500, rs::kFamilySdrPlay},
        {0x1df7, 0x3000, rs::kFamilySdrPlay}, {0x1df7, 0x3010, rs::kFamilySdrPlay},
        {0x1df7, 0x3020, rs::kFamilySdrPlay}, {0x1df7, 0x3030, rs::kFamilySdrPlay},
        {0x1df7, 0x3050, rs::kFamilySdrPlay}, {0x1df7, 0x3060, rs::kFamilySdrPlay},
        {0x2500, 0x0020, rs::kFamilyUsrp},    {0x2500, 0x0021, rs::kFamilyUsrp},
        {0x2500, 0x0022, rs::kFamilyUsrp},    {0x1d50, 0x6108, rs::kFamilyLime},
        {0x0403, 0x601f, rs::kFamilyLime},
    };
    for (const Want& w : want) {
        const rs::KnownDevice* d = rs::findKnownDevice(w.vid, w.pid);
        CHECK(d != nullptr);
        if (d != nullptr) { CHECK(std::string(d->family) == w.family); }
    }
    CHECK(rs::findKnownDevice(0x046d, 0xc52b) == nullptr);
    // 04b4:8613 and 04b4:00f1 are Cypress FX3's own ids, half of USB 3 shares
    // them: never claimed.
    CHECK(rs::findKnownDevice(0x04b4, 0x8613) == nullptr);
    CHECK(rs::findKnownDevice(0x04b4, 0x00f1) == nullptr);
    // No id twice (a second row would never be reached, and says one of the two
    // is wrong).
    std::set<std::pair<int, int>> seen;
    for (const rs::KnownDevice& d : rs::knownDevices()) {
        CHECK(seen.insert({d.vid, d.pid}).second);
        CHECK(d.name[0] != '\0');
    }
}

void testFamilyForDriver() {
    CHECK(rs::familyForDriver("rtlsdr") == rs::kFamilyRtl);
    CHECK(rs::familyForDriver("RTLSDR") == rs::kFamilyRtl);
    CHECK(rs::familyForDriver("hackrf") == rs::kFamilyHackRf);
    CHECK(rs::familyForDriver("airspy") == rs::kFamilyAirspy);
    CHECK(rs::familyForDriver("airspyhf") == rs::kFamilyAirspyHf);
    CHECK(rs::familyForDriver("sdrplay") == rs::kFamilySdrPlay);
    CHECK(rs::familyForDriver("miri") == rs::kFamilySdrPlay);
    CHECK(rs::familyForDriver("mirisdr") == rs::kFamilySdrPlay);
    CHECK(rs::familyForDriver("uhd") == rs::kFamilyUsrp);
    CHECK(rs::familyForDriver("lime") == rs::kFamilyLime);
    CHECK(rs::familyForDriver("pluto").empty());
    CHECK(rs::familyForDriver("").empty());
    // wire-b: guidance for the radios the USB table has no entry for (BladeRF, Pluto, AntSDR); the table itself is unchanged
    {
        const rs::DriverGuidance* b = rs::guidanceForDriver("BladeRF");
        CHECK(b != nullptr);
        if (b != nullptr) { CHECK(std::string(b->module) == "SoapyBladeRF" && std::string(b->text).find("SoapyBladeRF") != std::string::npos); }
        const rs::DriverGuidance* p = rs::guidanceForDriver("plutosdr");
        CHECK(p != nullptr);
        if (p != nullptr) { CHECK(std::string(p->text).find("no driver is needed") != std::string::npos && std::string(p->module) == "SoapyPlutoSDR"); }
        const rs::DriverGuidance* a = rs::guidanceForDriver("ANTSDR");
        CHECK(a != nullptr);
        if (a != nullptr) { CHECK(std::string(a->text).find("192.168.1.10") != std::string::npos && std::string(a->text).find("ADALM-Pluto source") != std::string::npos); }
        // ELAD (screen lane S5b, G1-07c): through the user-installed SoapyELAD module; nothing included or downloaded
        const rs::DriverGuidance* e = rs::guidanceForDriver("ELAD");
        CHECK(e != nullptr);
        if (e != nullptr) {
            const std::string t = e->text;
            CHECK(std::string(e->module) == "SoapyELAD" && t.find("SoapyELAD") != std::string::npos && t.find("does not include and does not download") != std::string::npos && t.find("GPL") != std::string::npos);
        }
        CHECK(rs::guidanceForDriver("rtlsdr") == nullptr);
        CHECK(rs::guidanceForDriver("") == nullptr);
    }
}

void testTheKindNames() {
    CHECK(std::string(rs::kindName(Kind::Usable)) == "usable");
    CHECK(std::string(rs::kindName(Kind::WrongDriver)) == "wrong-driver");
    CHECK(std::string(rs::kindName(Kind::VendorMissing)) == "vendor-missing");
    CHECK(std::string(rs::kindName(Kind::NotVisible)) == "not-visible");
    CHECK(std::string(rs::kindName(Kind::NoDevice)) == "no-device");
    CHECK(std::string(rs::kindName(Kind::NotChecked)) == "not-checked");
}

// --- the log line ------------------------------------------------------------------------

void testTheSummaryLinesNameTheDriverAndLeakNoIdentity() {
    Inventory inv = machine();
    addRtl(inv, "USB\\VID_0BDA&PID_2838\\SERIAL-1234", "RTL2832UUSB", "Realtek");
    const Findings f = rs::assess(inv);
    const std::vector<std::string> lines = rs::summaryLines(inv, f);
    std::string all;
    bool hasFinding = false;
    bool hasPage = false;
    for (const std::string& l : lines) {
        all += l + "\n";
        // Every line is a log line of its own: the prefix, and short enough that
        // the log (191 bytes a line, cut where it stands) keeps all of it. The
        // first version put everything on one line and lost the findings off
        // the end of it.
        CHECK(l.rfind("radio setup: ", 0) == 0);
        CHECK(l.size() < 150);
        if (contains(l, "wrong-driver [RTL2832UUSB (Realtek)]")) { hasFinding = true; }
        if (l == "radio setup: page wanted: yes") { hasPage = true; }
    }
    CHECK(hasFinding);
    CHECK(hasPage);
    CHECK(contains(all, "3 devnode(s) of known radios on the bus"));
    // No instance id, no serial, no path.
    CHECK(!contains(all, "SERIAL-1234"));
    CHECK(!contains(all, "USB\\"));

    // The worst case the bench produces - a long service state, several radios
    // listed - still fits.
    Inventory busy = machine();
    addRtl(busy, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
    busy.sdrplay.serviceState = "running, auto start (SDRplayAPIService)";
    busy.visible = {rs::kFamilyRtl, rs::kFamilyAirspy, rs::kFamilyHackRf, rs::kFamilyUsrp};
    busy.visibleCount = 4;
    for (const std::string& l : rs::summaryLines(busy, rs::assess(busy))) { CHECK(l.size() < 150); }

    Inventory off;
    off.note = "not probed on this platform";
    const std::vector<std::string> offLines = rs::summaryLines(off, rs::assess(off));
    CHECK(offLines.size() == 1);
    CHECK(contains(offLines[0], "not probed (not probed on this platform)"));

    Inventory unreadable = machine();
    unreadable.usbListed = false;
    const std::vector<std::string> badLines = rs::summaryLines(unreadable, rs::assess(unreadable));
    CHECK(badLines.size() == 1);
    CHECK(contains(badLines[0], "the USB bus could not be listed"));
}

// (lane RF1) INSTALLED BUT NOT RUNNING is not "not installed": the page told a person whose SDRplay API was installed, and whose service was merely stopped or
// disabled, to install it. It says the service is not running and how to start it, and does not send them to download anything.
void testSdrPlayServiceStopped() {
    Inventory stopped;
    CHECK(rs::fakeInventory("rsp-stopped", stopped));
    const Findings f = rs::assess(stopped);
    CHECK(f.items.size() == 1);
    if (f.items.empty()) { return; }
    CHECK(f.items[0].kind == Kind::VendorMissing);
    CHECK(contains(f.items[0].title, "SDRplay service not running") && !contains(f.items[0].title, "missing"));
    CHECK(contains(f.items[0].explanation, "is not running"));
    CHECK(!contains(f.items[0].explanation, "not installed"));
    CHECK(contains(f.items[0].install, "Windows Services"));
    CHECK(contains(f.items[0].install, "SDRplay API Service"));
    CHECK(contains(f.items[0].install, "Automatic"));
    CHECK(contains(f.items[0].install, "CHECK AGAIN"));
    CHECK(!contains(f.items[0].install, "Install"));
    // Without the service there at all, installing is still the advice.
    Inventory none;
    CHECK(rs::fakeInventory("rsp-noapi", none));
    const Findings g = rs::assess(none);
    CHECK(g.items.size() == 1 && contains(g.items[0].install, "Install the SDRplay API 3.x from sdrplay.com"));
    // ...and with a service but no library (a broken install), installing again is what repairs it.
    Inventory halfway = stopped;
    halfway.sdrplay.dllFound = false;
    const Findings h = rs::assess(halfway);
    CHECK(h.items.size() == 1 && contains(h.items[0].install, "Install the SDRplay API 3.x from sdrplay.com"));
}

// --- the synthetic machines the bounded run uses ---------------------------------------------

void testTheFakeMachines() {
    struct Row {
        const char* name;
        Kind kind;
        bool page;
    };
    const Row rows[] = {
        {"none", Kind::NoDevice, true},
        {"unreadable", Kind::NotChecked, false},
        {"rtl-dvbt", Kind::WrongDriver, true},
        {"rtl-nodriver", Kind::WrongDriver, true},
        {"rtl-winusb", Kind::NotVisible, true},
        {"rtl-winusb-listed", Kind::Usable, false},
        {"rsp-noapi", Kind::VendorMissing, true},
        {"rsp-stopped", Kind::VendorMissing, true},
        {"rsp-ok", Kind::Usable, false},
        {"usrp-nouhd", Kind::VendorMissing, true},
        {"usrp-ok", Kind::Usable, false},
        {"usrp-unlisted", Kind::NotVisible, true},
        {"usrp-noimages", Kind::VendorMissing, true},
    };
    for (const Row& r : rows) {
        Inventory inv;
        CHECK(rs::fakeInventory(r.name, inv));
        const Findings f = rs::assess(inv);
        checkComplete(f);
        CHECK(f.items.size() == 1);
        if (f.items.empty()) { continue; }
        if (f.items[0].kind != r.kind) {
            std::printf("  fake machine %s gave %s\n", r.name, rs::kindName(f.items[0].kind));
        }
        CHECK(f.items[0].kind == r.kind);
        CHECK(f.showPage == r.page);
        CHECK(inv.note == std::string("FOXSDR_FAKE_RADIO_SETUP=") + r.name);
    }
    // Any other text is refused and leaves the inventory alone.
    Inventory keep = machine();
    keep.note = "untouched";
    CHECK(!rs::fakeInventory("rtl-dvbt ", keep));
    CHECK(!rs::fakeInventory("", keep));
    CHECK(!rs::fakeInventory("RTL-DVBT", keep));
    CHECK(keep.note == "untouched");
}

// --- the probe thread --------------------------------------------------------------------------

using Clock = std::chrono::steady_clock;

// Polls until the probe leaves Running or `limit` passes; returns whether it left.
bool pollUntilSettled(rs::Probe& p, std::chrono::milliseconds limit) {
    const auto until = Clock::now() + limit;
    while (Clock::now() < until) {
        p.poll();
        if (!p.running()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

void testTheProbeDeliversItsResult() {
    rs::Probe p(std::chrono::milliseconds(5000));
    CHECK(p.state() == rs::Probe::State::Idle);
    CHECK(!p.poll());
    CHECK(p.start([]() {
        Inventory inv = machine();
        inv.note = "from the worker";
        return inv;
    }));
    CHECK(p.running());
    CHECK(pollUntilSettled(p, std::chrono::milliseconds(3000)));
    CHECK(p.state() == rs::Probe::State::Done);
    CHECK(p.inventory().note == "from the worker");
    CHECK(p.inventory().probed);
    CHECK(p.finished() == 1);

    // On demand, again: a fresh run replaces the answer.
    CHECK(p.start([]() {
        Inventory inv = machine();
        inv.note = "second";
        return inv;
    }));
    CHECK(pollUntilSettled(p, std::chrono::milliseconds(3000)));
    CHECK(p.inventory().note == "second");
    CHECK(p.finished() == 2);
}

// A PROBE THAT NEVER RETURNS costs a state, not the caller: poll() answers at
// once, the budget turns it into TimedOut, and a new probe may start. The
// first worker is still parked in the collector, as one inside SetupAPI would
// be, and is released at the end.
void testAProbeThatNeverReturns() {
    std::mutex m;
    std::condition_variable cv;
    bool release = false;
    rs::Probe p(std::chrono::milliseconds(60));
    CHECK(p.start([&]() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait(lk, [&] { return release; });
        return machine();
    }));
    // Starting a second while one is in flight is refused.
    CHECK(!p.start([]() { return machine(); }));
    // poll() itself never blocks: a call costs microseconds however long the
    // collector sits there.
    const auto t0 = Clock::now();
    p.poll();
    const auto firstPoll = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0);
    CHECK(firstPoll.count() < 50);
    CHECK(pollUntilSettled(p, std::chrono::milliseconds(3000)));
    CHECK(p.state() == rs::Probe::State::TimedOut);
    // Probed but unreadable: assess() calls it "could not read the USB devices"
    // and never raises the page for it.
    CHECK(p.inventory().probed);
    CHECK(!p.inventory().usbListed);
    {
        const Findings g = rs::assess(p.inventory());
        CHECK(g.items.size() == 1);
        CHECK(g.items[0].kind == Kind::NotChecked);
        CHECK(!g.showPage);
        CHECK(g.items[0].explanation.find("USB") != std::string::npos);
    }
    CHECK(p.inventory().note.find("did not finish") != std::string::npos);
    CHECK(p.finished() == 1);
    // The page may ask again.
    CHECK(p.start([]() {
        Inventory inv = machine();
        inv.note = "fresh";
        return inv;
    }));
    CHECK(pollUntilSettled(p, std::chrono::milliseconds(3000)));
    CHECK(p.state() == rs::Probe::State::Done);
    CHECK(p.inventory().note == "fresh");
    {
        std::lock_guard<std::mutex> lk(m);
        release = true;
    }
    cv.notify_all();
    // Let the abandoned worker finish writing into the state it kept alive; the
    // test would crash here if the probe had handed it a dangling reference.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    p.poll();
    CHECK(p.state() == rs::Probe::State::Done);
}

void testAProbeThatThrows() {
    rs::Probe p(std::chrono::milliseconds(5000));
    CHECK(p.start([]() -> Inventory { throw std::runtime_error("setupapi exploded"); }));
    CHECK(pollUntilSettled(p, std::chrono::milliseconds(3000)));
    CHECK(p.state() == rs::Probe::State::Done);
    CHECK(p.inventory().probed);
    CHECK(!p.inventory().usbListed);
    CHECK(p.inventory().note.find("setupapi exploded") != std::string::npos);
    CHECK(rs::assess(p.inventory()).items[0].kind == Kind::NotChecked);
    CHECK(!p.start(nullptr));  // nothing to run
}

// --- the machine this runs on ---------------------------------------------------------------------

// REPORTED, NOT ASSERTED beyond "it ran and answered coherently": what a bench
// holds cannot be known here. The line is printed so a run on a desk with radios
// shows what the probe saw.
void testTheRealProbe() {
    const Inventory inv = rs::collectInventory();
#if defined(_WIN32)
    CHECK(inv.probed);
    CHECK(inv.usbListed);
    CHECK(inv.nativeChecked);
    for (const UsbNode& n : inv.usb) { CHECK(rs::findKnownDevice(n.vid, n.pid) != nullptr); }
#else
    CHECK(!inv.probed);
    CHECK(inv.note == "not probed on this platform");
#endif
    const Findings f = rs::assess(inv);
    checkComplete(f);
    for (const std::string& l : rs::summaryLines(inv, f)) {
        std::printf("  real probe: %s\n", l.c_str());
    }
}

// --- a USB device VMware holds (0.99.120, lane VM1) ----------------------------------------------------------------------------------------------

rs::UsbBusDevice busDev(std::uint16_t vid, std::uint16_t pid, int problem) {
    rs::UsbBusDevice d;
    d.vid = vid;
    d.pid = pid;
    d.problemCode = problem;
    return d;
}

// THE PLACEHOLDER, AND ONLY IT: id 0E0F:0001, present, not working. Another vendor's id, a working placeholder (VMware gave the device to a running virtual machine on purpose)
// and an empty bus say nothing; a status that could not be read (-1) counts as not working.
void testTheVmwarePlaceholderIsJudgedFromTheBus() {
    CHECK(!rs::vmwareHoldFrom({}).held());
    CHECK(rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)}).held());                                   // the owner's case: "VMware USB Device", problem 10
    CHECK(rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)}).devices == 1);
    CHECK(rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, -1)}).held());                                   // status unreadable: held
    CHECK(!rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 0)}).held());                                   // working: a running VM has it on purpose
    CHECK(!rs::vmwareHoldFrom({busDev(0x0bda, 0x2838, 10)}).held());                                  // another device in trouble is not VMware's
    CHECK(!rs::vmwareHoldFrom({busDev(0x0e0f, 0x0002, 10)}).held());                                  // VMware's other ids are not the placeholder
    CHECK(!rs::vmwareHoldFrom({busDev(0x0e0e, 0x0001, 10)}).held());
    CHECK(rs::vmwareHoldFrom({busDev(0x0bda, 0x2838, 0), busDev(0x0e0f, 0x0001, 10), busDev(0x0e0f, 0x0001, 10)}).devices == 2);
}

// THE BUS READ IS INJECTED: a reader stands in for it, and one that throws says nothing (a check never takes a scan down).
void testTheBusReadIsInjectable() {
    int reads = 0;
    const rs::UsbBusReader held = [&reads] { ++reads; return std::vector<rs::UsbBusDevice>{busDev(0x0e0f, 0x0001, 10)}; };
    CHECK(rs::checkVmwareHold(held).held());
    CHECK(reads == 1);
    const rs::UsbBusReader clear = [] { return std::vector<rs::UsbBusDevice>{busDev(0x0bda, 0x2838, 0)}; };
    CHECK(!rs::checkVmwareHold(clear).held());
    const rs::UsbBusReader throws = []() -> std::vector<rs::UsbBusDevice> { throw std::runtime_error("the bus walk failed"); };
    CHECK(!rs::checkVmwareHold(throws).held());
    // The synthetic bus a bounded run names (FOXSDR_FAKE_USB_BUS): hex ids, an optional decimal problem code; rubbish is skipped.
    const std::vector<rs::UsbBusDevice> bus = rs::standInUsbBus("0e0f:0001:10,0bda:2838,zzz,,1234:5678:0");
    CHECK(bus.size() == 3);
    if (bus.size() == 3) {
        CHECK(bus[0].vid == 0x0e0f && bus[0].pid == 0x0001 && bus[0].problemCode == 10);
        CHECK(bus[1].vid == 0x0bda && bus[1].pid == 0x2838 && bus[1].problemCode == -1);
        CHECK(bus[2].vid == 0x1234 && bus[2].pid == 0x5678 && bus[2].problemCode == 0);
    }
    CHECK(rs::standInUsbBus("").empty());
    CHECK(rs::checkVmwareHold([] { return rs::standInUsbBus("0e0f:0001:10"); }).held());
#if !defined(_WIN32)
    CHECK(rs::readUsbBus().empty());   // the check is absent off Windows
    CHECK(!rs::checkVmwareHold().held());
#endif
}

// AN RX888 WITHOUT ITS WINUSB DRIVER IS NAMED AS ONE, AS FAR AS IT CAN BE (0.99.122; lane RK1's gap: the check said "No radio found"). Its two USB identities are Cypress
// FX3's own (04b4:00f3 before its firmware, 04b4:00f1 after), so the words are "may be an RX888", nothing is installed, and nothing new is counted or reported.
void testAnRx888WithoutWinUsbIsNamed() {
    for (const auto& [pid, service] : std::vector<std::pair<std::uint16_t, const char*>>{{0x00f3, ""}, {0x00f1, "CyUsb3"}}) {
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, pid, "USB\\VID_04B4\\1", -1, service, "", service[0] == '\0' ? 28u : 0u));
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 1);
        if (f.items.size() != 1) { continue; }
        const rs::Finding& x = f.items[0];
        CHECK(x.kind == Kind::WrongDriver);
        CHECK(x.family == "rx888");
        CHECK(x.maybe);
        CHECK(x.installTarget.empty());                        // never installed by FoxSDR
        CHECK(x.title.find("RX888") != std::string::npos);
        CHECK(x.explanation.find("WinUSB") != std::string::npos);
        CHECK(x.install.find("Zadig") != std::string::npos);
        CHECK(f.showPage && !f.anyUsable);
    }
    {   // with WinUSB bound it is left to the program's own list: the old answer
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, 0x00f1, "USB\\VID_04B4\\1", -1, "WinUSB", "libwdi"));
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 1 && f.items[0].kind == Kind::NoDevice);
    }
    {   // the other Cypress ids half the USB 3 world shares are never named
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, 0x8613, "USB\\VID_04B4\\2", -1, "", "", 28));
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 1 && f.items[0].kind == Kind::NoDevice);
    }
    {   // counted nowhere: alone it counts as the "no radio" it used to be; beside a radio only that radio is counted
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, 0x00f3, "USB\\VID_04B4\\1", -1, "", "", 28));
        const auto alone = rs::countsFor(rs::assess(inv));
        CHECK(alone.size() == 1 && alone[0].first == "no-device" && alone[0].second.empty());
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
        listedAs(inv, rs::kFamilyRtl);
        const auto beside = rs::countsFor(rs::assess(inv));
        CHECK(beside.size() == 1 && beside[0].first == "usable" && beside[0].second == "rtlsdr");
    }
    {   // beside a working RTL-SDR: both are listed, and the page does not raise itself
        Inventory inv = machine();
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "WinUSB", "libwdi");
        listedAs(inv, rs::kFamilyRtl);
        inv.usb.push_back(node(0x04b4, 0x00f3, "USB\\VID_04B4\\1", -1, "", "", 28));
        const Findings f = rs::assess(inv);
        CHECK(f.items.size() == 2 && f.anyUsable && !f.showPage);
    }
}

// THE SAME, OBSERVED (0.99.122; FW6's f8122fd8, fitted to the ids being named since): what noteFindings() puts in the health ledger and in the report folder for an FX3
// device on its own is the "no radio on the ports" count and no radio_found report. An RTL-SDR with no driver is the control: the same call counts something else and files
// the report, so the silence is the rule's and not a ledger or a reporter that was never on.
void testNothingNewIsCountedOrReportedForAnFx3Device() {
    namespace health = cascade::core::health;
    namespace rr = cascade::core::radioreport;
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "foxsdr_radio_setup_fx3";
    fs::remove_all(dir);
    fs::create_directories(dir / "radio-reports");
    const std::string id = cascade::core::newInstallId();   // a made-up one is refused, and a refused id counts nothing: the silence would be the test's own
    rr::Reporter::Options o;
    o.dir = (dir / "radio-reports").string();
    o.endpoint = "http://127.0.0.1:9/";
    o.liveSend = true;
    o.transport = [](const std::string&, const std::string&) { return rr::PostResult{true, 204, 0, ""}; };
    o.identity.installId = id;
    o.identity.version = "0.99.122";
    rr::global().configure(o);
    const auto written = [&dir] {
        CHECK(rr::global().waitDiskIdleForTest(30000));
        std::string all;
        for (const auto& f : fs::recursive_directory_iterator(dir / "radio-reports")) {
            if (!f.is_regular_file()) { continue; }
            std::ifstream in(f.path(), std::ios::binary);
            all.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        return all;
    };
    const auto countedBy = [&dir, &id](const char* folder, const std::function<void()>& file) {
        fs::create_directories(dir / folder);
        auto g = health::globalLedger();
        g->reset();
        g->arm(health::HealthLedger::pathIn((dir / folder).string()), id, false);
        file();
        const health::Counts c = g->counts();
        g->reset();
        return c;
    };
    const health::Counts noRadio = countedBy("none", [] { health::noteSetupFinding("no-device", ""); });
    CHECK(!noRadio.empty());
    const health::Counts fx3Counts = countedBy("fx3", [] {
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, 0x00f3, "USB\\VID_04B4\\1", -1, "", "", 28));
        rs::noteFindings(rs::assess(inv));
    });
    CHECK(fx3Counts == noRadio);
    CHECK(written().find("radio_found") == std::string::npos);
    const health::Counts rtlCounts = countedBy("rtl", [] {
        Inventory inv = machine();
        addRtl(inv, "USB\\VID_0BDA&PID_2838\\1", "", "", 28);
        rs::noteFindings(rs::assess(inv));
    });
    CHECK(!rtlCounts.empty() && rtlCounts != noRadio);
    CHECK(written().find("radio_found") != std::string::npos);
    rr::global().configure(rr::Reporter::Options{});
}

// ON A REAL PC (0.99.122): the bus walk keeps only the ids it is asked about, so without the two FX3 ids the guess above could never appear; a machine built by hand does not show that.
void testTheBusWalkKeepsTheFx3IdsAndAGuessIsFollowedUp() {
    CHECK(rs::busNodeWanted(0x04b4, 0x00f3));
    CHECK(rs::busNodeWanted(0x04b4, 0x00f1));
    CHECK(rs::busNodeWanted(0x0bda, 0x2838));
    CHECK(!rs::busNodeWanted(0x04b4, 0x8613));
    CHECK(rs::findKnownDevice(0x04b4, 0x00f3) == nullptr);   // the table still claims neither
    const auto fx3 = [](std::uint16_t pid, const char* service, unsigned problem) {
        Inventory inv = machine();
        inv.usb.push_back(node(0x04b4, pid, "USB\\VID_04B4\\1", -1, service, "", problem));
        return rs::assess(inv);
    };
    const Findings before = fx3(0x00f3, "", 28);
    // The row the first-time setup shows the guess under claims no more than the device's maker.
    CHECK(before.items.size() == 1 && before.items[0].deviceName == "Cypress FX3");
    // The driver goes on: the guess is gone because the device is bound, not because it was unplugged.
    const std::vector<std::string> bound = rs::recheckSentences(before, fx3(0x00f3, "WinUSB", 0));
    CHECK(bound.size() == 1 && bound[0] == "Checked again: Cypress FX3 is ready. Choose it in the Source section.");
    // It came back as its second identity, which needs the driver too: not ready, and not gone.
    const std::vector<std::string> second = rs::recheckSentences(before, fx3(0x00f1, "", 28));
    CHECK(second.size() == 1 && contains(second[0], "Cypress FX3 is still not ready"));
    const std::vector<std::string> gone = rs::recheckSentences(before, rs::assess(machine()));
    CHECK(gone.size() == 1 && contains(gone[0], "is no longer on the USB ports"));
}

// --- WHICH STICK IS WHICH (0.99.122) ------------------------------------------------------------------------------------------------------------------
// The setup listed "RTL-SDR (RTL2832U)" twice with nothing to tell them apart. These machines are built from devnodes as Windows lists them and put through
// the walk's own step: a composite device's product text sits on its device node ("Blog V4L"), and its interfaces say only "Bulk-In, Interface".
void put(Inventory& inv, const rs::BusDevnode& d) {
    UsbNode n;
    if (rs::busNodeFrom(d, n)) { inv.usb.push_back(n); }
}

void stick(Inventory& inv, const std::string& serial, const std::string& product, const char* service, std::uint16_t pid = 0x2838) {
    char base[40];
    std::snprintf(base, sizeof base, "USB\\VID_0BDA&PID_%04X", pid);
    const std::string device = std::string(base) + "\\" + serial;
    put(inv, {0x0bda, pid, device, "", "usbccgp", "Microsoft", "USB", product, 0u});
    put(inv, {0x0bda, pid, std::string(base) + "&MI_00\\7&" + serial, device, service, *service != '\0' ? "libwdi" : "", "USBDevice", "Bulk-In, Interface",
              *service != '\0' ? 0u : 28u});
    put(inv, {0x0bda, pid, std::string(base) + "&MI_01\\7&" + serial, device, "", "", "", "Bulk-In, Interface", 28u});
}

std::vector<std::string> shownNames(const Findings& f) {
    std::vector<std::string> out;
    for (const rs::Finding& x : f.items) { out.push_back(x.shownName); }
    return out;
}

const char* const kTableName = "RTL-SDR (RTL2832U)";
const char* const kV4L = "RTL-SDR Blog V4L (RTL2832U)";

void testAKnownStickIsCalledByItsName() {
    Inventory inv = machine();
    stick(inv, "A", "Blog V4L", "WinUSB");
    stick(inv, "B", "RTL2838UHIDIR", "");
    listedAs(inv, rs::kFamilyRtl);
    const Findings f = rs::assess(inv);
    CHECK(shownNames(f) == (std::vector<std::string>{kV4L, kTableName}));
    if (f.items.size() != 2) { return; }
    CHECK(f.items[0].deviceName == kTableName && f.items[1].deviceName == kTableName);   // what is compared, logged and reported is untouched
    CHECK(f.items[0].title == std::string(kV4L) + ": ready");
    CHECK(f.items[1].title == std::string(kTableName) + ": wrong driver");
    Inventory other = machine();
    stick(other, "A", "NESDR SMArt v5", "WinUSB");
    CHECK(shownNames(rs::assess(other)) == (std::vector<std::string>{"NESDR SMArt v5 (RTL2832U)"}));
    for (const char* generic : {"", "RTL2838UHIDIR", "RTL2832U", "Bulk-In, Interface", "USB2.0 DVB-T"}) {
        Inventory one = machine();
        stick(one, "A", generic, "WinUSB");
        CHECK(shownNames(rs::assess(one)) == (std::vector<std::string>{kTableName}));
    }
}

void testAStickNameIsForeignText() {
    const auto shown = [](const std::string& product) {
        Inventory inv = machine();
        stick(inv, "A", product, "WinUSB");
        const Findings f = rs::assess(inv);
        return f.items.size() == 1 ? f.items[0].shownName : std::string();
    };
    CHECK(shown("  Blog V4L\r\n\x01\xc3\xa9  ") == kV4L);                      // control and non-ASCII bytes are dropped
    CHECK(shown("Blog V4 %s%n") == "RTL-SDR Blog V4 %s%n (RTL2832U)");            // text, never a format
    CHECK(shown("\x07\x07") == kTableName);
    CHECK(shown("Blog V4" + std::string(200, 'x')) == "RTL-SDR Blog V4" + std::string(25, 'x') + " (RTL2832U)");   // 32 characters of the stick's at most
}

void testTwoRowsTheSameAreNumbered() {
    for (const char* product : {"RTL2838UHIDIR", "Blog V4L", ""}) {
        const std::string name = std::string(product) == "Blog V4L" ? kV4L : kTableName;
        Inventory forwards = machine();
        stick(forwards, "A", product, "WinUSB");
        stick(forwards, "B", product, "");
        Inventory backwards = machine();
        stick(backwards, "B", product, "");
        stick(backwards, "A", product, "WinUSB");
        CHECK(shownNames(rs::assess(forwards)) == (std::vector<std::string>{name + " 1", name + " 2"}));
        CHECK(shownNames(rs::assess(backwards)) == (std::vector<std::string>{name + " 2", name + " 1"}));   // the number is the device's, not the listing's
    }
}

void testCheckAgainNamesTheSameStick() {
    Inventory before = machine();
    stick(before, "A", "Blog V4L", "");
    Inventory after = machine();
    stick(after, "A", "Blog V4L", "WinUSB");
    listedAs(after, rs::kFamilyRtl);
    const std::vector<std::string> ready = rs::recheckSentences(rs::assess(before), rs::assess(after));
    CHECK(ready.size() == 1 && ready[0] == std::string("Checked again: ") + kV4L + " is ready. Choose it in the Source section.");
    // Two alike, the first one pulled out: it is the first that is said to be gone.
    Inventory two = machine();
    stick(two, "A", "RTL2838UHIDIR", "");
    stick(two, "B", "RTL2838UHIDIR", "");
    Inventory left = machine();
    stick(left, "B", "RTL2838UHIDIR", "");
    const std::vector<std::string> gone = rs::recheckSentences(rs::assess(two), rs::assess(left));
    CHECK(gone.size() == 2);
    if (gone.size() == 2) {
        CHECK(contains(gone[0], "RTL-SDR (RTL2832U) 1 is no longer on the USB ports"));
        CHECK(contains(gone[1], "RTL-SDR (RTL2832U) is still not ready"));
    }
}

// NOTHING NEW IS SENT: the radio-found report for a stick that has a name is, byte for byte, the one noteFindings() has always filed.
void testTheReportSaysWhatItAlwaysSaid() {
    namespace rr = cascade::core::radioreport;
    namespace fs = std::filesystem;
    const std::string id = cascade::core::newInstallId();
    const auto written = [&id](const char* folder, const std::function<void()>& file) {
        const fs::path dir = fs::temp_directory_path() / folder;
        fs::remove_all(dir);
        fs::create_directories(dir / "radio-reports");
        rr::Reporter::Options o;
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = true;
        o.nowEpoch = [] { return std::int64_t{1800000000}; };
        o.steadyMs = [] { return std::int64_t{1000}; };
        o.sessionId = "0123456789abcdef";
        o.sessionStartEpoch = 1800000000;
        o.transport = [](const std::string&, const std::string&) { return rr::PostResult{true, 204, 0, ""}; };
        o.identity.installId = id;
        o.identity.version = "0.99.122";
        rr::global().configure(o);
        file();
        CHECK(rr::global().waitDiskIdleForTest(30000));
        std::string all;
        for (const auto& f : fs::recursive_directory_iterator(dir / "radio-reports")) {
            if (!f.is_regular_file()) { continue; }
            std::ifstream in(f.path(), std::ios::binary);
            all.append(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        rr::global().configure(rr::Reporter::Options{});
        return all;
    };
    const std::string named = written("foxsdr_names_a", [] {
        Inventory inv = machine();
        stick(inv, "SECRET1", "Blog V4L", "", 0x2832);
        stick(inv, "SECRET2", "Blog V4L", "", 0x2832);
        rs::noteFindings(rs::assess(inv));
    });
    const std::string always = written("foxsdr_names_b", [] { rr::noteFound("rtlsdr", "", "RTL-SDR (RTL2832U)", "wrong-driver", "first-run-check", "0bda:2832"); });
    CHECK(rs::findKnownDevice(0x0bda, 0x2832) != nullptr);
    CHECK(contains(always, "radio_found"));
    CHECK(named == always);
    CHECK(!contains(named, "Blog"));
    CHECK(!contains(named, "SECRET"));   // nor the instance id, which can hold a serial number
}

// THE NOTICE IS NOT A FINDING: the findings are counted anonymously and filed as radio_found events (noteFindings reads f.items), so the placeholder must change none of them.
// It reaches the page and the log through Findings::vmware and nothing else.
void testTheVmwareNoticeIsNoFinding() {
    // placeholder present and no radio at all: the page's one finding is still "no radio on the USB ports"
    Inventory none = machine();
    none.vmware = rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)});
    const Findings fn = rs::assess(none);
    CHECK(fn.vmware.held());
    CHECK(fn.items.size() == 1 && fn.items[0].kind == Kind::NoDevice);
    CHECK(fn.showPage);
    // the same machine without it: the same finding, no notice
    const Findings plain = rs::assess(machine());
    CHECK(!plain.vmware.held());
    CHECK(plain.items.size() == fn.items.size() && plain.items[0].kind == fn.items[0].kind && plain.items[0].title == fn.items[0].title);
    // a radio that works beside it: usable, the page does not raise itself, the notice stays true
    Inventory both = machine();
    addRtl(both, "USB\\VID_0BDA&PID_2838\\A", "WinUSB", "libwdi");
    listedAs(both, rs::kFamilyRtl);
    both.vmware = rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)});
    const Findings fb = rs::assess(both);
    CHECK(fb.vmware.held() && fb.anyUsable && !fb.showPage);
    CHECK(fb.items.size() == 1 && fb.items[0].kind == Kind::Usable);
    // a bus that could not be read has no notice to give
    Inventory unreadable = machine();
    unreadable.usbListed = false;
    CHECK(!rs::assess(unreadable).vmware.held());
}

// NOTHING OF IT IS COUNTED OR SENT: the usage vocabulary (core/health_events.hpp, the only tokens a count can carry) has no word for it, and noteFindings() - which counts
// the findings' kinds and files radio_found events - is handed the same findings with and without the notice.
void testTheNoticeIsCountedNowhere() {
    for (const std::string& token : cascade::core::health::allTokens()) {
        std::string lower = token;
        for (char& c : lower) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
        CHECK(lower.find("vmware") == std::string::npos);
        CHECK(lower.find("0e0f") == std::string::npos);
    }
    Inventory held = machine();
    held.vmware = rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)});
    const Findings f = rs::assess(held);
    const Findings plain = rs::assess(machine());
    CHECK(f.items.size() == plain.items.size());
    for (std::size_t i = 0; i < f.items.size() && i < plain.items.size(); ++i) {
        CHECK(f.items[i].kind == plain.items[i].kind);
        CHECK(f.items[i].vid == plain.items[i].vid && f.items[i].pid == plain.items[i].pid);   // no radio is named by the placeholder, so no radio_found event is filed for it
        CHECK(f.items[i].family == plain.items[i].family && f.items[i].deviceName == plain.items[i].deviceName);
    }
}

// THE SENTENCES: the radio is named only when the saved radio is missing; the advice says what to do and that the radio must be plugged in again; nothing is made up about a model.
void testTheVmwareSentences() {
    const rs::VmwareHold none;
    rs::VmwareHold held;
    held.devices = 1;
    CHECK(rs::vmwareHoldNotice(none, "").empty());
    CHECK(rs::vmwareHoldNotice(none, "uhd b200").empty());
    CHECK(rs::vmwareHoldLogText(none).empty());
    const std::string plain = rs::vmwareHoldNotice(held, "");
    CHECK(plain.find("held by VMware") != std::string::npos);
    CHECK(plain.find("may be your radio") != std::string::npos);
    CHECK(plain.find("unplug the radio and plug it in again") != std::string::npos);
    CHECK(plain.find("Close VMware") != std::string::npos && plain.find("USB Arbitration Service") != std::string::npos);
    CHECK(plain.find("saved radio") == std::string::npos);   // no model is named, and no saved radio claimed
    const std::string named = rs::vmwareHoldNotice(held, "uhd b200");
    CHECK(named.find("your saved radio uhd b200 may be the one") != std::string::npos);
    CHECK(named.find("unplug the radio and plug it in again") != std::string::npos);
    CHECK(rs::vmwareHoldExplanation("").find("uhd b200") == std::string::npos);
    CHECK(rs::vmwareHoldTitle() == "A USB device is held by VMware");
    CHECK(rs::vmwareHoldNotice(held, "") == rs::vmwareHoldExplanation("") + " " + rs::vmwareHoldAdvice());
    // the log's line is English, whole, names no radio and carries no id of a device but the placeholder's own
    const std::string log = rs::vmwareHoldLogText(held);
    CHECK(log.find("held by VMware") != std::string::npos && log.find("VID_0E0F&PID_0001") != std::string::npos);
    CHECK(log.find("unplug the radio and plug it in again") != std::string::npos);
    CHECK(log.size() + 13 < 191);
}

// THE DIAGNOSTICS LOG says it once, as one of the check's own lines, short enough for the log's line; a machine without it has no such line.
void testTheVmwareSummaryLine() {
    Inventory inv = machine();
    inv.vmware = rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)});
    const std::vector<std::string> lines = rs::summaryLines(inv, rs::assess(inv));
    int said = 0;
    for (const std::string& l : lines) {
        CHECK(l.rfind("radio setup: ", 0) == 0);
        CHECK(l.size() < 191);
        if (l.find("held by VMware") != std::string::npos) { ++said; }
    }
    CHECK(said == 1);
    int plain = 0;
    for (const std::string& l : rs::summaryLines(machine(), rs::assess(machine()))) {
        if (l.find("VMware") != std::string::npos) { ++plain; }
    }
    CHECK(plain == 0);
}

// THE SYNTHETIC MACHINES a bounded run names: the placeholder alone raises the page with the notice; beside a working radio it raises nothing.
void testTheVmwareFakeMachines() {
    Inventory held;
    CHECK(rs::fakeInventory("vmware-held", held));
    const Findings f = rs::assess(held);
    CHECK(f.vmware.held() && f.showPage && f.items.size() == 1 && f.items[0].kind == Kind::NoDevice);
    Inventory ok;
    CHECK(rs::fakeInventory("vmware-held-rtl-ok", ok));
    const Findings g = rs::assess(ok);
    CHECK(g.vmware.held() && !g.showPage && g.items.size() == 1 && g.items[0].kind == Kind::Usable);
}

// A CHECK AGAIN AFTER IT GOES AWAY clears the notice: the next inventory carries none, and the re-check sentence is the ordinary one (the radio is on the bus now).
void testTheNoticeClearsWhenTheDeviceGoes() {
    Inventory before = machine();
    before.vmware = rs::vmwareHoldFrom({busDev(0x0e0f, 0x0001, 10)});
    const Findings was = rs::assess(before);
    CHECK(was.vmware.held());
    Inventory after = machine();
    addRtl(after, "USB\\VID_0BDA&PID_2838\\A", "WinUSB", "libwdi");
    listedAs(after, rs::kFamilyRtl);
    after.vmware = rs::vmwareHoldFrom({busDev(0x0bda, 0x2838, 0)});   // the radio's own id is back; the placeholder is gone
    const Findings now = rs::assess(after);
    CHECK(!now.vmware.held());
    const std::vector<std::string> said = rs::recheckSentences(was, now);
    CHECK(!said.empty());
    bool ready = false;
    for (const std::string& v : said) { ready = ready || v.find("is ready") != std::string::npos; }
    CHECK(ready);
}

}  // namespace

int main() {
    testEmptyBus();
    testRtlOnTheTelevisionDriverNamesZadig();
    testWrongDriverRtlOffersInterfaceZeroForTheOneClickInstall();
    testRtlWithNoDriverAtAll();
    testRtlOnWinUsbWithTheIrInterfaceInTrouble();
    testRtlBoundCorrectlyButNotListed();
    testRspWithNoApi();
    testRspIdsAreNeverSentToZadig();
    testRspWithTheApiButTheServiceStopped();
    testUsrpWithUhdAndListedIsUsable();
    testUsrpWithoutUhd();
    testUsrpBoundToTheWrongDriverNamesUhd();
    testUsrpTheScanNeverRanAndTheScanThatFoundNothing();
    testUsrpWithUhdButNoFirmwareImages();
    testLimeNeedsOnlyAWorkingDriver();
    testAHackRfProIsNamedFromWhatItAnnounces();
    testTheOtherNativeFamiliesNeedWinUsb();
    testTwoRadiosOneFine();
    testAnEnumeratedRadioOfNoKnownFamilySuppressesThePage();
    testNothingProbedRaisesNothing();
    testUnknownDevicesAreIgnored();
    testTheIdTable();
    testFamilyForDriver();
    testTheKindNames();
    testTheSummaryLinesNameTheDriverAndLeakNoIdentity();
    testTheFakeMachines();
    testSdrPlayServiceStopped();
    testTheProbeDeliversItsResult();
    testAProbeThatNeverReturns();
    testAProbeThatThrows();
    testTheVmwarePlaceholderIsJudgedFromTheBus();
    testTheBusReadIsInjectable();
    testTheVmwareNoticeIsNoFinding();
    testTheNoticeIsCountedNowhere();
    testTheVmwareSentences();
    testAKnownStickIsCalledByItsName();
    testAStickNameIsForeignText();
    testTwoRowsTheSameAreNumbered();
    testCheckAgainNamesTheSameStick();
    testTheReportSaysWhatItAlwaysSaid();
    testTheVmwareSummaryLine();
    testTheVmwareFakeMachines();
    testTheNoticeClearsWhenTheDeviceGoes();
    testAnRx888WithoutWinUsbIsNamed();
    testTheBusWalkKeepsTheFx3IdsAndAGuessIsFollowedUp();
    testNothingNewIsCountedOrReportedForAnFx3Device();
    testTheRealProbe();
    return testSummary("test_radio_setup");
}
