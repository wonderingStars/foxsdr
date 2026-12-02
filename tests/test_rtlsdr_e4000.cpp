// test_rtlsdr_e4000.cpp - AN RTL-SDR WITH AN ELONICS E4000 TUNER IS DRIVEN by FoxSDR's own driver (lane E25, 2026-12-01), proved on the wire against a fake
// that models the register file of the maker's datasheet (Elonics "E4000 Datasheet 4v0", S-E4000-DS001; tests/rtlsdr_fake_tuners.hpp). NO REAL E4000 HAS BEEN
// TRIED: what this holds is that the driver writes what the datasheet says, not that a radio hears anything.
//
// EVERY EXPECTED BYTE IS WORKED BY HAND FROM THE DATASHEET'S TABLES AND FORMULAS, with the working beside it, not read back from the driver:
//   f_VCO = f_xtal * (Z + X / 65536), f_LO = f_VCO / R, 2600 <= f_VCO <= 3900 MHz (1.3); R from table 2; band 0x07[2:1] table 3; bias 0x78 table 4;
//   RF filter 0x10 table 21; IF filters 0x11 / 0x12 tables 22 to 24 with the corner 350 kHz above the band edge (1.23); gains tables 6, 9 and 11 to 16.
//
//   A  open: identified, brought up with the datasheet's initialisation writes, demodulator left in zero-IF with its down-converter at 0
//   B  tuning at four frequencies in three bands; the gap and the ends of the range are refused
//   C  the IF filters follow the sample rate and a chosen bandwidth
//   D  the gains, and no automatic gain
//   E  what the rest of the program asks: direct sampling, the crystal correction, the rtl_tcp header, close
//   F  a PLL that does not lock is said
//   G  the synthesiser's arithmetic against the datasheet's worked example (section 1.8) and over the whole range
//   H  a re-open (the dongle dropped off USB) puts the settings back under the E4000's own gain names
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "core/diag_log.hpp"
#include "rtlsdr_fake_tuners.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/tuner_e4000.hpp"
#include "test_check.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeControl;
using cascade::usb::FakeUsbDevice;
using faketuners::E4000Chip;

