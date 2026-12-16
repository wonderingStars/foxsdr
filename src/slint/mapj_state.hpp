// mapj_state.hpp - SCREEN LANE J: the state the map pages and the Sky and Antenna pages keep (docs/multi-radio-records/screen-j.md). Header only, no Slint.
// MapJSurface is one map page's (inside KitPublisher::MapSurface); MapJShared is the publisher's (the signal log, the worked / heard marks and the seams a later lane wires).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "core/access_units.hpp"
#include "core/adsb_coverage.hpp"
#include "core/rf_position_log.hpp"
#include "mapj_logic.hpp"

namespace foxsdr::slintmapj {

struct MapJSurface {
    LayerSet layers = LayerSet::defaults();
    Replay replay;
    TrackRecorder recorder;
    AircraftFilter filter;
    cascade::core::access::UnitSystem units = cascade::core::access::UnitSystem::Automatic;
    bool layersOpen = false, replayBar = false, filterBar = false;
    // the ADS-B coverage model of this page: built when the receiver position is known, rebuilt when it moves (session only: owner decision 5 is open)
    std::unique_ptr<cascade::core::adsbcov::AdsbCoverage> coverage;
    double covLat = 0.0, covLon = 0.0;
    double lastFeedSec = -1.0, lastTickSec = -1.0;
    std::string altMinText, altMaxText, altMinError, altMaxError;   // what was typed (echoed back, with the error beside it)
    int hiddenByFilter = 0;
    int cellCount = 0, gridLevel = 0, labelCount = 0, lineCount = 0;   // what the last compose was handed (the drive scripts read them)
    int closedCount = 0;   // 0.99.121: how many closed outlines (airspaces, footprints) the last compose was handed: the key's "Airspace or footprint" row is there only while it is above 0 (lineCount is the APRS paths')
    int pathsDrawn = 0;    // E39: how many paths of the plugin the last compose was handed
    int ribbonTrails = 0;  // E39: how many trails the last compose coloured by altitude
};

// SESSIONS (0.99.121, lane RB1): what the engine's session facts said at the last tick (the list of kept sessions and the player). Filled by KitPublisher::refreshSession.
struct SessionView {
    std::vector<SessionRow> rows;      // the kept sessions, newest first (at most kSessionRowsShown are drawn)
    bool open = false;                 // a session is open: the map shows its objects, the radios play its sound
    bool playing = false;
    std::string id;                    // the open session's folder name
    long long posMs = 0, lengthMs = 0; // the position from the session's start, its length
    int radio = 0;                     // the radio whose sound is heard
    std::vector<int> radios;           // the radios the session holds sound for
};
constexpr std::size_t kSessionRowsShown = 6;

struct MapJShared {
    cascade::core::rfpos::RfPositionLog rfLog;                       // fed by the GPS reader and the pass thread once an engine lane wires them (hand-off); a bounded run fills it from a generated track
    std::vector<LocatorMark> locatorMarks;                           // the ft8-decoder plugin's worked / heard sets (hand-off); a test double fills it
    std::function<std::vector<PassSample>()> passProvider;           // the satellites plugin's az/el of a pass (hand-off)
    std::function<bool(const std::string& id, FilterSubject& subject)> filterDetail;   // the ADS-B plugin's type, operator and military (hand-off): true when it knew the aircraft
    std::string tileCacheRoot;                                       // "" = no cache folder known: the line says there is none
    AntennaInput antenna;
    std::array<std::string, 5> antennaText{"14.2", "100", "0.25", "0.66", "3"};
    std::string antennaError;                                        // the first field that is wrong: its sentence (an English key), "" when every typed field is good
    std::array<std::string, 5> antennaSlotError{};                   // each field's own, so a good entry in one does not clear another's
    bool testFeedsDone = false;
    std::string cacheLine;                                           // the tile cache's words, read every few seconds, not every tick
    bool cacheHas = false;
    std::shared_ptr<TileFigureCache> tiles;                          // counts the two tile folders off the window thread
    int skyRows = 0, antennaRows = 0;
    int layerRows = 0;   // how many layer switches the page drew on its last publish (the hidden layers have none)
    bool sessionBar = false;                                         // the sessions bar is open (every map page shares it)
    SessionView session;
    std::string sunEl;                                               // the Sun elevation as the Sky page last showed it (the drive scripts read it)
};

}  // namespace foxsdr::slintmapj
