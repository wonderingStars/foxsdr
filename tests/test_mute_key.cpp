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

using cascade::gui::MuteHolders;
using cascade::gui::muteHolders;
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

    // A plugin is the cause: it is named as holding the sound (MU1: never "muted"), and the second line says what the press does, which is the user's own mute only.
    st = quiet();
    mutedBy(st, "APRS and POCSAG");
    check(st, "M", "Sound is held by APRS and POCSAG, which is not playing anything.\nPress for your own mute as well (M)");
    CHECK(!muteKeyOwn(st));  // the lamp is not lit for a plugin's hold (MU1), and the key's own state is not set
    st.flags |= FOXAPI_RX_MUTED;
    check(st, "M", "Sound is held by APRS and POCSAG, which is not playing anything.\nPress to take your own mute off (M)");
    CHECK(muteKeyOwn(st));

    // A data decoder holds the sound (MU2): it has no sound to play, so the hint says that, not "held"; a mix says both, own sound first.
    st = quiet();
    mutedBy(st, "ADS-B");
    {
        const MuteHolders data = muteHolders(st, std::string(), "adsb-decoder.dll\tADS-B");
        const std::string tip = muteKeyTip(st, "M", data);
        CHECK(tip == std::string("Sound is off while ADS-B is decoding; it has no sound to play.\nPress for your own mute as well (M)"));
        CHECK(tip.find("held") == std::string::npos);
    }

    // A plugin that plays its own sound holds nothing down: no cause to name.
    st = quiet();
    mutedBy(st, "Digital voice");
    st.audioFlags |= FOXAPI_AUDIO_PLUGIN_PLAYING | FOXAPI_AUDIO_PROGRAMME;   // the engine sets both when a plugin's sound plays (engine.cpp)
    check(st, "M", "Mute the sound (M)");

    // The patch page's sound plays in the receiver's place: also no cause (the rule the banner and the lamp use).
    st = quiet();
    mutedBy(st, "APRS and POCSAG");
    st.audioFlags |= FOXAPI_AUDIO_PROGRAMME;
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
