// Tests for core/track_list_columns.hpp - which columns the map page's target
// list shows, in what order, and how that choice is written to and read back
// from the one settings key both windows share (AppConfig::mapListColumns).
//
// WHAT HAS TO HOLD, and why each check is here:
//   - THE DEFAULT IS TODAY'S LIST: Callsign, ID, Note, and an unset key is that
//     default, so an install that never opens the Columns menu sees no change.
//   - A SAVED CHOICE COMES BACK EXACTLY (order and ticks), including after a
//     second save of what was read.
//   - THE FILE IS USER-EDITABLE: an unknown name, an empty list, junk, a
//     repeated name or a very long value never crash and never lose a column.
//   - A COLUMN ADDED BY A LATER VERSION does not wipe the user's choice: a name
//     missing from the saved text is added at the end with its default tick,
//     and a name this build does not know (written by a NEWER build) is kept
//     and written back, so going back a version and forward again loses nothing.
//   - CALLSIGN AND ID CAN NEVER BE HIDDEN, whatever the file or the menu says.
//   - MOVE UP / DOWN stop at the ends; RESET puts the default back and saves "".
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

#include "core/plugin_abi.h"
#include "core/track_list_columns.hpp"
#include "test_check.hpp"

namespace tl = cascade::core::tracklist;
using tl::Column;

