// dab_face_logic.hpp - THE LCD RADIO OF THE SIMPLE VIEW: what has no window in it (0.99.122, lane LR1; owner, 16 Dec 2026, about the DAB page: "you need to present it in a better way we dont
// need to see all the details we need a like a lcd radio screen witht eh artist and the song and the station").
//
// FOR THE RADIO INSTRUMENT KIND (CASCADE_INSTRUMENT_RADIO), not for one plugin: any digital radio that publishes it gets this page. It HIDES CONTROLS, NEVER RESULTS: every technical row stays on
// the Standard view's page. What stands on the glass comes from the instrument's text slots, the station keys from the plugin's own panel rows (a row that is a key for a ROW-ONLY command), the
// channel keys from its presets.
//
// Nothing here starts, stops or tunes anything, and nothing is sent anywhere. tests/test_slint_host_dab_face.cpp runs it without a window.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/plugin_ui_data.hpp"
#include "kit_logic.hpp"

namespace foxsdr::simpleview::dabface {

// The signal bars on the glass.
inline constexpr int kBars = 5;

// The plugin's RADIO instrument, or nullptr (then the page is the one every other plugin has).
const cascade::core::HostInstrument* radioOf(const std::vector<cascade::core::HostInstrument>& all, const std::string& plugin);

// Text a transmitter or a plugin sent, made safe to show: invalid UTF-8 becomes U+FFFD, control characters become spaces, the ends are trimmed.
std::string cleanText(const std::string& raw);

struct In {
    bool running = false;       // the plugin runs
    bool receiverOn = false;    // the receiver runs
    bool locked = false;
    bool hasSound = false;      // values[2]: the host is playing the plugin's own sound
    double snrDb = 0.0;         // values[1], meaningful while locked
    double levelDbfs = 0.0;     // values[3], 0 = not measured
    std::string station, label, labelRest, mode, ensemble, song, artist;   // the slots, raw: text 0, 1, 7, 2, 4, 5, 6
};
// `in` may be null (a stopped plugin has no instrument): every slot is then empty.
In inOf(const cascade::core::HostInstrument* in, bool running, bool receiverOn);

enum class State { Stopped, Searching, Waiting, Playing };

// The glass, top to bottom. `station` very large, `main` large (the song; with none, the station's text; else a plain sentence), `artist` a little smaller, `text` small (up to two lines).
struct Screen {
    State state = State::Stopped;
    std::string ensemble, mode;
    int bars = 0;                  // 0..kBars
    std::string station, main, artist, text;
    bool mainIsSong = false;
    std::string spoken;            // the whole glass as one sentence, for a screen reader
};
Screen screenOf(const In& in);

// A STATION KEY
struct Station {
    std::string name;
    std::uint32_t command = 0;     // the command its row presses
    bool on = false;               // the station that is playing
};
// The panel rows that are keys for a ROW-ONLY command the plugin registered, in their order; `playing` marks the key by name when no row is marked.
std::vector<Station> stationsOf(const std::vector<CascadePanelRow>& rows, const std::vector<cascade::core::HostCommand>& commands, const std::string& playing);
// Previous (-1) / next (+1): the index to press, round the list; with none playing the first or the last. -1: there is nothing else to press.
int stationStep(const std::vector<Station>& stations, int dir);
// The command of the station a key SHOWED, in the list as it is now (a plugin may bind its ids anew between drawing and pressing): 0 when the station has gone.
std::uint32_t commandFor(const std::vector<Station>& now, const Station& shown);

// A CHANNEL KEY (a preset of the plugin)
struct Channel {
    std::string label;             // the name on the key
    std::string full;              // the preset's whole label
    int preset = 0;                // into PluginRow::presets
    bool on = false;               // the receiver is on it
};
struct Channels {
    std::vector<Channel> shown;    // the ones with a name ("DAB 12B - BBC National DAB" says "BBC National DAB") and the one the receiver is on
    std::vector<Channel> more;     // behind "More"
};
Channels channelsOf(const std::vector<slintkit::Preset>& presets, double deviceCentreHz, double tunedHz);

// The station is received and chosen, and the host is not playing its sound: the moment "Set up what it needs" is of use (the publisher waits for it to last).
bool soundMissing(const In& in);

}  // namespace foxsdr::simpleview::dabface
