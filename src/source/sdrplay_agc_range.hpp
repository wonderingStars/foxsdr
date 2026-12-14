// sdrplay_agc_range.hpp - the AGC set point the SDRplay service accepts, which depends on the sample rate.
//
// WHERE THIS COMES FROM. SDRplay API Specification 3.15 (SDRplay Limited, revision of 10 May 2024), section 2.5.3, page 14, "Valid Setpoint Values vs
// Sample Rate" (read in the document itself on 14 Dec 2026, lane SQ1):
//     -72 <= setpoint_dBfs <= -20 for sample rates below 8.064 MSPS,
//     -60 <= setpoint_dBfs <= -20 for sample rates from 8.064 to 9.216 MSPS,
//     -48 <= setpoint_dBfs <= -20 for sample rates above 9.216 MSPS,
// each with the upper end 0 instead of -20 "depending on the setting of sdrplay_api_GainT.minGr" (NORMAL_MIN_GR gives -20; this driver always sets
// NORMAL_MIN_GR). The default set point is -60 (section 2.5.2, AGC control parameters).
//
// WHY IT MATTERS. A set point outside the range is a parameter set incorrectly: sdrplay_api_Update answers sdrplay_api_OutOfRange (section 3.17, "One or more
// parameters are set incorrectly"). The field's radio journal holds eight sessions (RSP1, RSP1A, RSP1B, RSP2, RSPdx, RSPduo; 0.99.116 to 0.99.120) where
// the person chose 10 MS/s and the next AGC switch-on was refused with "AGC change failed: sdrplay_api_OutOfRange"; the driver sent -60, and above 9.216
// MSPS the lowest set point the service takes is -48. Which rate the specification means (the ADC rate, fsHz, or the delivered rate) it does not say in
// words; at the rates this driver offers the two are the same above 8 MS/s (decimation 1), and below 8.064 MS/s every one of them is in the widest range.
//
// PURE: no vendor call, no state.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>

namespace cascade::source {

// The lowest set point (dBfs) the service takes at this ADC rate.
inline int sdrPlayAgcSetPointMin(double fsHz) {
    if (fsHz > 9216000.0) { return -48; }
    if (fsHz >= 8064000.0) { return -60; }
    return -72;
}

// The highest: -20 with the normal minimum gain reduction, 0 with the extended one.
inline int sdrPlayAgcSetPointMax(bool extendedMinGr) { return extendedMinGr ? 0 : -20; }

// `wanted` brought into the range the service takes at `fsHz`.
inline int sdrPlayAgcSetPointForRate(int wanted, double fsHz, bool extendedMinGr = false) {
    return std::clamp(wanted, sdrPlayAgcSetPointMin(fsHz), sdrPlayAgcSetPointMax(extendedMinGr));
}

}  // namespace cascade::source