namespace {

std::string shownKeys(const tl::Layout& l) {
    std::string out;
    for (Column c : tl::shownColumns(l)) {
        if (!out.empty()) { out += ","; }
        out += tl::columnKey(c);
    }
    return out;
}

std::string allKeys(const tl::Layout& l) {
    std::string out;
    for (const tl::Entry& e : l.entries) {
        if (!out.empty()) { out += ","; }
        out += (e.shown ? "" : "-");
        out += tl::columnKey(e.col);
    }
    return out;
}

// Every known column exactly once: the invariant every path must keep.
bool everyColumnOnce(const tl::Layout& l) {
    if (static_cast<int>(l.entries.size()) != tl::kColumnCount) { return false; }
    for (int i = 0; i < tl::kColumnCount; ++i) {
        int seen = 0;
        for (const tl::Entry& e : l.entries) { if (static_cast<int>(e.col) == i) { ++seen; } }
        if (seen != 1) { return false; }
    }
    return true;
}

bool lockedShown(const tl::Layout& l) {
    for (const tl::Entry& e : l.entries) {
        if (tl::columnLocked(e.col) && !e.shown) { return false; }
    }
    return true;
}

void testDefault() {
    const tl::Layout d = tl::defaultLayout();
    CHECK(everyColumnOnce(d));
    // Today's Slint list, unchanged for anyone who never opens the menu.
    CHECK(shownKeys(d) == "callsign,id,note");
    CHECK(allKeys(d) == "callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,note,-vertical_rate,-selected_altitude,-selected_heading");
    // An unchanged layout saves as "" so the key stays out of the user's way
    // and a later default change reaches them.
    CHECK(tl::formatLayout(d).empty());
    CHECK(tl::isDefault(d));
    // Unset key = default.
    CHECK(allKeys(tl::parseLayout("")) == allKeys(d));
    CHECK(tl::columnLocked(Column::Callsign));
    CHECK(tl::columnLocked(Column::Id));
    CHECK(!tl::columnLocked(Column::Altitude));
    CHECK(!tl::columnLocked(Column::Note));
    // Stable keys: these strings are in users' files, never rename them.
    CHECK(std::string(tl::columnKey(Column::Callsign)) == "callsign");
    CHECK(std::string(tl::columnKey(Column::Id)) == "id");
    CHECK(std::string(tl::columnKey(Column::Altitude)) == "altitude");
    CHECK(std::string(tl::columnKey(Column::Speed)) == "speed");
    CHECK(std::string(tl::columnKey(Column::Course)) == "course");
    CHECK(std::string(tl::columnKey(Column::Distance)) == "distance");
    CHECK(std::string(tl::columnKey(Column::Bearing)) == "bearing");
    CHECK(std::string(tl::columnKey(Column::Seen)) == "seen");
    CHECK(std::string(tl::columnKey(Column::Note)) == "note");
    for (int i = 0; i < tl::kColumnCount; ++i) {
        Column c = Column::Note;
        CHECK(tl::columnFromKey(tl::columnKey(static_cast<Column>(i)), c) && c == static_cast<Column>(i));
    }
    {
        Column c = Column::Note;
        CHECK(!tl::columnFromKey("squawk", c));
        CHECK(!tl::columnFromKey("", c));
        CHECK(!tl::columnFromKey("Altitude", c));   // the saved names are lower case; the menu sends them as they are
        CHECK(c == Column::Note);                    // untouched on a miss
    }
    CHECK(std::string(tl::columnHeading(Column::Callsign)) == "Callsign");
    CHECK(std::string(tl::columnHeading(Column::Seen)) == "Seen");
}

void testRoundTrip() {
    tl::Layout l = tl::defaultLayout();
    CHECK(tl::setShown(l, Column::Altitude, true));
    CHECK(tl::setShown(l, Column::Speed, true));
    CHECK(tl::setShown(l, Column::Note, false));
    CHECK(tl::moveColumn(l, Column::Speed, -1));   // above altitude
    CHECK(shownKeys(l) == "callsign,id,speed,altitude");
    const std::string saved = tl::formatLayout(l);
    CHECK(!saved.empty());
    CHECK(saved == "callsign,id,speed,altitude,-course,-distance,-bearing,-seen,-note,-vertical_rate,-selected_altitude,-selected_heading");
    const tl::Layout back = tl::parseLayout(saved);
    CHECK(everyColumnOnce(back));
    CHECK(allKeys(back) == allKeys(l));
    CHECK(shownKeys(back) == "callsign,id,speed,altitude");
    // A second save of what was read is the same text (no drift across restarts).
    CHECK(tl::formatLayout(back) == saved);
    CHECK(!tl::isDefault(back));
}

void testUnknownNames() {
    // "squawk" and "-bogus" are names a NEWER build might write. Never a crash,
    // never a lost column, and both are written back (at the end) so the newer
    // build finds them again.
    const tl::Layout l = tl::parseLayout("callsign,id,-bogus,altitude,squawk,note");
    CHECK(everyColumnOnce(l));
    CHECK(lockedShown(l));
    CHECK(shownKeys(l) == "callsign,id,altitude,note");
    CHECK(l.unknown.size() == 2u);
    CHECK(l.unknown.size() == 2u && l.unknown[0] == "-bogus" && l.unknown[1] == "squawk");
    const std::string saved = tl::formatLayout(l);
    const std::string tail = ",-bogus,squawk";
    CHECK(saved.size() > tail.size() && saved.substr(saved.size() - tail.size()) == tail);
    CHECK(tl::formatLayout(tl::parseLayout(saved)) == saved);
    // Only unknown names: the default columns, the names still kept.
    const tl::Layout only = tl::parseLayout("squawk,vrate");
    CHECK(everyColumnOnce(only));
    CHECK(shownKeys(only) == "callsign,id,note");
    CHECK(only.unknown.size() == 2u);
    // A token that is not a name at all (spaces inside, odd characters) is
    // dropped, not kept, so junk cannot grow in the file.
    const tl::Layout junk = tl::parseLayout("call sign,<x>,id;note,\x01\x02");
    CHECK(everyColumnOnce(junk));
    CHECK(lockedShown(junk));
    CHECK(junk.unknown.empty());
}

void testEmptyAndJunk() {
    const std::string def = allKeys(tl::defaultLayout());
    CHECK(allKeys(tl::parseLayout("")) == def);
    CHECK(allKeys(tl::parseLayout("   ")) == def);
    CHECK(allKeys(tl::parseLayout(",,,")) == def);
    CHECK(allKeys(tl::parseLayout("-")) == def);
    CHECK(allKeys(tl::parseLayout("--altitude")) == def);   // a doubled minus is not a name
    // A huge value (a hand edit gone wrong): bounded, no crash, default columns.
    std::string huge;
    for (int i = 0; i < 20000; ++i) { huge += "zz" + std::to_string(i) + ","; }
    const tl::Layout big = tl::parseLayout(huge);
    CHECK(everyColumnOnce(big));
    CHECK(big.unknown.size() <= tl::kMaxUnknownNames);
    CHECK(tl::formatLayout(big).size() <= tl::kMaxLayoutChars);
    // Whitespace and case are forgiven.
    const tl::Layout loose = tl::parseLayout(" ALTITUDE , -Speed ,Callsign,ID ");
    CHECK(everyColumnOnce(loose));
    CHECK(shownKeys(loose) == "altitude,callsign,id,note");
    // A repeated name: the first place and tick win.
    const tl::Layout twice = tl::parseLayout("id,-altitude,callsign,altitude,id");
    CHECK(everyColumnOnce(twice));
    CHECK(shownKeys(twice) == "id,callsign,note");
}

void testMissingNamesKeepChoice() {
    // Saved by a build that knew fewer columns: the user's order and ticks
    // stand, and every column the saved text does not name is added AFTER them
    // with its default tick (hidden ones hidden, Note shown).
    const tl::Layout l = tl::parseLayout("altitude,callsign,-speed,id");
    CHECK(everyColumnOnce(l));
    CHECK(allKeys(l) == "altitude,callsign,-speed,id,-course,-distance,-bearing,-seen,note,-vertical_rate,-selected_altitude,-selected_heading");
    CHECK(shownKeys(l) == "altitude,callsign,id,note");
}

void testLocked() {
    tl::Layout l = tl::parseLayout("-callsign,-id,altitude");
    CHECK(lockedShown(l));
    CHECK(shownKeys(l) == "callsign,id,altitude,note");
    // The file's minus is not written back for a locked column.
    CHECK(tl::formatLayout(l).find("-callsign") == std::string::npos);
    CHECK(tl::formatLayout(l).find("-id") == std::string::npos);
    CHECK(!tl::setShown(l, Column::Callsign, false));
    CHECK(!tl::setShown(l, Column::Id, false));
    CHECK(lockedShown(l));
    // A locked column can still be MOVED.
    CHECK(tl::moveColumn(l, Column::Id, -1));
    CHECK(shownKeys(l) == "id,callsign,altitude,note");
    // No change asked: false, nothing moves.
    CHECK(!tl::setShown(l, Column::Altitude, true));
    CHECK(tl::setShown(l, Column::Altitude, false));
    CHECK(shownKeys(l) == "id,callsign,note");
}

void testReorder() {
    tl::Layout l = tl::defaultLayout();
    CHECK(!tl::moveColumn(l, Column::Callsign, -1));   // already first
    CHECK(!tl::moveColumn(l, Column::SelectedHeading, +1));   // already last
    CHECK(allKeys(l) == allKeys(tl::defaultLayout()));
    CHECK(tl::moveColumn(l, Column::Note, -1));
    CHECK(allKeys(l) == "callsign,id,-altitude,-speed,-course,-distance,-bearing,note,-seen,-vertical_rate,-selected_altitude,-selected_heading");
    CHECK(tl::moveColumn(l, Column::Callsign, +1));
    CHECK(allKeys(l) == "id,callsign,-altitude,-speed,-course,-distance,-bearing,note,-seen,-vertical_rate,-selected_altitude,-selected_heading");
    // Out-of-range steps are refused rather than clamped somewhere unexpected.
    CHECK(!tl::moveColumn(l, Column::Altitude, 0));
    CHECK(!tl::moveColumn(l, Column::Altitude, 2));
    CHECK(!tl::moveColumn(l, static_cast<Column>(99), 1));
    CHECK(!tl::setShown(l, static_cast<Column>(-1), true));
    CHECK(everyColumnOnce(l));
    // canMove* agree with moveColumn.
    CHECK(!tl::canMoveUp(l, Column::Id));
    CHECK(tl::canMoveDown(l, Column::Id));
    CHECK(!tl::canMoveDown(l, Column::SelectedHeading));   // the last column of the default order
}

void testReset() {
    tl::Layout l = tl::parseLayout("note,altitude,callsign,id,squawk");
    CHECK(!tl::isDefault(l));
    tl::resetLayout(l);
    CHECK(tl::isDefault(l));
    CHECK(allKeys(l) == allKeys(tl::defaultLayout()));
    CHECK(l.unknown.empty());
    CHECK(tl::formatLayout(l).empty());
    // A layout that only LOOKS like the default (all spelled out) is default too.
    CHECK(tl::isDefault(tl::parseLayout("callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,note")));
    CHECK(tl::formatLayout(tl::parseLayout("callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,note")).empty());
}

void testCells() {
    using cascade::core::access::UnitSystem;
    using cascade::core::access::ObjectKind;
    tl::CellInput in;
    in.label = "BAW123";
    in.id = "4CA2B1";
    in.note = "42 km 270";
    in.altM = 10668.0;          // 35000 ft
    in.speedMps = 231.5;        // 450 kt
    in.courseDeg = 45.0;
    in.distanceKm = 42.4;
    in.bearingDeg = 270.2;
    in.ageMs = 5400;
    const UnitSystem a = UnitSystem::Automatic;
    const ObjectKind k = ObjectKind::Aircraft;
    CHECK(tl::cellText(Column::Callsign, in, a, k) == "BAW123");
    CHECK(tl::cellText(Column::Id, in, a, k) == "4CA2B1");
    CHECK(tl::cellText(Column::Note, in, a, k) == "42 km 270");
    CHECK(tl::cellText(Column::Altitude, in, a, k) == "35000 ft");
    CHECK(tl::cellText(Column::Speed, in, a, k) == "450 kt");
    CHECK(tl::cellText(Column::Course, in, a, k) == "045");
    CHECK(tl::cellText(Column::Distance, in, a, k) == "42 km");
    CHECK(tl::cellText(Column::Bearing, in, a, k) == "270");
    CHECK(tl::cellText(Column::Seen, in, a, k) == "5 s");
    in.ageMs = 125000;
    CHECK(tl::cellText(Column::Seen, in, a, k) == "2 min");
    in.ageMs = 0;
    CHECK(tl::cellText(Column::Seen, in, a, k) == "0 s");
    // The user's unit choice is honoured.
    CHECK(tl::cellText(Column::Altitude, in, UnitSystem::Metric, k) == "10668 m");
    CHECK(tl::cellText(Column::Distance, in, UnitSystem::Metric, k) == "42 km");
    // Not reported = an empty cell, never a made-up figure.
    const double nan = std::numeric_limits<double>::quiet_NaN();
    in.altM = nan; in.speedMps = nan; in.courseDeg = nan; in.distanceKm = nan; in.bearingDeg = nan;
    CHECK(tl::cellText(Column::Altitude, in, a, k).empty());
    CHECK(tl::cellText(Column::Speed, in, a, k).empty());
    CHECK(tl::cellText(Column::Course, in, a, k).empty());
    CHECK(tl::cellText(Column::Distance, in, a, k).empty());
    CHECK(tl::cellText(Column::Bearing, in, a, k).empty());
    // 359.6 rounds to 360, which is written as 000 (north), never "360".
    in.courseDeg = 359.6;
    CHECK(tl::cellText(Column::Course, in, a, k) == "000");
    CHECK(tl::cellText(static_cast<Column>(42), in, a, k).empty());
}

// THE THREE COLUMNS OF 0.99.121 (a tester on 0.99.120: "VR is the one I would like the most").
void testNewColumnKeysAndDefaults() {
    // Stable keys: they are in users' files from the first save that names them, never rename them.
    CHECK(std::string(tl::columnKey(Column::VerticalRate)) == "vertical_rate");
    CHECK(std::string(tl::columnKey(Column::SelectedAltitude)) == "selected_altitude");
    CHECK(std::string(tl::columnKey(Column::SelectedHeading)) == "selected_heading");
    CHECK(std::string(tl::columnHeading(Column::VerticalRate)) == "Vertical rate");
    CHECK(std::string(tl::columnHeading(Column::SelectedAltitude)) == "Selected altitude");
    CHECK(std::string(tl::columnHeading(Column::SelectedHeading)) == "Selected heading");
    // APPENDED: the first nine keep their numbers (a saved or remembered index is an index into this order).
    CHECK(static_cast<int>(Column::Note) == 8);
    CHECK(static_cast<int>(Column::VerticalRate) == 9);
    CHECK(static_cast<int>(Column::SelectedAltitude) == 10);
    CHECK(static_cast<int>(Column::SelectedHeading) == 11);
    CHECK(tl::kColumnCount == 12);
    // OFF BY DEFAULT, and not locked, so the default list is today's list.
    for (Column c : {Column::VerticalRate, Column::SelectedAltitude, Column::SelectedHeading}) {
        CHECK(!tl::defaultShown(c));
        CHECK(!tl::columnLocked(c));
    }
    CHECK(shownKeys(tl::defaultLayout()) == "callsign,id,note");
    CHECK(tl::formatLayout(tl::defaultLayout()).empty());
}

void testNewColumnsChoosableAndSaved() {
    tl::Layout l = tl::defaultLayout();
    CHECK(tl::setShown(l, Column::VerticalRate, true));
    CHECK(tl::setShown(l, Column::SelectedAltitude, true));
    CHECK(tl::setShown(l, Column::SelectedHeading, true));
    CHECK(shownKeys(l) == "callsign,id,note,vertical_rate,selected_altitude,selected_heading");
    CHECK(tl::moveColumn(l, Column::VerticalRate, -1));
    const std::string saved = tl::formatLayout(l);
    CHECK(saved == "callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,vertical_rate,note,selected_altitude,selected_heading");
    const tl::Layout back = tl::parseLayout(saved);
    CHECK(everyColumnOnce(back));
    CHECK(allKeys(back) == allKeys(l));
    CHECK(tl::formatLayout(back) == saved);
    CHECK(back.unknown.empty());
}

// A LAYOUT WRITTEN BY 0.99.120 (nine columns) LOADS UNCHANGED: every choice and the order it had stand, and the three new columns come in after
// them, hidden.
void testLayoutOfThe0120BuildLoadsUnchanged() {
    const std::string old = "id,callsign,altitude,-speed,course,-distance,-bearing,seen,-note";
    const tl::Layout l = tl::parseLayout(old);
    CHECK(everyColumnOnce(l));
    CHECK(shownKeys(l) == "id,callsign,altitude,course,seen");
    CHECK(allKeys(l) == old + ",-vertical_rate,-selected_altitude,-selected_heading");
    CHECK(l.unknown.empty());
    // and saved again it is the same choice (the three new names are written, hidden, which a 0.99.120 build keeps as names it does not know)
    CHECK(shownKeys(tl::parseLayout(tl::formatLayout(l))) == shownKeys(l));
    // the 0.99.120 default saves as "" and is still the default
    CHECK(tl::isDefault(tl::parseLayout("callsign,id,-altitude,-speed,-course,-distance,-bearing,-seen,note")));
    // a 0.99.120 build's hand-kept unknown names are still kept beside the new known ones
    const tl::Layout withUnknown = tl::parseLayout("callsign,id,squawk,vertical_rate");
    CHECK(withUnknown.unknown.size() == 1u && withUnknown.unknown[0] == "squawk");
    CHECK(shownKeys(withUnknown) == "callsign,id,vertical_rate,note");
}

void testVerticalRateCell() {
    using cascade::core::access::UnitSystem;
    using cascade::core::access::ObjectKind;
    tl::CellInput in;
    const ObjectKind k = ObjectKind::Aircraft;
    const double nan = std::numeric_limits<double>::quiet_NaN();
    // unknown is an EMPTY cell, as every other column's is
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k).empty());
    CHECK(tl::cellText(Column::SelectedAltitude, in, UnitSystem::Automatic, k).empty());
    CHECK(tl::cellText(Column::SelectedHeading, in, UnitSystem::Automatic, k).empty());
    in.verticalRateMps = nan;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k).empty());
    // climbing: 1500 ft/min = 7.62 m/s, with a plain "+"; the unit goes with the altitude's (feet, so feet per minute)
    in.verticalRateMps = 7.62;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k) == "+1500 ft/min");
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Aviation, k) == "+1500 ft/min");
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Imperial, k) == "+1500 ft/min");
    // coming down: a plain "-"
    in.verticalRateMps = -4.064;   // 800 ft/min
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k) == "-800 ft/min");
    // level, or so slow it rounds to nothing: no sign, never "-0"
    in.verticalRateMps = 0.0;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k) == "0 ft/min");
    in.verticalRateMps = -0.001;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k) == "0 ft/min");
    // where the altitude is in metres the rate is in metres per second
    in.verticalRateMps = 7.62;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Metric, k) == "+7.6 m/s");
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Nautical, k) == "+7.6 m/s");
    in.verticalRateMps = -0.04;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Metric, k) == "0.0 m/s");
    // and it follows the ALTITUDE's choice for what the target is: a satellite's altitude is in km, so its rate is in km/s
    in.verticalRateMps = 250.0;
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, ObjectKind::Satellite) == "+0.25 km/s");
    // infinity is not a reading
    in.verticalRateMps = std::numeric_limits<double>::infinity();
    CHECK(tl::cellText(Column::VerticalRate, in, UnitSystem::Automatic, k).empty());
}

