// hpsdr_words.hpp - THE SENTENCES AN HPSDR PROTOCOL 1 RADIO'S FAILURES ARE TOLD IN (lane HL1, 0.99.119). The source writes them in English (what the log, the health
// count and a radio report carry); the windows say the same sentence in the person's language (core/plain_error.cpp matches the English and fills the translation).
// So each one is ONE format, kept here and nowhere else. %s and %d are the only gaps, and a translation keeps them in the same order (tests/test_i18n.cpp).
//
// WHY THE FIRST ONE NAMES ANOTHER PROGRAM. A Hermes-Lite 2 that is streaming to one program answers a second program's request to the STREAM's address, so the
// second hears nothing at all (its gateware, softerhardware/Hermes-Lite2 commit 10da726e, rtl/ethernet/network.v; facts only). "No radio answered" is therefore what
// a person with Thetis open sees. UNPROVED on a real radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/i18n.hpp"

namespace cascade::core::hpsdrwords {

// An empty address and nothing answered.
inline constexpr const char* kNoAnswerSearch = FOX_TR_NOOP(
    "no HPSDR radio answered on this network. A Hermes-Lite 2 that another program is using (Thetis or SparkSDR, for example) does not answer: close that program. "
    "Otherwise check that the radio is switched on and on the same network. Then try again, or type its address");
// A typed (or saved) address and nothing answered. %s = the address.
inline constexpr const char* kNoAnswerAt = FOX_TR_NOOP(
    "no HPSDR radio answered at %s. A Hermes-Lite 2 that another program is using (Thetis or SparkSDR, for example) does not answer: close that program. "
    "Otherwise check the address and that the radio is switched on. Then try again");
// The radio's own reply says it is sending to somebody. %s = what it is, %s = its address.
inline constexpr const char* kInUse = FOX_TR_NOOP(
    "%s at %s is being used by another program on this network (Thetis or SparkSDR, for example). Close that program, then press the key again");
// More than one answered an empty address. %d = how many, %s = the list.
inline constexpr const char* kSeveral = FOX_TR_NOOP("%d HPSDR radios answered: %s. Type the address of the one you want");
// It answered, was started, and no data ever came. %s = what it is, %s = its address, %d = seconds.
inline constexpr const char* kNoData = FOX_TR_NOOP(
    "%s at %s answered, but no signal data arrived within %d seconds. A firewall or security program on this computer may be blocking the data, "
    "or another program may have started using the radio. Check both, then choose the radio again");
// It was sending and stopped. %s, %s, %d as above.
inline constexpr const char* kStopped = FOX_TR_NOOP(
    "%s at %s stopped sending: no signal data for %d seconds. Check that it is still switched on and on the network, and that no other program took it over, "
    "then choose the radio again");
// Asked for as a Hermes-Lite 2 (the found-radios list does that for board 6), and the radio's reply says otherwise: which board it said, and what to type. A radio
// built after the Hermes-Lite 2 (the SQUARE SDR is one) answers as board 6; one that answers differently still opens as a plain openHPSDR radio.
inline constexpr const char* kTooShort = FOX_TR_NOOP("the radio says it is a Hermes-Lite 2 (board id 6), but its reply is too short to carry what a Hermes-Lite 2 sends. To open it as a plain openHPSDR radio, type profile=generic after its address");
inline constexpr const char* kNotHl2 = FOX_TR_NOOP("the radio that answered is not a Hermes-Lite 2: it says it is %s. To open it as that, type profile=generic after its address");
// An open the person cancelled.
inline constexpr const char* kCancelled = FOX_TR_NOOP("the open was cancelled");
// Who did not open, when only the kind is known (the address box was empty or held an address, so there is no radio's name to say).
inline constexpr const char* kTheRadio = FOX_TR_NOOP("The HPSDR radio");

// (lane HF1) A SETTING THE SOURCE REFUSED, shown under the Source section while the radio keeps running. The English is what it always was.
inline constexpr const char* kLnaRange = FOX_TR_NOOP("the LNA gain takes whole decibels, -12 to +48");
inline constexpr const char* kAttenRange = FOX_TR_NOOP("the attenuator takes whole decibels, 0 to 31");
inline constexpr const char* kNoGainControl = FOX_TR_NOOP("this radio has no gain control");
inline constexpr const char* kOnlyLna = FOX_TR_NOOP("this radio has one gain, \"LNA gain\"");
inline constexpr const char* kOnlyAtten = FOX_TR_NOOP("this radio has one gain, \"Attenuator\"");
inline constexpr const char* kTunesRedPitaya = FOX_TR_NOOP("the Red Pitaya receiver tunes 0 to 61.44 MHz");
inline constexpr const char* kTunesHl2 = FOX_TR_NOOP("the Hermes-Lite 2 receiver tunes 0 to 38.4 MHz");
inline constexpr const char* kTunesAtMost = FOX_TR_NOOP("the frequency field is 32 bits: 4.29 GHz at most");
inline constexpr const char* kRatesRedPitaya = FOX_TR_NOOP("this radio takes 48000, 96000 or 192000 samples per second");
inline constexpr const char* kRatesHpsdr = FOX_TR_NOOP("an HPSDR radio takes 48000, 96000, 192000 or 384000 samples per second");
inline constexpr const char* kNotSentLna = FOX_TR_NOOP("could not send the new LNA gain to the radio");
inline constexpr const char* kNotSentAtten = FOX_TR_NOOP("could not send the new attenuation to the radio");
inline constexpr const char* kNotSentRate = FOX_TR_NOOP("could not send the new rate to the radio");
inline constexpr const char* kNotSentFrequency = FOX_TR_NOOP("could not send the new frequency to the radio");

}  // namespace cascade::core::hpsdrwords
