// The Rafael Micro R820T / R820T2 / R828D tuner, over the RTL2832U's I2C
// repeater.
//
// WHAT THE PART IS. A single-conversion silicon tuner: a tracking RF filter,
// an LNA, a mixer driven by a fractional-N PLL, and an IF chain with a VGA.
// It has no register map in the public domain; what everybody knows about it
// comes from the DVB drivers, and what is encoded here are those facts - the
// register addresses, the initialisation values, the PLL arithmetic and the
// band tables. They are facts about the silicon, not anybody's expression of
// them; librtlsdr was consulted as documentation and no code was taken. See
// THIRD-PARTY-LICENSES.txt.
//
// THE SHADOW REGISTERS, and why they are not an optimisation. The R82xx can
// only be READ from register 0, in order, with every byte BIT-REVERSED - you
// cannot ask it what register 0x1a currently holds. So a read-modify-write of
// one field is impossible against the hardware, and every driver for this
// part keeps a shadow copy of registers 0x05 upwards and modifies that. A
// shadow that falls out of step with the chip produces a tuner that is
// plausibly, quietly, wrong, which is why init() writes the whole block
// rather than trusting whatever the last program left behind.
//
// THE THREE GAINS. The part has three amplification stages - LNA, mixer and
// VGA - each a 16-step index rather than a dB value, and the dB each step is
// worth was MEASURED (at 928 MHz, -60 dBm, on a GSM test set) rather than
// specified. This driver exposes all three by name, plus an aggregate
// "TUNER" gain that walks the LNA and mixer up together the way every RTL-SDR
// application's single gain slider does. The measured step tables are the
// oracle's; the dB conversions here are derived from them.
//
// THE RTL-SDR BLOG V4 is an R828D with two things bolted on: a 28.8 MHz
// upconverter in front of an HF input, and switchable notch filters. Up to
// 28.8 MHz the tuner is asked for rf + 28.8 MHz and the dongle's own GPIO 5
// plus tuner input registers route the antenna through the upconverter. It is
// not an optional extra here: sixteen of this product's users have one, and
// without this path a V4 hears nothing at all below 24 MHz.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "source/rtl2832u.hpp"
#include "source/rtl_tuner.hpp"

namespace cascade::source {

// The two I2C addresses an R82xx answers on, which is also how the two chips
// are told apart: the probe reads register 0 at each and looks for 0x69.
constexpr std::uint8_t kR820tI2cAddr = 0x34;
constexpr std::uint8_t kR828dI2cAddr = 0x74;
constexpr std::uint8_t kR82xxCheckReg = 0x00;
constexpr std::uint8_t kR82xxCheckValue = 0x69;

// The intermediate frequency the part runs at in its 6 MHz mode, which is
// what this driver leaves it in: the demodulator's down-converter removes it,
// so the user sees baseband.
constexpr std::uint32_t kR82xxIfFreqHz = 3570000;

// A standard (non-Blog-V4) R828D dongle clocks its tuner from a 16 MHz
// crystal rather than the demodulator's 28.8 MHz one.
constexpr std::uint32_t kR828dXtalHz = 16000000;

// The 28.8 MHz the Blog V4's upconverter adds, and the frequency at and below
// which it is switched in - the PLL offset, the input switch and antenna()
// all take this boundary inclusively.
constexpr std::uint32_t kBlogV4UpconvertHz = 28800000;

class TunerR82xx final : public RtlTuner {
public:
    enum class Chip { R820T, R828D };
    enum class Stage { Lna, Mixer, Vga };

    struct Config {
        Chip chip = Chip::R820T;
        std::uint8_t i2cAddr = kR820tI2cAddr;
        // The tuner's own reference, which is NOT always the demodulator's.
        std::uint32_t xtalHz = kDefaultXtalHz;
        // True only for a dongle whose USB strings say RTLSDRBlog / Blog V4.
        bool blogV4 = false;
        // True only for RTLSDRBlog / Blog V4L ("V4 Lite"): the same up-converter frequency as the V4, but the tuner answers as an R820T, has two inputs rather than
        // three (the up-converter feeds cable 1), no notch, and wants a VCO power reference of 1. Facts from the maker's driver (rtlsdrblog/rtl-sdr-blog); the code is ours.
        bool blogV4L = false;
    };

