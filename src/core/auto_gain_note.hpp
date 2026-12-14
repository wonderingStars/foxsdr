// auto_gain_note.hpp - WHAT THE PROGRAM SAYS WHEN A RADIO WILL NOT PUT BACK THE AUTOMATIC GAIN THE USER LEFT ON (lane KM1, 0.99.121; ledger row 58).
//
// Until now this was one line in the log ("auto gain remembered on but the radio refused it") and the box came up unticked with no reason on the screen: the person had left
// automatic gain on, the radio opened on manual gain, and nothing said so. Two cases are told apart because the remedy differs:
//   * the radio has no automatic gain at all (an RTL-SDR with an E4000 tuner is one: FoxSDR keeps it on manual gain) - nothing to do;
//   * the radio has it and turned the request down - it may work on the next open.
// Both say what the program did instead: the gain stays on manual. The sentence is added to the source line of the radio (the line the Source section already shows in both
// windows, next to the rate and tuning notices). It is never sent anywhere.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

#include "core/i18n.hpp"

namespace cascade::core::autogainnote {

inline std::string sentence(bool radioHasAutoGain) {
    return radioHasAutoGain ? i18n::tr("The radio did not accept automatic gain, so it stays on manual gain.")
                            : i18n::tr("This radio has no automatic gain, so it stays on manual gain.");
}

// The source line with the sentence added after whatever notice it already carries (a rate that was coerced, say), once.
inline std::string addedTo(const std::string& existing, const std::string& sentenceText) {
    if (sentenceText.empty() || existing.find(sentenceText) != std::string::npos) { return existing; }
    return existing.empty() ? sentenceText : existing + " " + sentenceText;
}

}  // namespace cascade::core::autogainnote