namespace {

struct Reg {
    std::uint8_t reg;
    std::uint8_t value;
};

// Every register in `want` was LAST written, since write number `from`, with that value.
void expectRegs(const char* what, const E4000Chip& chip, std::size_t from, const std::vector<Reg>& want) {
    for (const Reg& w : want) {
        int got = -1;
        for (std::size_t i = from; i < chip.writes.size(); ++i) {
            if (chip.writes[i].first == w.reg) { got = chip.writes[i].second; }
        }
        if (got != w.value) { std::printf("*** %s: register 0x%02X want 0x%02X, got %s0x%02X\n", what, w.reg, w.value, got < 0 ? "nothing, " : "", got < 0 ? 0 : got); }
        CHECK(got == w.value);
    }
}

// The demodulator's last value of (page, address), or -1.
int demodReg(const std::vector<FakeControl>& v, unsigned page, unsigned addr) {
    int out = -1;
    for (const FakeControl& c : v) {
        if (c.out && c.index == (0x10 | page) && c.value == ((addr << 8) | 0x20) && !c.data.empty()) { out = c.data[0]; }
    }
    return out;
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_e4000\n");
    auto chip = std::make_shared<E4000Chip>();
    chip->reg[0x2d] = 0x07;   // the DC offset register as a part might hold it: range detector and both look-up tables on
    FakeUsbDevice* raw = nullptr;
    RtlSdrSource src;

    {
        std::printf("A: the dongle opens\n");
        auto fake = faketuners::e4000Dongle(chip);
        raw = fake.get();
        const bool opened = src.openWithTransport(std::move(fake), "fake E4000 dongle");
        if (!opened) { std::printf("   open said: %s\n", src.lastError()); }
        CHECK(opened);
        if (!opened) { return testSummary("test_rtlsdr_e4000"); }
        CHECK(src.tunerName() == "E4000");
        CHECK_NEAR(src.sampleRateHz(), 2400000.0, 1.0);
        CHECK_NEAR(src.centerFrequencyHz(), 100000000.0, 1.0);
        double lo = 0.0, hi = 0.0;
        CHECK(src.frequencyRangeHz(lo, hi));
        CHECK_NEAR(lo, 64000000.0, 1.0);
        CHECK_NEAR(hi, 1700000000.0, 1.0);
        // THE INITIALISATION, in order: reset (0x00=0x01), normal operation with the POR flag cleared (0x06), the two keys before any register above 0x80,
        // the values the register map says to write at initialisation, 0x24 = 5, serial gain control.
        const std::vector<Reg> init = {{0x00, 0x01}, {0x00, 0x06}, {0x7e, 0x01}, {0x7f, 0xfe}, {0x87, 0x20}, {0x88, 0x01}, {0x9f, 0x7f}, {0xa0, 0x07},
                                       {0x24, 0x05}, {0x1a, 0x10}, {0x2d, 0x04}, {0x70, 0x01}, {0x71, 0x01}};
        std::size_t at = 0;
        for (const Reg& w : init) {
            while (at < chip->writes.size() && !(chip->writes[at].first == w.reg && chip->writes[at].second == w.value)) { ++at; }
            if (at >= chip->writes.size()) { std::printf("*** initialisation: 0x%02X = 0x%02X missing or out of order\n", w.reg, w.value); }
            CHECK(at < chip->writes.size());
        }
        // THE DEMODULATOR STAYS ZERO-IF: 0xB1 = 0x1B as initBaseband leaves it (the R82xx path writes 0x1A), the down-converter at 0, no spectrum inversion,
        // and the R82xx's single-ADC write (page 0, 0x08) is never made.
        CHECK(demodReg(raw->controls, 1, 0xb1) == 0x1b);
        CHECK(demodReg(raw->controls, 1, 0x19) == 0x00 && demodReg(raw->controls, 1, 0x1a) == 0x00 && demodReg(raw->controls, 1, 0x1b) == 0x00);
        CHECK(demodReg(raw->controls, 1, 0x15) == 0x00);
        CHECK(demodReg(raw->controls, 0, 0x08) == -1);
        // AT 100 MHz (the open's default): below 350 MHz, so three-phase mixing; the smallest R with 100 * R >= 2600 is 32 (code 5): 0x0D = 0x08 | 5.
        // VCO 3200 MHz / 28.8 = 111.1111...: Z = 111, X = 0.11111 * 65536 = 7281.8 -> 7282 = 0x1C72. VHF II: 0x07 = 0, bias 0x78 = 3, RF filter 0.
        expectRegs("100 MHz", *chip, 0, {{0x07, 0x00}, {0x78, 0x03}, {0x10, 0x00}, {0x0d, 0x0d}, {0x09, 111}, {0x0a, 0x72}, {0x0b, 0x1c}, {0x0e, 0x05}, {0x29, 0x01}});
        // THE GAINS AT OPEN: the aggregate 29.7 dB -> the nearest rung, 29.5 = LNA 17.5 (code 1011) + mixer 12 (bit 1). The IF at the chip's reset codes,
        // 26 dB: 0x16 = 1 | 3<<1 | 1<<3 | 2<<5 = 0x4F, 0x17 = 0.
        expectRegs("gain at open", *chip, 0, {{0x14, 0x0b}, {0x15, 0x01}, {0x16, 0x4f}, {0x17, 0x00}});
        // THE FILTERS AT 2.4 MS/s: band edge 1200 kHz + 350 = 1550. Mixer filter: narrowest at or above is 1900 (1111). RC: 1800 (1101): 0x11 = 0xFD.
        // Channel: its narrowest, 2150 (11111): 0x12 = 0x1F (bit 5 clear: enabled).
        expectRegs("filters at 2.4 MS/s", *chip, 0, {{0x11, 0xfd}, {0x12, 0x1f}});
    }

    {
        std::printf("B: tuning\n");
        // 433.92 MHz: single phase; 433.92 * 6 = 2603.52 (R = 6, code 2). / 28.8 = 90.4: Z = 90, X = 26214.4 -> 26214 = 0x6666. UHF: 0x07 = 2<<1;
        // RF filter: table 21's UHF centres 425 (0011) and 450: 425 is nearer.
        std::size_t from = chip->writes.size();
        CHECK(src.setCenterFrequencyHz(433920000.0));
        expectRegs("433.92 MHz", *chip, from, {{0x07, 0x04}, {0x78, 0x03}, {0x10, 0x03}, {0x0d, 0x02}, {0x09, 90}, {0x0a, 0x66}, {0x0b, 0x66}, {0x0e, 0x05}});
        // 1575.42 MHz: R = 2 (code 0), VCO 3150.84 / 28.8 = 109.40417: Z = 109, X = 26487.5 (26487.47) -> 26487 = 0x6777. L band: 0x07 = 3<<1,
        // bias 0x78 = 0 (table 4). RF filter: L centres 1560 and 1590: 1590 (1001) is nearer.
        from = chip->writes.size();
        CHECK(src.setCenterFrequencyHz(1575420000.0));
        expectRegs("1575.42 MHz", *chip, from, {{0x07, 0x06}, {0x78, 0x00}, {0x10, 0x09}, {0x0d, 0x00}, {0x09, 109}, {0x0a, 0x77}, {0x0b, 0x67}});
        // 200 MHz (VHF III): three-phase, 200 * 16 = 3200 (code 3): 0x0D = 0x0B; Z = 111, X = 7282.
        from = chip->writes.size();
        CHECK(src.setCenterFrequencyHz(200000000.0));
        expectRegs("200 MHz", *chip, from, {{0x07, 0x02}, {0x78, 0x03}, {0x10, 0x00}, {0x0d, 0x0b}, {0x09, 111}, {0x0a, 0x72}, {0x0b, 0x1c}});
        CHECK_NEAR(src.centerFrequencyHz(), 200000000.0, 1.0);
        // THE GAP: no divider puts the VCO in range between 975 and 1300 MHz. Refused, nothing moved, and the words carry no frequency.
        from = chip->writes.size();
        CHECK(!src.setCenterFrequencyHz(1090000000.0));
        CHECK(std::string(src.lastError()).find("E4000") != std::string::npos);
        CHECK(std::string(src.lastError()).find("1090") == std::string::npos);
        CHECK_NEAR(src.centerFrequencyHz(), 200000000.0, 1.0);
        CHECK(chip->writes.size() == from);
        CHECK(src.setCenterFrequencyHz(975000000.0));
        CHECK(src.setCenterFrequencyHz(1300000000.0));
        // THE ENDS
        CHECK(src.setCenterFrequencyHz(64000000.0));
        CHECK(src.setCenterFrequencyHz(1700000000.0));
        CHECK(!src.setCenterFrequencyHz(63000000.0));
        CHECK(!src.setCenterFrequencyHz(1701000000.0));
        CHECK(src.setCenterFrequencyHz(100000000.0));
    }

    {
        std::printf("C: the filters follow the rate and a chosen bandwidth\n");
        std::size_t from = chip->writes.size();
        CHECK(src.setSampleRateHz(3200000.0));
        // 1600 + 350 = 1950: mixer 2300 (1110), RC 2600 (1100): 0xEC; channel 2150: 0x1F.
        expectRegs("3.2 MS/s", *chip, from, {{0x11, 0xec}, {0x12, 0x1f}});
        from = chip->writes.size();
        CHECK(src.setIfBandwidthHz(8000000));
        // 4000 + 350 = 4350: mixer 4600 (1000), RC 4400 (1010): 0x8A; channel 4400 (00101).
        expectRegs("8 MHz wide", *chip, from, {{0x11, 0x8a}, {0x12, 0x05}});
        CHECK(src.setIfBandwidthHz(0));
        CHECK(demodReg(raw->controls, 1, 0x19) == 0x00);   // the down-converter never moves off 0 for this tuner
    }

    {
        std::printf("D: the gains\n");
        const auto gains = src.gains();
        CHECK(gains.size() == 4);
        if (gains.size() == 4) {
            CHECK(gains[0].name == "TUNER" && std::fabs(gains[0].minDb - -1.0) < 0.01 && std::fabs(gains[0].maxDb - 42.0) < 0.01);
            CHECK(gains[1].name == "LNA" && std::fabs(gains[1].minDb - -5.0) < 0.01 && std::fabs(gains[1].maxDb - 30.0) < 0.01);
            CHECK(gains[2].name == "MIXER" && std::fabs(gains[2].minDb - 4.0) < 0.01 && std::fabs(gains[2].maxDb - 12.0) < 0.01);
            CHECK(gains[3].name == "IF" && std::fabs(gains[3].minDb - 3.0) < 0.01 && std::fabs(gains[3].maxDb - 56.0) < 0.01);
        }
        std::size_t from = chip->writes.size();
        CHECK(src.setGainDb("TUNER", 6.5));   // LNA 2.5 + mixer 4: code 0101, bit 0
        expectRegs("TUNER 6.5", *chip, from, {{0x14, 0x05}, {0x15, 0x00}});
        CHECK_NEAR(src.gainDb("TUNER"), 6.5, 0.01);
        from = chip->writes.size();
        CHECK(src.setGainDb("TUNER", 100.0));   // clamped to the top rung: LNA 30 (1110) + mixer 12
        expectRegs("TUNER max", *chip, from, {{0x14, 0x0e}, {0x15, 0x01}});
        CHECK_NEAR(src.gainDb("TUNER"), 42.0, 0.01);
        from = chip->writes.size();
        CHECK(src.setGainDb("LNA", -5.0));
        expectRegs("LNA -5", *chip, from, {{0x14, 0x00}});
        CHECK_NEAR(src.gainDb("LNA"), -5.0, 0.01);
        CHECK(src.setGainDb("MIXER", 4.0));
        CHECK_NEAR(src.gainDb("MIXER"), 4.0, 0.01);
        from = chip->writes.size();
        CHECK(src.setGainDb("IF", 56.0));   // every stage at its top: 0x16 = 1 | 3<<1 | 3<<3 | 2<<5 = 0x5F; 0x17 = 4 | 4<<3 = 0x24
        expectRegs("IF max", *chip, from, {{0x16, 0x5f}, {0x17, 0x24}});
        CHECK_NEAR(src.gainDb("IF"), 56.0, 0.01);
        from = chip->writes.size();
        CHECK(src.setGainDb("IF", 3.0));   // every stage at its bottom
        expectRegs("IF min", *chip, from, {{0x16, 0x00}, {0x17, 0x00}});
        CHECK(!src.setGainDb("VGA", 10.0));   // this radio has no gain of that name
        // NO AUTOMATIC GAIN: not offered, and refused if asked, with the demodulator's own AGC left off
        CHECK(!src.autoGainSupported());
        CHECK(!src.setAutoGain(true));
        CHECK(!src.autoGain());
        CHECK(std::string(src.lastError()).find("no automatic gain") != std::string::npos);
        CHECK(demodReg(raw->controls, 0, 0x19) == 0x05);   // SDR mode with the demodulator's digital AGC (bit 5) still off
        CHECK(src.setAutoGain(false));
    }

    {
        std::printf("E: the rest of the program's questions\n");
        CHECK(!src.directSamplingSupported());
        CHECK(!src.setDirectSamplingChoice(3));
        CHECK(src.setDirectSamplingChoice(0));
        CHECK(src.directSamplingMode() == 0);
        CHECK(src.rtlTcpTunerCode() == 1);
        CHECK(src.tunerGainSteps() == 13);
        // THE CRYSTAL CORRECTION moves the tuner's reference too: +100 ppm makes 28.8 MHz 28802880 Hz; 100 MHz: 3200 / 28.80288 = 111.1000 -> Z = 111,
        // X = (3200000000 - 111 * 28802880) * 65536 / 28802880 = 6553.7 -> 6554 (it was 7282 without the correction).
        CHECK(src.setCenterFrequencyHz(100000000.0));
        const std::size_t from = chip->writes.size();
        CHECK(src.setFreqCorrectionPpm(100));
        const std::uint64_t xtal = 28802880ull;
        const std::uint64_t z = 3200000000ull / xtal;
        const std::uint64_t x = ((3200000000ull % xtal) * 65536ull + xtal / 2) / xtal;
        expectRegs("100 ppm", *chip, from, {{0x09, static_cast<std::uint8_t>(z)}, {0x0a, static_cast<std::uint8_t>(x & 0xff)}, {0x0b, static_cast<std::uint8_t>(x >> 8)}});
        CHECK(x != 7282);
        // CLOSE puts the part into standby (register 0x00 bit 1 clear)
        const std::size_t beforeClose = chip->writes.size();
        src.closeDevice();
        expectRegs("close", *chip, beforeClose, {{0x00, 0x00}});
        CHECK(!src.isOpen());
    }

    {
        std::printf("F: a PLL that does not lock is said, once\n");
        auto deaf = std::make_shared<E4000Chip>();
        deaf->locks = false;
        RtlSdrSource other;
        CHECK(other.openWithTransport(faketuners::e4000Dongle(deaf), "fake E4000 that never locks"));
        std::string log;
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshotFor(cascade::core::DiagLog::ReportFamily::Usage)) { log += line + "\n"; }
        CHECK(log.find("PLL did not lock") != std::string::npos);
        CHECK(log.find("E4000 from a 28.8000 MHz reference") != std::string::npos);
    }