    TunerR82xx(Rtl2832u& rtl, Config cfg) : rtl_(rtl), cfg_(cfg) {}

    // Probes both I2C addresses and reports what answered. The caller has
    // already switched the repeater on. Returns false when neither did.
    static bool detect(Rtl2832u& rtl, Chip& chip, std::uint8_t& i2cAddr);

    static const char* chipName(Chip c) { return c == Chip::R828D ? "R828D" : "R820T"; }
    const char* name() const override { return cfg_.blogV4 ? "R828D (RTL-SDR Blog V4)" : (cfg_.blogV4L ? "R828S (RTL-SDR Blog V4L)" : chipName(cfg_.chip)); }
    Chip chip() const { return cfg_.chip; }
    // "a Blog with the up-converter": either model
    bool blogV4() const override { return cfg_.blogV4 || cfg_.blogV4L; }
    std::uint32_t rtlTcpCode() const override { return cfg_.chip == Chip::R828D ? 6u : 5u; }
    // A standard R828D has its own 16 MHz crystal; every other R82xx dongle clocks the tuner from the demodulator's.
    bool sharesDemodCrystal() const override { return !(cfg_.chip == Chip::R828D && !cfg_.blogV4); }
    void tuneRangeHz(double& loHz, double& hiHz) const override;
    // Not on a Blog V4 or V4L: they have an upconverter for HF and never leave the tuner.
    bool supportsDirectSampling() const override { return !blogV4(); }
    // The R82xx delivers a low IF: the demodulator takes one ADC, shifts the IF down and undoes the mixing's spectrum inversion.
    bool configureDemod(Rtl2832u& rtl) override;

    // Writes the whole register block, calibrates the IF filter and puts the
    // part in its digital-television configuration - which, with the
    // demodulator in SDR mode, is what an SDR wants.
    bool init() override;

    // Powers the analogue blocks down. Called on close so a dongle left
    // plugged in is not heating up for nothing.
    bool standby() override;

    // Tunes to an RF frequency. On a Blog V4 below 28.8 MHz this is where the
    // upconverter, the input switch and the notch filters are arranged; on
    // any other R828D it is where the Air-In / Cable-1 input is chosen.
    bool setFreqHz(std::uint32_t rfHz) override;
    std::uint32_t freqHz() const { return rfHz_; }

    // The tuner's PLL reference. Changed only by a crystal-correction (ppm)
    // change, which moves the demodulator's crystal and the tuner's together
    // on every dongle whose tuner shares it.
    void setXtalHz(std::uint32_t hz) override { cfg_.xtalHz = hz; }
    std::uint32_t xtalHz() const override { return cfg_.xtalHz; }

    // Chooses the IF filter for a signal this wide and reports the IF the
    // part will now run at, which the caller must feed to the demodulator's
    // down-converter or the spectrum lands in the wrong place.
    bool setBandwidthHz(int bandwidthHz) override;
    std::uint32_t ifFreqHz() const override { return ifFreqHz_; }

    // True when the PLL reported lock after the last tune. A tune that did
    // not lock still returns true (the part is in a defined state) but
    // delivers noise, so the caller logs this.
    bool locked() const override { return locked_; }

    // --- gain ---------------------------------------------------------------

    // The tuner's own AGC: the LNA and mixer follow the signal, the VGA is
    // parked at a fixed 26.5 dB. Off restores the last manual indices.
    bool autoGainSupported() const override { return true; }
    bool setAutoGain(bool on) override;
    bool autoGain() const override { return autoGain_; }

