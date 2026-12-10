/*
 * THE MUTE LAMP IS A KEY, AND IT SAYS WHAT IT CAN AND CANNOT DO (lane FS2).
 *
 * A press of the lamp is exactly key M: it puts the user's own mute on or takes
 * it off. The lamp is also lit by a plugin that takes the sound and, in the
 * volume meter's sense, silence also comes from a keyed transmitter - and the
 * press undoes neither. gui/mute_key.hpp holds the one rule both windows draw
 * their hint from; this holds that rule against the engine's state.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cstdio>
#include <cstring>
#include <string>

#include "core/i18n.hpp"
#include "gui/mute_key.hpp"
#include "test_check.hpp"

using cascade::gui::letReceiverPlayLabel;
using cascade::gui::letReceiverPlayTip;
using cascade::gui::muteKeyOwn;
using cascade::gui::muteKeyTip;

namespace {

FoxReceiverState quiet() {
    FoxReceiverState st;
    std::memset(&st, 0, sizeof(st));
    return st;
}

void mutedBy(FoxReceiverState& st, const char* who) {
    std::snprintf(st.audioMutedBy, sizeof(st.audioMutedBy), "%s", who);
}

void check(const FoxReceiverState& st, const std::string& key, const std::string& want) {
    const std::string got = muteKeyTip(st, key);
    if (got != want) { std::printf("  want \"%s\"\n  got  \"%s\"\n", want.c_str(), got.c_str()); }
    CHECK(got == want);
}

}  // namespace

int main() {
    cascade::i18n::setLanguage("en");

    // Nothing muting: the hint names the action and the key that does the same.
    FoxReceiverState st = quiet();
    check(st, "M", "Mute the sound (M)");
    CHECK(!muteKeyOwn(st));
    // The user's own mute: the same key takes it off.
    st.flags |= FOXAPI_RX_MUTED;
    check(st, "M", "Unmute the sound (M)");
    CHECK(muteKeyOwn(st));
    // The key is the one saved, and none is named when the action has none.
    check(st, "Ctrl+K", "Unmute the sound (Ctrl+K)");
    check(st, "", "Unmute the sound");
    check(st, "None", "Unmute the sound");

    // A plugin is the cause: it is named, and the hint says the press does not undo it.
    st = quiet();
    mutedBy(st, "APRS and POCSAG");
    check(st, "M", "Sound is held by APRS and POCSAG; this key does not undo that. The keys in the note do.\nPress for your own mute as well (M)");
    CHECK(!muteKeyOwn(st));  // the lamp is dark for a plugin's hold (lane MU1: it is not a mute), and the key's own state is not set
    st.flags |= FOXAPI_RX_MUTED;
    check(st, "M", "Sound is held by APRS and POCSAG; this key does not undo that. The keys in the note do.\nPress to take your own mute off (M)");
    CHECK(muteKeyOwn(st));

    // THE NOTE'S SECOND KEY (lane MU1): its label and the sentence that says what it does, naming the plugins and the tick box that undoes it.
    CHECK(letReceiverPlayLabel() == "Let the receiver play");
    CHECK(letReceiverPlayTip("APRS and POCSAG") ==
          "Let the receiver's own sound play while APRS and POCSAG runs. It keeps running; tick \"Mute audio while running\" on its page to turn this back on.");

    // A plugin that plays its own sound holds nothing down: no cause to name.
    st = quiet();
    mutedBy(st, "Digital voice");
    st.audioFlags |= FOXAPI_AUDIO_PLUGIN_PLAYING;
    check(st, "M", "Mute the sound (M)");

    // The transmitter is the cause, and it is said first.
    st = quiet();
    st.flags |= FOXAPI_RX_TX_KEYED;
    check(st, "M", "Muted while you transmit; this key does not undo that.\nPress for your own mute as well (M)");
    mutedBy(st, "APRS");
    check(st, "M", "Muted while you transmit; this key does not undo that.\nPress for your own mute as well (M)");
    // Monitoring while transmitting: the transmitter mutes nothing.
    st = quiet();
    st.flags |= FOXAPI_RX_TX_KEYED;
    st.txFlags |= FOXAPI_TX_MONITOR;
    check(st, "M", "Mute the sound (M)");

    return testSummary("test_mute_key");
}
