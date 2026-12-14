// tuning_reads.hpp - the pure parts of what the tuning surface reads from the
// engine's table (window port, group 6, docs/engine-stage4.md 6.5; API 0.3 section
// 8.5): the top bar, the frequency readout, the keys and the centre panels. No
// ImGui, no engine object: arithmetic over rows and numbers, so a test can hold
// each rule against the table it restates.
//
//   - the lamps: when the MUTE lamp is lit, and what the volume meter treats as
//     muted (the pipeline's own audioMuted), from the state's flags,
//     audioMutedBy and audioFlags; and the sentence that takes the mute's place
//     while a plugin's own sound is playing. EVERY SCREEN READS THESE.
//   - the bookmark rows as the window keeps them (BOOKMARKS' entries: the markers' and, since
//     group 7, the Bookmarks section's) and the
//     binary search for the ones in view - core::FreqManager::range's rule
//   - what a typed frequency has to be before the table will take it
//
// What the surface sends is the engine's own limits applied for the frame (the VFO
// reach, the bandwidth bounds): those are the engine's functions, called as the
// engine calls them (core/soundcard_panel.hpp, core/receiver_tables.hpp), not
// restated here.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/i18n.hpp"
#include "core/tune_control.hpp"   // joinMuteNames
#include "core/utf8_text.hpp"
#include "foxsdr_api.h"

