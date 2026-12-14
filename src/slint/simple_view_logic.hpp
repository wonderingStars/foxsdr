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
#include <map>
#include <string>
#include <vector>

#include "core/access_units.hpp"
#include "core/first_sound.hpp"
#include "kit_logic.hpp"
#include "plugin_menus_logic.hpp"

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
    std::string label;     // the plugin's name; "Radio" (translated)
    FaceKind kind = FaceKind::Generic;
    std::string file;      // the module file; "" for the radio
    bool running = false;  // the plugin is being fed (its one key says Stop)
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
int signalBars(double sMeter01, bool playing);       // 0..8; 0 when nothing plays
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
    static constexpr std::size_t kMaxListed = 8;       // the face shows eight chips
    explicit StationList(cascade::core::firstsound::Band band = {}) : band_(band) {}
    void setBand(const cascade::core::firstsound::Band& band) { if (band.loHz != band_.loHz || band.hiHz != band_.hiHz) { band_ = band; clear(); } }
    const cascade::core::firstsound::Band& band() const { return band_; }
    void addFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz);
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
std::string aircraftCountText(std::size_t placed);
// "Farthest heard: 141 km" from the rows, "" when none has a distance.
std::string farthestText(const std::vector<AircraftRow>& rows, cascade::core::access::UnitSystem units);

}  // namespace foxsdr::simpleview