void testSelectedCells() {
    using cascade::core::access::UnitSystem;
    using cascade::core::access::ObjectKind;
    tl::CellInput in;
    const ObjectKind k = ObjectKind::Aircraft;
    in.selectedAltM = 10668.0;      // FL350
    in.selectedHeadingDeg = 45.0;
    CHECK(tl::cellText(Column::SelectedAltitude, in, UnitSystem::Automatic, k) == "35000 ft");
    CHECK(tl::cellText(Column::SelectedAltitude, in, UnitSystem::Metric, k) == "10668 m");
    CHECK(tl::cellText(Column::SelectedHeading, in, UnitSystem::Automatic, k) == "045");
    in.selectedHeadingDeg = 359.6;   // written as 000 (north), never "360"
    CHECK(tl::cellText(Column::SelectedHeading, in, UnitSystem::Automatic, k) == "000");
    in.selectedHeadingDeg = 0.0;     // a real heading, not "unknown"
    CHECK(tl::cellText(Column::SelectedHeading, in, UnitSystem::Automatic, k) == "000");
    in.selectedAltM = 0.0;           // a real altitude too
    CHECK(tl::cellText(Column::SelectedAltitude, in, UnitSystem::Automatic, k) == "0 ft");
    // the other columns do not read the new values and the new ones do not read the old
    in.altM = 1000.0; in.courseDeg = 90.0; in.bearingDeg = 180.0;
    in.selectedHeadingDeg = 270.0;
    CHECK(tl::cellText(Column::SelectedHeading, in, UnitSystem::Automatic, k) == "270");
    CHECK(tl::cellText(Column::Course, in, UnitSystem::Automatic, k) == "090");
    CHECK(tl::cellText(Column::Bearing, in, UnitSystem::Automatic, k) == "180");
}

