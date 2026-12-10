// plugin_pressure_text.hpp - THE WORDS OF THE "COMPUTER IS SHORT" OFFER, IN THE LANGUAGE IN FORCE (lane TB1, 0.99.120).
//
// Both windows draw the offer from the same engine fact (plugin_pressure.hpp: decodeOffer) and take every sentence from here, so the classic window and
// the new one say the same thing in the same words. Each sentence is a tr() key, machine-translated in the 33 catalogues (declared as such in the release
// notes). The engine's own English (offerTitle(), costWords(), ...) stays what the log and the tests read.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PLUGIN_PRESSURE_TEXT_HPP
#define CASCADE_CORE_PLUGIN_PRESSURE_TEXT_HPP

#include <string>

#include "core/plugin_pressure.hpp"

namespace cascade::core::pressure_text {

std::string title();        // "This computer is short of processor time."
std::string body();         // what it means; that nothing changes until a key is pressed; that a closed plugin is only stopped
std::string unusedHead();   // "Running, and nothing is using them"
std::string inUseHead();    // "In use"
std::string closeKey();     // "Close these"
std::string keepKey();      // "Keep everything running"
std::string settingLabel(); // "Do not offer to close plugins when the computer is short"
// "about 12 % of one processor", ... : what the plugin costs.
std::string cost(std::uint32_t cpuPermille);
// The line after a plugin's name: its cost, then (in use) "in use: <why>" or (a pin from an earlier run) "set to keep running".
std::string itemNote(const OfferItem& it);

}  // namespace cascade::core::pressure_text

#endif  // CASCADE_CORE_PLUGIN_PRESSURE_TEXT_HPP
