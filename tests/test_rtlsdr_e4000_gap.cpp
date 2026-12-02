// test_rtlsdr_e4000_gap.cpp - AN E4000 DONGLE TUNED INTO ITS GAP SAYS SO, AS A RANGE REFUSAL (review of 0.99.118, drivers finding 3).
//
// The E4000 cannot make an oscillator between 975 and 1300 MHz (TunerE4000::pllFor), but the driver published one unbroken range, 64 to 1700 MHz. A tune to
// 1090 MHz (ADS-B) therefore passed the range check, failed in the tuner, was filed as a refusal BY THE RADIO, and the engine's tuneRefusedMessage says nothing
// for a refusal inside the published range (a busy driver): the dial stayed, no sentence said why, and every attempt added a refusal report.
//
// Held here, on the shipping driver over a fake wire that models the E4000's register file (tests/rtlsdr_fake_tuners.hpp; NO REAL E4000 HAS BEEN TRIED):
//   A  the source publishes the gap (DeviceSource::frequencyGapHz), 975 to 1300 MHz, and an R82xx dongle publishes none;
//   B  a tune strictly inside the gap is refused in words that name the E4000 and carry no frequency, nothing is written to the chip, the dial stays;
//   C  that refusal is reported as the person's own out-of-range value (refusedClass `range`, reason "out of range: frequency"), once, and never as the radio's;
//   D  the ends of the gap are tunable (975 and 1300 MHz), and a tune just outside the gap works.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "radio_report_rig.hpp"
#include "rtlsdr_fake_tuners.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;
using faketuners::E4000Chip;

namespace {
const std::vector<std::uint8_t> kTunerAnswer = {0x69, 0x00, 0x02, 0x00, 0xA4};
}  // namespace

int main() {
    std::printf("test_rtlsdr_e4000_gap\n");
    namespace rr = cascade::core::radioreport;

    {
        rrrig::Rig t;
        const rr::RadioIdentity id = rr::identify("rtlsdr", "serial=00000001");
        auto chip = std::make_shared<E4000Chip>();
        RtlSdrSource src;
        CHECK(src.openWithTransport(faketuners::e4000Dongle(chip), "fake E4000 dongle"));
        rr::registerSource(&src, id);
        CHECK(src.tunerName() == "E4000");

        // A: the gap is published
        double gLo = 0.0, gHi = 0.0;
        const cascade::source::DeviceSource& dev = src;
        CHECK(dev.frequencyGapHz(gLo, gHi));
        CHECK_NEAR(gLo, 975000000.0, 1.0);
        CHECK_NEAR(gHi, 1300000000.0, 1.0);

        // B: a tune into it is refused in the person's terms, nothing is written
        CHECK(src.setCenterFrequencyHz(200000000.0));
        const std::size_t writesBefore = chip->writes.size();
        CHECK(!src.setCenterFrequencyHz(1090000000.0));
        const std::string said = src.lastError();
        std::printf("  tune to the gap: %s\n", said.c_str());
        CHECK(said.find("E4000") != std::string::npos);
        CHECK(said.find("1090") == std::string::npos);
        CHECK_NEAR(src.centerFrequencyHz(), 200000000.0, 1.0);
        CHECK(chip->writes.size() == writesBefore);

        // C: reported as a range refusal, once, and not as the radio's
        const std::vector<rrrig::json> msgs = rrrig::ofKind(t.flush(), "radio_settings");
        std::printf("  radio_settings reports: %zu\n", msgs.size());
        CHECK(msgs.size() == 1);
        if (msgs.size() == 1) {
            const auto& b = msgs[0]["body"];
            CHECK(b["refusedClass"] == "range");
            const std::string reason = b["reason"];
            CHECK(reason.rfind("out of range: frequency", 0) == 0);
            CHECK(reason.find("1090") == std::string::npos);
        }

        // D: the ends of the gap are the tuner's, and both sides of it tune
        CHECK(src.setCenterFrequencyHz(975000000.0));
        CHECK(src.setCenterFrequencyHz(1300000000.0));
        CHECK(src.setCenterFrequencyHz(1575420000.0));
        rr::forgetRadio(id.key);
    }

    {
        RtlSdrSource src;
        auto fk = std::make_unique<FakeUsbDevice>();
        fk->answerIn(0, 0x0034, 0x0600, kTunerAnswer);
        fk->answerIn(0, 0x00a0, 0x0600, {0x00});
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        double gLo = 0.0, gHi = 0.0;
        const cascade::source::DeviceSource& dev = src;
        CHECK(!dev.frequencyGapHz(gLo, gHi));   // an R82xx has no gap
        CHECK(src.setCenterFrequencyHz(1090000000.0));
    }

    return testSummary("test_rtlsdr_e4000_gap");
}
