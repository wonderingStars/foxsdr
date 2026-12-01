// The Elonics E4000 tuner: how the driver recognises one.
//
// WRITTEN FROM THE MAKER'S DATASHEET: Elonics Ltd, "E4000 Datasheet 4v0", document S-E4000-DS001, August 2010. No driver for this chip was read: the ones
// that exist for RTL-SDR dongles are GPL.
//
// UNVERIFIED ON REAL HARDWARE: proved against a fake that models the datasheet's registers (tests/rtlsdr_fake_tuners.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

#include "source/rtl2832u.hpp"

namespace cascade::source {

constexpr std::uint8_t kE4000I2cAddr = 0xc8;   // section 1.1, table 1, A1 = A0 = 0: 7-bit 0x64, written as 0xC8
constexpr std::uint8_t kE4000IdReg = 0x02;     // register map: "Master3, Elonics identifier"
constexpr std::uint8_t kE4000IdValue = 0x40;   // its default, 0100 0000

// Asks the chip at the E4000's address who it is. The datasheet (section 1.2) says the first access after power-on is not acknowledged and only configures
// the interface, so a throwaway one is made first: a register-select with no value. Nothing on any chip is written - one register number is sent and one
// byte read, the same exchange the R82xx is identified by. The caller has switched the I2C repeater on. False for no answer or another answer.
bool probeE4000(Rtl2832u& rtl);

}  // namespace cascade::source
