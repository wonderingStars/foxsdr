// simple_view_logic.hpp - THE SIMPLE VIEW'S PURE RULES (0.99.121, lane SV1; owner 11 Dec 2026: "a super simple ui for real beginners").
//
// THE RULE: the Simple view HIDES CONTROLS, NEVER RESULTS. It is another face on the same engine and the same plugins. This file holds what has no window in it: which activities the
// left rail offers, which plugin face each one shows, the automatic choices (the one section a generic face draws, the stations the FM look found, the steps of the volume, the bars of
// the signal), and the aircraft the Aircraft face names, nearest first, in the person's own units. No Slint type, no engine header beyond the kit's rows (kit_logic.hpp), so
// tests/test_slint_host_simple_view.cpp runs it without a window.
//
// NOTHING HERE STARTS, STOPS OR TUNES ANYTHING: simple_view_publish.cpp turns a press into the command a key of the Standard view would send.
// NOTHING HERE IS SENT ANYWHERE. The name "simple" is also the plugin menus' Simple mode (plugin_menus_logic.hpp, 0.99.119): that is a different thing (one panel of the DECODE bank);
// this namespace is foxsdr::simpleview and its words are "view" and "face".
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "core/access_units.hpp"
#include "core/drop_warning.hpp"
#include "core/first_sound.hpp"
#include "kit_logic.hpp"
#include "plugin_menus_logic.hpp"
#include "simple_gain.hpp"

