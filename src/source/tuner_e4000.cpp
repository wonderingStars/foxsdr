// See tuner_e4000.hpp for the source (Elonics "E4000 Datasheet 4v0"), what is assumed about the dongle, and what is deliberately left out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/tuner_e4000.hpp"

#include <cstddef>
#include <cstdlib>

namespace cascade::source {

namespace {

// --- the synthesiser ----------------------------------------------------------

constexpr std::uint64_t kVcoMinHz = 2600000000ull;   // section 1.3
constexpr std::uint64_t kVcoMaxHz = 3900000000ull;

// TABLE 2, the output divider R for register 0x0D bits 2:0, without and with three-phase mixing.
const std::uint8_t kDividerSinglePhase[8] = {2, 4, 6, 8, 12, 16, 20, 24};
const std::uint8_t kDividerThreePhase[8] = {4, 8, 12, 16, 24, 32, 40, 48};
constexpr std::uint8_t kSynth7ThreePhase = 0x08;     // register 0x0D bit 3

// TABLE 21, the RF filter's centre frequencies in MHz for register 0x10 bits 3:0, in the two bands where it is a band-pass.
const std::uint16_t kRfCentreUhf[16] = {360, 380, 405, 425, 450, 475, 505, 540, 575, 615, 670, 720, 760, 840, 890, 970};
const std::uint16_t kRfCentreL[16] = {1300, 1320, 1360, 1410, 1445, 1460, 1490, 1530, 1560, 1590, 1640, 1660, 1680, 1700, 1720, 1750};

// --- the IF filters -------------------------------------------------------------

// "the filter corner frequency is set 350kHz above the wanted band edge" (section 1.23, without calibration).
constexpr int kCornerMarginKHz = 350;

struct FilterStep {
    std::uint8_t code;
    int cornerKHz;
};
// TABLE 22, the mixer filter, register 0x11 bits 7:4 (any code 0xxx is the 27 MHz setting).
const FilterStep kMixerFilter[] = {{0x0, 27000}, {0x8, 4600}, {0x9, 4200}, {0xa, 3800}, {0xb, 3400}, {0xc, 3000}, {0xd, 2700}, {0xe, 2300}, {0xf, 1900}};
// TABLE 23, the IF RC filter, register 0x11 bits 3:0.
const FilterStep kRcFilter[] = {{0x0, 21400}, {0x1, 21000}, {0x2, 17600}, {0x3, 14700}, {0x4, 12400}, {0x5, 10600}, {0x6, 9000}, {0x7, 7700},
                                {0x8, 6400},  {0x9, 5300},  {0xa, 4400},  {0xb, 3400},  {0xc, 2600},  {0xd, 1800},  {0xe, 1200}, {0xf, 1000}};
// TABLE 24, the channel filter, register 0x12 bits 4:0 (bit 5, the disable, stays 0).
const int kChannelCornerKHz[32] = {5500, 5300, 5000, 4800, 4600, 4400, 4300, 4100, 3900, 3800, 3700, 3600, 3400, 3300, 3200, 3100,
                                   3000, 2950, 2900, 2800, 2750, 2700, 2600, 2550, 2500, 2450, 2400, 2300, 2280, 2240, 2200, 2150};

// The narrowest setting whose corner is at or above `wantKHz`; the widest when none is.
template <std::size_t N>
std::uint8_t filterCode(const FilterStep (&table)[N], int wantKHz) {
    int best = -1;
    int widest = 0;
    for (std::size_t i = 0; i < N; ++i) {
        if (table[i].cornerKHz > table[widest].cornerKHz) { widest = static_cast<int>(i); }
        if (table[i].cornerKHz >= wantKHz && (best < 0 || table[i].cornerKHz < table[best].cornerKHz)) { best = static_cast<int>(i); }
    }
    return table[best < 0 ? widest : best].code;
}

std::uint8_t channelCode(int wantKHz) {
    for (int i = 31; i >= 0; --i) {   // narrowest first
        if (kChannelCornerKHz[i] >= wantKHz) { return static_cast<std::uint8_t>(i); }
    }
    return 0;
}

// --- gain, all in tenths of a dB ----------------------------------------------

// TABLE 6, the LNA, register 0x14 bits 3:0.
struct LnaStep {
    std::uint8_t code;
    int tenthDb;
};
const LnaStep kLna[] = {{0x0, -50}, {0x1, -25}, {0x4, 0},   {0x5, 25},  {0x6, 50},  {0x7, 75},  {0x8, 100},
                        {0x9, 125}, {0xa, 150}, {0xb, 175}, {0xc, 200}, {0xd, 250}, {0xe, 300}};
constexpr int kLnaCount = static_cast<int>(sizeof(kLna) / sizeof(kLna[0]));

// TABLE 9, the mixer, register 0x15 bit 0.
const int kMixer[2] = {40, 120};
// "For higher LNA gains, Mixer gain = 12dB. For 7.5dB or lower gains, Mixer gain = 4dB" (section 1.15.2).
constexpr int kMixerSwitchTenthDb = 75;

// TABLES 11 to 16, the six IF stages, by register code.
const int kIfStage[6][5] = {{-30, 60, 0, 0, 0}, {0, 30, 60, 90, 0}, {0, 30, 60, 90, 0}, {0, 10, 20, 0, 0}, {30, 60, 90, 120, 150}, {30, 60, 90, 120, 150}};
const int kIfStageCount[6] = {2, 4, 4, 3, 5, 5};
constexpr int kIfMinTenthDb = -30 + 0 + 0 + 0 + 30 + 30;
constexpr int kIfMaxTenthDb = 60 + 90 + 90 + 20 + 150 + 150;

int ifTotal(const int (&code)[6]) {
    int total = 0;
    for (int s = 0; s < 6; ++s) { total += kIfStage[s][code[s]]; }
    return total;
}

// The codes whose total is nearest `target`. Among equals the gain is put as early in the chain as it will go (the higher code in stage 1, then stage 2 and
// so on), which is where it costs the least noise, and which gives the chip's own reset codes for their own total.
void ifCodesFor(int target, int (&out)[6]) {
    int nearest = -1;
    int c[6];
    for (c[0] = kIfStageCount[0] - 1; c[0] >= 0; --c[0]) {
        for (c[1] = kIfStageCount[1] - 1; c[1] >= 0; --c[1]) {
            for (c[2] = kIfStageCount[2] - 1; c[2] >= 0; --c[2]) {
                for (c[3] = kIfStageCount[3] - 1; c[3] >= 0; --c[3]) {
                    for (c[4] = kIfStageCount[4] - 1; c[4] >= 0; --c[4]) {
                        for (c[5] = kIfStageCount[5] - 1; c[5] >= 0; --c[5]) {
                            const int distance = std::abs(ifTotal(c) - target);
                            if (nearest < 0 || distance < nearest) {
                                nearest = distance;
                                for (int s = 0; s < 6; ++s) { out[s] = c[s]; }
                            }
                        }
                    }
                }
            }
        }
    }
}

int aggregateAt(int lnaStep) { return kLna[lnaStep].tenthDb + kMixer[kLna[lnaStep].tenthDb > kMixerSwitchTenthDb ? 1 : 0]; }

// How many times the PLL's lock bit is read after a tune. Each read is two USB transfers, which is the only wait there is.
constexpr int kLockReads = 5;

}  // namespace

// --- register plumbing ----------------------------------------------------------

bool TunerE4000::writeReg(std::uint8_t reg, std::uint8_t value) {
    const std::uint8_t buf[2] = {reg, value};
    if (!rtl_.i2cWrite(kE4000I2cAddr, buf, 2)) {
        lastError_ = "the E4000 tuner stopped answering on the I2C bus";
        return false;
    }
    return true;
}

int TunerE4000::readReg(std::uint8_t reg) {
    // The E4000 returns its bytes as the datasheet draws them: no bit reversal (the R82xx's is that chip's own).
    return rtl_.i2cReadReg(kE4000I2cAddr, reg);
}

// --- identification -------------------------------------------------------------

bool probeE4000(Rtl2832u& rtl) {
    // THE THROWAWAY ACCESS (section 1.2): a register-select with no value, so it changes nothing whether or not it is acknowledged.
    const std::uint8_t reg = kE4000IdReg;
    (void)rtl.i2cWrite(kE4000I2cAddr, &reg, 1);
    return rtl.i2cReadReg(kE4000I2cAddr, kE4000IdReg) == kE4000IdValue;
}

// --- bring-up -------------------------------------------------------------------

bool TunerE4000::configureDemod(Rtl2832u& rtl) {
    bool ok = true;
    ok = rtl.demodWriteReg(1, 0xb1, 0x1b, 1) && ok;   // zero-IF input on, as initBaseband() sets it
    ok = rtl.demodWriteReg(1, 0x15, 0x00, 1) && ok;   // no spectrum inversion
    ok = rtl.setIfFreqHz(0) && ok;
    return ok;
}

bool TunerE4000::init() {
    // A reset, so that nothing another program left behind survives; the access after a reset is again the one that is not acknowledged (section 1.2).
    {
        const std::uint8_t reg = 0x00;
        (void)rtl_.i2cWrite(kE4000I2cAddr, &reg, 1);
    }
    if (!writeReg(0x00, 0x01)) { return false; }      // register 0x00 bit 0: reset
    {
        const std::uint8_t reg = 0x00;
        (void)rtl_.i2cWrite(kE4000I2cAddr, &reg, 1);
    }
    if (!writeReg(0x00, 0x06)) { return false; }      // bit 1: normal operation (not standby); bit 2: clear the power-on-reset flag

    // The two keys that permit the registers above 0x80, then the values the register map says to write "when tuner is initialised".
    if (!writeReg(0x7e, 0x01) || !writeReg(0x7f, 0xfe)) { return false; }
    if (!writeReg(0x87, 0x20) || !writeReg(0x88, 0x01)) { return false; }   // the mixer
    if (!writeReg(0x9f, 0x7f) || !writeReg(0xa0, 0x07)) { return false; }   // the LNA
    if (!writeReg(0x24, 0x05)) { return false; }      // LNA gain enhancement, recommended and assumed by every LNA figure (section 1.16)
    if (!writeReg(0x1a, 0x10)) { return false; }      // gains by the serial interface (table 5, 0000); bit 4 at its default

    // The DC offset look-up table is not filled in, so it is switched off ("If this method is not used, this feature should be disabled", section 1.27.1),
    // keeping the register's other bits; the time-varying correction the datasheet recommends is switched on for both channels (table 25).
    const int dc5 = readReg(0x2d);
    if (dc5 < 0) {
        lastError_ = "the E4000 tuner stopped answering on the I2C bus";
        return false;
    }
    if (!writeReg(0x2d, static_cast<std::uint8_t>(dc5 & ~0x03))) { return false; }
    if (!writeReg(0x70, 0x01) || !writeReg(0x71, 0x01)) { return false; }

    if (!applyRfGain() || !applyIfGain() || !applyFilters()) { return false; }
    initDone_ = true;
    return true;
}

bool TunerE4000::standby() {
    if (!initDone_) { return true; }
    return writeReg(0x00, 0x00);   // register 0x00 bit 1 clear: standby
}

// --- tuning ---------------------------------------------------------------------

bool TunerE4000::pllFor(std::uint32_t rfHz, std::uint32_t xtalHz, Pll& out) {
    if (xtalHz == 0 || rfHz < kE4000MinHz || rfHz > kE4000MaxHz) { return false; }
    const bool threePhase = rfHz < kE4000ThreePhaseBelowHz;
    const std::uint8_t* dividers = threePhase ? kDividerThreePhase : kDividerSinglePhase;
    for (int code = 0; code < 8; ++code) {   // the smallest divider that reaches the VCO's range
        const std::uint64_t vco = static_cast<std::uint64_t>(rfHz) * dividers[code];
        if (vco < kVcoMinHz) { continue; }
        if (vco > kVcoMaxHz) { return false; }
        std::uint64_t z = vco / xtalHz;
        std::uint64_t x = ((vco % xtalHz) * 65536ull + xtalHz / 2u) / xtalHz;
        if (x == 65536ull) {
            ++z;
            x = 0;
        }
        if (z > 255) { return false; }
        Pll p;
        // TABLE 3's four bands, split at points no listed band reaches.
        p.band = rfHz < 140000000u ? 0 : rfHz < kE4000ThreePhaseBelowHz ? 1 : rfHz < 1135000000u ? 2 : 3;
        p.synth7 = static_cast<std::uint8_t>((threePhase ? kSynth7ThreePhase : 0) | code);
        p.divider = dividers[code];
        p.z = static_cast<std::uint8_t>(z);
        p.x = static_cast<std::uint16_t>(x);
        out = p;
        return true;
    }
    return false;
}

bool TunerE4000::setFreqHz(std::uint32_t rfHz) {
    Pll p;
    if (!pllFor(rfHz, xtalHz_, p)) {
        // No frequency in these words: they can travel in a failure report, which may carry none.
        lastError_ = "the E4000 tuner cannot make an oscillator for that frequency: it has a gap between its upper two ranges";
        return false;
    }
    if (!writeReg(0x07, static_cast<std::uint8_t>(p.band << 1))) { return false; }   // table 3; the clock range bits stay 00
    if (!writeReg(0x78, p.band == 3 ? 0x00 : 0x03)) { return false; }                // table 4, the bias current that goes with the band
    // TABLE 21: in VHF the RF filter is a low pass well above the band at its first setting; in UHF and L the nearest band-pass centre.
    std::uint8_t rfFilter = 0;
    if (p.band >= 2) {
        const std::uint16_t* centres = p.band == 2 ? kRfCentreUhf : kRfCentreL;
        std::int64_t best = -1;
        for (int i = 0; i < 16; ++i) {
            const std::int64_t off = std::llabs(static_cast<std::int64_t>(centres[i]) * 1000000 - static_cast<std::int64_t>(rfHz));
            if (best < 0 || off < best) {
                best = off;
                rfFilter = static_cast<std::uint8_t>(i);
            }
        }
    }
    if (!writeReg(0x10, rfFilter)) { return false; }
    if (!writeReg(0x0d, p.synth7)) { return false; }
    if (!writeReg(0x09, p.z)) { return false; }
    if (!writeReg(0x0a, static_cast<std::uint8_t>(p.x & 0xff))) { return false; }
    if (!writeReg(0x0b, static_cast<std::uint8_t>(p.x >> 8))) { return false; }
    // "The E4000 VCO should be calibrated after a frequency change" (section 1.9): bit 2 asks, bits 1:0 = 01 leave automatic calibration on.
    if (!writeReg(0x0e, 0x05)) { return false; }
    // The DC offset depends on the frequency (section 1.26): ask for a new calibration.
    if (!writeReg(0x29, 0x01)) { return false; }
    rfHz_ = rfHz;
    locked_ = false;
    for (int i = 0; i < kLockReads && !locked_; ++i) {
        const int synth1 = readReg(0x07);
        if (synth1 < 0) {
            lastError_ = "the E4000 tuner stopped answering on the I2C bus";
            return false;
        }
        locked_ = (synth1 & 0x01) != 0;   // register 0x07: "PLL locked, 1 = locked"
    }
    return true;
}

bool TunerE4000::applyFilters() {
    const int wantKHz = bandwidthHz_ / 2000 + kCornerMarginKHz;   // the band edge of a signal this wide, centred on 0 Hz
    const std::uint8_t reg11 = static_cast<std::uint8_t>((filterCode(kMixerFilter, wantKHz) << 4) | filterCode(kRcFilter, wantKHz));
    return writeReg(0x11, reg11) && writeReg(0x12, channelCode(wantKHz));
}

bool TunerE4000::setBandwidthHz(int bandwidthHz) {
    if (bandwidthHz <= 0) {
        lastError_ = "the E4000 tuner was asked for no bandwidth at all";
        return false;
    }
    bandwidthHz_ = bandwidthHz;
    return applyFilters();
}

// --- gain -----------------------------------------------------------------------

bool TunerE4000::applyRfGain() {
    return writeReg(0x14, kLna[lnaStep_].code) && writeReg(0x15, static_cast<std::uint8_t>(mixerStep_));
}

bool TunerE4000::applyIfGain() {
    const std::uint8_t reg16 = static_cast<std::uint8_t>(ifCode_[0] | (ifCode_[1] << 1) | (ifCode_[2] << 3) | (ifCode_[3] << 5));
    const std::uint8_t reg17 = static_cast<std::uint8_t>(ifCode_[4] | (ifCode_[5] << 3));
    return writeReg(0x16, reg16) && writeReg(0x17, reg17);
}

bool TunerE4000::setAutoGain(bool on) {
    if (!on) { return true; }
    lastError_ = "FoxSDR's E4000 support has no automatic gain; set the gain by hand";
    return false;
}

bool TunerE4000::setAggregateGainTenthDb(int tenthDb) {
    int best = 0;
    for (int i = 1; i < kLnaCount; ++i) {
        if (std::abs(aggregateAt(i) - tenthDb) < std::abs(aggregateAt(best) - tenthDb)) { best = i; }
    }
    lnaStep_ = best;
    mixerStep_ = kLna[best].tenthDb > kMixerSwitchTenthDb ? 1 : 0;
    return applyRfGain();
}

int TunerE4000::aggregateGainTenthDb() const { return kLna[lnaStep_].tenthDb + kMixer[mixerStep_]; }

void TunerE4000::gainRangeTenthDb(int& lo, int& hi) const {
    lo = aggregateAt(0);
    hi = aggregateAt(kLnaCount - 1);
}

std::uint32_t TunerE4000::gainStepCount() const { return kLnaCount; }

bool TunerE4000::setSlotGainTenthDb(int slot, int tenthDb) {
    if (slot == 0) {
        int best = 0;
        for (int i = 1; i < kLnaCount; ++i) {
            if (std::abs(kLna[i].tenthDb - tenthDb) < std::abs(kLna[best].tenthDb - tenthDb)) { best = i; }
        }
        lnaStep_ = best;
        return applyRfGain();
    }
    if (slot == 1) {
        mixerStep_ = std::abs(tenthDb - kMixer[1]) < std::abs(tenthDb - kMixer[0]) ? 1 : 0;
        return applyRfGain();
    }
    ifCodesFor(tenthDb, ifCode_);
    return applyIfGain();
}

int TunerE4000::slotGainTenthDb(int slot) const {
    if (slot == 0) { return kLna[lnaStep_].tenthDb; }
    if (slot == 1) { return kMixer[mixerStep_]; }
    return ifTotal(ifCode_);
}

void TunerE4000::slotRangeTenthDb(int slot, int& lo, int& hi) const {
    if (slot == 0) {
        lo = kLna[0].tenthDb;
        hi = kLna[kLnaCount - 1].tenthDb;
    } else if (slot == 1) {
        lo = kMixer[0];
        hi = kMixer[1];
    } else {
        lo = kIfMinTenthDb;
        hi = kIfMaxTenthDb;
    }
}

}  // namespace cascade::source
