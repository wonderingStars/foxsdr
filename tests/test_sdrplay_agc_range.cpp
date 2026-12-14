// test_sdrplay_agc_range.cpp - THE AGC SET POINT IS SENT IN THE RANGE THE SERVICE TAKES AT THE SAMPLE RATE (0.99.121, lane SQ1, to-fix row 31).
//
// THE FIELD. The radio journal holds eight sessions on 0.99.116 to 0.99.120 (RSP1, RSP1A, RSP1B, RSP2, RSPdx, RSPduo; six PCs) in which the person set the
// sample rate to 10 MS/s and the next switch of the AGC was refused: "AGC change failed: sdrplay_api_OutOfRange". The driver sent the default set point, -60.
//
// THE DOCUMENT. SDRplay API Specification 3.15, section 2.5.3 (p.14): -72 <= setpoint_dBfs <= -20 for sample rates below 8.064 MSPS, -60 <= .. <= -20 from 8.064
// to 9.216 MSPS, -48 <= .. <= -20 above 9.216 MSPS (the upper end 0 instead of -20 with the extended minimum gain reduction, which this driver never sets).
// Section 3.17: sdrplay_api_Update answers sdrplay_api_OutOfRange for "one or more parameters set incorrectly"; section 3.15 says the same of Init.
// The stand-in service (tests/sdrplay_fake_api.hpp, enforceAgcSetPointRange) holds the driver to exactly those numbers, written out there and here.
//
// NO SDRplay API, service or radio is touched.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_agc_range.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"

namespace src = cascade::source;
namespace abi = cascade::source::sdrplay_abi;
using fakesdrplay::FakeSdrPlayApi;
using src::SdrPlaySource;

namespace {

// Writes the numbers of the document again, so the pure function is held to the document and not to itself.
void pureFunction() {
    CHECK(src::sdrPlayAgcSetPointMin(2000000.0) == -72);
    CHECK(src::sdrPlayAgcSetPointMin(8063999.0) == -72);
    CHECK(src::sdrPlayAgcSetPointMin(8064000.0) == -60);
    CHECK(src::sdrPlayAgcSetPointMin(9216000.0) == -60);
    CHECK(src::sdrPlayAgcSetPointMin(9216001.0) == -48);
    CHECK(src::sdrPlayAgcSetPointMin(10000000.0) == -48);
    CHECK(src::sdrPlayAgcSetPointMax(false) == -20);
    CHECK(src::sdrPlayAgcSetPointMax(true) == 0);
    CHECK(src::sdrPlayAgcSetPointForRate(-60, 10000000.0) == -48);
    CHECK(src::sdrPlayAgcSetPointForRate(-60, 2000000.0) == -60);
    CHECK(src::sdrPlayAgcSetPointForRate(-10, 2000000.0) == -20);
    CHECK(src::sdrPlayAgcSetPointForRate(-100, 2000000.0) == -72);
}

bool openRsp(SdrPlaySource& s, FakeSdrPlayApi& fake, unsigned char hw) {
    fake.addDevice("1717000002", hw);
    s.setApiForTest(&fake.table);
    return s.open("serial=1717000002");
}

}  // namespace

