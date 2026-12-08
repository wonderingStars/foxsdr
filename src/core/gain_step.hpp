// gain_step.hpp - WHAT A GAIN CONTROL SENDS (lane HF1, 0.99.119). A slider is a fraction of a track, a radio's gain is a step it declares (GainInfo::stepDb): both
// windows put the value on that step before it leaves them, however it was moved (pointer, drag, wheel, arrow keys). A Hermes-Lite 2 declares whole decibels, and
// 0.54 of -12..+48 is 20.4: sent as it was, the source refused it and the control looked stuck.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cmath>

namespace cascade::core {

// `db` on the grid lo + n * step, inside [lo, hi]; the two ends are always reachable. No step declared (step <= 0), no range, or not a number: `db` as it is.
inline double snapGainDb(double db, double lo, double hi, double step) {
    if (!std::isfinite(db) || !(step > 0.0) || !(hi > lo)) { return db; }
    if (db >= hi) { return hi; }
    if (db <= lo) { return lo; }
    return std::clamp(lo + std::round((db - lo) / step) * step, lo, hi);
}

// How far along a 0..1 track one wheel notch or arrow key moves a gain slider: 5 % of the range, or one whole step where a step is coarser than that (otherwise the
// notch would land back on the value it left, and the key would do nothing).
inline float gainWheelStep(double lo, double hi, double step) {
    constexpr double kNotch = 0.05;
    if (!(step > 0.0) || !(hi > lo)) { return static_cast<float>(kNotch); }
    return static_cast<float>(std::min(1.0, std::max(kNotch, step / (hi - lo))));
}

}  // namespace cascade::core
