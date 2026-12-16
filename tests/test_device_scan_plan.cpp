// Tests for core/device_scan_plan.hpp - which SoapySDR drivers may be asked
// for devices while radios are open.
//
// The report (2026-09-23): the owner's B200 never appeared on the patch page
// while the receiver had an RTL-SDR open, because the SoapySDR scan was
// deferred outright. The danger that deferral guarded against is SoapyRTLSDR
// resetting a streaming RTL dongle - a SAME-FAMILY danger - so the plan now
// leaves out only the open radios' own drivers, and defers only when it cannot
// vouch for one.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/device_scan_plan.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "test_check.hpp"

using cascade::gui::OpenRadio;
using cascade::gui::planSoapyScan;
using cascade::gui::rowFromSkippedDriver;
using cascade::gui::SoapyScanMode;
using cascade::gui::soapyModulesForFamily;

namespace {

using Names = std::vector<std::string>;

void testNothingOpenIsAFullScan() {
    const auto p = planSoapyScan({}, 0, false);
    CHECK(p.mode == SoapyScanMode::Full);
    CHECK(p.skipDrivers.empty());
    // The generator and a file are not radios.
    const auto q = planSoapyScan({{"siggen", ""}, {"file", ""}}, 0, false);
    CHECK(q.mode == SoapyScanMode::Full);
    CHECK(q.skipDrivers.empty());
}

// THE OWNER'S CASE: an RTL-SDR in the receiver, looking for a B200.
void testAnOpenRtlSdrLeavesOutOnlyTheRtlDriver() {
    const auto p = planSoapyScan({{"rtlsdr", "serial=00000001"}}, 0, false);
    CHECK(p.mode == SoapyScanMode::SkipSome);
    CHECK(p.skipDrivers == Names({"rtlsdr"}));
    // uhd is not left out: that is the whole fix.
    CHECK(!rowFromSkippedDriver(p.skipDrivers, "driver=uhd,serial=31"));
    CHECK(rowFromSkippedDriver(p.skipDrivers, "driver=rtlsdr,serial=1"));
}

// A SoapySDR radio is known by its args' driver - and the receiver on a B200
// leaves only UHD out, so a second dongle can still be found.
void testAnOpenSoapyRadioLeavesOutItsOwnDriver() {
    const auto p = planSoapyScan({{"soapy", "driver=uhd,serial=31"}}, 0, false);
    CHECK(p.mode == SoapyScanMode::SkipSome);
    CHECK(p.skipDrivers == Names({"uhd"}));
    // Case in the args does not matter; nor do spaces round the '='.
    const auto q = planSoapyScan({{"SOAPY", "serial=1, Driver = HackRF"}}, 0, false);
    CHECK(q.skipDrivers == Names({"hackrf"}));
}

// The receiver's radio and every patch radio count, each family once.
void testSeveralRadiosUnionTheirFamilies() {
    const auto p = planSoapyScan({{"rtlsdr", "serial=1"},
                                  {"soapy", "driver=uhd,serial=31"},
                                  {"rtlsdr", "serial=2"},
                                  {"siggen", ""}},
                                 0, false);
    CHECK(p.mode == SoapyScanMode::SkipSome);
    CHECK(p.skipDrivers == Names({"rtlsdr", "uhd"}));
}

void testTheFamilyTable() {
    bool known = false;
    CHECK(soapyModulesForFamily("hackrf", "", known) == Names({"hackrf"}) && known);
    CHECK(soapyModulesForFamily("airspy", "", known) == Names({"airspy"}) && known);
    CHECK(soapyModulesForFamily("airspyhf", "", known) == Names({"airspyhf"}) && known);
    // A Mirics chip is claimed by the SDRplay module as well as SoapyMiri -
    // and the claim runs BOTH WAYS. An RSP1/RSP1A/RSP2 opened through the
    // native SDRplay API driver is still a Mirics chip on the bus, so
    // SoapyMiri's probe can reach it exactly as SoapySDRPlay's can reach a
    // unit opened by the native Mirics driver. Through 0.99.34 "sdrplay" left
    // out only {"sdrplay"}, and a scan beside an open RSP still asked miri.
    CHECK(soapyModulesForFamily("sdrplay", "", known) == Names({"sdrplay", "miri", "mirisdr"}) &&
          known);
    CHECK(soapyModulesForFamily("mirisdr", "", known) == Names({"sdrplay", "miri", "mirisdr"}) &&
          known);
    // The same unit opened THROUGH SoapySDR, by either module, is the same
    // chip with the same two modules able to probe it.
    CHECK(soapyModulesForFamily("soapy", "driver=sdrplay,serial=1", known) ==
              Names({"sdrplay", "miri", "mirisdr"}) &&
          known);
    CHECK(soapyModulesForFamily("soapy", "driver=miri,index=0", known) ==
              Names({"sdrplay", "miri", "mirisdr"}) &&
          known);
    CHECK(soapyModulesForFamily("rx888", "", known) == Names({"sddc"}) && known);
    CHECK(soapyModulesForFamily("pluto", "", known) == Names({"plutosdr"}) && known);
    CHECK(soapyModulesForFamily("siggen", "", known).empty() && known);
    // Unknown: never guessed.
    soapyModulesForFamily("newradio", "", known);
    CHECK(!known);
    soapyModulesForFamily("soapy", "serial=31", known);  // no driver named
    CHECK(!known);
    // THE RTL_TCP CLIENT (0.99.70) IS A KNOWN FAMILY WITH NO SOAPY MODULE: it is
    // a TCP connection no module's probe touches, so it protects no local
    // dongle and a scan beside it must not be deferred (a deferral would say
    // "the vendor probe opens and resets every dongle" about a socket).
    CHECK(soapyModulesForFamily("rtltcp", "rtltcp=127.0.0.1:1234", known).empty());
    CHECK(known);
    {
        const auto p = planSoapyScan({{"rtltcp", "rtltcp=127.0.0.1:1234"}}, 0, false);
        CHECK(p.mode != SoapyScanMode::Defer);
        CHECK(p.mode == SoapyScanMode::SkipSome);
        CHECK(p.skipDrivers.empty());  // nothing is left out of the scan
        // Beside a real dongle it adds nothing to what that dongle leaves out.
        const auto q = planSoapyScan({{"rtltcp", "rtltcp=10.0.0.5:1234"}, {"rtlsdr", "serial=1"}},
                                     0, false);
        CHECK(q.mode == SoapyScanMode::SkipSome);
        CHECK(q.skipDrivers == Names({"rtlsdr"}));
        // Still deferred for the reasons that have nothing to do with the family.
        CHECK(planSoapyScan({{"rtltcp", "rtltcp=127.0.0.1:1234"}}, 0, true).mode ==
              SoapyScanMode::Defer);
        CHECK(planSoapyScan({{"rtltcp", "rtltcp=127.0.0.1:1234"}}, 1, false).mode ==
              SoapyScanMode::Defer);
    }
}

// DEFERRED, exactly as before, whenever it cannot vouch for a driver.
void testItDefersWhenItCannotVouch() {
    // A radio still opening: its device may already be inside a driver.
    CHECK(planSoapyScan({}, 0, true).mode == SoapyScanMode::Defer);
    CHECK(planSoapyScan({{"rtlsdr", "serial=1"}}, 0, true).mode == SoapyScanMode::Defer);
    // A family nobody has told this table about.
    const auto u = planSoapyScan({{"rtlsdr", "serial=1"}, {"newradio", ""}}, 0, false);
    CHECK(u.mode == SoapyScanMode::Defer);
    CHECK(u.skipDrivers.empty());
    // A SoapySDR device open that no receiver or patch radio accounts for -
    // one the dead-device policy abandoned; its driver cannot be named.
    CHECK(planSoapyScan({}, 1, false).mode == SoapyScanMode::Defer);
    CHECK(planSoapyScan({{"soapy", "driver=uhd"}}, 1, false).mode == SoapyScanMode::Defer);
}

// A PATCH RADIO WAITS for a scan that may probe it (found in the hardware
// check: the page's first-frame scan started as the patch opened its radios).
void testWhatAScanInFlightMayProbe() {
    using cascade::gui::scanMayProbe;
    // A whole-bus scan may probe anything but the generator.
    CHECK(scanMayProbe(Names({}), "rtlsdr", "serial=1"));
    CHECK(scanMayProbe(Names({}), "soapy", "driver=uhd"));
    CHECK(!scanMayProbe(Names({}), "siggen", ""));
    // A TCP source is never on a bus a probe walks: a patch radio on one does
    // not wait for a scan, whole-bus or partial.
    CHECK(!scanMayProbe(Names({}), "rtltcp", "rtltcp=127.0.0.1:1234"));
    CHECK(!scanMayProbe(Names({"rtlsdr"}), "rtltcp", "rtltcp=127.0.0.1:1234"));
    // A scan that left rtlsdr out does not touch an RTL dongle...
    CHECK(!scanMayProbe(Names({"rtlsdr"}), "rtlsdr", "serial=2"));
    // ...but does ask uhd, so a B200 waits.
    CHECK(scanMayProbe(Names({"rtlsdr"}), "soapy", "driver=uhd,serial=31"));
    // A Mirics chip is only safe when every module that claims it was left out.
    CHECK(scanMayProbe(Names({"sdrplay"}), "mirisdr", ""));
    CHECK(!scanMayProbe(Names({"sdrplay", "miri", "mirisdr"}), "mirisdr", ""));
    // ...and so is an RSP opened through the SDRplay API: a scan that left
    // out only the SDRplay module still asks SoapyMiri, which can reach it.
    CHECK(scanMayProbe(Names({"sdrplay"}), "sdrplay", ""));
    CHECK(!scanMayProbe(Names({"sdrplay", "miri", "mirisdr"}), "sdrplay", ""));
    // THE REPORTED CASE, through the plan: an RSP open on the native SDRplay
    // driver leaves every module that claims a Mirics chip out of the scan.
    const auto rsp = planSoapyScan({{"sdrplay", "serial=1811003EFB"}}, 0, false);
    CHECK(rsp.mode == SoapyScanMode::SkipSome);
    CHECK(rsp.skipDrivers == Names({"sdrplay", "miri", "mirisdr"}));
    // Unknown families are assumed probed.
    CHECK(scanMayProbe(Names({"rtlsdr"}), "newradio", ""));
    CHECK(scanMayProbe(Names({"rtlsdr"}), "soapy", "serial=9"));
}

void testRowsWithoutADriverAreNotKeptBlindly() {
    CHECK(!rowFromSkippedDriver(Names({"rtlsdr"}), "serial=1"));
    CHECK(!rowFromSkippedDriver(Names({}), "driver=rtlsdr"));
    CHECK(rowFromSkippedDriver(Names({"uhd"}), "type=b200,Driver=UHD,serial=31"));
}

// --- F204602B5329B268: UHD IS ASKED ONLY WHEN A USRP COULD BE HERE ---------
//
// The child probing driver=uhd died on a machine whose only radio was an
// SDRplay RSPdx. The rule, with a fake USB list standing in for the SetupAPI
// / sysfs listing: no USRP on the bus -> uhd left out; a USRP plugged in, a
// saved or open UHD source, or the network switch -> asked.
void testUhdIsAskedOnlyWhenAUsrpCouldBeHere() {
    using cascade::gui::isUsrpUsbId;
    using cascade::gui::soapyDriversWithNoHardware;
    using cascade::gui::UsbVidPid;
    const Names uhd{"uhd"};

    // The field machine: an SDRplay RSPdx (1df7:3060) and ordinary USB kit.
    const std::vector<UsbVidPid> sdrplayOnly{{0x1DF7, 0x3060}, {0x046D, 0xC52B}, {0x8087, 0x0026}};
    CHECK(soapyDriversWithNoHardware(sdrplayOnly, true, Names({}), false) == uhd);
    // An empty bus is still a listing that answered.
    CHECK(soapyDriversWithNoHardware({}, true, Names({}), false) == uhd);
    // Soapy args naming other drivers do not bring uhd back.
    CHECK(soapyDriversWithNoHardware(sdrplayOnly, true,
                                     Names({"driver=sdrplay,serial=1", "", "driver=rtlsdr"}),
                                     false) == uhd);

    // A USRP ON THE BUS, every id UHD itself searches (b200_iface.hpp /
    // uhd-usrp.rules): each alone brings uhd back.
    const std::vector<UsbVidPid> usrps{{0x2500, 0x0020},   // B200/B210
                                       {0x2500, 0x0021},   // B200mini
                                       {0x2500, 0x0022},   // B205mini
                                       {0x2500, 0x0023},   // B206mini
                                       {0x2500, 0x0002},   // B100
                                       {0x2500, 0x7777},   // any later Ettus product
                                       {0x3923, 0x7813},   // NI-branded B200
                                       {0x3923, 0x7814},   // NI-branded B210
                                       {0xFFFE, 0x0002}};  // USRP1
    for (const UsbVidPid& id : usrps) {
        CHECK(isUsrpUsbId(id));
        std::vector<UsbVidPid> bus = sdrplayOnly;
        bus.push_back(id);
        CHECK(soapyDriversWithNoHardware(bus, true, Names({}), false).empty());
    }
    // National Instruments makes much that is not a USRP, and a bare FX3
    // bootloader is not something b200_find looks for.
    for (const UsbVidPid& id : std::vector<UsbVidPid>{{0x3923, 0x7812},
                                                      {0x3923, 0x7815},
                                                      {0x3923, 0x7166},
                                                      {0x04B4, 0x00F3},
                                                      {0x04B4, 0x00F0},
                                                      {0xFFFE, 0x0003},
                                                      {0x2501, 0x0020}}) {
        CHECK(!isUsrpUsbId(id));
        std::vector<UsbVidPid> bus = sdrplayOnly;
        bus.push_back(id);
        CHECK(soapyDriversWithNoHardware(bus, true, Names({}), false) == uhd);
    }

    // A SAVED OR OPEN UHD SOURCE: the user has a USRP - on the network, or
    // switched off today - and its args are how the scan knows. Case and
    // spacing as a hand-edited config might spell them.
    CHECK(soapyDriversWithNoHardware(sdrplayOnly, true, Names({"driver=uhd,serial=31"}), false)
              .empty());
    CHECK(soapyDriversWithNoHardware(sdrplayOnly, true,
                                     Names({"", "type=usrp2, Driver = UHD ,addr=192.168.10.2"}),
                                     false)
              .empty());

    // THE NETWORK SWITCH.
    CHECK(soapyDriversWithNoHardware(sdrplayOnly, true, Names({}), true).empty());

    // A LISTING THAT FAILED is not an empty bus: absence is unknown, and the
    // probe runs as it always did.
    CHECK(soapyDriversWithNoHardware({}, false, Names({}), false).empty());
}

// --- DRIVE FIXES 3, ITEM 1: NO PROBE THAT CAN RAISE THE FIREWALL'S PROMPT UNLESS NETWORK RADIOS WERE ASKED FOR ---
// A real-mouse drive opened a Radio node's Device list in the Patch inspector; the helper's probe made a socket and Windows put its "allow this app"
// prompt over the whole desktop. Every scan - the Source list opening, Refresh, the Patch inspector's Device list - ends in Engine::scanSoapy, which
// takes its list of drivers to leave out from soapyDriversToLeaveOut: so the Patch inspector's probe passes the same switches as the SIGNAL bank's.
void testNetworkProbesNeedTheSwitch() {
    using cascade::gui::soapyDriversToLeaveOut;
    using cascade::gui::soapyUhdUsbOnly;
    using cascade::gui::UsbVidPid;
    const std::vector<UsbVidPid> b200{{0x2500, 0x0020}};
    const std::vector<UsbVidPid> none{{0x046D, 0xC52B}};
    const auto has = [](const Names& v, const char* n) { return std::find(v.begin(), v.end(), std::string(n)) != v.end(); };

    // switch off, a USRP on the USB bus (the drive's machine): the network drivers are out, UHD is asked - on the USB bus only
    const Names off = soapyDriversToLeaveOut(b200, true, Names({}), false);
    CHECK(has(off, "remote") && has(off, "netsdr") && has(off, "redpitaya"));
    CHECK(!has(off, "uhd"));
    CHECK(soapyUhdUsbOnly(off, Names({}), false));
    // switch off, no USRP: UHD out as before, the network drivers out, nothing to restrict
    const Names noUsrp = soapyDriversToLeaveOut(none, true, Names({}), false);
    CHECK(has(noUsrp, "uhd") && has(noUsrp, "remote"));
    CHECK(!soapyUhdUsbOnly(noUsrp, Names({}), false));
    // a failed USB listing is not a reason to probe the network
    const Names unlisted = soapyDriversToLeaveOut({}, false, Names({}), false);
    CHECK(has(unlisted, "remote") && has(unlisted, "netsdr") && has(unlisted, "redpitaya") && !has(unlisted, "uhd"));
    // the switch on: nothing is left out, UHD is not restricted
    CHECK(soapyDriversToLeaveOut(b200, true, Names({}), true).empty());
    CHECK(soapyDriversToLeaveOut(none, true, Names({}), true).empty());
    CHECK(!soapyUhdUsbOnly({}, Names({}), true));
    // a saved or open source of one of them keeps that driver asked (the user has one) - and a named UHD source is not restricted
    const Names namedRemote = soapyDriversToLeaveOut(none, true, Names({"driver=remote,remote=tcp://10.0.0.5"}), false);
    CHECK(!has(namedRemote, "remote") && has(namedRemote, "netsdr"));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,addr=192.168.10.2"}), false));
    // the old rule is untouched underneath
    CHECK(has(soapyDriversWithNoHardware(none, true, Names({}), false), "uhd"));
}

// THE SAVED B200 (LB1, 0.99.121, crash row 52). UHD's find starts one thread per device family at once; with no `type` in its hint the B200, B100 and
// USRP1 families all walk the USB bus through one shared libusb context, and libusb 1.0.27's Windows backend crashes when two threads list devices at the
// same time (libusb issue 1793, fixed in 1.0.30), while the X300, USRP2 and MPM families send a network broadcast. A saved or open radio that is
// positively a USB B200 - the row the search wrote: type=b200, no address of any kind - must therefore keep the scan USB-only, exactly as a machine with a
// USRP on the bus and no saved UHD radio already gets. Anything not positively a B200 keeps today's rule: the user may have a network USRP whose address
// lives in exactly those args.
void testASavedB200KeepsTheUhdScanUsbOnly() {
    using cascade::gui::soapyUhdUsbOnly;
    // the row the search writes for a B200 (what the config holds after the radio was opened once)
    const std::string row = "driver=uhd, label=B200 EDR04ZDB2, name=, product=B200, serial=EDR04ZDB2, type=b200";
    CHECK(soapyUhdUsbOnly({}, Names({row}), false));
    // the same row as the open radio, the saved radio and a patch radio all say it: every named UHD source is a B200
    CHECK(soapyUhdUsbOnly({}, Names({"", row, row, "driver=rtlsdr,serial=1"}), false));
    // case of the key and the value is not significant, spaces around fields are not either
    CHECK(soapyUhdUsbOnly({}, Names({"DRIVER=uhd,TYPE=B200,serial=31"}), false));
    CHECK(soapyUhdUsbOnly({}, Names({"driver = uhd , type = b200 , serial = 31"}), false));

    // NOT positively a B200 - today's rule stands (UHD is not restricted)
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,serial=31"}), false));                       // a hand-written row: no type
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=x300,serial=31"}), false));             // another UHD family
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=x300,addr=192.168.10.2"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=usrp2,addr=192.168.10.2"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b100,serial=31"}), false));             // a USB family, but not the B200 one
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b2000"}), false));                      // a prefix is not the value
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b200,addr=192.168.10.2"}), false));     // a type that contradicts an address: the address wins
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b200,resource=RIO0"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b200,mgmt_addr=192.168.10.2"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,type=b200,second_addr=192.168.20.2"}), false));
    // another driver that merely mentions b200 is not a UHD source at all (and does not restrict anything by itself)
    CHECK(soapyUhdUsbOnly({}, Names({"driver=remote,type=b200"}), false));

    // a B200 saved beside a network USRP that is also named: the network one needs the broadcast, so no restriction
    CHECK(!soapyUhdUsbOnly({}, Names({row, "driver=uhd,type=x300,addr=192.168.10.2"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({row, "driver=uhd,serial=31"}), false));
    CHECK(!soapyUhdUsbOnly({}, Names({"driver=uhd,serial=31", row}), false));                  // the order does not matter

    // the two switches that already won stay on top of it
    CHECK(!soapyUhdUsbOnly({}, Names({row}), true));                                          // "Look for network USRPs" is ticked
    CHECK(!soapyUhdUsbOnly(Names({"uhd"}), Names({row}), false));                             // UHD is left out of this scan altogether
}

// The one choke point: nothing but Engine::scanSoapy starts the isolated enumeration, and it takes its list from the function above.
void testEveryScanGoesThroughOnePlace(const std::string& engineSource) {
    std::size_t calls = 0;
    for (std::size_t at = engineSource.find("enumerateIsolated("); at != std::string::npos; at = engineSource.find("enumerateIsolated(", at + 1)) {
        const std::size_t lineStart = engineSource.rfind('\n', at);
        const std::string line = engineSource.substr(lineStart + 1, at - lineStart);
        if (line.find("//") == std::string::npos) { ++calls; }
    }
    CHECK(calls == 1);
    CHECK(engineSource.find("soapyDriversToLeaveOut(") != std::string::npos);
    CHECK(engineSource.find("soapyUhdUsbOnly(") != std::string::npos);
}

// THE HINT UNDER THE SOURCE LIST (review of 5e7b968): shown exactly when the
// scan left UHD out, and never otherwise - driven from the same answer the
// scan used, end to end through the rule above.
// THE OPEN OF A SAVED UHD ROW WITH NO TYPE (LB2, 0.99.121, crash row 52). Lane HB1's real-B200 test saw the start-up crash ONLY in this open: a hand-written
// "driver=uhd,serial=<S>" makes SoapySDR run UHD's find with no type, every Ettus family at once. The rule: when - and only when - that serial is, exactly, the
// serial of a B200-family USB device on the bus now, Device::make is given type=b200 as well. Everything else is left exactly as it is.
void testATypelessUhdRowIsOpenedB200OnlyWhenItsSerialIsOnTheBus() {
    using cascade::gui::isB200FamilyUsbId;
    using cascade::gui::isTypelessUhdRowWithSerial;
    using cascade::gui::UsbVidPidSerial;
    using cascade::gui::withUsbB200Type;
    const std::vector<UsbVidPidSerial> bus = {{0x0bda, 0x2838, "00000001"}, {0x2500, 0x0020, "SER1"}, {0x1d50, 0x6089, "HACK1"}};
    const std::string row = "driver=uhd,serial=SER1";
    const std::string typed = withUsbB200Type(row, bus);

    // the positive case: the type is added, what was there is kept, and the answer is positively a B200 by the scan's own test
    CHECK(typed == "driver=uhd,serial=SER1,type=b200");
    CHECK(cascade::gui::detail::isUsbB200Args(typed));
    CHECK(!cascade::gui::detail::isUsbB200Args(row));          // (the saved row itself is untouched: the function returns a new string)
    // spaces and the case of the NAMES do not matter; the serial is compared as written, spaces round it aside
    CHECK(withUsbB200Type("Driver = uhd , Serial = SER1", bus).find("type=b200") != std::string::npos);

    // every USB id UHD calls type "b200": B200/B210, B200mini, B205mini, B206mini, and the National Instruments ids
    const std::uint16_t ettusPids[] = {0x0020, 0x0021, 0x0022, 0x0023};
    for (const std::uint16_t pid : ettusPids) {
        CHECK(isB200FamilyUsbId(0x2500, pid));
        CHECK(withUsbB200Type(row, {{0x2500, pid, "SER1"}}) == typed);
    }
    CHECK(isB200FamilyUsbId(0x3923, 0x7813));
    CHECK(isB200FamilyUsbId(0x3923, 0x7814));
    CHECK(withUsbB200Type(row, {{0x3923, 0x7813, "SER1"}}) == typed);
    CHECK(withUsbB200Type(row, {{0x3923, 0x7814, "SER1"}}) == typed);
    // the radio is anywhere in the list, not only first
    CHECK(withUsbB200Type(row, {{0x1d50, 0x6089, "HACK1"}, {0x0bda, 0x2838, "00000001"}, {0x2500, 0x0020, "SER1"}}) == typed);

    // NOT a B200-family id, even with the serial and an Ettus-looking vendor: B100 (2500:0002), USRP1 (fffe:0002), another NI product, another vendor
    CHECK(!isB200FamilyUsbId(0x2500, 0x0002));
    CHECK(!isB200FamilyUsbId(0x2500, 0x0024));
    CHECK(!isB200FamilyUsbId(0x2500, 0x001f));
    CHECK(!isB200FamilyUsbId(0xfffe, 0x0002));
    CHECK(!isB200FamilyUsbId(0x3923, 0x7812));
    CHECK(!isB200FamilyUsbId(0x1d50, 0x0020));
    CHECK(withUsbB200Type(row, {{0x2500, 0x0002, "SER1"}}) == row);
    CHECK(withUsbB200Type(row, {{0xfffe, 0x0002, "SER1"}}) == row);
    CHECK(withUsbB200Type(row, {{0x3923, 0x1234, "SER1"}}) == row);
    CHECK(withUsbB200Type(row, {{0x1d50, 0x0020, "SER1"}}) == row);

    // the serial must be the same string: other serial, case, a longer or shorter one, a space inside
    CHECK(withUsbB200Type(row, {{0x2500, 0x0020, "SER2"}}) == row);
    CHECK(withUsbB200Type(row, {{0x2500, 0x0020, "ser1"}}) == row);
    CHECK(withUsbB200Type("driver=uhd,serial=ser1", bus) == "driver=uhd,serial=ser1");
    CHECK(withUsbB200Type(row, {{0x2500, 0x0020, "SER10"}}) == row);
    CHECK(withUsbB200Type("driver=uhd,serial=SER10", bus) == "driver=uhd,serial=SER10");
    CHECK(withUsbB200Type("driver=uhd,serial=SER", bus) == "driver=uhd,serial=SER");
    CHECK(withUsbB200Type("driver=uhd,serial=SER 1", {{0x2500, 0x0020, "SER 1"}}).find("type=b200") != std::string::npos);   // (a serial with a space is still that string)
    // no radio on the bus, an empty bus, a listing that gave nothing
    CHECK(withUsbB200Type(row, {}) == row);
    CHECK(withUsbB200Type(row, {{0x0bda, 0x2838, "00000001"}}) == row);
    // a bus-generated id is not a serial ("7&38A180A5&0&0000": Windows' answer for a device that reports none), so it proves nothing, and neither does an empty one
    CHECK(withUsbB200Type("driver=uhd,serial=7&38A180A5&0&0000", {{0x2500, 0x0020, "7&38A180A5&0&0000"}}) == "driver=uhd,serial=7&38A180A5&0&0000");
    CHECK(withUsbB200Type("driver=uhd,serial=", {{0x2500, 0x0020, ""}}) == "driver=uhd,serial=");

    // the row is not the shape: no serial, an empty serial, another driver, a type already there (whatever it says), any key that names a network or PCIe address
    CHECK(withUsbB200Type("driver=uhd", bus) == "driver=uhd");
    CHECK(withUsbB200Type("driver=uhd,product=B200", bus) == "driver=uhd,product=B200");
    CHECK(withUsbB200Type("", bus).empty());
    CHECK(withUsbB200Type("driver=rtlsdr,serial=SER1", bus) == "driver=rtlsdr,serial=SER1");
    CHECK(withUsbB200Type("serial=SER1", bus) == "serial=SER1");
    CHECK(withUsbB200Type("driver=uhd,serial=SER1,type=b200", bus) == "driver=uhd,serial=SER1,type=b200");
    CHECK(withUsbB200Type("driver=uhd,serial=SER1,type=x300", bus) == "driver=uhd,serial=SER1,type=x300");
    CHECK(withUsbB200Type("driver=uhd,serial=SER1,type=", bus) == "driver=uhd,serial=SER1,type=");
    for (const char* key : {"addr", "second_addr", "mgmt_addr", "resource"}) {
        const std::string net = std::string("driver=uhd,serial=SER1,") + key + "=192.0.2.5";
        CHECK(withUsbB200Type(net, bus) == net);
    }
    // the row the program writes after a search needs nothing: it already is B200-only
    const std::string written = "driver=uhd, label=B200 SER1, name=, product=B200, serial=SER1, type=b200";
    CHECK(withUsbB200Type(written, bus) == written);
    CHECK(!isTypelessUhdRowWithSerial(written));
    CHECK(isTypelessUhdRowWithSerial(row));
    CHECK(isTypelessUhdRowWithSerial("DRIVER=UHD, SERIAL = SER1"));
    CHECK(!isTypelessUhdRowWithSerial("driver=uhd"));
    CHECK(!isTypelessUhdRowWithSerial("driver=uhd,serial="));
    CHECK(!isTypelessUhdRowWithSerial("driver=uhd,serial=SER1,addr=192.0.2.5"));
    CHECK(!isTypelessUhdRowWithSerial("driver=hackrf,serial=SER1"));
}

void testTheNetworkUsrpHintOnlyWhenUhdWasSkipped() {
    using cascade::gui::networkUsrpHint;
    using cascade::gui::soapyDriversWithNoHardware;
    using cascade::gui::UsbVidPid;
    const std::string want =
        "Network USRPs are not searched - tick Look for network USRPs to include them";
    const std::vector<UsbVidPid> sdrplayOnly{{0x1DF7, 0x3060}};
    const std::vector<UsbVidPid> withB200{{0x1DF7, 0x3060}, {0x2500, 0x0020}};

    // Skipped: the hint, word for word (it is a catalogue key).
    const char* skipped =
        networkUsrpHint(soapyDriversWithNoHardware(sdrplayOnly, true, Names({}), false));
    CHECK(skipped != nullptr);
    CHECK(skipped != nullptr && want == skipped);
    CHECK(networkUsrpHint(Names({"UHD"})) != nullptr);

    // Asked, every way the rule asks: no hint.
    CHECK(networkUsrpHint(soapyDriversWithNoHardware(withB200, true, Names({}), false)) ==
          nullptr);
    CHECK(networkUsrpHint(soapyDriversWithNoHardware(sdrplayOnly, true, Names({}), true)) ==
          nullptr);
    CHECK(networkUsrpHint(soapyDriversWithNoHardware(
              sdrplayOnly, true, Names({"driver=uhd,addr=192.168.10.2"}), false)) == nullptr);
    CHECK(networkUsrpHint(soapyDriversWithNoHardware({}, false, Names({}), false)) == nullptr);
    // Other drivers left out are not UHD.
    CHECK(networkUsrpHint(Names({})) == nullptr);
    CHECK(networkUsrpHint(Names({"rtlsdr", "uhdx", "sdrplay"})) == nullptr);
}

// THE HINT FOR UHD WITH NO FIRMWARE IMAGES (2026-10-21): shown exactly when
// the scan itself reported UHD's "no firmware images" warning AND a USRP was
// on the USB bus - so it never claims a radio that is not there, and never
// blames the images for a list that is empty for some other reason.
void testTheUhdImagesMissingHint() {
    using cascade::gui::anyUsrpUsbId;
    using cascade::gui::uhdImagesMissingHint;
    using cascade::gui::UsbVidPid;
    const std::string want =
        "A USRP is plugged in but UHD has no firmware images - install the UHD images "
        "package (radioconda: run uhd_images_downloader) or set UHD_IMAGES_DIR";

    // The USB half, through the same id rule the scan's UHD gate uses.
    CHECK(anyUsrpUsbId({{0x2500, 0x0020}}));                     // B200
    CHECK(anyUsrpUsbId({{0x1DF7, 0x3060}, {0x3923, 0x7814}}));  // NI B210 beside an RSP
    CHECK(!anyUsrpUsbId({{0x1DF7, 0x3060}}));                   // an RSP alone
    CHECK(!anyUsrpUsbId({}));

    // Both facts present: the hint, word for word (it is a catalogue key).
    const char* hint = uhdImagesMissingHint(true, true);
    CHECK(hint != nullptr);
    CHECK(hint != nullptr && want == hint);

    // Either fact missing: nothing drawn.
    CHECK(uhdImagesMissingHint(true, false) == nullptr);
    CHECK(uhdImagesMissingHint(false, true) == nullptr);
    CHECK(uhdImagesMissingHint(false, false) == nullptr);
}

// A SAVED B200 THAT UHD "CANNOT FIND" (lane KM2, 0.99.121): the verdict is driven with (UHD's error text, the saved row, what the bus listing holds) - never with a radio.
void testAB200UhdCannotFindIsToldBusyFromAbsent() {
    using cascade::gui::UhdNoDevicesVerdict;
    using cascade::gui::UsbVidPidSerial;
    using cascade::gui::uhdErrorSaysNoDevices;
    using cascade::gui::uhdNoDevicesVerdict;
    const std::string kNone = "open failed: LookupError: KeyError: No devices found for -----> Device Address:\n    type: b200\n  serial: SER1 (args: driver=uhd)";
    const std::string kSaved = "driver=uhd, label=B200 SER1, name=, product=B200, serial=SER1, type=b200";   // the row the program writes
    const std::vector<UsbVidPidSerial> none;

    // UHD's words, wherever they sit and in whatever case
    CHECK(uhdErrorSaysNoDevices(kNone));
    CHECK(uhdErrorSaysNoDevices("open failed: lookuperror: keyerror: no devices found for -----> device address:"));
    CHECK(!uhdErrorSaysNoDevices("open failed: RuntimeError: the board's firmware did not load"));
    CHECK(!uhdErrorSaysNoDevices(""));

    // the serial IS on the bus: the board is there and UHD could not open it - the busy case
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus);
    for (std::uint16_t pid : {0x0020, 0x0021, 0x0022, 0x0023}) { CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, pid, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus); }
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x3923, 0x7813, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x0bda, 0x2838, "00000001"}, {0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus);
    // a row with no type whose serial is a B200 here: also the busy case (the program never writes this row; a hand-written one is held the same way)
    CHECK(uhdNoDevicesVerdict("driver=uhd,serial=SER1", kNone, true, {{0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus);

    // NOT on the bus: nothing listed, another B200 with another serial, another kind of device carrying that serial, a B100 (not "b200"): not plugged in
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, none) == UhdNoDevicesVerdict::NotOnTheBus);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0020, "OTHER9"}}) == UhdNoDevicesVerdict::NotOnTheBus);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x0bda, 0x2838, "SER1"}}) == UhdNoDevicesVerdict::NotOnTheBus);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0002, "SER1"}}) == UhdNoDevicesVerdict::NotOnTheBus);

    // NO LISTING: no claim either way - the program must not say "busy" (or "not plugged in") without evidence
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, false, none) == UhdNoDevicesVerdict::Unknown);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, false, {{0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::Unknown);   // (devices of a listing that did not answer mean nothing)
    // a B200 whose serial the bus walk could not read MAY be this one: not "absent"
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0020, ""}}) == UhdNoDevicesVerdict::Unknown);
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0020, "7&38A180A5&0&0000"}}) == UhdNoDevicesVerdict::Unknown);
    // ...unless the serial is also listed: the board is there
    CHECK(uhdNoDevicesVerdict(kSaved, kNone, true, {{0x2500, 0x0020, ""}, {0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::OnTheBus);
    // a row with no type that is not on the bus may be a radio on the network: not "absent" either
    CHECK(uhdNoDevicesVerdict("driver=uhd,serial=SER1", kNone, true, none) == UhdNoDevicesVerdict::Unknown);

    // ROWS THE BUS SAYS NOTHING ABOUT: a network or PCIe USRP (any address key), a type that is not b200, another driver, no serial
    for (const char* row : {"driver=uhd,type=x300,addr=192.0.2.10,serial=SER1", "driver=uhd,serial=SER1,addr=192.0.2.10", "driver=uhd,type=b200,serial=SER1,second_addr=192.0.2.11",
                            "driver=uhd,type=b200,serial=SER1,mgmt_addr=192.0.2.12", "driver=uhd,type=b200,serial=SER1,resource=RIO0", "driver=uhd,type=x300,serial=SER1",
                            "driver=uhd,type=n3xx,serial=SER1", "driver=rtlsdr,serial=SER1", "driver=uhd,type=b200", "driver=uhd,type=b200,serial=", ""}) {
        CHECK(uhdNoDevicesVerdict(row, kNone, true, {{0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::NotApplicable);
        CHECK(uhdNoDevicesVerdict(row, kNone, true, none) == UhdNoDevicesVerdict::NotApplicable);
    }
    // an error that is not UHD's "No devices found" (a firmware load, a vendor exception) is not this rule's
    CHECK(uhdNoDevicesVerdict(kSaved, "open failed: RuntimeError: firmware did not load", true, {{0x2500, 0x0020, "SER1"}}) == UhdNoDevicesVerdict::NotApplicable);
    CHECK(uhdNoDevicesVerdict(kSaved, "", true, none) == UhdNoDevicesVerdict::NotApplicable);
}

}  // namespace

// The crashed-driver note names the Ettus driver the way a user knows it, and leaves the rest as they are.
void testFriendlyDriverNames() {
    std::string again, left;
    cascade::gui::splitCrashedSearch("uhd, airspy", "", again, left);
    CHECK(again == "uhd, airspy" && left.empty());
    cascade::gui::splitCrashedSearch("uhd, airspy", "uhd", again, left);
    CHECK(again == "airspy" && left == "uhd");
    cascade::gui::splitCrashedSearch("uhd", "uhd", again, left);
    CHECK(again.empty() && left == "uhd");
    cascade::gui::splitCrashedSearch("", "", again, left);
    CHECK(again.empty() && left.empty());
    // A DRIVER WHOSE LAST RETRY RAN OUT ITS TIME is told as "did not finish in time", never as a crash, and the others keep the crashed sentences.
    {
        std::string slowAgain, slowLeft;
        cascade::gui::splitSearchNotes("uhd, airspy", "", "uhd", again, left, slowAgain, slowLeft);
        CHECK(again == "airspy" && left.empty() && slowAgain == "uhd" && slowLeft.empty());
        cascade::gui::splitSearchNotes("uhd, airspy", "uhd", "uhd", again, left, slowAgain, slowLeft);
        CHECK(again == "airspy" && left.empty() && slowAgain.empty() && slowLeft == "uhd");
        cascade::gui::splitSearchNotes("uhd", "", "", again, left, slowAgain, slowLeft);   // nothing timed out: exactly the crashed note as before
        CHECK(again == "uhd" && left.empty() && slowAgain.empty() && slowLeft.empty());
        cascade::gui::splitSearchNotes("airspy", "", "uhd", again, left, slowAgain, slowLeft);   // a timed-out name that is not on the crashed list says nothing
        CHECK(again == "airspy" && slowAgain.empty() && slowLeft.empty());
    }
    CHECK(cascade::gui::friendlyDriverList("uhd") == "Ettus (UHD)");
    CHECK(cascade::gui::friendlyDriverList("uhd, airspy") == "Ettus (UHD), airspy");
    CHECK(cascade::gui::friendlyDriverList("airspy, uhd, hackrf") == "airspy, Ettus (UHD), hackrf");
    CHECK(cascade::gui::friendlyDriverList("").empty());
}

// DEEPER USB RECEIVE BUFFERING FOR A USB B200 (SF3, 0.99.122): which rows get the two UHD transport keys, and that a value the person typed is kept.
void testAUsbB200IsGivenDeeperReceiveBuffers() {
    using cascade::gui::withUsbB200Buffers;
    const std::string row = "driver=uhd, serial=STANDIN1, type=b200";
    CHECK(withUsbB200Buffers(row) == row + ",recv_frame_size=16360");
    CHECK(withUsbB200Buffers("driver=UHD,type=B200") == "driver=UHD,type=B200,recv_frame_size=16360");

    // UHD's own count of transfers (16) is not touched: only the size of each is given. A size the person set wins and is neither changed nor repeated.
    CHECK(withUsbB200Buffers(row + ", num_recv_frames=32") == row + ", num_recv_frames=32,recv_frame_size=16360");
    CHECK(withUsbB200Buffers(row + ", recv_frame_size=1024") == row + ", recv_frame_size=1024");
    CHECK(withUsbB200Buffers(row + ",num_recv_frames=8,recv_frame_size=8176") == row + ",num_recv_frames=8,recv_frame_size=8176");
    CHECK(withUsbB200Buffers(row + ", recv_frame_size=") == row + ", recv_frame_size=");

    // every other row is given exactly what it was
    for (const char* other : {"driver=uhd", "driver=uhd,serial=STANDIN1", "driver=uhd,type=x300,serial=STANDIN1", "driver=uhd,type=usrp2", "driver=uhd,type=b100",
                              "driver=uhd,type=b2000", "driver=uhd,type=b200,addr=192.0.2.10", "driver=uhd,type=b200,resource=RIO0", "driver=uhd,type=b200,mgmt_addr=192.0.2.10",
                              "driver=rtlsdr,type=b200", "driver=remote,remote:driver=uhd,type=b200", "type=b200", ""}) {
        CHECK(withUsbB200Buffers(other) == other);
    }
}

void testTheReadWaitOfAUsbB200FollowsItsTransfer() {
    using cascade::gui::usbB200ReadWaitUs;
    // one 4086-sample transfer every 65 ms at 62.5 kS/s: half as long again
    CHECK(usbB200ReadWaitUs(4086, 62500.0, 20000) == 98064);
    CHECK(usbB200ReadWaitUs(4086, 200000.0, 20000) == 30645);
    CHECK(usbB200ReadWaitUs(4086, 10000000.0, 20000) == 20000);   // the floor
    CHECK(usbB200ReadWaitUs(4086, 1000.0, 20000) == 100000);      // never past 100 ms: a stop waits behind one read
    CHECK(usbB200ReadWaitUs(0, 62500.0, 20000) == 20000);         // not such a radio
    CHECK(usbB200ReadWaitUs(4086, 0.0, 20000) == 20000);          // a rate not yet known
}

int main() {
    {
        std::ifstream in(std::string(CASCADE_SOURCE_DIR) + "/src/engine/engine.cpp", std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(!text.empty());
        testEveryScanGoesThroughOnePlace(text);
    }
    testNothingOpenIsAFullScan();
    testAnOpenRtlSdrLeavesOutOnlyTheRtlDriver();
    testAnOpenSoapyRadioLeavesOutItsOwnDriver();
    testSeveralRadiosUnionTheirFamilies();
    testTheFamilyTable();
    testItDefersWhenItCannotVouch();
    testWhatAScanInFlightMayProbe();
    testRowsWithoutADriverAreNotKeptBlindly();
    testUhdIsAskedOnlyWhenAUsrpCouldBeHere();
    testNetworkProbesNeedTheSwitch();
    testASavedB200KeepsTheUhdScanUsbOnly();
    testATypelessUhdRowIsOpenedB200OnlyWhenItsSerialIsOnTheBus();
    testAB200UhdCannotFindIsToldBusyFromAbsent();
    testTheNetworkUsrpHintOnlyWhenUhdWasSkipped();
    testTheUhdImagesMissingHint();
    testFriendlyDriverNames();
    testAUsbB200IsGivenDeeperReceiveBuffers();
    testTheReadWaitOfAUsbB200FollowsItsTransfer();
    return testSummary("test_device_scan_plan");
}