namespace cascade::gui {

// A PLUGIN IS MUTING THE SOUND: one suppresses the receiver's audio (audioMutedBy
// names it) AND no programme sound is playing in its place. Pipeline::pluginAudioMuted
// is the same two facts. audioMutedBy ALONE IS NOT A MUTE: a decoder with a preset
// and its own decoded speech (CASCADE_CAP_AUDIO_OUT) is named there while its speech
// is playing and being recorded, and until 0.99.119 every window called that muted.
inline bool pluginMuteDown(const FoxReceiverState& st) {
    return st.audioMutedBy[0] != '\0' && (st.audioFlags & FOXAPI_AUDIO_PROGRAMME) == 0u;
}

// ...and the other half: the receiver is suppressed and a plugin's, or the patch's,
// sound is what is playing.
inline bool programmeOverMute(const FoxReceiverState& st) {
    return st.audioMutedBy[0] != '\0' && (st.audioFlags & FOXAPI_AUDIO_PROGRAMME) != 0u;
}

// What the notes say then, in the mute note's place; "" otherwise. It names who is
// HEARD, which need not be who suppresses. With no plugin named as holding the
// speakers it is the patch's sound when the patch runs.
inline std::string programmeNote(const FoxReceiverState& st) {
    if (!programmeOverMute(st)) { return {}; }
    const char* who = st.audioPlayingPlugin;
    if (who[0] == '\0') {
        if ((st.flags & FOXAPI_RX_PATCH_RUNNING) != 0u) { return cascade::i18n::tr("Playing sound from the patch"); }
        who = st.audioMutedBy;
    }
    return cascade::core::formatText(cascade::i18n::tr("Playing sound from %s"), who);
}

// WHAT A PLUGIN HOLDING THE SOUND IS CALLED (lane MU1, 0.99.120). pluginMuteDown above is "a plugin has the receiver's sound and plays none". The
// windows used to call that "muted", and a plugin's hold is not a mute the Mute key can undo: the owner's DAB radio, starved of the stream, held the
// sound and played nothing, and the window said "Sound muted by DAB / DAB+ Radio" over a lamp that M could not put out (9 Dec 2026, "dab radio say muted and
// i can t unmute ti"). So the plugin's hold has its own sentence, its own word and its own lamp-free place on screen, with the "Stop plugin" key beside
// it; "muted" is the USER's mute and nothing else.
//
// The sentence, whole: the plugin (or "A and B") has the sound, and nothing is coming out of it. "" when no plugin holds the sound with nothing
// playing. (No "yet": a decoder that is waiting may never get its signal.)
inline std::string pluginHoldNote(const FoxReceiverState& st) {
    if (!pluginMuteDown(st)) { return {}; }
    return cascade::core::formatText(cascade::i18n::tr("Sound is held by %s, which is not playing anything."), st.audioMutedBy);
}

// THE MUTE LAMP on the deck: the USER's own mute (FOXAPI_RX_MUTED), and only that. Until 0.99.120 a plugin holding the sound lit it too ("a lamp that
// only knew about plugins would sit dark over silent speakers"), which left a lit lamp the Mute key could not put out. The speakers' silence is said where
// it is explained: the note beside the status bar's "Stop plugin" key (pluginHoldNote), the Sinks row's HELD, and the volume meter, which still reads
// what the speakers get (audioHardMuted).
inline bool masterMuteLamp(const FoxReceiverState& st) {
    return (st.flags & FOXAPI_RX_MUTED) != 0u;
}

// WHAT THE VOLUME METER TAKES AS SILENCED: the pipeline's hard mute (Pipeline::audioMuted = the user's mute or a plugin that holds the sound and plays
// none) and a third cause - a keyed transmitter that is not monitored (the receiver on the frequency it is transmitting on is a howl). The meter reads
// what the speakers get, whoever silenced them; the LAMP reads only the user's own key. tests/test_programme_audio_app.cpp holds this equal to
// Pipeline::audioMuted with a real module, in all four combinations of "a plugin suppresses the receiver" and "a programme is playing".
inline bool audioHardMuted(const FoxReceiverState& st) {
    return masterMuteLamp(st) || pluginMuteDown(st) ||
           ((st.flags & FOXAPI_RX_TX_KEYED) != 0u && (st.txFlags & FOXAPI_TX_MONITOR) == 0u);
}

// WHICH DECODERS ARE BEING DENIED PART OF THE STREAM (lane MU1; core/iq_loss_watch.hpp): fact.plugin.starved is one decoder a line,
// "<module file>\t<name>", for every running I/Q decoder that was not handed more than 2 % of the last ten seconds of the radio's stream - the DSP thread
// was behind, so the runner kept the radio's own samples and withheld the decoder's. A decoder starved of a fifth of the stream (the owner's DAB radio)
// decodes nothing, and until 0.99.120 only the log said why.
struct StarvedDecoder {
    std::string key;    // the module file: what a Stop key acts on
    std::string name;   // what the user calls it
};
inline std::vector<StarvedDecoder> parseStarvedFact(const std::string& text) {
    std::vector<StarvedDecoder> out;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) { end = text.size(); }
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0 || tab + 1 >= line.size()) { continue; }
        out.push_back({line.substr(0, tab), line.substr(tab + 1)});
    }
    return out;
}
// The notice: who missed part of the signal, and what that means for them. "" when nobody did. (Agreement-free: "missed" does for one decoder or two.)
inline std::string starvedNote(const std::vector<StarvedDecoder>& starved) {
    if (starved.empty()) { return {}; }
    std::vector<std::string> names;
    for (const StarvedDecoder& d : starved) { names.push_back(d.name); }
    return cascade::core::formatText(cascade::i18n::tr("%s missed part of the signal: this computer is not keeping up, so it may decode nothing."),
                                     cascade::gui::joinMuteNames(names).c_str());
}
// WHO HOLDS THE SOUND, BY KIND (lane MU2, 0.99.120). A plugin that declares CASCADE_CAP_AUDIO_OUT has sound of its own to play (DAB, DRM, HD Radio), and when it
// holds the receiver's sound and plays none, that is a state to put right: "held". A data decoder (ADS-B, AIS, POCSAG) has no sound at all; the engine silences the
// receiver whenever the radio is on its preset, and for it silence is how things are, not a fault. The engine says which is which in two facts, one holder a line,
// "<module file><TAB><name>" (the same lines as fact.plugin.starved): fact.mute.ownSound and fact.mute.dataOnly. They are additive: fact.mute.subject and the
// state's audioMutedBy mean what they always did, and a reader that has neither fact (an older engine) treats every holder as having sound of its own, as before.
struct MuteHolders {
    std::string ownSound;   // the holders with sound of their own, named as joinMuteNames does ("A and B"); "" none
    std::string dataOnly;   // the data-only holders, likewise
};
inline MuteHolders muteHolders(const FoxReceiverState& st, const std::string& ownSoundFact, const std::string& dataOnlyFact) {
    MuteHolders h;
    if (!pluginMuteDown(st)) { return h; }
    const auto names = [](const std::string& text) {
        std::vector<std::string> out;
        for (const StarvedDecoder& d : parseStarvedFact(text)) { out.push_back(d.name); }
        return out;
    };
    const std::vector<std::string> data = names(dataOnlyFact);
    if (data.empty()) {   // nobody is named as data-only (or the engine does not say): the state's own sentence, as lane MU1 made it
        h.ownSound = st.audioMutedBy;
        return h;
    }
    const std::vector<std::string> own = names(ownSoundFact);
    h.dataOnly = cascade::gui::joinMuteNames(data);
    if (!own.empty()) { h.ownSound = cascade::gui::joinMuteNames(own); }
    return h;
}
// The sentence(s): each kind in its own, own-sound first. "" when nobody holds the sound. With one kind present the text is exactly that kind's sentence.
inline std::string pluginHoldNote(const FoxReceiverState& st, const MuteHolders& h) {
    if (!pluginMuteDown(st)) { return {}; }
    std::string text;
    if (!h.ownSound.empty()) {
        text = cascade::core::formatText(cascade::i18n::tr("Sound is held by %s, which is not playing anything."), h.ownSound.c_str());
    }
    if (!h.dataOnly.empty()) {
        text += (text.empty() ? "" : " ") +
                cascade::core::formatText(cascade::i18n::tr("Sound is off while %s is decoding; it has no sound to play."), h.dataOnly.c_str());
    }
    return text;
}
// The Sinks row's line and the recorder's warning, which name the holders where the way out is: "Held by A" (and "Held by A - this take is silent") for holders with
// sound of their own, exactly as lane MU1 made them; for a data decoder the same sentence the status note carries, because "held" is the one thing it is not.
inline std::string pluginHeldByLine(const MuteHolders& h) {
    std::string text;
    if (!h.ownSound.empty()) { text = cascade::core::formatText(cascade::i18n::tr("Held by %s"), h.ownSound.c_str()); }
    if (!h.dataOnly.empty()) {
        text += (text.empty() ? "" : " ") +
                cascade::core::formatText(cascade::i18n::tr("Sound is off while %s is decoding; it has no sound to play."), h.dataOnly.c_str());
    }
    return text;
}
inline std::string pluginTakeSilentLine(const MuteHolders& h) {
    std::string text;
    if (!h.ownSound.empty()) { text = cascade::core::formatText(cascade::i18n::tr("Held by %s - this take is silent"), h.ownSound.c_str()); }
    if (!h.dataOnly.empty()) {
        text += (text.empty() ? "" : " ") +
                cascade::core::formatText(cascade::i18n::tr("Sound is off while %s is decoding; it has no sound to play."), h.dataOnly.c_str());
    }
    return text;
}
// The short word on the SINK card and the Sinks chip while a plugin holds the sound: HELD when any holder has sound of its own (something is to be put right),
// OFF when every holder is a data decoder (nothing is). The existing key "OFF" is used: no new word.
inline bool holdersAreDataOnly(const MuteHolders& h) { return h.ownSound.empty() && !h.dataOnly.empty(); }
inline std::string pluginHoldWord(const MuteHolders& h) {
    return holdersAreDataOnly(h) ? cascade::i18n::tr("OFF") : cascade::i18n::tr("HELD");
}

