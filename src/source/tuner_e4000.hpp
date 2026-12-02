// The Elonics E4000 tuner, over the RTL2832U's I2C repeater.
//
// WRITTEN FROM THE MAKER'S DATASHEET AND NOTHING ELSE: Elonics Ltd, "E4000 Datasheet 4v0", document S-E4000-DS001, August 2010 ("the datasheet" below;
// sections and table numbers are its own). No driver for this chip was read: the ones that exist for RTL-SDR dongles are GPL.
//
// UNVERIFIED ON REAL HARDWARE. Everything here is proved against a fake that models the datasheet's register file (tests/rtlsdr_fake_tuners.hpp); no E4000
// dongle has been tried. Beyond the datasheet it rests on three assumptions about the dongle, which the datasheet cannot settle:
//   * the E4000 is clocked by the RTL2832U's 28.8 MHz crystal (the datasheet allows 16 to 32 MHz; a PLL that does not lock is reported);
//   * it is strapped to address 0xC8 (A1 = A0 = 0, table 1);
//   * nothing on the board holds it in power-down (its PDNB pin) - a dongle that did would not answer the identity read at all.
// For that reason a SoapySDR route the person has chosen still wins over this driver (DeviceSource::setHasFallbackRoute).
//
// WHAT THE PART IS. A zero-IF (direct conversion) tuner: the demodulator takes its I and Q at 0 Hz, so there is no intermediate frequency to remove. Its
// local oscillator is VCO / R, the VCO is f_xtal * (Z + X / 65536) and must stay within 2600 to 3900 MHz (section 1.3), which with the output dividers of
// table 2 leaves one range it cannot reach, between 975 and 1300 MHz.
//
// WHAT IS NOT DONE, on purpose: automatic gain (the datasheet's autonomous LNA loop needs two thresholds it does not give values for, registers 0x1D and
// 0x1E); the DC offset look-up table (section 1.27.1; it is switched off, and the time-varying correction it recommends is on); the channel filter
// calibration (section 1.23 allows leaving it out, with the corner 350 kHz above the wanted band edge, which is what is done).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>

#include "source/rtl_tuner.hpp"

namespace cascade::source {

constexpr std::uint8_t kE4000I2cAddr = 0xc8;      // table 1, A1 = A0 = 0: 7-bit 0x64, written as 0xC8
constexpr std::uint8_t kE4000IdReg = 0x02;        // register map: "Master3, Elonics identifier"
constexpr std::uint8_t kE4000IdValue = 0x40;      // its default, 0100 0000
constexpr std::uint32_t kE4000MinHz = 64000000;   // "64MHz to 1700MHz Input Frequency Range"
constexpr std::uint32_t kE4000MaxHz = 1700000000;
// THE GAP between the upper two ranges: with the single-phase dividers 4 (to 975 MHz, VCO 3900) and 2 (from 1300 MHz, VCO 2600) no oscillator can be made strictly
// between them (TunerE4000::pllFor; test_rtlsdr_e4000 case G walks the whole range and finds exactly this).
constexpr std::uint32_t kE4000GapLoHz = 975000000;
constexpr std::uint32_t kE4000GapHiHz = 1300000000;
// Three-phase mixing is "for VHF operation and not for UHF or L band" (section 1.7). Below this it is on.
constexpr std::uint32_t kE4000ThreePhaseBelowHz = 350000000;

// Asks the chip at the E4000's address who it is. The datasheet (section 1.2) says the first access after power-on is not acknowledged and only configures
// the interface, so a throwaway one is made first: a register-select with no value. Nothing on any chip is written - one register number is sent and one
// byte read, the same exchange the R82xx is identified by. The caller has switched the I2C repeater on. False for no answer or another answer.
bool probeE4000(Rtl2832u& rtl);

class TunerE4000 final : public RtlTuner {
public:
    // The synthesiser's settings for one frequency (sections 1.3 to 1.7).
    struct Pll {
        std::uint8_t band = 0;     // register 0x07 bits 2:1 (table 3): 0 VHF II, 1 VHF III, 2 UHF, 3 L
        std::uint8_t synth7 = 0;   // register 0x0D: bit 3 three-phase mixing, bits 2:0 the output divider code (table 2)
        std::uint8_t divider = 0;  // R itself
        std::uint8_t z = 0;        // register 0x09
        std::uint16_t x = 0;       // registers 0x0A (low byte) and 0x0B (high byte)
    };
    // False when no output divider puts the VCO inside 2600 to 3900 MHz, or the frequency is outside the chip's range. Pure.
    static bool pllFor(std::uint32_t rfHz, std::uint32_t xtalHz, Pll& out);

    TunerE4000(Rtl2832u& rtl, std::uint32_t xtalHz) : rtl_(rtl), xtalHz_(xtalHz) {}

    const char* name() const override { return "E4000"; }
    std::uint32_t rtlTcpCode() const override { return 1; }
    void tuneRangeHz(double& loHz, double& hiHz) const override {
        loHz = kE4000MinHz;
        hiHz = kE4000MaxHz;
    }
    bool tuneGapHz(double& loHz, double& hiHz) const override {
        loHz = kE4000GapLoHz;
        hiHz = kE4000GapHiHz;
        return true;
    }

    // The demodulator stays as initBaseband() leaves it: zero-IF input on, down-converter at 0 Hz.
    bool configureDemod(Rtl2832u& rtl) override;

    bool init() override;
    bool standby() override;
    bool setFreqHz(std::uint32_t rfHz) override;
    bool locked() const override { return locked_; }
    bool setBandwidthHz(int bandwidthHz) override;
    std::uint32_t ifFreqHz() const override { return 0; }
    void setXtalHz(std::uint32_t hz) override { xtalHz_ = hz; }
    std::uint32_t xtalHz() const override { return xtalHz_; }

    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool on) override;
    bool autoGain() const override { return false; }
    // The aggregate walks the LNA's table, with the mixer at 12 dB once the LNA is above 7.5 dB and at 4 dB otherwise (section 1.15.2).
    bool setAggregateGainTenthDb(int tenthDb) override;
    int aggregateGainTenthDb() const override;
    void gainRangeTenthDb(int& lo, int& hi) const override;
    std::uint32_t gainStepCount() const override;
    const char* stageName(int slot) const override { return slot == 0 ? "LNA" : slot == 1 ? "MIXER" : "IF"; }
    bool setSlotGainTenthDb(int slot, int tenthDb) override;
    int slotGainTenthDb(int slot) const override;
    void slotRangeTenthDb(int slot, int& lo, int& hi) const override;

    const std::string& lastError() const override { return lastError_; }

private:
    bool writeReg(std::uint8_t reg, std::uint8_t value);
    int readReg(std::uint8_t reg);
    bool applyRfGain();   // registers 0x14 and 0x15
    bool applyIfGain();   // registers 0x16 and 0x17
    bool applyFilters();  // registers 0x11 and 0x12

    Rtl2832u& rtl_;
    std::uint32_t xtalHz_;
    std::uint32_t rfHz_ = 0;
    bool locked_ = false;
    bool initDone_ = false;
    int bandwidthHz_ = 2400000;

    int lnaStep_ = 8;     // index into the LNA table: 15 dB
    int mixerStep_ = 1;   // 12 dB
    // The six IF stages' codes, at the chip's own reset defaults (tables 11 to 16): 6, 9, 3, 2, 3 and 3 dB, 26 dB in all.
    int ifCode_[6] = {1, 3, 1, 2, 0, 0};

    std::string lastError_;
};

}  // namespace cascade::source
