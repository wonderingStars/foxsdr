// track_list_columns.hpp - which columns the map page's target list shows, in
// what order, and the one line of text that choice is saved as.
//
// WHY THIS EXISTS. The owner (2026-12-01): "on the ADS-B airplane plugin we
// need it so you can customize the columns". The aircraft list is the HOST's,
// not the plugin's: every track source (ADS-B, AIS, APRS, satellites) hands its
// targets over as CascadeTrack and the map page lists them. Until 0.99.118 the
// list had fixed columns (Slint: Callsign, ID, Note; the classic window:
// Callsign, ID and a details button). The host already knows more about every
// row - altitude, speed, course, distance, bearing and how long since it was
// heard - so those become columns the user can tick, and every column can be
// moved up or down in the order. THREE MORE (0.99.121, a tester's request: "VR is the one
// I would like the most as I like to easily see if a plane is climbing or coming in"):
// Vertical rate, Selected altitude and Selected heading. Unlike the others they are not
// something the host measures: a source gives them (plugin_abi.h CASCADE_CAP_TRACK_EXTRA,
// read by core/plugin_ui_data.hpp trackExtraView), and a row whose source gives none
// shows an empty cell. They are off by default.
//
// BOTH WINDOWS USE THIS FILE AND ONE SETTINGS KEY (AppConfig::mapListColumns),
// so a choice made in one is the choice in the other.
//
// THE SAVED TEXT. Column names, comma-separated, left to right; a leading '-'
// marks a hidden column: "callsign,id,altitude,-speed,...". It is in a file
// the user can edit, and it may have been written by an OLDER or a NEWER build,
// so the reader is forgiving and the rules are:
//   - EMPTY (or nothing recognisable) is the default list.
//   - A known name takes the place it is written in; its first mention wins.
//   - CALLSIGN AND ID ARE ALWAYS SHOWN. They are what a row IS (the callsign,
//     or the address until a callsign is heard): a list without them is a list
//     of numbers belonging to nothing. A '-' on either is ignored.
//   - A known column the text does not name (one a LATER build added) is added
//     after the named ones with its default tick, so the user's choice is never
//     wiped by an upgrade.
//   - A well-formed name this build does not know (a NEWER build's column) is
//     KEPT, in order, and written back at the end, so going back a version and
//     forward again loses nothing. Bounded: at most kMaxUnknownNames names of at
//     most kMaxNameChars characters, and the whole text at most kMaxLayoutChars.
//   - Anything else (spaces inside a name, punctuation, control bytes) is junk
//     and dropped.
//   - A layout that equals the default saves as "", so the key stays empty for
//     everyone who never changed it and a later change of default reaches them.
//
// PURE: no window, no settings store, no clock. Everything here is tested in
// tests/test_track_list_columns.cpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/access_units.hpp"
#include "core/i18n.hpp"  // FOX_TR_NOOP only: the headings are catalogue keys

