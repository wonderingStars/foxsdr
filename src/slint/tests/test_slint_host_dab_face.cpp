// The LCD radio's rules (0.99.122, lane LR1; ../dab_face_logic.hpp): what stands on the glass in each state, the station keys from the plugin's rows, the channel keys from its presets.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"

#include "dab_face_logic.hpp"

#include <cstdio>
#include <cstring>

using namespace foxsdr::simpleview::dabface;
using cascade::core::HostCommand;
using cascade::core::HostInstrument;

namespace {

HostInstrument radio(const char* plugin) {
    HostInstrument h;
    h.plugin = plugin;
    h.kind = CASCADE_INSTRUMENT_RADIO;
    h.have = true;
    h.state.flags = CASCADE_INSTRUMENT_FLAG_LOCK;
    return h;
}
void set(HostInstrument& h, int slot, const std::string& s) { std::snprintf(h.state.text[slot], CASCADE_INSTRUMENT_TEXT_CHARS, "%s", s.c_str()); }

CascadePanelRow row(const char* name, std::uint32_t flags) {
    CascadePanelRow r{};
    r.kind = CASCADE_ROW_CELLS;
    r.flags = flags;
    std::snprintf(r.cells[0], CASCADE_PANEL_CELL_CHARS, "%s", name);
    return r;
}

foxsdr::slintkit::Preset preset(const char* label, double hz) {
    foxsdr::slintkit::Preset p;
    p.label = label;
    p.hz = hz;
    p.deviceCentre = true;
    return p;
}

void whichPlugin() {
    std::vector<HostInstrument> all;
    HostInstrument other = radio("POCSAG");
    other.kind = CASCADE_INSTRUMENT_PAGER;
    all.push_back(other);
    CHECK(radioOf(all, "POCSAG") == nullptr);            // another instrument: the page every plugin has
    CHECK(radioOf(all, "DAB") == nullptr);               // an older DAB plugin, with no instrument at all
    all.push_back(radio("DAB"));
    CHECK(radioOf(all, "DAB") == &all[1]);
}

void playing() {
    HostInstrument h = radio("DAB");
    set(h, 0, "Radio 6 Music");
    set(h, 1, "Now playing: Blue Monday by New ");
    set(h, 7, "Order on 6 Music");
    set(h, 2, "DAB+");
    set(h, 3, "12B");
    set(h, 4, "BBC National DAB");
    set(h, 5, "Blue Monday");
    set(h, 6, "New Order");
    h.state.values[3] = -40.0;
    const Screen s = screenOf(inOf(&h, true, true));
    CHECK(s.state == State::Playing);
    CHECK(s.ensemble == "BBC National DAB");
    CHECK(s.mode == "DAB+");
    CHECK(s.station == "Radio 6 Music");
    CHECK(s.main == "Blue Monday");
    CHECK(s.mainIsSong);
    CHECK(s.artist == "New Order");
    CHECK(s.text == "Now playing: Blue Monday by New Order on 6 Music");   // both halves of the label, joined as they were cut
    CHECK(s.bars == 3);   // -40 dBFS on -70..-10 is half the glass's five bars, rounded
    CHECK(s.spoken.find("Radio 6 Music") != std::string::npos);
    CHECK(s.spoken.find("Blue Monday") != std::string::npos);
    CHECK(s.spoken.find("New Order") != std::string::npos);
    CHECK(s.spoken.find("12B") == std::string::npos);   // the block is not said: it is not shown
}

void noSong() {
    HostInstrument h = radio("DAB");
    set(h, 0, "Radio 4");
    set(h, 1, "The World at One with the day's news");
    const Screen s = screenOf(inOf(&h, true, true));
    CHECK(s.station == "Radio 4");
    CHECK(!s.mainIsSong);
    CHECK(s.main == "The World at One with the day's news");   // the station's text stands where the song stands
    CHECK(s.artist.empty());
    CHECK(s.text.empty());                                      // and is not said twice
    HostInstrument quiet = radio("DAB");
    set(quiet, 0, "Radio 3");
    CHECK(screenOf(inOf(&quiet, true, true)).main == "Waiting for the first results...");
    // the label that only repeats the song and artist is not printed again
    HostInstrument same = radio("DAB");
    set(same, 0, "Heart");
    set(same, 1, "Roxette");
    set(same, 5, "Joyride");
    set(same, 6, "Roxette");
    CHECK(screenOf(inOf(&same, true, true)).text.empty());
}

void notPlaying() {
    HostInstrument h = radio("DAB");
    set(h, 0, "Radio 4");
    set(h, 5, "A song");
    Screen s = screenOf(inOf(&h, false, true));                 // the plugin stopped
    CHECK(s.state == State::Stopped);
    CHECK(s.main == "Stopped");
    CHECK(s.station.empty());
    CHECK(s.bars == 0);
    s = screenOf(inOf(&h, true, false));                        // the receiver stopped
    CHECK(s.state == State::Stopped);
    CHECK(s.main == "Stopped");
    s = screenOf(inOf(nullptr, false, true));                   // stopped: there is no instrument at all
    CHECK(s.state == State::Stopped);
    h.state.flags = 0;                                          // searching: no lock, whatever old texts are still in the slots
    s = screenOf(inOf(&h, true, true));
    CHECK(s.state == State::Searching);
    CHECK(s.main == "NO SIGNAL");
    CHECK(s.text == "searching");
    CHECK(s.station.empty());
    CHECK(s.artist.empty());
    h.have = false;                                             // nothing from the plugin yet
    CHECK(screenOf(inOf(&h, true, true)).state == State::Searching);
    HostInstrument bare = radio("DAB");                         // locked, no station chosen yet
    s = screenOf(inOf(&bare, true, true));
    CHECK(s.state == State::Waiting);
    CHECK(s.main == "Waiting for the first results...");
    CHECK(s.station.empty());
}

void badText() {
    CHECK(cleanText("Radio\xff 4") == "Radio\xef\xbf\xbd 4");
    CHECK(cleanText("caf\xc3\xa9") == "caf\xc3\xa9");
    CHECK(cleanText("cut \xc3") == "cut \xef\xbf\xbd");             // half a character at the end of a slot
    CHECK(cleanText("\xc0\xaf") == "\xef\xbf\xbd\xef\xbf\xbd");     // overlong
    CHECK(cleanText("\xed\xa0\x80").find('\xed') == std::string::npos);   // a surrogate
    CHECK(cleanText(" a\nb\tc\x01 ") == "a b c");
    CHECK(cleanText("<b>&amp;</b>") == "<b>&amp;</b>");             // markup is text: shown as it is
    // a slot filled to the brim, with no terminator, stays inside its slot
    HostInstrument h = radio("DAB");
    std::memset(h.state.text[0], 'A', CASCADE_INSTRUMENT_TEXT_CHARS);
    std::memset(h.state.text[1], 'B', CASCADE_INSTRUMENT_TEXT_CHARS);
    CHECK(inOf(&h, true, true).station.size() == CASCADE_INSTRUMENT_TEXT_CHARS);
    // a label cut inside a character between the two halves is whole again when joined
    HostInstrument cut = radio("DAB");
    set(cut, 0, "S");
    set(cut, 1, "caf\xc3");
    set(cut, 7, "\xa9 society");
    CHECK(screenOf(inOf(&cut, true, true)).main == "caf\xc3\xa9 society");
}

void stations() {
    const std::vector<HostCommand> cmds = {{1u, "NEXT STATION", false}, {20u, "Station 1", true}, {21u, "Station 2", true}, {22u, "Station 3", true}};
    std::vector<CascadePanelRow> rows = {
        row("Playing", CASCADE_ROW_FLAG_GOOD),
        row("Radio 1", CASCADE_ROW_KEY_FLAGS(20u)),
        row("Radio 2", CASCADE_ROW_KEY_FLAGS(21u) | CASCADE_ROW_FLAG_GOOD | CASCADE_ROW_FLAG_SELECTED),
        row("Radio 3", CASCADE_ROW_KEY_FLAGS(22u)),
        row("NEXT STATION", CASCADE_ROW_KEY_FLAGS(1u)),        // a command key, not a station
        row("Ghost", CASCADE_ROW_KEY_FLAGS(99u)),              // a command nobody registered
        row("Data service", CASCADE_ROW_FLAG_MUTED),
    };
    const std::vector<Station> st = stationsOf(rows, cmds, "Radio 2");
    CHECK(st.size() == 3u);
    if (st.size() != 3u) { return; }
    CHECK(st[0].name == "Radio 1");                            // no number in front, no SId, no bit rate
    CHECK(st[0].command == 20u && !st[0].on);
    CHECK(st[1].on);
    CHECK(!st[2].on);
    CHECK(stationStep(st, 1) == 2);
    CHECK(stationStep(st, -1) == 0);
    std::vector<Station> last = st;
    last[1].on = false;
    last[2].on = true;
    CHECK(stationStep(last, 1) == 0);                          // round the list
    last[2].on = false;
    CHECK(stationStep(last, 1) == 0);                          // none playing
    CHECK(stationStep(last, -1) == 2);
    CHECK(stationStep({}, 1) == -1);
    CHECK(stationStep({st[1]}, 1) == -1);                      // only the one that is playing
    // no row marked: the name on the glass marks it
    rows[2].flags = CASCADE_ROW_KEY_FLAGS(21u);
    CHECK(stationsOf(rows, cmds, "Radio 3")[2].on);
    CHECK(!stationsOf(rows, cmds, "")[0].on);
    // THE LIST CHANGED between drawing and pressing: the key presses the station it showed, under whatever id it has now, or nothing
    std::vector<Station> now = st;
    now[0].command = 22u;
    now[2].command = 20u;
    CHECK(commandFor(now, st[0]) == 22u);
    now.erase(now.begin());
    CHECK(commandFor(now, st[0]) == 0u);
    std::vector<Station> twice = {{"Same", 20u, false}, {"Same", 21u, false}};
    CHECK(commandFor(twice, twice[1]) == 21u);                 // two of one name: the one with the id it had
}

void channels() {
    const std::vector<foxsdr::slintkit::Preset> presets = {preset("DAB 12B - BBC National DAB", 225.648e6), preset("DAB 11D - Digital One", 222.064e6),
                                                          preset("DAB 11A - SDL National", 216.928e6), preset("DAB 5A", 174.928e6), preset("DAB 5B", 176.640e6)};
    Channels c = channelsOf(presets, 222.064e6, 222.064e6);
    CHECK(c.shown.size() == 3u && c.more.size() == 2u);
    if (c.shown.size() != 3u || c.more.size() != 2u) { return; }
    CHECK(c.shown[0].label == "BBC National DAB");
    CHECK(c.shown[0].full == "DAB 12B - BBC National DAB");
    CHECK(c.shown[1].on && !c.shown[0].on);
    CHECK(c.more[0].label == "DAB 5A" && c.more[0].preset == 3);
    c = channelsOf(presets, 176.640e6, 176.640e6);             // on one of the others: it is shown, lit, so that the person sees where they are
    CHECK(c.shown.size() == 4u && c.more.size() == 1u);
    CHECK(c.shown.back().label == "DAB 5B" && c.shown.back().on && c.shown.back().preset == 4);
    c = channelsOf({preset("5A", 1e8), preset("5B", 2e8), preset("5C", 3e8), preset("5D", 4e8)}, 0.0, 0.0);
    CHECK(c.shown.size() == 3u && c.more.size() == 1u);        // none has a name: the first three
    // THE DAB MODULE'S OTHER PRESETS name a frequency, not a station group ("DAB 7A - 188.928 MHz"): they are not "channels with a name" and stand behind More
    c = channelsOf({preset("DAB 12B - BBC National DAB", 225.648e6), preset("DAB 7A - 188.928 MHz", 188.928e6), preset("DAB 5A - 174.928 MHz", 174.928e6)}, 225.648e6, 225.648e6);
    CHECK(c.shown.size() == 1u && c.more.size() == 2u);
    CHECK(c.more.size() == 2u && c.more[0].label == "188.928 MHz");
    c = channelsOf({}, 0.0, 0.0);
    CHECK(c.shown.empty() && c.more.empty());
}

void sound() {
    HostInstrument h = radio("DAB");
    set(h, 0, "Radio 4");
    In in = inOf(&h, true, true);
    CHECK(soundMissing(in));                                   // received, chosen, and nothing is being played
    in.hasSound = true;
    CHECK(!soundMissing(in));
    in = inOf(&h, false, true);
    CHECK(!soundMissing(in));
    h.state.flags = 0;
    CHECK(!soundMissing(inOf(&h, true, true)));
}

}  // namespace

int main() {
    whichPlugin();
    playing();
    noSong();
    notPlaying();
    badText();
    stations();
    channels();
    sound();
    return testSummary("test_slint_host_dab_face");
}
