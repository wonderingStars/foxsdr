// mute_key.hpp - the words of the MUTE lamp's key (lane FS2). Both windows draw
// the lamp as a key that does what key M does: it puts the user's own mute
// (FOXAPI_RX_MUTED) on or takes it off. The sound can also be down for a reason
// the key does not touch - a plugin that takes it, or a keyed transmitter that
// is not monitored - and the hint says so rather than leaving a press that
// changes nothing anyone can hear.
//
// No ImGui and no engine object: the state in, the sentence out
// (tests/test_mute_key.cpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "foxsdr_api.h"
#include "gui/tuning_reads.hpp"   // pluginMuteDown: the one rule for "a plugin is muting the sound" (0.99.119, lane X2)

namespace cascade::gui {

// The key's own state: the user's mute, whatever else is holding the sound down.
inline bool muteKeyOwn(const FoxReceiverState& st) { return (st.flags & FOXAPI_RX_MUTED) != 0u; }

// A plugin is holding the sound down. One that plays sound of its own (or the
// patch page's sound) is named in audioMutedBy too, and is not a reason for
// silence. This is the same rule the banner, the deck lamp and the volume meter
// use (pluginMuteDown reads FOXAPI_AUDIO_PROGRAMME), so the hint cannot
// disagree with them.
inline bool muteKeyPluginCause(const FoxReceiverState& st) {
    return pluginMuteDown(st);
}

// THE HINT. `key` is the saved binding of the mute action as the key table
// writes it ("M", "Ctrl+K"); "" or "None" when the action has no key.
inline std::string muteKeyTip(const FoxReceiverState& st, const std::string& key, const MuteHolders& holders) {
    const bool own = muteKeyOwn(st);
    const std::string suffix = (key.empty() || key == "None") ? std::string() : " (" + key + ")";
    const bool transmitting =
        (st.flags & FOXAPI_RX_TX_KEYED) != 0u && (st.txFlags & FOXAPI_TX_MONITOR) == 0u;
    std::string cause;
    if (transmitting) {
        cause = cascade::i18n::tr("Muted while you transmit; this key does not undo that.");
    } else if (muteKeyPluginCause(st)) {
        // (0.99.120, lane MU1: a plugin's hold is "held", never "muted" - the sentence is the one the status bar and the Sinks row use)
        cause = pluginHoldNote(st, holders);   // (0.99.120, lane MU2: a data decoder says "Sound is off while X is decoding", not "held")
    }
    if (cause.empty()) {
        return std::string(own ? cascade::i18n::tr("Unmute the sound") : cascade::i18n::tr("Mute the sound")) + suffix;
    }
    return cause + "\n" +
           (own ? cascade::i18n::tr("Press to take your own mute off")
                : cascade::i18n::tr("Press for your own mute as well")) +
           suffix;
}

// Without the two facts that say which holders are data decoders (an older engine, the tests of the words): every holder has sound of its own, as before MU2.
inline std::string muteKeyTip(const FoxReceiverState& st, const std::string& key) {
    return muteKeyTip(st, key, muteHolders(st, std::string(), std::string()));
}

}  // namespace cascade::gui