    {
        std::printf("G: the synthesiser's arithmetic, against the datasheet's own example and across the range\n");
        using cascade::source::TunerE4000;
        TunerE4000::Pll p;
        // SECTION 1.8: 666 MHz from a 26 MHz crystal: R = 4, 0x0D = 1, N = 102, X = 30247 = 0x7627, UHF.
        CHECK(TunerE4000::pllFor(666000000u, 26000000u, p));
        CHECK(p.synth7 == 0x01 && p.divider == 4 && p.z == 102 && p.x == 0x7627 && p.band == 2);
        // EVERY 100 kHz FROM END TO END with the dongle's 28.8 MHz: either a setting whose VCO is inside 2600 to 3900 MHz and whose frequency, worked
        // back from Z and X, is within one step of the synthesiser (28.8 MHz / 65536 / R); or a refusal, which happens only strictly inside the one gap.
        int tuned = 0, refused = 0, wrong = 0;
        for (std::uint32_t hz = 64000000u; hz <= 1700000000u; hz += 100000u) {
            if (!TunerE4000::pllFor(hz, 28800000u, p)) {
                ++refused;
                if (!(hz > 975000000u && hz < 1300000000u)) { ++wrong; }
                continue;
            }
            ++tuned;
            const double vco = 28800000.0 * (p.z + p.x / 65536.0);
            const double step = 28800000.0 / 65536.0 / p.divider;
            if (vco < 2599999000.0 || vco > 3900001000.0 || std::fabs(vco / p.divider - hz) > step) { ++wrong; }
        }
        std::printf("   %d tuned, %d refused inside the gap, %d wrong\n", tuned, refused, wrong);
        CHECK(wrong == 0);
        CHECK(refused == 3249);   // 975.1 to 1299.9 MHz in 100 kHz steps
        CHECK(!TunerE4000::pllFor(63999999u, 28800000u, p));
        CHECK(!TunerE4000::pllFor(1700000001u, 28800000u, p));
        CHECK(!TunerE4000::pllFor(100000000u, 0u, p));
    }

