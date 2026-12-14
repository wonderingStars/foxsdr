// WHO HOLDS THE RECEIVER'S SOUND, BY KIND (lane MU2, 0.99.120): the reads every window and the Sinks rows share (gui/tuning_reads.hpp).
// A plugin with sound of its own (CASCADE_CAP_AUDIO_OUT: DAB, DRM) that holds the sound and plays none is "held"; a data decoder (ADS-B, AIS) has no sound
// to play, the engine silences the receiver on its preset, and that silence is how things are: its own sentence, the word OFF. The engine names the two kinds
// in fact.mute.ownSound and fact.mute.dataOnly (one "<module file><TAB><name>" a line); a reader without them calls every holder as lane MU1 did.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <cstdio>
#include <string>

#include "foxsdr_api.h"
#include "gui/tuning_reads.hpp"
#include "test_check.hpp"

namespace {

using cascade::gui::MuteHolders;

const char* const kHeldDab = "Sound is held by DAB Radio, which is not playing anything.";
const char* const kOffAdsb = "Sound is off while ADS-B Aircraft Decoder is decoding; it has no sound to play.";

// A state in which the named plugins hold the receiver's sound; `programme` = one of them is playing sound of its own.
FoxReceiverState holding(const char* names, bool programme = false) {
    FoxReceiverState st{};
    std::snprintf(st.audioMutedBy, sizeof(st.audioMutedBy), "%s", names);
    if (programme) { st.audioFlags |= FOXAPI_AUDIO_PROGRAMME; }
    return st;
}

}  // namespace

