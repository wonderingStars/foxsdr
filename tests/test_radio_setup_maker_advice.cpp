// 0.99.121, lane RK1: A MAKER'S ADVICE IS FOR THE OWNER OF THAT MAKER'S RADIO.
//
// THE FAULT (lane FR1, 10 Dec 2026, REPORT-FR1 finding 1): on a new profile whose computer held only an RTL-SDR and a B200, the Source panel showed "SDRplay API -
// sdrplay_api.dll not found" and the log said "SDRplay enumeration skipped - ... install it". The engine composed that advice (Engine::scanNative: sdrPlaySourceAdvice) whenever
// the API listed no RSP, which is true on EVERY computer without an RSP. The rule these tests pin: the advice is shown only when the maker's radio is on USB (or the program's own
// lists already hold one of that maker's rows).
//
// Pure: a bus is a vector of devnodes (the same type readUsbBus() returns), nothing is probed, opened or sent.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <string>
#include <vector>

#include "core/radio_setup.hpp"
#include "source/rsp_rows.hpp"
#include "test_check.hpp"

namespace rs = cascade::core::radiosetup;

namespace {

rs::UsbBusDevice dev(std::uint16_t vid, std::uint16_t pid, int problem = 0) {
    rs::UsbBusDevice d;
    d.vid = vid;
    d.pid = pid;
    d.problemCode = problem;
    return d;
}

const rs::UsbBusDevice kRtl = dev(0x0bda, 0x2838);          // RTL-SDR (RTL2832U), the owner's stick
const rs::UsbBusDevice kRtlIr = dev(0x0bda, 0x2838, 28);    // ...its second interface's devnode has the same id
const rs::UsbBusDevice kB200 = dev(0x2500, 0x0020);         // USRP B200
const rs::UsbBusDevice kRsp1a = dev(0x1df7, 0x3000);        // SDRplay RSP1A
const rs::UsbBusDevice kRspDx = dev(0x1df7, 0x3030);        // SDRplay RSPdx (not in the Mirics driver's table)
const rs::UsbBusDevice kTvStick = dev(0x2040, 0xd300);      // Hauppauge WinTV 133559 LF: a Mirics TV stick, NOT an RSP
const rs::UsbBusDevice kUnrelated = dev(0x046d, 0xc52b);    // somebody's receiver dongle

// THE REPORTED MACHINE: an RTL-SDR and a B200, no SDRplay API on the computer, nothing in the program's lists from the SDRplay API.
void testTheReportedMachineSeesNoSdrPlayAdvice() {
    const std::vector<rs::UsbBusDevice> bus = {kRtl, kRtlIr, kB200, kUnrelated};
    // What the engine composed on that machine: the API did not load, no row was found, no skip reason.
    const std::string composed = cascade::source::sdrPlaySourceAdvice(/*orphaned=*/false, /*anyApiRowsFound=*/false, /*apiResolved=*/false, /*apiVersion=*/0.0f, std::string());
    CHECK(!composed.empty());   // the premise: the driver's own sentence exists, and is not empty
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, composed, bus, /*listedOtherwise=*/false).empty());
}

void testAnRspOnTheBusKeepsTheAdvice() {
    const std::string advice = "install the SDRplay API";
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, advice, {kRsp1a}, false) == advice);
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, advice, {kRtl, kRspDx}, false) == advice);   // among other radios
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, advice, {kRsp1a}, true) == advice);
}

void testAMiricsTelevisionStickIsNotAnRsp() {
    // The Mirics driver's table holds television sticks; they are not RSPs and the SDRplay API is nothing to them.
    CHECK(!rs::makerRadioOnUsb(rs::kFamilySdrPlay, {kTvStick}));
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, "install the SDRplay API", {kTvStick}, false).empty());
}

void testTheProgramsOwnListsCountWhateverTheBusSays() {
    // A radio the program lists (or holds hidden) is there, whatever the bus walk read: the advice about it stays.
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, "restart the SDRplay API service", {}, /*listedOtherwise=*/true) == "restart the SDRplay API service");
}

void testNothingIsInvented() {
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, std::string(), {kRsp1a}, true).empty());
    CHECK(rs::gateMakerAdvice(rs::kFamilySdrPlay, std::string(), {}, false).empty());
}

void testEveryMakersRadioOnTheBusIsFoundByItsOwnFamilyOnly() {
    struct Row { const char* family; rs::UsbBusDevice dev; };
    const Row rows[] = {
        {rs::kFamilySdrPlay, kRsp1a}, {rs::kFamilyUsrp, kB200}, {rs::kFamilyRtl, kRtl},
        {rs::kFamilyAirspy, dev(0x1d50, 0x60a1)}, {rs::kFamilyAirspyHf, dev(0x03eb, 0x800c)}, {rs::kFamilyHackRf, dev(0x1d50, 0x6089)},
        {rs::kFamilyLime, dev(0x1d50, 0x6108)}, {rs::kFamilyMirics, kTvStick},
    };
    for (const Row& r : rows) {
        CHECK(rs::makerRadioOnUsb(r.family, {r.dev}));
        CHECK(!rs::makerRadioOnUsb(r.family, {}));
        CHECK(!rs::makerRadioOnUsb(r.family, {kUnrelated}));
        for (const Row& other : rows) {
            if (std::string(other.family) == r.family) { continue; }
            // The Mirics stick and the RSP share a driver table but not a family: neither stands in for the other.
            if (!(r.dev.vid == other.dev.vid && r.dev.pid == other.dev.pid)) { CHECK(!rs::makerRadioOnUsb(r.family, {other.dev})); }
        }
    }
    CHECK(!rs::makerRadioOnUsb("", {kRsp1a}));
    CHECK(!rs::makerRadioOnUsb(nullptr, {kRsp1a}));
}

// THE USRP'S ADVICE FOLLOWS THE SAME RULE: UHD is advice for the owner of a USRP.
void testTheSameRuleForUhd() {
    CHECK(rs::gateMakerAdvice(rs::kFamilyUsrp, "install UHD", {kRtl}, false).empty());
    CHECK(rs::gateMakerAdvice(rs::kFamilyUsrp, "install UHD", {kRtl, kB200}, false) == "install UHD");
}

}  // namespace

int main() {
    testTheReportedMachineSeesNoSdrPlayAdvice();
    testAnRspOnTheBusKeepsTheAdvice();
    testAMiricsTelevisionStickIsNotAnRsp();
    testTheProgramsOwnListsCountWhateverTheBusSays();
    testNothingIsInvented();
    testEveryMakersRadioOnTheBusIsFoundByItsOwnFamilyOnly();
    testTheSameRuleForUhd();
    return testSummary("test_radio_setup_maker_advice");
}