namespace foxsdr::simpleview {

// ---------------------------------------------------------------------------------------------------------------------------------
// the saved choice: Simple or Standard, one raw entry of the window's text (view3d_prefs.hpp kRawSimpleView)
// ---------------------------------------------------------------------------------------------------------------------------------
// The entry's body is "1" for the Simple view and absent otherwise. Anything else, an old build's or a damaged file's, reads as Standard: a person is never put into a view they did not choose.
bool simpleOfSaved(const std::string& body);
std::string savedOfSimple(bool simple);   // "1", or "" (the entry is removed)

// ---------------------------------------------------------------------------------------------------------------------------------
// the left rail: one button per activity
// ---------------------------------------------------------------------------------------------------------------------------------
enum class FaceKind { Radio, Aircraft, Generic };

struct RailItem {
    std::string id;        // "radio" or "plugin:<module file>"
    std::string label;     // the name on the key: the plugin's short name (shortPluginName); "Radio" (translated)
    FaceKind kind = FaceKind::Generic;
    std::string file;      // the module file; "" for the radio
    std::string full;      // the plugin's whole name: the key's tooltip, and what a search also matches
    std::string runId;     // the file without its version; "" for the radio
    bool running = false;  // the plugin is being fed (its one key says Stop)
    bool tool = false;     // it gives a person nothing to listen to or watch (an uploader, an effect, a calculator): under "More", not on the short list
};

inline constexpr const char* kRadioId = "radio";
std::string railIdOf(const std::string& file);      // "plugin:<file>"
bool isPluginId(const std::string& id, std::string* file = nullptr);

// Whether a plugin has something to show: it loaded, and it has a data window (map, table, instrument or picture) or decoded text. A plugin that did not load, or one with no window at all (a
// pure audio plugin), has no face; it is still reached by "Show all controls".
bool hasFace(const slintkit::PluginRow& r);
// The Aircraft face is the ADS-B plugin's (its module name starts "adsb"); every other plugin gets the generic face.
FaceKind faceKindOf(const slintkit::PluginRow& r);
// THE ONE SECTION a generic face draws, by the rule "the most of what the plugin shows": map, picture, instrument, table, then its decoded text. About when it has none.
slintkit::Section faceSectionOf(const slintkit::PluginRow& r);
// The rail: Radio always first, then one per installed plugin that has a face, by name.
std::vector<RailItem> railOf(const std::vector<slintkit::PluginRow>& rows);
// The rail item that is showing after a change: the chosen one if it still exists, else the radio (a plugin removed while it was open never leaves a blank page).
std::string railChoiceAfter(const std::vector<RailItem>& rail, const std::string& chosen);

// ---------------------------------------------------------------------------------------------------------------------------------
// the SHORT LIST (lane SV2, 0.99.122; the owner, 15 Dec 2026: "a short list of the plugins in use with the rest behind More")
// ---------------------------------------------------------------------------------------------------------------------------------
// The name a key shows: the plugin's own name without what a beginner does not read - a "(...)" group, a " - ... companion" tail, a last word "Decoder". Never empty.
std::string shortPluginName(const std::string& name);

inline constexpr std::size_t kShortList = 6;     // plugin keys under the radio before "More"
inline constexpr const char* kMoreId = "more";   // the last key: opens every activity with a search box

// The rail as it is drawn: the radio, then at most kShortList activities - the chosen one, those running, those used in Simple lately, then the ones a beginner knows (aircraft, ships...) -
// in a stable order, then "More" when any was left out. With kShortList or fewer activities every one is listed and there is no "More".
std::vector<RailItem> shortRailOf(const std::vector<RailItem>& all, const std::string& chosen, const std::vector<std::string>& recent);
// The activities whose name (short or whole) holds what was typed, any case; all of them (the radio first) when nothing was.
std::vector<RailItem> searchRail(const std::vector<RailItem>& all, const std::string& typed);

// ---------------------------------------------------------------------------------------------------------------------------------
// SWITCHING (lane SV2): choosing one thing stops what SIMPLE ITSELF started before and puts the radio back. What the person started or kept running is never stopped here.
// ---------------------------------------------------------------------------------------------------------------------------------
// THE RADIO A PERSON LISTENS TO, in their word. "Radio" alone means the device elsewhere (German "SDR"), so Simple has a key of its own.
std::string everydayRadio();

// THE SOUND NOTE ("X has the sound, so the radio is silent") is for somewhere else: not on the page of the activity that itself holds it (just chosen, with Stop beside it)
bool soundNoteWanted(const std::string& chosenRailId, const std::vector<std::string>& muteFiles);

// THE CHOSEN RADIO IS LOSING SIGNAL: the sentence Standard's receiver chip shows (core/drop_warning.hpp), for radio number `chosen` only, "" when it has no episode.
// `fact(key, out)` is true when the engine has that fact.
template <class FactFn>
std::string radioTroubleLine(int chosen, FactFn&& fact) {
    std::string value;
    if (!fact("fact.radio." + std::to_string(chosen) + ".dropNote", value)) { return std::string(); }
    // SIMPLE'S OWN WORDS: Standard's ask for a lower sample rate (Simple has no such control) and name the device (some languages with "SDR"). "link" (lane SF2: the radio's samples are not
    // all arriving) is read as "other" for the parse. The built-in test signal has no USB port: Standard's own words for it, without the sample rate.
    namespace dw = cascade::core::dropwarn;
    const std::size_t at = value.find(" link ");
    if (at != std::string::npos) { value.replace(at, 6, " other "); }
    const dw::Parsed p = dw::parseFact(value);
    if (!p.active) { return std::string(); }
    if (p.signalGenerator) { return dw::sentence(p.advice == dw::Advice::Busy ? dw::Advice::Other : p.advice, true); }
    const std::string head = cascade::i18n::tr("FoxSDR is losing part of the signal.");
    if (p.advice == dw::Advice::BatterySaver || p.advice == dw::Advice::SlowClock) { return head + " " + dw::adviceLine(p.advice, false); }
    return head + " " + cascade::i18n::tr("Try another USB port, or close other programs.");
}

// THE STATION SEARCH'S REFUSAL in Simple's words (core/first_sound.cpp): Standard says "choose a radio", and Simple has no radio chooser, only "Show all controls". "" and any other sentence pass.
std::string simpleLookNote(const std::string& standard);

// WHAT THE CHOSEN RADIO IS REALLY LISTENING TO: a person must always know whether a real radio is there. Test: the built-in signal generator, chosen; StandIn: the generator because the chosen
// radio did not open; Recording: an I/Q file; SoundCard. Radio: a real one, one that is opening this moment, or nothing known yet (nothing is claimed then).
enum class SourceKind { Radio, Test, StandIn, Recording, SoundCard };
// `fact(key, out)` is true when the engine has that fact. "source.opening" and "source.standin" are the first radio's facts.
template <class FactFn>
SourceKind sourceOf(int chosen, FactFn&& fact) {
    std::string kind;
    if (!fact("fact.radio." + std::to_string(chosen) + ".source", kind)) { return SourceKind::Radio; }
    if (kind == "file") { return SourceKind::Recording; }
    if (kind == "soundcard") { return SourceKind::SoundCard; }
    if (kind != "siggen") { return SourceKind::Radio; }
    std::string value;
    if (chosen != 1) { return SourceKind::Test; }
    if (fact("fact.source.opening", value) && !value.empty()) { return SourceKind::Radio; }
    return fact("fact.source.standin", value) && value == "1" ? SourceKind::StandIn : SourceKind::Test;
}
// What Simple says and offers on such a source. playing: the words for "Playing" ("" keeps them); stations: the station keys; search: "Stations found near you" and "Look for stations again";
// steps: Previous / Next station; key: the one key that opens the setup at its radio page ("" none).
struct SourceFace {
    std::string note, key, playing;
    bool stations = true, search = true, steps = true;
};
SourceFace sourceFace(SourceKind kind);

struct Started {
    std::string runId;
    int modeBefore = 0;          // the run mode found: 0 AUTO, 2 STOPPED (1, pinned by the person, is never recorded)
    bool wasRunning = false;     // it was already being fed: it is handed back its mode, not stopped
    bool hadSound = false;       // ...and it already held the sound. One that did not, and does when it is left, is stopped: awake is not the same as playing
};
// Remembered on this PC only (the config key "simpleMemory"); nothing of it is sent.
struct Memory {
    std::vector<std::string> recent;   // run ids, newest first, at most kShortList
    std::vector<Started> started;
    bool haveRadio = false;            // where the radio was before Simple's first start retuned it
    double tunedHz = 0.0, centreHz = 0.0, bandwidthHz = 0.0;
    unsigned demod = 0;
    // THE GAIN ROW (job SG1): what was chosen per page, newest first, and what the radio had before Simple changed it (simple_gain.hpp)
    std::vector<simplegain::Choice> gains;
    std::optional<simplegain::Held> gainHeld;
};
std::string memoryText(const Memory& m);
Memory memoryOf(const std::string& text);   // lenient: a damaged entry is skipped
void noteRecent(Memory& m, const std::string& runId);
void noteGain(Memory& m, const simplegain::Choice& choice);   // this page's gain from now on

// A face that needs to know where the receiver is (A4 of the addendum): the Aircraft face (distance and direction), and a generic face whose section is a map. With no position known the
// face shows one plain card, never an empty map.
bool faceNeedsPlace(FaceKind k, slintkit::Section s);

// ---------------------------------------------------------------------------------------------------------------------------------
// the Radio face
// ---------------------------------------------------------------------------------------------------------------------------------
struct FrequencyText { std::string value, unit; };
// "98.4" "MHz"; "98.425" "MHz"; "1090" "MHz" (a trailing run of zeros goes, one decimal stays for MHz under a thousand); "810" "kHz" under 1 MHz; "" with no frequency (<= 0 or not finite).
FrequencyText frequencyText(double hz);

inline constexpr int kSignalBars = 8;
// THE METER SHOWS HOW FAR THE TUNED CHANNEL STANDS ABOVE THE NOISE, not how loud the capture is (it read 6 of 8 on an empty channel). The noise is the 20th percentile
// of narrow windows across the usable middle of the capture, so noise alone reads about 0 dB however the frames are averaged. nullopt: the frame does not hold the channel, or is too narrow to hold noise beside it.
std::optional<double> channelSnrDb(const float* binsDb, std::size_t n, double centreHz, double spanHz, double tunedHz, double widthHz);
int signalBars(double sMeter01, bool playing);       // the level as the engine measures it, 0..8: only for a capture that cannot tell its noise
int signalBarsAbove(double snrDb, bool playing);     // 0..8; 0 when nothing plays or the channel is at the noise
// What the Radio page shows: the channel over the noise, or, when the capture cannot tell (no snrDb), the level as the engine measures it, never flat on what is playing.
int meterBars(const std::optional<double>& snrDb, double sMeter01, bool playing);

// THE AIRCRAFT MAP AS IT OPENS (0.99.121 opened on the whole world, and the first "+" zoomed into open sea): round the saved position, else round what is heard.
// false: neither yet, the view is left as it is and asked again on a later tick.
inline constexpr double kFaceSpanHomeDeg = 6.0;    // the width of the map round a saved position: about as far as an aircraft is heard from a rooftop
inline constexpr double kFaceSpanHeardDeg = 3.0;   // ...and the closest it opens round what is heard when no position is saved
bool frameFaceView(bool haveHome, double latDeg, double lonDeg, const std::vector<cascade::core::HostTrack>& heard, double aspect, double& centreLat, double& centreLon,
                   double& spanDeg);
inline constexpr int kVolumeSteps = 10;
int volumeStepsOf(double volume01);                  // 0..10, nearest
double volumeAfter(double volume01, int stepDelta);  // the volume one tenth up or down, clamped; never above 1 or below 0

struct Station {
    double hz = 0.0;       // on the 100 kHz grid
    double snrDb = 0.0;
    int hits = 0;          // frames it was found in
};
// THE FM LOOK'S STATIONS. Calls the first-run look's own judge (core/first_sound.hpp scoreFrame) once per 100 kHz channel, so a station is whatever that look says a station is; a channel must be
// judged a station in kMinHits frames before it is listed (one noisy frame never makes a station). Frames are the ones the window already reads.
class StationList {
public:
    static constexpr int kMinHits = 2;
    static constexpr std::size_t kMaxListed = 12;      // the face shows twelve chips at most
    explicit StationList(cascade::core::firstsound::Band band = {}) : band_(band) {}
    void setBand(const cascade::core::firstsound::Band& band) { if (band.loHz != band_.loHz || band.hiHz != band_.hiHz) { band_ = band; clear(); } }
    const cascade::core::firstsound::Band& band() const { return band_; }
    // `sweeping`: a look is moving the capture across the band. While only listening, a channel at the very edge of the usable middle of the capture is not believed
    // (the filter roll-off and what folds back there listed a "station" with nothing on it); a look's steps need every channel up to that edge.
    void addFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz, bool sweeping = false);
    void clear() { seen_.clear(); }
    // The stations to show: at most kMaxListed (the strongest), lowest frequency first.
    std::vector<Station> listed() const;
    std::size_t count() const;   // every station found, listed or not
private:
    std::vector<Station> listedAll() const;   // every station, skirts left out, lowest first
    cascade::core::firstsound::Band band_;
    std::map<std::int64_t, Station> seen_;   // by Hz on the grid
};
// "98.4": the chip's text for a station.
std::string stationLabel(double hz);
// Previous (dir < 0) or next (dir > 0) station from `hz`: of the listed stations when there are any, wrapping round the band; with none, one 100 kHz channel in the band, wrapping. A frequency
// within 50 kHz of a station is on it. Returns the frequency to tune; hz itself when dir is 0.
double neighbourStation(const std::vector<Station>& listed, const cascade::core::firstsound::Band& band, double hz, int dir);
// "Stop X and resume sound" was pressed: the plugin had moved the radio. The station to go back to (`lastHz`, the last one heard in the band) when the radio now sits
// outside the band, else 0 (it is where a station can be, or none was ever heard): the radio is left alone.
double returnAfterSoundStop(const cascade::core::firstsound::Band& band, double tunedHz, double lastHz);
// The station chip that is on (the one the tuned frequency is on, within 50 kHz), or -1.
int stationOn(const std::vector<Station>& listed, double tunedHz);