int main() {
    const std::string tab = "\t";

    // ---- nobody holds the sound: nothing is said, whatever the facts say ----
    {
        const FoxReceiverState st = holding("");
        const MuteHolders h = cascade::gui::muteHolders(st, "dab.dll" + tab + "DAB Radio", "adsb.dll" + tab + "ADS-B Aircraft Decoder");
        CHECK(h.ownSound.empty() && h.dataOnly.empty());
        CHECK(cascade::gui::pluginHoldNote(st, h).empty());
        CHECK(cascade::gui::pluginHeldByLine(h).empty() && cascade::gui::pluginTakeSilentLine(h).empty());
    }
    // ---- a plugin's own sound is playing: it is not a hold at all (the programme note says so), data decoder named or not ----
    {
        const FoxReceiverState st = holding("DAB Radio", true);
        const MuteHolders h = cascade::gui::muteHolders(st, "dab.dll" + tab + "DAB Radio", "");
        CHECK(h.ownSound.empty() && h.dataOnly.empty());
        CHECK(cascade::gui::pluginHoldNote(st, h).empty());
    }
    // ---- only holders with sound of their own: lane MU1's sentence and word, to the letter ----
    {
        const FoxReceiverState st = holding("DAB Radio");
        const MuteHolders h = cascade::gui::muteHolders(st, "dab.dll" + tab + "DAB Radio", "");
        CHECK(h.ownSound == "DAB Radio" && h.dataOnly.empty());
        CHECK(cascade::gui::pluginHoldNote(st, h) == kHeldDab);
        CHECK(cascade::gui::pluginHoldNote(st, h) == cascade::gui::pluginHoldNote(st));   // the one-argument form is the same sentence
        CHECK(cascade::gui::pluginHoldWord(h) == "HELD" && !cascade::gui::holdersAreDataOnly(h));
        CHECK(cascade::gui::pluginHeldByLine(h) == "Held by DAB Radio");
        CHECK(cascade::gui::pluginTakeSilentLine(h) == "Held by DAB Radio - this take is silent");
    }
    // ---- no facts at all (an engine that predates them): every holder is called as lane MU1 called it ----
    {
        const FoxReceiverState st = holding("DAB Radio and ADS-B Aircraft Decoder");
        const MuteHolders h = cascade::gui::muteHolders(st, "", "");
        CHECK(h.ownSound == "DAB Radio and ADS-B Aircraft Decoder" && h.dataOnly.empty());
        CHECK(cascade::gui::pluginHoldWord(h) == "HELD");
        CHECK(cascade::gui::pluginHoldNote(st, h) == "Sound is held by DAB Radio and ADS-B Aircraft Decoder, which is not playing anything.");
    }
    // ---- only data decoders: their own sentence, the word OFF ----
    {
        const FoxReceiverState st = holding("ADS-B Aircraft Decoder");
        const MuteHolders h = cascade::gui::muteHolders(st, "", "adsb.dll" + tab + "ADS-B Aircraft Decoder");
        CHECK(h.ownSound.empty() && h.dataOnly == "ADS-B Aircraft Decoder");
        CHECK(cascade::gui::holdersAreDataOnly(h));
        CHECK(cascade::gui::pluginHoldNote(st, h) == kOffAdsb);
        CHECK(cascade::gui::pluginHoldNote(st, h).find("held") == std::string::npos);   // a data decoder is never "held"
        CHECK(cascade::gui::pluginHoldWord(h) == "OFF");
        CHECK(cascade::gui::pluginHeldByLine(h) == kOffAdsb);
        CHECK(cascade::gui::pluginTakeSilentLine(h) == kOffAdsb);
        // two data decoders are named as the mute sentence names any two
        const FoxReceiverState two = holding("ADS-B Aircraft Decoder and AIS Ship Decoder");
        const MuteHolders h2 = cascade::gui::muteHolders(two, "", "adsb.dll" + tab + "ADS-B Aircraft Decoder\nais.dll" + tab + "AIS Ship Decoder");
        CHECK(h2.dataOnly == "ADS-B Aircraft Decoder and AIS Ship Decoder");
        CHECK(cascade::gui::pluginHoldNote(two, h2) == "Sound is off while ADS-B Aircraft Decoder and AIS Ship Decoder is decoding; it has no sound to play.");
    }
    // ---- one of each kind: each in its own sentence, the holder with sound of its own first; the word is HELD ----
    {
        const FoxReceiverState st = holding("ADS-B Aircraft Decoder and DAB Radio");   // (the engine's order; the sentences do not follow it)
        const MuteHolders h = cascade::gui::muteHolders(st, "dab.dll" + tab + "DAB Radio", "adsb.dll" + tab + "ADS-B Aircraft Decoder");
        CHECK(h.ownSound == "DAB Radio" && h.dataOnly == "ADS-B Aircraft Decoder");
        CHECK(cascade::gui::pluginHoldNote(st, h) == std::string(kHeldDab) + " " + kOffAdsb);
        CHECK(cascade::gui::pluginHoldWord(h) == "HELD" && !cascade::gui::holdersAreDataOnly(h));
        CHECK(cascade::gui::pluginHeldByLine(h) == std::string("Held by DAB Radio ") + kOffAdsb);
        CHECK(cascade::gui::pluginTakeSilentLine(h) == std::string("Held by DAB Radio - this take is silent ") + kOffAdsb);
    }
    // ---- the lamp is the user's mute whatever the holders are, and the meter still reads the real silence ----
    {
        FoxReceiverState st = holding("ADS-B Aircraft Decoder");
        CHECK(!cascade::gui::masterMuteLamp(st) && cascade::gui::audioHardMuted(st) && cascade::gui::pluginMuteDown(st));
        st.flags |= FOXAPI_RX_MUTED;
        CHECK(cascade::gui::masterMuteLamp(st) && cascade::gui::audioHardMuted(st));
    }
    // ---- a line with no name or no key is not a holder ----
    {
        const FoxReceiverState st = holding("ADS-B Aircraft Decoder");
        const MuteHolders h = cascade::gui::muteHolders(st, "", "garbage-without-a-tab\n" + tab + "no key\nadsb.dll" + tab);
        CHECK(h.dataOnly.empty() && h.ownSound == "ADS-B Aircraft Decoder");   // nothing readable: as before
    }
    return testSummary("test_mute_holders");
}
