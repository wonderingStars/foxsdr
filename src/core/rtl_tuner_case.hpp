// rtl_tuner_case.hpp - THE SENTENCES FOR AN RTL-SDR WHOSE TUNER THE BUILT-IN DRIVER DOES NOT DRIVE, and the tuner word its failure report carries.
//
// WHY (the 0.99.117 reports, 2026-12-01): 26 failure reports from 7 installs said only "no R820T or R828D tuner answered; this dongle's tuner is not one this
// driver supports yet". Nobody - not the person and not the owner - could tell which chip the dongle had, and nothing said what to do about it.
//
// WHAT CAN BE NAMED, AND WHY NOT MORE. A chip is named only where its I2C address and identity register come from the chip maker's own datasheet:
//   Elonics E4000   Elonics "E4000 Datasheet 4v0" (S-E4000-DS001, August 2010): section 1.1 table 1 (7-bit address 0x64 with A1 = A0 = 0, 0xC8 as the 8-bit
//                   write address), the register map (0x02 "Elonics identifier", default 0100 0000).
// The Fitipower FC0012 / FC0013 and the FCI FC2580 also ship on RTL-SDR dongles. No datasheet and no lawfully licensed reference giving their address and
// identity register was found (the references that exist are GPL or translations of GPL code, which this project does not read), so they are NOT probed and a
// dongle carrying one is reported as "not identified" rather than guessed at.
//
// THE SENTENCES go through tr() and are matched in English and in the language in force (the same rule as core/rtl_open_case.hpp), so a translated window
// still files the same tuner word and still takes the SoapySDR fallback.
//
// THE E4000 IS DRIVEN (source/tuner_e4000.hpp, from the maker's datasheet) BUT HAS NOT BEEN TRIED ON A REAL DONGLE. A person who reaches such a dongle
// through SoapySDR today - a SoapySDR row they picked, or saved SoapySDR settings - must not lose a working radio to it, so there the driver steps aside
// and says why; picking the dongle's "(native)" row uses FoxSDR's driver.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_RTL_TUNER_CASE_HPP
#define CASCADE_CORE_RTL_TUNER_CASE_HPP

#include <string>
#include <string_view>

#include "core/i18n.hpp"

namespace cascade::core::rtltuner {

enum class Case {
    NotIdentified,        // nothing this driver knows how to ask answered
    E4000LeftToFallback,  // an Elonics E4000 answered, and the caller has a SoapySDR route to it
};

inline constexpr const char kNotIdentifiedEnglish[] = FOX_TR_NOOP(
    "FoxSDR cannot tell which tuner chip this dongle has (it asked for an R820T, an R828D and an E4000), and this tuner is not one this driver supports yet. "
    "To use the dongle now, run rtl_tcp (it comes with radioconda), then pick \"rtl_tcp server (network)\" in the Source list and press Open.");
inline constexpr const char kE4000LeftToFallbackEnglish[] = FOX_TR_NOOP(
    "This dongle's tuner is an Elonics E4000. FoxSDR's own E4000 support has not been tried on a real dongle yet, so your SoapySDR driver is used for it. "
    "If SoapySDR cannot open it either, pick the dongle's \"(native)\" row in the Source list to try FoxSDR's driver.");

inline const char* english(Case c) {
    switch (c) {
        case Case::E4000LeftToFallback: return kE4000LeftToFallbackEnglish;
        case Case::NotIdentified: break;
    }
    return kNotIdentifiedEnglish;
}

inline std::string sentence(Case c) { return cascade::i18n::tr(english(c)); }

// Whether `error` says case `c` - the sentence in English or in the language in force, anywhere inside `error` (the engine wraps the open's sentence).
inline bool says(std::string_view error, Case c) {
    const char* en = english(c);
    if (error.find(en) != std::string_view::npos) { return true; }
    const std::string local = cascade::i18n::tr(en);
    return !local.empty() && error.find(local) != std::string_view::npos;
}

inline bool saysAny(std::string_view error) { return says(error, Case::NotIdentified) || says(error, Case::E4000LeftToFallback); }

// THE ONE NEW FACT A RADIO FAILURE REPORT CARRIES (body.tuner), from the fixed vocabulary "E4000" / "unidentified"; nullptr for every failure that is not one of
// these, and the report then has no such field. Read off the driver's own sentence, so every route that files the failure (a pick, a patch radio, a saved radio
// at start-up, a fallback to SoapySDR) says the same thing without carrying anything beside the sentence.
inline const char* reportWord(std::string_view error) {
    if (says(error, Case::E4000LeftToFallback)) { return "E4000"; }
    if (says(error, Case::NotIdentified)) { return "unidentified"; }
    return nullptr;
}

}  // namespace cascade::core::rtltuner

#endif  // CASCADE_CORE_RTL_TUNER_CASE_HPP