// ---------------------------------------------------------------------------------------------------------------------------------
// the Aircraft face
// ---------------------------------------------------------------------------------------------------------------------------------
struct AircraftIn {
    std::string id;           // the ICAO address
    std::string label;        // the callsign, "" when none is decoded
    std::string typeName;     // the aircraft type as the track-info plugin knows it ("" unknown)
    bool hasPosition = false;
    double latDeg = 0.0, lonDeg = 0.0;
    double altM = 0.0, speedMps = 0.0, courseDeg = 0.0;   // NaN when the plugin does not report them
};
struct Home { bool known = false; double latDeg = 0.0, lonDeg = 0.0; };

struct AircraftRow {
    std::string id;
    std::string flight;       // the callsign, else the address
    std::string type;         // "" when unknown
    std::string height, speed, distance, direction;   // text in the person's units; "" when the plugin has not reported it
    double distanceKm = -1.0; // -1 unknown; the sort key
    bool placed = false;
};
// Straight ground distance and the bearing to point at, from the receiver (the great circle on a 6371 km sphere, as the map's range column).
double rangeKm(double lat1, double lon1, double lat2, double lon2);
double bearingDeg(double lat1, double lon1, double lat2, double lon2);   // 0..360; NaN for the same point
// "north", "north-east"... the way the aircraft is FLYING (its course), in words a beginner reads; translated. "" for NaN.
std::string compassWord(double courseDeg);
// One aircraft in the person's units (the Units setting; Automatic gives the aviation ones the map has always shown).
AircraftRow aircraftRowOf(const AircraftIn& in, const Home& home, cascade::core::access::UnitSystem units);
// Every aircraft, nearest first; one with no distance (unplaced, or no home) goes after the placed ones, by flight name.
std::vector<AircraftRow> aircraftListOf(const std::vector<AircraftIn>& in, const Home& home, cascade::core::access::UnitSystem units);
// "7 aircraft near you" / "1 aircraft near you" / "No aircraft yet": the head of the face.
// The head over the face: every aircraft in the list, "near you" only when the person's position is set.
std::string aircraftCountText(const std::vector<AircraftRow>& rows, bool homeKnown);
// The line under the map: how to choose one, or (none has sent a position) why the map shows none.
std::string aircraftHintText(const std::vector<AircraftRow>& rows, bool chosen);
// WHO the chosen aircraft is, under its type: operator and registration, whichever the look-up answered
// VOLUME on a page only where there is sound to set: the Radio page, a plugin with sound of its own, and a plugin beside which the receiver's sound stays on
// SOUND OFF (owner, 16 Dec: "Yes, switch it off"): while the page chosen runs a plugin that only shows text or pictures, the receiver's sound is off. By capability, never by name.
// The person's own "Mute audio while running" wins: an IQ decoder they unticked stays audible.
bool pageSilences(const foxsdr::slintkit::PluginRow* row, bool running);
// The plugin the engine was last asked to be quiet beside ("" none): asked once a change.
struct Silencer {
    std::string key;
    std::optional<std::string> tick(const std::string& want) {
        if (want == key) { return std::nullopt; }
        key = want;
        return want;
    }
};
bool soundOnPage(const std::string& chosenId, const foxsdr::slintkit::PluginRow* row);
std::string aircraftWhoText(const std::string& operatorName, const std::string& registration);
// "Farthest heard: 141 km" from the rows, "" when none has a distance.
std::string farthestText(const std::vector<AircraftRow>& rows, cascade::core::access::UnitSystem units);