void testObjectKind() {
    using cascade::core::access::ObjectKind;
    // Held to the ABI's own numbers, so the copy in the header cannot drift.
    CHECK(tl::objectKindOfTrack(CASCADE_TRACK_AIRCRAFT) == ObjectKind::Aircraft);
    CHECK(tl::objectKindOfTrack(CASCADE_TRACK_VESSEL) == ObjectKind::Vessel);
    CHECK(tl::objectKindOfTrack(CASCADE_TRACK_SATELLITE) == ObjectKind::Satellite);
    CHECK(tl::objectKindOfTrack(CASCADE_TRACK_STATION) == ObjectKind::Other);
    CHECK(tl::objectKindOfTrack(CASCADE_TRACK_UNKNOWN) == ObjectKind::Other);
    CHECK(tl::objectKindOfTrack(77u) == ObjectKind::Other);
    // A satellite's altitude reads in km under Automatic, an aircraft's in ft.
    tl::CellInput in;
    in.altM = 420000.0;
    CHECK(tl::cellText(Column::Altitude, in, cascade::core::access::UnitSystem::Automatic, ObjectKind::Satellite) == "420 km");
}

}  // namespace

int main() {
    testDefault();
    testRoundTrip();
    testUnknownNames();
    testEmptyAndJunk();
    testMissingNamesKeepChoice();
    testLocked();
    testReorder();
    testReset();
    testCells();
    testNewColumnKeysAndDefaults();
    testNewColumnsChoosableAndSaved();
    testLayoutOfThe0120BuildLoadsUnchanged();
    testVerticalRateCell();
    testSelectedCells();
    testObjectKind();
    return testSummary("test_track_list_columns");
}