    {
        std::printf("H: a re-opened E4000 gets its settings back, each gain under its own stage name\n");
        auto firstChip = std::make_shared<E4000Chip>();
        auto secondChip = std::make_shared<E4000Chip>();
        const auto streaming = [](const std::shared_ptr<E4000Chip>& c) {
            auto f = faketuners::e4000Dongle(c);
            f->onBeginBulk = [](FakeUsbDevice& d) {
                for (int i = 0; i < 4; ++i) { d.bulkQueue.push_back(std::vector<std::uint8_t>(2048, 0x80)); }
            };
            return f;
        };
        RtlSdrSource radio;
        auto f0 = streaming(firstChip);
        FakeUsbDevice* live = f0.get();
        CHECK(radio.openWithTransport(std::move(f0), "fake E4000 that drops off USB"));
        auto spare = std::make_shared<std::unique_ptr<FakeUsbDevice>>(streaming(secondChip));
        // What the program asks WHILE the radio is being re-opened (asked from inside the finder, when the old chip is closed and the new one not yet up).
        auto thirdGain = std::make_shared<std::string>();
        auto ifDuring = std::make_shared<double>(-1.0);
        auto autoTaken = std::make_shared<bool>(true);
        radio.setReopenForTest([&radio, spare, thirdGain, ifDuring, autoTaken](std::string& error, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = true;
            const auto list = radio.gains();
            *thirdGain = list.size() == 4 ? list[3].name : std::string();
            *ifDuring = radio.gainDb("IF");
            *autoTaken = radio.setAutoGain(true);
            if (!*spare) {
                error = "fake: no device to hand out";
                return nullptr;
            }
            return std::unique_ptr<cascade::usb::UsbDevice>(std::move(*spare));
        });
        radio.setReopenBoundsForTest(3000, 20);
        CHECK(radio.setGainDb("LNA", 2.5));
        CHECK(radio.setGainDb("MIXER", 4.0));
        CHECK(radio.setGainDb("IF", 40.0));
        CHECK(radio.setCenterFrequencyHz(433920000.0));
        CHECK(radio.start());
        live->failBulkAfterText = "a bulk read failed (Windows error 1167)";   // it left the bus: straight to the re-open
        live->failBulkAfter = live->bulkReads;
        std::vector<std::complex<float>> buf(4096);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(8000);
        while (std::chrono::steady_clock::now() < until && !(radio.reopenCount() == 1 && !radio.reopeningForTest()) && !radio.faulted()) {
            radio.read(buf.data(), buf.size());
        }
        if (radio.faulted()) { std::printf("   faulted: %s\n", radio.lastError()); }
        CHECK(radio.reopenCount() == 1);
        CHECK(!radio.faulted());
        CHECK(*thirdGain == "IF");
        CHECK_NEAR(*ifDuring, 40.0, 0.01);
        CHECK(!*autoTaken);   // refused: taken in, it would be put back onto a chip that has none, and the re-open would fail
        CHECK(radio.tunerName() == "E4000");
        // 2.5 dB LNA (0101) and 4 dB mixer; IF 40 dB with the gain early in the chain: 6 + 9 + 9 + 1 + 12 + 3: 0x16 = 1 | 3<<1 | 3<<3 | 1<<5 = 0x3F,
        // 0x17 = 3 = 0x03; and 433.92 MHz again (Z = 90, X = 0x6666).
        expectRegs("after the re-open", *secondChip, 0, {{0x14, 0x05}, {0x15, 0x00}, {0x16, 0x3f}, {0x17, 0x03}, {0x09, 90}, {0x0a, 0x66}, {0x0b, 0x66}});
        CHECK_NEAR(radio.gainDb("LNA"), 2.5, 0.01);
        CHECK_NEAR(radio.gainDb("IF"), 40.0, 0.01);
        radio.stop();
    }

    return testSummary("test_rtlsdr_e4000");
}