enum class SourceKind;
// WHICH PAGE HAS A GAIN OF ITS OWN (job SG1): the Radio page and every plugin page that receives from the chosen radio, on a real radio. id "": no row, and what
// Simple changed is given back. nothing: "More" is being looked through, leave things as they are.
std::optional<simplegain::Page> gainPageOf(const std::string& chosenId, const slintkit::PluginRow* row, SourceKind source);

// ---------------------------------------------------------------------------------------------------------------------------------
// what the keys send to the engine, and the view switch
// ---------------------------------------------------------------------------------------------------------------------------------
// A key never talks to the engine directly: it names the acts, the publisher turns each into the command the same Standard-view key sends (FOXAPI_OP_RUN, _SET_MODE, _SET_CENTRE, _SET_FREQUENCY,
// _SET_VOLUME). So the automatic choices are testable without an engine.
enum class ActKind { Run, SetMode, SetCentre, Tune, Volume, SetBandwidth };
struct Act {
    ActKind kind = ActKind::Run;
    double value = 0.0;   // Run: 1 start / 0 stop; SetMode: the FOXAPI_DEMOD_* number; SetCentre and Tune: Hz; Volume: 0..1
};
inline constexpr unsigned kDemodWfm = 2;   // FOXAPI_DEMOD_WFM (the publisher checks it against the header)

