// See tuner_e4000.hpp for the source (Elonics "E4000 Datasheet 4v0").
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/tuner_e4000.hpp"

namespace cascade::source {

bool probeE4000(Rtl2832u& rtl) {
    // THE THROWAWAY ACCESS (section 1.2): a register-select with no value, so it changes nothing whether or not it is acknowledged.
    const std::uint8_t reg = kE4000IdReg;
    (void)rtl.i2cWrite(kE4000I2cAddr, &reg, 1);
    // The E4000 returns its bytes as the datasheet draws them: no bit reversal (the R82xx's is that chip's own).
    return rtl.i2cReadReg(kE4000I2cAddr, kE4000IdReg) == kE4000IdValue;
}

}  // namespace cascade::source