int main() {
    std::printf("test_sdrplay_agc_range\n");
    pureFunction();

    // Every model that takes the AGC: the rule is the same for all of them.
    const unsigned char models[] = {abi::kRsp1, abi::kRsp1A, abi::kRsp2, abi::kRspDx};
    for (unsigned char hw : models) {
        // A: 10 MS/s, then the AGC on. Before the fix: -60 was sent and the service refused ("AGC change failed").
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, hw));
        CHECK(s->start());   // a change is only SENT to the service once the stream is running; before that it waits in the block for Init
        CHECK(s->setSampleRateHz(10000000.0));
        const bool on = s->setAutoGain(true);
        std::printf("  hw %u: 10 MS/s then AGC on: %d (%s), refusals %d, set point read back %d\n", static_cast<unsigned>(hw), on ? 1 : 0, s->lastError(),
                    fake.agcRangeRefusals.load(), s->agcSetPointDbfs());
        CHECK(on);
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(s->autoGain());
        CHECK(s->agcSetPointDbfs() == -48);   // the lowest the service takes there; the person's -60 is kept to go back to
        s.reset();
        fake.stopService();
    }

    // B: 9 MS/s is in the middle range: -60 stands
    {
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, abi::kRsp1A));
        CHECK(s->start());
        CHECK(s->setSampleRateHz(9000000.0));
        CHECK(s->setAutoGain(true));
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(s->agcSetPointDbfs() == -60);
        s.reset();
        fake.stopService();
    }

    // C: the AGC is ON at -70, the rate goes up to 10 MS/s and back: never refused, and the person's -70 comes back
    {
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, abi::kRsp1A));
        CHECK(s->start());
        CHECK(s->setAgcSetPointDbfs(-70));
        CHECK(s->setAutoGain(true));
        CHECK(s->agcSetPointDbfs() == -70);
        CHECK(s->setSampleRateHz(10000000.0));
        std::printf("  AGC on at -70, rate up: refusals %d, read back %d (%s)\n", fake.agcRangeRefusals.load(), s->agcSetPointDbfs(), s->lastError());
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(s->agcSetPointDbfs() == -48);
        CHECK(fake.chA.ctrlParams.agc.setPoint_dBfs == -48);   // what the service holds
        CHECK(s->setSampleRateHz(2000000.0));
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(s->agcSetPointDbfs() == -70);                    // back to what was asked
        CHECK(fake.chA.ctrlParams.agc.setPoint_dBfs == -70);
        s.reset();
        fake.stopService();
    }

    // D: a set point above -20 is not sent as asked (the ceiling is -20 with the normal minimum gain reduction)
    {
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, abi::kRsp2));
        CHECK(s->start());
        CHECK(s->setAutoGain(true));
        CHECK(s->setAgcSetPointDbfs(-5));
        std::printf("  set point -5 asked: sent %d, refusals %d (%s)\n", fake.chA.ctrlParams.agc.setPoint_dBfs, fake.agcRangeRefusals.load(), s->lastError());
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(fake.chA.ctrlParams.agc.setPoint_dBfs == -20);
        CHECK(s->agcSetPointDbfs() == -20);
        // and the floor follows the rate
        CHECK(s->setSampleRateHz(10000000.0));
        CHECK(s->setAgcSetPointDbfs(-72));
        CHECK(fake.agcRangeRefusals.load() == 0);
        CHECK(fake.chA.ctrlParams.agc.setPoint_dBfs == -48);
        s.reset();
        fake.stopService();
    }

    // E: the AGC on at 10 MS/s and the radio started: Init takes it (the specification refuses a wrong set point at Init too)
    {
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, abi::kRsp1A));
        CHECK(s->setSampleRateHz(10000000.0));
        CHECK(s->setAutoGain(true));
        const bool started = s->start();
        std::printf("  start with the AGC on at 10 MS/s: %d (%s), refusals %d\n", started ? 1 : 0, s->lastError(), fake.agcRangeRefusals.load());
        CHECK(started);
        CHECK(fake.agcRangeRefusals.load() == 0);
        s->stop();
        s.reset();
        fake.stopService();
    }

    // F: with the AGC OFF a rate change sends no AGC update at all (nothing else about it changes)
    {
        FakeSdrPlayApi fake;
        fake.enforceAgcSetPointRange = true;
        auto s = std::make_unique<SdrPlaySource>();
        CHECK(openRsp(*s, fake, abi::kRsp1A));
        CHECK(s->start());
        const std::string agcUpdate = FakeSdrPlayApi::updateCall(abi::Update_Ctrl_Agc, abi::Update_Ext1_None);
        CHECK(s->setSampleRateHz(10000000.0));
        int agcCalls = 0;
        for (const std::string& c : fake.calls) { if (c == agcUpdate) { ++agcCalls; } }
        CHECK(agcCalls == 0);
        s.reset();
        fake.stopService();
    }

    return testSummary("test_sdrplay_agc_range");
}