// The keys a Stop key acts on, one per line, as FOXAPP_OP_DECODER_STOP_LIST takes them.
inline std::string starvedKeys(const std::vector<StarvedDecoder>& starved) {
    std::string keys;
    for (const StarvedDecoder& d : starved) { keys += (keys.empty() ? "" : "\n") + d.key; }
    return keys;
}

// THE MOST A TYPED FREQUENCY MAY BE, and the least it may not be: FOXAPI_OP_SET_FREQUENCY
// is refused outside (0, 6 GHz] (ApiHostImpl::validate, OUT_OF_RANGE). The readout checks
// the same range before it sends, and says so; tests/test_tuning_surface.cpp holds this
// against what the table answers at the edges.
inline constexpr double kTunableMaxHz = 6.0e9;
inline bool typedFrequencyTunable(double hz) { return hz > 0.0 && hz <= kTunableMaxHz; }  // NaN: no

// THE DECODERS THE WATERFALL'S CAPTION NAMES: how many DECODERS entries are FED (a
// decoder is fed only with the receiver running, so a stopped receiver counts none), and
// the first of them. "ADS-B - DECODING" for one, "ADS-B +1 - DECODING" for two.
struct FedDecoders {
    int count = 0;
    std::string first;
    void clear() {
        count = 0;
        first.clear();
    }
    // One DECODERS entry, as read: its item flags and its name.
    void add(std::uint32_t itemFlags, const char* name) {
        if ((itemFlags & FOXAPI_ITEM_FED) == 0u) { return; }
        if (count == 0) { first = name; }
        ++count;
    }
};

// One bookmark as the window keeps it: BOOKMARKS' entry, copied when the store's version moves
// (fact.bookmarks.version). The spectrum's markers read where, whether starred and the name
// (cut by the table at the list item's 95 bytes); since window port group 7 the Bookmarks
// section reads the rest from the same copy - the id its commands name, the group (the item's
// detail, cut at 159 bytes), the mode code and the bandwidth - so there is ONE copy of a list
// that can hold tens of thousands, made once per change of the store.
struct BookmarkRow {
    double hz = 0.0;
    bool favourite = false;
    std::string name;
    std::uint64_t id = 0;
    std::string group;
    std::uint32_t mode = 0;  // FOXAPI_DEMOD_*; 0 for a mode no code names
    double bandwidthHz = 0.0;
    bool ticked = false;     // FOXAPI_ITEM_TICKED (stub campaign B6): the scanner's list mode scans it, the Airband monitor plays it (AM or NFM)
    double heardS = 0.0;     // BOOKMARKS value[3] (stub campaign B6/B7): seconds the Airband monitor has heard this row talking, as last written to the list
};
using MarkerRow = BookmarkRow;  // (the markers' name for it, group 6)

// The rows [first, last) with loHz <= hz <= hiHz, of rows sorted by hz ascending (the order
// BOOKMARKS is in, and the model's): core::FreqManager::range's rule - lower_bound on
// "hz < lo", upper_bound on "hi < hz" - so a list of 33 000 costs what the dozen in view cost.
inline std::pair<std::size_t, std::size_t> markerRange(const std::vector<BookmarkRow>& rows, double loHz,
                                                       double hiHz) {
    const auto lo = std::lower_bound(rows.begin(), rows.end(), loHz,
                                     [](const BookmarkRow& x, double f) { return x.hz < f; });
    const auto hi = std::upper_bound(lo, rows.end(), hiHz,
                                     [](double f, const BookmarkRow& x) { return f < x.hz; });
    return {static_cast<std::size_t>(lo - rows.begin()), static_cast<std::size_t>(hi - rows.begin())};
}

}  // namespace cascade::gui