    // The aggregate slider: walks the LNA and mixer indices up alternately
    // until their combined measured gain reaches the request, exactly as
    // every RTL-SDR application's single gain control does. `tenthDb` is in
    // tenths of a dB because that is the resolution the measurement has.
    bool setAggregateGainTenthDb(int tenthDb) override;
    int aggregateGainTenthDb() const override;
    void gainRangeTenthDb(int& lo, int& hi) const override { aggregateRangeTenthDb(lo, hi); }
    // THE NUMBER AN rtl_tcp SERVER REPORTS FOR AN R820T OR R828D: 29 (the vendor library's gain table for these tuners; `rtl_test -t` on the real R820T of
    // the 2026-11-17 check listed 29 values, 0.0 to 49.6 dB). This driver's own aggregate ladder (aggregateLadderTenthDb) has 30 rungs because it also counts
    // its own starting point, so it is not what a client that sizes a gain list by this number expects.
    std::uint32_t gainStepCount() const override { return 29; }
    const char* stageName(int slot) const override { return slot == 0 ? "LNA" : slot == 1 ? "MIXER" : "VGA"; }
    static Stage stageOfSlot(int slot) { return slot == 0 ? Stage::Lna : slot == 1 ? Stage::Mixer : Stage::Vga; }
    bool setSlotGainTenthDb(int slot, int tenthDb) override { return setStageIndex(stageOfSlot(slot), nearestStageIndex(stageOfSlot(slot), tenthDb)); }
    int slotGainTenthDb(int slot) const override { return stageGainTenthDb(stageOfSlot(slot), stageIndex(stageOfSlot(slot))); }
    void slotRangeTenthDb(int slot, int& lo, int& hi) const override { stageRangeTenthDb(stageOfSlot(slot), lo, hi); }

    // One stage by index (0..15). Out of range is clamped.
    bool setStageIndex(Stage stage, int index);
    int stageIndex(Stage stage) const;

    // The measured gain of one stage at one index, in tenths of a dB. The
    // LNA and mixer start at 0; the VGA starts at -4.7 dB.
    static int stageGainTenthDb(Stage stage, int index);
    // The index whose measured gain is closest to `tenthDb`. The mixer table
    // is not monotonic (step 15 is negative), so this is a search, not
    // arithmetic.
    static int nearestStageIndex(Stage stage, int tenthDb);
    static void stageRangeTenthDb(Stage stage, int& loOut, int& hiOut);
    // The aggregate's own range, which is the LNA and mixer walked together.
    static void aggregateRangeTenthDb(int& loOut, int& hiOut);
    // THE LADDER ITSELF: every setting the aggregate walk (setAggregateGainTenthDb)
    // can land on, in tenths of a dB, ascending, from 0 to the peak
    // aggregateRangeTenthDb reports. Built by the same walk rather than typed
    // out, so the tables above stay the one source of these numbers. The
    // rtl_tcp client (rtl_tcp_source.hpp) uses it to tell its gain slider which
    // values exist; a remote server rounds to its own tuner's steps anyway.
    static std::vector<int> aggregateLadderTenthDb();

    const std::string& lastError() const override { return lastError_; }

private:
    bool write(std::uint8_t reg, const std::uint8_t* values, int len);
    bool writeReg(std::uint8_t reg, std::uint8_t value);
    bool writeMask(std::uint8_t reg, std::uint8_t value, std::uint8_t mask);
    int cached(std::uint8_t reg) const;
    // Reads `len` bytes from register 0, bit-reversing each - the only read
    // the part offers.
    bool read(std::uint8_t* out, int len);

    bool setMux(std::uint32_t loHz);
    bool setPll(std::uint32_t loHz);
    bool setTvStandard();
    bool sysFreqSelect();
    bool applyVgaIndex();

    Rtl2832u& rtl_;
    Config cfg_;

    // Shadow of registers 0x05 .. 0x22. See the header: the part cannot be
    // read back by address, so this is the only copy of its state there is.
    static constexpr int kShadowFirst = 0x05;
    static constexpr int kShadowCount = 30;
    std::uint8_t regs_[kShadowCount] = {0};

    std::uint32_t rfHz_ = 0;
    std::uint32_t ifFreqHz_ = kR82xxIfFreqHz;
    std::uint8_t filterCalCode_ = 0;
    bool locked_ = false;
    bool initDone_ = false;

    // The input the Blog V4 / R828D switch last selected, so a retune inside
    // one band does not rewrite the switch registers on every step.
    int selectedInput_ = -1;

    bool autoGain_ = false;
    int lnaIndex_ = 0;
    int mixerIndex_ = 0;
    // 8 is the index the reference driver hard-codes on every tune (16.3 dB).
    // Kept as state here instead, so a user who moves the VGA does not have
    // it silently reset by the next retune.
    int vgaIndex_ = 8;

    std::string lastError_;
};

}  // namespace cascade::source