struct RadioIn {
    bool running = false;
    double tunedHz = 0.0, centreHz = 0.0, spanHz = 0.0;   // spanHz: the sample rate, what the radio sees
    double volume = 0.0;
    unsigned demod = 0;
    double bandwidthHz = 0.0;
};
// The one play key: starts a stopped radio, stops a running one.
std::vector<Act> actsForPlay(bool runningNow);
// A station chosen from the chips or the previous / next keys: WFM when it is inside the FM band and the mode is another (the Standard view's default for the band), the centre moved first when the
// station is not inside the middle 80 % of what the radio sees (or that is not known), then the tune.
std::vector<Act> actsForStation(const RadioIn& radio, const cascade::core::firstsound::Band& band, double hz);
// One tenth up or down; nothing when the volume is already at that end.
std::vector<Act> actsForVolume(const RadioIn& radio, int stepDelta);

// What a press on an activity does, in this order: `first` (the radio's Play, when a decoder is about to start on a stopped radio), `ops` (the plugin commands), `last` (the radio back where it was).
enum class PluginOpKind { Stop, RunMode, Start };
struct PluginOp {
    PluginOpKind kind = PluginOpKind::Start;
    std::string file;
    int mode = 0;            // RunMode: 0 AUTO, 2 STOPPED
    bool endMute = false;    // Stop: it was holding the sound
};
struct SwitchPlan {
    std::vector<Act> first;
    std::vector<PluginOp> ops;
    std::vector<Act> last;
};
// `toId` is the rail item pressed; `muteFiles` the module files that hold the sound muted. Changes `m` (the started list and the radio remembered).
SwitchPlan planSwitch(Memory& m, const std::vector<slintkit::PluginRow>& rows, const std::vector<std::string>& muteFiles, const RadioIn& radio, const std::string& toId);
// CARRYING A SWITCH OUT, in the one order that works: the pages of the activity being left are closed, the engine is TOLD so, and only then is anything stopped or handed back. (A plugin
// handed back to AUTO while its page still counted as open was woken again at once: leaving ACARS left the radio silent for 30 s.)
struct SwitchSteps {
    std::function<void()> closePages;                              // empty: no page to close
    std::function<void()> reportPages;                             // the plugin-use table, sent now
    std::function<void(const std::vector<Act>&)> act;
    std::function<void(const PluginOp&)> run;
};
void runSwitch(const SwitchPlan& plan, const SwitchSteps& steps);

