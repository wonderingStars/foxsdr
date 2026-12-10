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

namespace cascade::gui {

// The key's own state: the user's mute, whatever else is holding the sound down.
inline bool muteKeyOwn(const FoxReceiverState& st) { return (st.flags & FOXAPI_RX_MUTED) != 0u; }

// A plugin is holding the sound down. One that plays sound of its own is named
// in audioMutedBy too, and is not a reason for silence.
inline bool muteKeyPluginCause(const FoxReceiverState& st) {
    return st.audioMutedBy[0] != '\0' && (st.audioFlags & FOXAPI_AUDIO_PLUGIN_PLAYING) == 0u;
}

// THE NOTE'S SECOND KEY (lane MU1, 0.99.120): beside "Stop plugin", a plugin that holds the receiver's sound can be left running and
// told to let the receiver play - the same stored switch as its page's "Mute audio while running" tick box, so nothing new is saved.
inline std::string letReceiverPlayLabel() { return cascade::i18n::tr("Let the receiver play"); }
inline std::string letReceiverPlayTip(const std::string& who) {
    return cascade::core::formatText(
        cascade::i18n::tr("Let the receiver's own sound play while %s runs. It keeps running; tick \"Mute audio while running\" on its page to turn this back on."),
        who.c_str());
}

// THE HINT. `key` is the saved binding of the mute action as the key table
// writes it ("M", "Ctrl+K"); "" or "None" when the action has no key.
inline std::string muteKeyTip(const FoxReceiverState& st, const std::string& key) {
    const bool own = muteKeyOwn(st);
    const std::string suffix = (key.empty() || key == "None") ? std::string() : " (" + key + ")";
    const bool transmitting =
        (st.flags & FOXAPI_RX_TX_KEYED) != 0u && (st.txFlags & FOXAPI_TX_MONITOR) == 0u;
    std::string cause;
    if (transmitting) {
        cause = cascade::i18n::tr("Muted while you transmit; this key does not undo that.");
    } else if (muteKeyPluginCause(st)) {
        // A PLUGIN THAT HOLDS THE SOUND IS NOT A MUTE (lane MU1): the lamp is dark for it, and the note that says so has the two keys that put it right.
        cause = cascade::core::formatText(
            cascade::i18n::tr("Sound is held by %s; this key does not undo that. The keys in the note do."), st.audioMutedBy);
    }
    if (cause.empty()) {
        return std::string(own ? cascade::i18n::tr("Unmute the sound") : cascade::i18n::tr("Mute the sound")) + suffix;
    }
    return cause + "\n" +
           (own ? cascade::i18n::tr("Press to take your own mute off")
                : cascade::i18n::tr("Press for your own mute as well")) +
           suffix;
}

}  // namespace cascade::gui
