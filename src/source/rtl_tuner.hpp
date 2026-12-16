// rtl_tuner.hpp - WHAT THE RTL-SDR DRIVER ASKS OF A TUNER CHIP, whichever one the dongle carries.
//
// The demodulator (Rtl2832u) is the same on every RTL-SDR; the tuner in front of it is not. RtlSdrSource talks to the tuner only through this, so that a chip
// is added by writing one class rather than by threading "which chip is it" through the driver. The R82xx (tuner_r82xx.hpp) and the Elonics E4000
// (tuner_e4000.hpp) implement it.
//
// THE THREE STAGES have fixed SLOTS, 0, 1 and 2, because the driver remembers a stage gain by slot to put it back after a re-open. Each chip names its own:
// the R82xx calls them LNA, MIXER and VGA; the E4000 LNA, MIXER and IF.
//
// The caller holds the device lock and has the demodulator's I2C repeater switched on around every call that reaches the bus.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "source/rtl2832u.hpp"

namespace cascade::source {

constexpr int kTunerStageSlots = 3;

class RtlTuner {
public:
    virtual ~RtlTuner() = default;

    // --- what it is ---------------------------------------------------------
    virtual const char* name() const = 0;
    // The tuner number an rtl_tcp server's header carries (rtl_tcp_source.hpp): 1 E4000, 5 R820T, 6 R828D.
    virtual std::uint32_t rtlTcpCode() const = 0;
    // True for an RTL-SDR Blog with the up-converter: the V4 (an R828D) or the V4L.
    virtual bool blogV4() const { return false; }
    // True when the tuner is clocked from the demodulator's crystal, so that a crystal correction moves both.
    virtual bool sharesDemodCrystal() const { return true; }
    // The range the chip itself tunes.
    virtual void tuneRangeHz(double& loHz, double& hiHz) const = 0;
    // A gap strictly inside that range the chip cannot tune (the E4000's, 975 to 1300 MHz); false when it has none.
    virtual bool tuneGapHz(double& loHz, double& hiHz) const { (void)loHz; (void)hiHz; return false; }
    // Whether the demodulator's direct-sampling input is offered beside this tuner.
    virtual bool supportsDirectSampling() const { return false; }

    // --- the demodulator's front end, which depends on the tuner ---------------
    // Sets the demodulator up for what this tuner delivers (a low IF, or I and Q at 0 Hz), on a demodulator initBaseband() has brought up or that direct
    // sampling has left. ifFreqHz() is what the down-converter is then given.
    virtual bool configureDemod(Rtl2832u& rtl) = 0;

    // --- the chip ------------------------------------------------------------
    virtual bool init() = 0;
    virtual bool standby() = 0;
    virtual bool setFreqHz(std::uint32_t rfHz) = 0;
    virtual bool locked() const = 0;
    virtual bool setBandwidthHz(int bandwidthHz) = 0;
    virtual std::uint32_t ifFreqHz() const = 0;
    virtual void setXtalHz(std::uint32_t hz) = 0;
    virtual std::uint32_t xtalHz() const = 0;

    // --- gain ------------------------------------------------------------------
    virtual bool autoGainSupported() const = 0;
    virtual bool setAutoGain(bool on) = 0;
    virtual bool autoGain() const = 0;
    virtual bool setAggregateGainTenthDb(int tenthDb) = 0;
    virtual int aggregateGainTenthDb() const = 0;
    virtual void gainRangeTenthDb(int& lo, int& hi) const = 0;
    // How many gain steps an rtl_tcp server says this tuner has.
    virtual std::uint32_t gainStepCount() const = 0;
    virtual const char* stageName(int slot) const = 0;
    virtual bool setSlotGainTenthDb(int slot, int tenthDb) = 0;
    virtual int slotGainTenthDb(int slot) const = 0;
    virtual void slotRangeTenthDb(int slot, int& lo, int& hi) const = 0;

    virtual const std::string& lastError() const = 0;
};

}  // namespace cascade::source