namespace cascade::core::tracklist {

// The order here is the DEFAULT ORDER. Append new columns at the end (before
// nothing): a saved layout that predates one gets it after its own columns.
enum class Column : int { Callsign = 0, Id, Altitude, Speed, Course, Distance, Bearing, Seen, Note, VerticalRate, SelectedAltitude, SelectedHeading };
inline constexpr int kColumnCount = 12;

inline constexpr std::size_t kMaxUnknownNames = 16;
inline constexpr std::size_t kMaxNameChars = 24;
inline constexpr std::size_t kMaxLayoutChars = 512;

struct Entry {
    Column col = Column::Callsign;
    bool shown = true;
};

struct Layout {
    std::vector<Entry> entries;        // every known column exactly once, in the user's order
    std::vector<std::string> unknown;  // well-formed names a newer build wrote, kept verbatim ("-squawk" keeps its '-')
};

// What a row knows. Distances and angles are NaN when not known.
struct CellInput {
    std::string label;  // the callsign, or the id until one is heard
    std::string id;
    std::string note;   // the list's own note: "42 km 270", "estimated", "no position yet"
    double altM = std::nan("");
    double speedMps = std::nan("");
    double courseDeg = std::nan("");
    double distanceKm = std::nan("");
    double bearingDeg = std::nan("");
    std::uint64_t ageMs = 0;
    // From the source's CASCADE_CAP_TRACK_EXTRA (0.99.121), NaN when it gives none or the value is stale (trackExtraView).
    double verticalRateMps = std::nan("");     // metres per second, positive = climbing
    double selectedAltM = std::nan("");        // what the autopilot is set to, metres
    double selectedHeadingDeg = std::nan("");  // what the autopilot is set to, degrees true
};

inline bool validColumn(Column c) {
    const int i = static_cast<int>(c);
    return i >= 0 && i < kColumnCount;
}

// The name in the saved text. NEVER RENAME ONE: it is in users' files.
inline const char* columnKey(Column c) {
    switch (c) {
        case Column::Callsign: return "callsign";
        case Column::Id: return "id";
        case Column::Altitude: return "altitude";
        case Column::Speed: return "speed";
        case Column::Course: return "course";
        case Column::Distance: return "distance";
        case Column::Bearing: return "bearing";
        case Column::Seen: return "seen";
        case Column::Note: return "note";
        case Column::VerticalRate: return "vertical_rate";
        case Column::SelectedAltitude: return "selected_altitude";
        case Column::SelectedHeading: return "selected_heading";
    }
    return "";
}

// The heading, in English; the caller translates it (tr()).
inline const char* columnHeading(Column c) {
    switch (c) {
        case Column::Callsign: return FOX_TR_NOOP("Callsign");
        case Column::Id: return FOX_TR_NOOP("ID");
        case Column::Altitude: return FOX_TR_NOOP("Altitude");
        case Column::Speed: return FOX_TR_NOOP("Speed");
        case Column::Course: return FOX_TR_NOOP("Course");
        case Column::Distance: return FOX_TR_NOOP("Distance");
        case Column::Bearing: return FOX_TR_NOOP("Bearing");
        case Column::Seen: return FOX_TR_NOOP("Seen");
        case Column::Note: return FOX_TR_NOOP("Note");
        case Column::VerticalRate: return FOX_TR_NOOP("Vertical rate");
        case Column::SelectedAltitude: return FOX_TR_NOOP("Selected altitude");
        case Column::SelectedHeading: return FOX_TR_NOOP("Selected heading");
    }
    return "";
}

// The column a saved name stands for; false for any other text.
inline bool columnFromKey(const std::string& key, Column& out) {
    for (int i = 0; i < kColumnCount; ++i) {
        if (key == columnKey(static_cast<Column>(i))) { out = static_cast<Column>(i); return true; }
    }
    return false;
}

inline bool columnLocked(Column c) { return c == Column::Callsign || c == Column::Id; }

inline bool defaultShown(Column c) { return c == Column::Callsign || c == Column::Id || c == Column::Note; }

inline Layout defaultLayout() {
    Layout l;
    l.entries.reserve(kColumnCount);
    for (int i = 0; i < kColumnCount; ++i) {
        const Column c = static_cast<Column>(i);
        l.entries.push_back({c, defaultShown(c)});
    }
    return l;
}

inline bool isDefault(const Layout& l) {
    if (!l.unknown.empty() || l.entries.size() != static_cast<std::size_t>(kColumnCount)) { return false; }
    for (int i = 0; i < kColumnCount; ++i) {
        const Entry& e = l.entries[static_cast<std::size_t>(i)];
        if (e.col != static_cast<Column>(i) || e.shown != defaultShown(e.col)) { return false; }
    }
    return true;
}

namespace detail {

inline bool nameChar(char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
}

inline int indexOf(const Layout& l, Column c) {
    for (std::size_t i = 0; i < l.entries.size(); ++i) {
        if (l.entries[i].col == c) { return static_cast<int>(i); }
    }
    return -1;
}

}  // namespace detail

inline Layout parseLayout(const std::string& textIn) {
    Layout l;
    bool have[kColumnCount] = {};
    // Bounded first: a hand edit gone wrong cannot make the loop or the result big.
    const std::string text = textIn.size() > kMaxLayoutChars * 4 ? textIn.substr(0, kMaxLayoutChars * 4) : textIn;
    std::size_t at = 0;
    while (at <= text.size()) {
        std::size_t comma = text.find(',', at);
        if (comma == std::string::npos) { comma = text.size(); }
        std::string tok = text.substr(at, comma - at);
        at = comma + 1;
        // trim spaces, fold case
        std::size_t b = 0, e = tok.size();
        while (b < e && (tok[b] == ' ' || tok[b] == '\t')) { ++b; }
        while (e > b && (tok[e - 1] == ' ' || tok[e - 1] == '\t')) { --e; }
        tok = tok.substr(b, e - b);
        for (char& ch : tok) { if (ch >= 'A' && ch <= 'Z') { ch = static_cast<char>(ch - 'A' + 'a'); } }
        bool hidden = false;
        std::string name = tok;
        if (!name.empty() && name[0] == '-') { hidden = true; name.erase(0, 1); }
        if (name.empty() || name.size() > kMaxNameChars) { continue; }
        bool clean = true;
        for (char ch : name) { if (!detail::nameChar(ch)) { clean = false; break; } }
        if (!clean) { continue; }   // junk: dropped
        int known = -1;
        for (int i = 0; i < kColumnCount; ++i) {
            if (name == columnKey(static_cast<Column>(i))) { known = i; break; }
        }
        if (known >= 0) {
            if (have[known]) { continue; }   // first mention wins
            have[known] = true;
            const Column c = static_cast<Column>(known);
            l.entries.push_back({c, columnLocked(c) ? true : !hidden});
        } else if (l.unknown.size() < kMaxUnknownNames) {
            const std::string kept = hidden ? "-" + name : name;
            bool dup = false;
            for (const std::string& u : l.unknown) { if (u == kept || u == name || u == "-" + name) { dup = true; break; } }
            if (!dup) { l.unknown.push_back(kept); }
        }
    }
    // Every column the text did not name, after the named ones, with its default tick.
    for (int i = 0; i < kColumnCount; ++i) {
        if (!have[i]) {
            const Column c = static_cast<Column>(i);
            l.entries.push_back({c, defaultShown(c)});
        }
    }
    return l;
}

inline std::string formatLayout(const Layout& l) {
    if (isDefault(l)) { return std::string(); }
    std::string out;
    for (const Entry& e : l.entries) {
        if (!validColumn(e.col)) { continue; }
        if (!out.empty()) { out += ","; }
        if (!e.shown && !columnLocked(e.col)) { out += "-"; }
        out += columnKey(e.col);
    }
    for (const std::string& u : l.unknown) {
        if (out.size() + 1 + u.size() > kMaxLayoutChars) { break; }
        out += ",";
        out += u;
    }
    return out;
}

inline std::vector<Column> shownColumns(const Layout& l) {
    std::vector<Column> out;
    for (const Entry& e : l.entries) {
        if (validColumn(e.col) && (e.shown || columnLocked(e.col))) { out.push_back(e.col); }
    }
    return out;
}

// Ticks or unticks a column. False when nothing changed: a locked column, an
// unknown one, or the tick it already has.
inline bool setShown(Layout& l, Column c, bool shown) {
    if (!validColumn(c) || columnLocked(c)) { return false; }
    const int i = detail::indexOf(l, c);
    if (i < 0 || l.entries[static_cast<std::size_t>(i)].shown == shown) { return false; }
    l.entries[static_cast<std::size_t>(i)].shown = shown;
    return true;
}

inline bool canMoveUp(const Layout& l, Column c) { return validColumn(c) && detail::indexOf(l, c) > 0; }

inline bool canMoveDown(const Layout& l, Column c) {
    const int i = validColumn(c) ? detail::indexOf(l, c) : -1;
    return i >= 0 && i + 1 < static_cast<int>(l.entries.size());
}

// One place up (step -1) or down (step +1). False at an end, for any other step,
// or for a column that is not there.
inline bool moveColumn(Layout& l, Column c, int step) {
    if (step != -1 && step != 1) { return false; }
    if (step == -1 ? !canMoveUp(l, c) : !canMoveDown(l, c)) { return false; }
    const int i = detail::indexOf(l, c);
    std::swap(l.entries[static_cast<std::size_t>(i)], l.entries[static_cast<std::size_t>(i + step)]);
    return true;
}

inline void resetLayout(Layout& l) { l = defaultLayout(); }

// What a CascadeTrack's `kind` (CASCADE_TRACK_*: 1 aircraft, 2 vessel, 3 station, 4 satellite; plugin_abi.h) is, for the units: the
// rule mapj_logic.cpp objectKindOf uses. Copied as numbers so this header needs no ABI header; the test holds them to plugin_abi.h.
inline access::ObjectKind objectKindOfTrack(std::uint32_t kind) {
    switch (kind) {
        case 1u: return access::ObjectKind::Aircraft;
        case 2u: return access::ObjectKind::Vessel;
        case 4u: return access::ObjectKind::Satellite;
        default: return access::ObjectKind::Other;
    }
}

// THE VERTICAL RATE AS A PERSON READS IT: a plain sign and a number, "+1500 ft/min" climbing, "-800 ft/min" coming down, "0 ft/min" level. The unit
// goes with the altitude's (access_units.hpp unitFor): feet per minute where the altitude is in feet (an aircraft under Automatic, Imperial
// and Aviation), metres per second where it is in metres, kilometres per second where it is in kilometres. Nothing that rounds to zero carries a
// sign. Unknown (NaN) is an empty cell.
inline std::string verticalRateText(access::UnitSystem units, access::ObjectKind kind, double mps) {
    if (!std::isfinite(mps)) { return std::string(); }
    const access::Unit lengthUnit = access::unitFor(units, kind, access::Quantity::Altitude);
    double v = 0.0;
    int decimals = 0;
    const char* unit = "m/s";
    if (lengthUnit == access::Unit::Foot) { v = access::fromBase(access::Unit::Foot, mps) * 60.0; unit = "ft/min"; }
    else if (lengthUnit == access::Unit::Kilometre) { v = mps / 1000.0; decimals = 2; unit = "km/s"; }
    else { v = mps; decimals = 1; unit = "m/s"; }
    const double scale = std::pow(10.0, decimals);
    const double rounded = std::round(std::fabs(v) * scale) / scale;
    char buf[64];
    if (rounded == 0.0) { std::snprintf(buf, sizeof buf, "%.*f %s", decimals, 0.0, unit); }
    else { std::snprintf(buf, sizeof buf, "%c%.*f %s", v < 0.0 ? '-' : '+', decimals, rounded, unit); }
    return buf;
}

// The text of one cell. Units follow the user's unit choice and what the
// target is (a satellite's altitude in km, an aircraft's in ft under
// Automatic): core/access_units.hpp's rules, the same ones the map's words use.
// Unknown values are an EMPTY cell, never a made-up figure.
inline std::string cellText(Column c, const CellInput& in, access::UnitSystem units, access::ObjectKind kind) {
    char buf[48];
    switch (c) {
        case Column::Callsign: return in.label;
        case Column::Id: return in.id;
        case Column::Note: return in.note;
        case Column::Altitude:
            return access::text(access::quantify(units, kind, access::Quantity::Altitude, in.altM));
        case Column::Speed:
            return access::text(access::quantify(units, kind, access::Quantity::Speed, in.speedMps));
        case Column::Distance:
            return access::text(access::quantify(units, kind, access::Quantity::Distance, in.distanceKm * 1000.0));
        case Column::VerticalRate: return verticalRateText(units, kind, in.verticalRateMps);
        case Column::SelectedAltitude:
            return access::text(access::quantify(units, kind, access::Quantity::Altitude, in.selectedAltM));
        case Column::Course:
        case Column::Bearing:
        case Column::SelectedHeading: {
            const double deg = c == Column::Course ? in.courseDeg : c == Column::Bearing ? in.bearingDeg : in.selectedHeadingDeg;
            if (!std::isfinite(deg)) { return std::string(); }
            double r = std::fmod(std::round(deg), 360.0);
            if (r < 0) { r += 360.0; }
            std::snprintf(buf, sizeof buf, "%03.0f", r);
            return buf;
        }
        case Column::Seen: {
            const std::uint64_t s = in.ageMs / 1000u;
            if (s < 60u) { std::snprintf(buf, sizeof buf, "%llu s", static_cast<unsigned long long>(s)); }
            else if (s < 3600u) { std::snprintf(buf, sizeof buf, "%llu min", static_cast<unsigned long long>(s / 60u)); }
            else { std::snprintf(buf, sizeof buf, "%llu h", static_cast<unsigned long long>(s / 3600u)); }
            return buf;
        }
    }
    return std::string();
}

}  // namespace cascade::core::tracklist