// THE KEYS OF A PLUGIN'S PAGE (MAIN, 16 Dec 2026: DAB was a page of instructions naming keys that were not there). What Standard shows for the plugin, pressed by the same commands: its
// presets (the top of its page), then its own command keys (its page's plate).
struct FaceKey {
    std::string label;
    bool lit = false;       // a preset the receiver is on
    bool preset = false;    // else a command key
    int index = 0;          // into PluginRow::presets, or into plateCommands(PluginRow::commands)
};
struct FaceKeys {
    std::vector<FaceKey> keys;
    bool askTune = false;   // the plugin may ask to move the receiver and may not yet: the question is shown beside its keys, never granted by itself
};
FaceKeys faceKeysOf(const slintkit::PluginRow& r, double centreHz, double tunedHz);
// The sample rate to set when the page is opened: the one the engine says the plugin is waiting for, if the radio offers it; else 0.
double faceRateToSet(const slintkit::PluginRow& r, const std::vector<double>& offeredHz);

// THE VIEW AND THE RAIL CHOICE. Whether the Simple view is up (the saved choice) and which rail item is chosen. Switching the view never acts on the engine, so a radio that plays keeps playing.
class Session {
public:
    explicit Session(const std::string& saved) : simple_(simpleOfSaved(saved)) {}
    bool simple() const { return simple_; }
    std::vector<Act> setSimple(bool simple) { simple_ = simple; return {}; }
    const std::string& chosen() const { return chosen_; }
    void choose(const std::string& id) { chosen_ = id; }
    std::string saved() const { return savedOfSimple(simple_); }
private:
    bool simple_ = false;
    std::string chosen_ = kRadioId;
};

// THE AM BAND (lane WF1): the waterfall's page hands the stations of the band it shows, and in AM the station keys, Previous/Next and the big figure follow that list.
struct BandStation {
    double hz = 0.0;
    std::string name;
};
struct BandList {
    bool am = false;                     // false: FM, the view's own list
    std::vector<BandStation> stations;   // in the order the keys show them
};
std::string kiloText(double hz);                                              // "1089"; "1089.5" off a whole kilohertz; "" with no frequency
int bandStationOn(const std::vector<BandStation>& list, double tunedHz);      // the key that is lit, -1 none
double bandNeighbour(const std::vector<BandStation>& list, double tunedHz, int dir);   // the next station up or down in frequency, round the ends; tunedHz with none
std::vector<Act> actsForBandStation(const RadioIn& radio, double hz);         // tunes it and LEAVES THE MODE ALONE; moves the centre when the radio does not see it

}  // namespace foxsdr::simpleview
