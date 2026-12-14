// Tests for gui/track_metrics.hpp - the pure half of the map's three
// receiver-relative features: the great-circle range and bearing behind the
// track table's DISTANCE and BEARING columns (and the slant range, which for
// anything in orbit is a different number entirely), the altitude band that
// decides a marker's colour, and the per-bearing coverage accumulator.
//
// WHY THE GEODESY IS CHECKED TWO WAYS. The axis-aligned pairs (due north, due
// east on the equator, across the antimeridian) have analytic answers - the
// distance is the radius times the angle in radians and the bearing is exactly
// 0 or 90 - so those are asserted against the arithmetic rather than against a
// number somebody remembered. The oblique southern-hemisphere pair has no such
// closed form, so it is cross-checked against the SPHERICAL LAW OF COSINES
// computed here in the test: a different derivation of the same quantity, which
// is the only cross-check that can catch a haversine with a sign or a factor
// wrong, since a remembered constant would only prove the memory.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "gui/track_metrics.hpp"
#include "test_check.hpp"

using cascade::gui::altBandStyle;
using cascade::gui::altitudeBandIndex;
using cascade::gui::CoverageMap;
using cascade::gui::coverageLimitKm;
using cascade::gui::coverageVertex;
using cascade::gui::CoverageVertex;
using cascade::gui::kLineOfSightCoverageKm;
using cascade::gui::recordCoverage;
using cascade::gui::destinationPoint;
using cascade::gui::greatCircleKm;
using cascade::gui::initialBearingDeg;
using cascade::gui::LatLon;
using cascade::gui::lonDeltaDeg;
using cascade::gui::kAltBandCount;
using cascade::gui::sortTrackRows;
using cascade::gui::TrackRow;
using cascade::gui::TrackSortKey;

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kR = 6371.0;

double deg2rad(double d) { return d * kPi / 180.0; }

// An INDEPENDENT distance: the spherical law of cosines, which shares no term
// with the haversine under test. It is the formula haversine replaced (it loses
// precision at small separations), so it is only used here on a pair hundreds
// of kilometres apart, where it is accurate to well under a metre.
double lawOfCosinesKm(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = deg2rad(lat1);
    const double p2 = deg2rad(lat2);
    const double dl = deg2rad(lon2 - lon1);
    double c = std::sin(p1) * std::sin(p2) + std::cos(p1) * std::cos(p2) * std::cos(dl);
    if (c > 1.0) { c = 1.0; }
    if (c < -1.0) { c = -1.0; }
    return kR * std::acos(c);
}

// One degree of arc on this sphere, which is what the axis-aligned expectations
// are built from rather than from a recalled "111 km".
const double kKmPerDegree = kR * kPi / 180.0;

// Bounds-safe row access, so an assertion about row i still RUNS - and fails -
// when the sort produced fewer rows than it should have, instead of vanishing
// inside an `if (i < size)` and quietly shrinking the check tally.
TrackRow rowAt(const std::vector<TrackRow>& rows, std::size_t i) {
    if (i < rows.size()) { return rows[i]; }
    return TrackRow{};
}

// The ids of a row vector in order, compared as a WHOLE value: an order
// assertion that compares element by element under a size guard is an
// assertion that disappears when the size is wrong.
std::vector<std::string> idsOf(const std::vector<TrackRow>& rows) {
    std::vector<std::string> out;
    out.reserve(rows.size());
    for (const TrackRow& r : rows) { out.push_back(r.id); }
    return out;
}

TrackRow makeRow(const char* id, const char* label, double altM, double speedMps,
                 double courseDeg, double distanceKm, double bearingDeg,
                 std::uint64_t ageMs, std::size_t source) {
    TrackRow r;
    r.id = id;
    r.label = label;
    r.altM = altM;
    r.speedMps = speedMps;
    r.courseDeg = courseDeg;
    r.distanceKm = distanceKm;
    r.bearingDeg = bearingDeg;
    r.ageMs = ageMs;
    r.source = source;
    return r;
}

const double kNaN = std::numeric_limits<double>::quiet_NaN();

// --- how far apart two band colours actually are ------------------------------
//
// WHY LAB AND NOT A CHANNEL COMPARE. The aviation palette's test asserts only
// that no two bands are byte-identical, which passes for two colours a reader
// cannot tell apart on a six-pixel marker. The orbital ladder's header states
// measured separations - it claims its closest pair is no closer than the
// closest pair of the palette that already shipped - and a stated measurement
// that nothing checks is a number that rots. So the conversion is done here,
// in the test, from the same sRGB the styles carry.
//
// CIE Lab with the D65 white point, and the 1976 distance. Not the 2000
// refinement: dE76 over-weights saturated blues, which makes it the
// CONSERVATIVE choice for a palette whose upper half is blue and violet - it
// reports those pairs as further apart than a reader finds them, so an
// assertion that passes under dE76 is not passing because the metric was
// generous where this palette needed it.
double srgbToLinear(double c) {
    c /= 255.0;
    return (c <= 0.04045) ? (c / 12.92) : std::pow((c + 0.055) / 1.055, 2.4);
}

struct Lab { double l, a, b; };

Lab toLab(int r8, int g8, int b8) {
    const double r = srgbToLinear(r8);
    const double g = srgbToLinear(g8);
    const double b = srgbToLinear(b8);
    const double X = r * 0.4124564 + g * 0.3575761 + b * 0.1804375;
    const double Y = r * 0.2126729 + g * 0.7151522 + b * 0.0721750;
    const double Z = r * 0.0193339 + g * 0.1191920 + b * 0.9503041;
    const double xn = 0.95047, yn = 1.0, zn = 1.08883;
    const auto f = [](double t) {
        const double d = 6.0 / 29.0;
        return (t > d * d * d) ? std::pow(t, 1.0 / 3.0) : (t / (3.0 * d * d) + 4.0 / 29.0);
    };
    const double fx = f(X / xn), fy = f(Y / yn), fz = f(Z / zn);
    return Lab{116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz)};
}

double deltaE76(const cascade::gui::AltBandStyle& a, int r, int g, int b) {
    const Lab la = toLab(a.r, a.g, a.b);
    const Lab lb = toLab(r, g, b);
    return std::sqrt((la.l - lb.l) * (la.l - lb.l) + (la.a - lb.a) * (la.a - lb.a) +
                     (la.b - lb.b) * (la.b - lb.b));
}

double deltaE76(const cascade::gui::AltBandStyle& a, const cascade::gui::AltBandStyle& b) {
    return deltaE76(a, b.r, b.g, b.b);
}

// An INDEPENDENT destination point, by 3-D vector arithmetic rather than by the
// spherical-trig direct formula under test. The start point, the local east and
// north unit vectors and the initial direction of travel are built as Cartesian
// vectors and the destination is P*cos(delta) + D*sin(delta) - a derivation that
// shares no trigonometric identity with the asin/atan2 pair in
// destinationPoint, so a sign or a swapped term in one cannot hide in the
// other. This is the same trick lawOfCosinesKm plays on the haversine.
std::pair<double, double> destVectorForm(double latDeg, double lonDeg, double bearingDeg,
                                         double km) {
    const double p = deg2rad(latDeg);
    const double l = deg2rad(lonDeg);
    const double b = deg2rad(bearingDeg);
    const double d = km / kR;
    const double P[3] = {std::cos(p) * std::cos(l), std::cos(p) * std::sin(l), std::sin(p)};
    const double E[3] = {-std::sin(l), std::cos(l), 0.0};
    const double N[3] = {-std::sin(p) * std::cos(l), -std::sin(p) * std::sin(l), std::cos(p)};
    double Q[3];
    for (int i = 0; i < 3; ++i) {
        const double dir = N[i] * std::cos(b) + E[i] * std::sin(b);
        Q[i] = P[i] * std::cos(d) + dir * std::sin(d);
    }
    return {std::asin(Q[2]) * 180.0 / kPi, std::atan2(Q[1], Q[0]) * 180.0 / kPi};
}

// --- the target detail block --------------------------------------------------
//
// WHY IT IS TESTED AT ALL. The block used to be two hand-written runs of
// ImGui::Text - one in the map's hover tooltip, one in the flight list - and
// they had already drifted: the altitude band, the units and the registry
// fields each changed in one copy and not the other. Nothing about that was
// reachable from a test, because the strings only existed inside the drawing
// call. buildTrackDetailLines produces them as data, which is what makes the
// wording and the units - the two things a user actually complains about -
// assertable.

using cascade::gui::buildTrackDetailLines;
using cascade::gui::TrackDetailInput;
using cascade::gui::TrackDetailLine;
using cascade::gui::TrackKind;

std::vector<std::string> detailTexts(const std::vector<TrackDetailLine>& lines) {
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (const TrackDetailLine& l : lines) { out.push_back(l.text); }
    return out;
}

// How many lines are followed by a rule. A rule with nothing above it is the
// failure mode the registry block has: a plugin that answers "not in my data"
// emits no lines, and the separator must go with them.
std::size_t detailSeparatorCount(const std::vector<TrackDetailLine>& lines) {
    std::size_t n = 0;
    for (const TrackDetailLine& l : lines) {
        if (l.separatorAfter) { ++n; }
    }
    return n;
}

bool detailHasText(const std::vector<TrackDetailLine>& lines, const std::string& text) {
    const std::vector<std::string> t = detailTexts(lines);
    return std::find(t.begin(), t.end(), text) != t.end();
}

// True when any line STARTS with `prefix` - for asserting a whole class of line
// is absent ("no range line at all"), which a whole-string compare cannot do.
bool detailHasPrefix(const std::vector<TrackDetailLine>& lines, const std::string& prefix) {
    for (const TrackDetailLine& l : lines) {
        if (l.text.compare(0, prefix.size(), prefix) == 0) { return true; }
    }
    return false;
}

// The aircraft from the owner's screenshot of the block, which is the
// specification this reproduces line for line.
TrackDetailInput exampleAircraft() {
    TrackDetailInput in;
    in.label = "EXS72SD";
    in.id = "406CAB";
    in.source = "ADS-B";
    in.latDeg = 53.71039;
    in.lonDeg = -2.12262;
    // 7848.6 m prints as 7849 m and as 25750 ft, which is the pair on the
    // screenshot - the two figures come from ONE value and one conversion, so
    // a changed conversion factor moves both and cannot pass.
    in.altM = 7848.6;
    in.speedMps = 370.0 / 1.94384;  // 370 kt
    in.courseDeg = 20.0;
    in.ageMs = 14100u;
    in.infoActive = true;
    in.infoKnown = true;
    in.registration = "G-JZHA";
    in.typeCode = "B738";
    in.typeName = "737NG 8K5/W";
    in.operatorName = "Jet2";
    in.country = "United Kingdom";
    return in;
}

// THE ISS AS A SATELLITE PLUGIN REPORTS IT, which is the case every unit in
// the block above is wrong for. Placed one degree of longitude east of a
// receiver on the equator so that the ground distance is analytic - 6371 km
// times pi/180 - and the slant range is the one figure that needs geometry the
// aeroplane never did.
//
// NO TRACK-INFO PLUGIN, on purpose: a registry of aircraft registrations has
// nothing to say about a spacecraft, so the block is the radio half only.
TrackDetailInput exampleSatellite() {
    TrackDetailInput in;
    in.label = "ISS (ZARYA)";
    in.id = "25544";
    in.source = "Satellites";
    in.kind = TrackKind::Satellite;
    in.latDeg = 0.0;
    in.lonDeg = 1.0;
    // 421 km up and 7.66 km/s along, which is where the station actually is.
    in.altM = 421000.0;
    in.speedMps = 7660.0;
    in.courseDeg = 92.0;
    in.ageMs = 2500u;
    in.hasHome = true;
    in.homeLatDeg = 0.0;
    in.homeLonDeg = 0.0;
    return in;
}

void testTrackDetailLines() {
    // --- the owner's example, line for line ----------------------------------
    // THE WHOLE VECTOR IS COMPARED, not a line at a time inside a size guard.
    // A per-line check nested in "if the size is right" SKIPS silently when the
    // size is wrong, which is the one case there was something to report.
    {
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(exampleAircraft());
        const std::vector<std::string> want = {
            "EXS72SD",
            "reg     G-JZHA",
            "type    737NG 8K5/W",
            "oper    Jet2",
            "reg'd   United Kingdom",
            "id      406CAB",
            "from    ADS-B",
            "pos     53.71039, -2.12262",
            "alt     7849 m (25750 ft, 20-30 kft)",
            "speed   370 kt",
            "course  20 deg",
            "age     14.1 s",
        };
        CHECK(detailTexts(lines) == want);
        // The callsign is the heading and nothing else is.
        std::size_t headings = 0;
        for (const TrackDetailLine& l : lines) {
            if (l.heading) { ++headings; }
        }
        CHECK(headings == 1u);
        CHECK(!lines.empty() && lines.front().heading);
        // Two rules: under the callsign, and under the registry block.
        CHECK(detailSeparatorCount(lines) == 2u);
        // Every line here is a known value; none is dimmed.
        std::size_t unknowns = 0;
        for (const TrackDetailLine& l : lines) {
            if (!l.known) { ++unknowns; }
        }
        CHECK(unknowns == 0u);
    }

    // --- the spelled-out type wins over the code -----------------------------
    // "737NG 8K5/W" tells a user what is overhead and "B738" does not; the code
    // is the fallback, not the choice.
    {
        TrackDetailInput in = exampleAircraft();
        in.typeName.clear();
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "type    B738"));
        CHECK(!detailHasText(lines, "type    737NG 8K5/W"));
    }

    // --- no track-info plugin: the registry lines are ABSENT, not empty ------
    // An empty "reg" line would be a claim about the aircraft. "No plugin
    // installed" is a fact about the host and shows as nothing at all.
    {
        TrackDetailInput in = exampleAircraft();
        in.infoActive = false;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(!detailHasPrefix(lines, "reg "));
        CHECK(!detailHasPrefix(lines, "reg'd"));
        CHECK(!detailHasPrefix(lines, "type"));
        CHECK(!detailHasPrefix(lines, "oper"));
        CHECK(!detailHasText(lines, "looking up..."));
        // Only the rule under the callsign is left - no rule with nothing
        // above it.
        CHECK(detailSeparatorCount(lines) == 1u);
        // What the radio heard is untouched by the registry being absent.
        CHECK(detailHasText(lines, "id      406CAB"));
        CHECK(detailHasText(lines, "age     14.1 s"));
    }

    // --- asked, nothing back yet ---------------------------------------------
    {
        TrackDetailInput in = exampleAircraft();
        in.infoKnown = false;
        in.infoPending = true;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "looking up..."));
        CHECK(!detailHasPrefix(lines, "reg "));
        CHECK(detailSeparatorCount(lines) == 2u);
        // Dimmed: it is a state, not a value.
        std::size_t dimmedLookups = 0;
        for (const TrackDetailLine& l : lines) {
            if (l.text == "looking up..." && !l.known) { ++dimmedLookups; }
        }
        CHECK(dimmedLookups == 1u);
    }

    // --- answered "not in my data" -------------------------------------------
    // No lines, and therefore NO RULE either: a separator belonging to a block
    // that emitted nothing would float with nothing above it.
    {
        TrackDetailInput in = exampleAircraft();
        in.infoKnown = false;
        in.infoPending = false;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(!detailHasText(lines, "looking up..."));
        CHECK(!detailHasPrefix(lines, "reg "));
        CHECK(detailSeparatorCount(lines) == 1u);
    }

    // --- unknowns say so, and are dimmed -------------------------------------
    // "0 kt" and "no speed reported" are different facts and must not look the
    // same. The ABI reports the second as NaN.
    {
        TrackDetailInput in = exampleAircraft();
        in.altM = kNaN;
        in.speedMps = kNaN;
        in.courseDeg = kNaN;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "alt     unknown"));
        CHECK(detailHasText(lines, "speed   unknown"));
        CHECK(detailHasText(lines, "course  unknown"));
        // None of them printed as a zero.
        CHECK(!detailHasPrefix(lines, "alt     0"));
        CHECK(!detailHasText(lines, "speed   0 kt"));
        CHECK(!detailHasText(lines, "course  0 deg"));
        std::size_t dimmed = 0;
        for (const TrackDetailLine& l : lines) {
            if (!l.known) { ++dimmed; }
        }
        CHECK(dimmed == 3u);
    }

    // --- RANGE AND BEARING, the pair the three-column list has no room for ---
    // They were added in 0.60.0 to answer "what is nearest me" and the list
    // dropping to three columns must not take them with it. This is where they
    // live now, so this is where they are pinned.
    {
        // No receiver position: no range line at all, rather than a distance
        // measured from the Gulf of Guinea.
        TrackDetailInput in = exampleAircraft();
        in.hasHome = false;
        CHECK(!detailHasPrefix(buildTrackDetailLines(in), "range"));
    }
    {
        // ONE DEGREE OF LONGITUDE ALONG THE EQUATOR, whose distance and
        // bearing are both analytic: 6371 km times pi/180, and exactly due
        // east. Chosen so the assertion is against arithmetic rather than
        // against a number produced by the same call it is checking.
        TrackDetailInput in = exampleAircraft();
        in.latDeg = 0.0;
        in.lonDeg = 1.0;
        in.hasHome = true;
        in.homeLatDeg = 0.0;
        in.homeLonDeg = 0.0;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "range   111.2 km at 90 deg"));
        // And it sits between the course and the age, which is where a reader
        // scanning the block expects it.
        const std::vector<std::string> t = detailTexts(lines);
        const std::size_t iRange = static_cast<std::size_t>(
            std::find(t.begin(), t.end(), "range   111.2 km at 90 deg") - t.begin());
        const std::size_t iCourse = static_cast<std::size_t>(
            std::find(t.begin(), t.end(), "course  20 deg") - t.begin());
        const std::size_t iAge = static_cast<std::size_t>(
            std::find(t.begin(), t.end(), "age     14.1 s") - t.begin());
        CHECK(iCourse < iRange);
        CHECK(iRange < iAge);
        CHECK(iAge < t.size());
    }
    {
        // A TARGET ON TOP OF THE RECEIVER has no bearing from it, and "nan deg"
        // or a fabricated "000 deg" would both be worse than saying so.
        TrackDetailInput in = exampleAircraft();
        in.latDeg = 53.5;
        in.lonDeg = -2.0;
        in.hasHome = true;
        in.homeLatDeg = 53.5;
        in.homeLonDeg = -2.0;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "range   0.0 km, bearing undefined"));
        CHECK(!detailHasPrefix(lines, "range   0.0 km at"));
    }

    // --- A SATELLITE IS NOT DESCRIBED IN AEROPLANE UNITS ---------------------
    //
    // WHAT THIS BLOCK IS FOR. The block had no idea what it was describing, so
    // the ISS came out of it in feet, knots and a great-circle distance:
    // "alt 421000 m (1381234 ft, > 30 kft)", "14890 kt", and a "range" that is
    // the distance to the point on the ground UNDER the station rather than to
    // the station. Three correct numbers, not one of them the quantity a reader
    // takes it for.
    //
    // THE STATION IS ONE DEGREE EAST HERE, not overhead, so the ground distance
    // is a figure - 111.2 km - rather than the zero that several wrong
    // implementations would also produce. Every line is asserted WHOLE, and the
    // exact lines that shipped are asserted ABSENT: a block that emitted both
    // would pass a presence check.
    {
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(exampleSatellite());
        const std::vector<std::string> want = {
            "ISS (ZARYA)",
            "id      25544",
            "from    Satellites",
            "pos     0.00000, 1.00000",
            // Kilometres and the ORBITAL ladder's own band, not feet and a band
            // whose boundary is 9 km for something 421 km up.
            "alt     421000 m (421 km, < 500 km)",
            "speed   7.66 km/s",
            "course  92 deg",
            // 111.2 km along the ground and 436.4 km to the station itself, and
            // the second is the one the word "range" now names. Both figures
            // come from the same pair of coordinates, so a wrong geometry
            // cannot satisfy both.
            "range   436.4 km slant at 90 deg",
            "ground  111.2 km to sub-point",
            "age     2.5 s",
        };
        CHECK(detailTexts(lines) == want);

        // THE EXACT LINES THAT SHIPPED, asserted absent by name. Checking only
        // that the new ones are present would pass a block that emitted both.
        CHECK(!detailHasText(lines, "alt     421000 m (1381234 ft, > 30 kft)"));
        CHECK(!detailHasText(lines, "speed   14890 kt"));
        CHECK(!detailHasText(lines, "range   111.2 km at 90 deg"));

        // AND NO AVIATION UNIT ANYWHERE IN IT, stated over every line rather
        // than over the three that were noticed.
        for (const std::string& t : detailTexts(lines)) {
            CHECK(t.find(" kt") == std::string::npos);
            CHECK(t.find(" ft") == std::string::npos);
            CHECK(t.find("kft") == std::string::npos);
        }

        // One rule, under the heading: an aircraft registry has nothing to say
        // about a spacecraft, so there is no registry block and no rule under
        // one that emitted nothing.
        CHECK(detailSeparatorCount(lines) == 1u);
    }
    {
        // AN ORBITAL TARGET WHOSE SOURCE SENT NO ALTITUDE. There is no slant
        // range to compute, so the one distance there is says what it is
        // instead of borrowing the word "range" and letting a reader assume the
        // height is in it.
        TrackDetailInput in = exampleSatellite();
        in.altM = kNaN;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "alt     unknown"));
        CHECK(detailHasText(lines, "ground  111.2 km at 90 deg"));
        CHECK(!detailHasPrefix(lines, "range"));
        CHECK(!detailHasText(lines, "ground  111.2 km to sub-point"));
    }
    {
        // DIRECTLY OVERHEAD: the slant range is exactly the altitude, the
        // ground distance is zero, and there is no bearing to a target on top
        // of the receiver - the same rule the aeroplane case above states,
        // reaching the slant line rather than the ground one.
        TrackDetailInput in = exampleSatellite();
        in.lonDeg = 0.0;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(detailHasText(lines, "range   421.0 km slant, bearing undefined"));
        CHECK(detailHasText(lines, "ground  0.0 km to sub-point"));
        CHECK(!detailHasPrefix(lines, "range   0.0 km"));
    }
    {
        // NO RECEIVER POSITION: neither line, for the reason the aeroplane case
        // gives - a distance from nowhere is a distance from the Gulf of
        // Guinea.
        TrackDetailInput in = exampleSatellite();
        in.hasHome = false;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(!detailHasPrefix(lines, "range"));
        CHECK(!detailHasPrefix(lines, "ground"));
    }

    // --- and every other kind is described exactly as it always was ----------
    //
    // THE DEFAULT IS THE AEROPLANE, which is what every caller that predates
    // the field meant: a block built without saying what its target is must
    // come out byte for byte as it did before the field existed. A vessel and
    // an APRS station keep the same units too - both report their speed in
    // knots and their altitude in feet - so the satellite is the ONE kind that
    // reads differently, and that is asserted rather than assumed.
    {
        TrackDetailInput fresh;
        CHECK(fresh.kind == TrackKind::Aircraft);

        const std::vector<std::string> aviation =
            detailTexts(buildTrackDetailLines(exampleAircraft()));
        for (TrackKind k : {TrackKind::Aircraft, TrackKind::Vessel, TrackKind::Other}) {
            TrackDetailInput in = exampleAircraft();
            in.kind = k;
            CHECK(detailTexts(buildTrackDetailLines(in)) == aviation);
        }
        TrackDetailInput sat = exampleAircraft();
        sat.kind = TrackKind::Satellite;
        CHECK(detailTexts(buildTrackDetailLines(sat)) != aviation);
    }

    // --- a target with no callsign yet ---------------------------------------
    // An aircraft's ICAO address is known from its first frame and its callsign
    // arrives in a separate message, so the heading falls back to the id - the
    // host does that before this is called, and an EMPTY heading would leave
    // the block untitled.
    {
        TrackDetailInput in = exampleAircraft();
        in.label = in.id;
        const std::vector<TrackDetailLine> lines = buildTrackDetailLines(in);
        CHECK(!lines.empty() && lines.front().text == "406CAB");
        CHECK(!lines.empty() && lines.front().heading);
    }
}

}  // namespace

int main() {
    // --- great-circle distance: analytic pairs -------------------------------
    {
        // NORTH-SOUTH, ten degrees up the prime meridian. On a sphere this is
        // exactly ten degrees of arc whatever the longitude.
        CHECK_NEAR(greatCircleKm(0.0, 0.0, 10.0, 0.0), 10.0 * kKmPerDegree, 1e-6);
        // ...and southwards from the equator, the same arc.
        CHECK_NEAR(greatCircleKm(0.0, 0.0, -10.0, 0.0), 10.0 * kKmPerDegree, 1e-6);

        // EAST-WEST, ten degrees along the equator, where a degree of longitude
        // is a degree of arc. (It is not, away from the equator - see below.)
        CHECK_NEAR(greatCircleKm(0.0, 0.0, 0.0, 10.0), 10.0 * kKmPerDegree, 1e-6);

        // ...AND THE SAME TEN DEGREES AT 60 DEGREES NORTH IS HALF THE DISTANCE,
        // because cos(60) is exactly 0.5. This is the check that a "degrees
        // times 111" range column could never pass, and the reason the column
        // needs real geodesy at all. (Along a parallel the great circle is
        // slightly SHORTER than the parallel itself, so the comparison is an
        // upper bound, not an equality.)
        const double at60 = greatCircleKm(60.0, 0.0, 60.0, 10.0);
        CHECK(at60 < 0.5 * 10.0 * kKmPerDegree);
        CHECK(at60 > 0.49 * 10.0 * kKmPerDegree);

        // THE ANTIMERIDIAN. +179.5 to -179.5 is one degree apart, not 359.
        CHECK_NEAR(greatCircleKm(0.0, 179.5, 0.0, -179.5), kKmPerDegree, 1e-6);
        // And the long way round is not taken from either side.
        CHECK_NEAR(greatCircleKm(0.0, -179.5, 0.0, 179.5), kKmPerDegree, 1e-6);
        // Off the equator too, where the naive "difference of longitudes"
        // version would also be wrong about the scale.
        CHECK(greatCircleKm(51.0, 179.9, 51.0, -179.9) < 20.0);

        // IDENTICAL POINTS: distance exactly zero, no negative-square-root or
        // NaN escaping the formula.
        CHECK(greatCircleKm(51.5, -0.12, 51.5, -0.12) == 0.0);
        CHECK(greatCircleKm(-33.87, 151.21, -33.87, 151.21) == 0.0);

        // ANTIPODES: half the circumference, and the formula must not overshoot
        // into a domain error at the far limit.
        CHECK_NEAR(greatCircleKm(0.0, 0.0, 0.0, 180.0), kR * kPi, 1e-6);
        CHECK_NEAR(greatCircleKm(45.0, 10.0, -45.0, -170.0), kR * kPi, 1e-6);
    }

    // --- great-circle distance: southern hemisphere, cross-checked -----------
    {
        // Sydney to Melbourne: an oblique pair, both coordinates negative in
        // latitude, checked against the law of cosines rather than a recalled
        // figure. A degenerate haversine (dropping the cos(lat) product, say)
        // is off by hundreds of kilometres here and the cross-check catches it.
        const double sydLat = -33.8688, sydLon = 151.2093;
        const double melLat = -37.8136, melLon = 144.9631;
        const double hav = greatCircleKm(sydLat, sydLon, melLat, melLon);
        const double loc = lawOfCosinesKm(sydLat, sydLon, melLat, melLon);
        CHECK_NEAR(hav, loc, 0.001);
        // Sanity on the magnitude, so a formula that agreed with a broken
        // cross-check would still be caught: this pair is several hundred km
        // apart, not tens and not thousands.
        CHECK(hav > 600.0);
        CHECK(hav < 800.0);
        // SYMMETRIC: distance has no direction.
        CHECK_NEAR(greatCircleKm(melLat, melLon, sydLat, sydLon), hav, 1e-9);
    }

    // --- initial bearing -----------------------------------------------------
    {
        // Due north, due south, due east, due west - the four analytic cases.
        CHECK_NEAR(initialBearingDeg(0.0, 0.0, 10.0, 0.0), 0.0, 1e-9);
        CHECK_NEAR(initialBearingDeg(0.0, 0.0, -10.0, 0.0), 180.0, 1e-9);
        CHECK_NEAR(initialBearingDeg(0.0, 0.0, 0.0, 10.0), 90.0, 1e-9);
        CHECK_NEAR(initialBearingDeg(0.0, 0.0, 0.0, -10.0), 270.0, 1e-9);

        // Due north and due south IN THE SOUTHERN HEMISPHERE, where a sign
        // error in the latitude terms would flip the answer.
        CHECK_NEAR(initialBearingDeg(-20.0, 30.0, -10.0, 30.0), 0.0, 1e-9);
        CHECK_NEAR(initialBearingDeg(-10.0, 30.0, -20.0, 30.0), 180.0, 1e-9);

        // ACROSS THE ANTIMERIDIAN: due east from +179.5 to -179.5, which the
        // unwrapped difference of longitudes would call due WEST.
        CHECK_NEAR(initialBearingDeg(0.0, 179.5, 0.0, -179.5), 90.0, 1e-9);
        CHECK_NEAR(initialBearingDeg(0.0, -179.5, 0.0, 179.5), 270.0, 1e-9);

        // ALWAYS IN 0..360, never negative: a bearing of -90 is a bearing no
        // rotator and no compass rose accepts.
        for (double lon = -180.0; lon <= 180.0; lon += 7.5) {
            const double b = initialBearingDeg(51.5, -0.12, 40.0, lon);
            CHECK(b >= 0.0);
            CHECK(b < 360.0);
        }

        // SOUTHERN-HEMISPHERE OBLIQUE: Sydney to Melbourne runs south-west, so
        // the bearing sits in the third quadrant. Checked as a quadrant rather
        // than a constant for the same reason as above - and the reciprocal
        // must come back within a degree of 180 away, which no single wrong
        // formula satisfies by accident.
        const double out = initialBearingDeg(-33.8688, 151.2093, -37.8136, 144.9631);
        CHECK(out > 180.0);
        CHECK(out < 270.0);
        const double back = initialBearingDeg(-37.8136, 144.9631, -33.8688, 151.2093);
        CHECK(back > 0.0);
        CHECK(back < 90.0);
        // On a sphere the two differ by 180 plus the convergence of the
        // meridians, which over this pair is a few degrees, not none and not
        // tens.
        const double delta = std::fabs(out - back - 180.0);
        CHECK(delta > 0.5);
        CHECK(delta < 10.0);

        // IDENTICAL POINTS: explicitly undefined. atan2(0,0) is 0.0 in IEEE
        // arithmetic, so an implementation that just lets the formula run
        // reports due north for a target directly overhead.
        CHECK(std::isnan(initialBearingDeg(51.5, -0.12, 51.5, -0.12)));
        CHECK(std::isnan(initialBearingDeg(-33.87, 151.21, -33.87, 151.21)));
        CHECK(std::isnan(initialBearingDeg(0.0, 0.0, 0.0, 0.0)));
    }

    // --- the slant range, which is not the ground distance -------------------
    //
    // WHAT THIS BLOCK IS FOR. greatCircleKm measures along the GROUND, and the
    // detail block printed that number under the word "range" for everything.
    // For an aeroplane the two agree to a third of a kilometre; for the ISS 421
    // km up and one degree away they are 111 km and 436 km, and the 111 was
    // what a user was shown. Every assertion below is against a DIFFERENT
    // derivation of the same quantity or against a case whose answer is known
    // without any formula at all - the implementation's own half-angle
    // rearrangement is never used to check itself.
    {
        using cascade::gui::slantRangeKm;

        // AN INDEPENDENT DISTANCE, exactly as lawOfCosinesKm is for the
        // haversine: the plane triangle whose apex is the centre of the earth,
        // written out as r^2 + h^2 - 2rh cos(theta) rather than as the sum of
        // squares the implementation uses. The two are the same quantity by
        // algebra and share no term as written, so a dropped factor or a
        // swapped side in one cannot hide in the other.
        const auto refSlantKm = [](double groundKm, double altM) {
            const double h = kR + altM / 1000.0;
            const double theta = groundKm / kR;
            return std::sqrt(kR * kR + h * h - 2.0 * kR * h * std::cos(theta));
        };

        // DIRECTLY OVERHEAD, where the answer needs no geometry: the slant
        // range IS the altitude. This is the case that would still pass if the
        // ground term were dropped entirely, which is why it is not the only
        // one here.
        CHECK_NEAR(slantRangeKm(0.0, 421000.0), 421.0, 1e-9);
        CHECK_NEAR(slantRangeKm(0.0, 11000.0), 11.0, 1e-9);
        CHECK_NEAR(slantRangeKm(0.0, 0.0), 0.0, 1e-12);

        // ON THE GROUND, where the answer is the CHORD of the arc - shorter
        // than the arc itself, and the one property a "slant range" that
        // secretly returned the ground distance could never satisfy.
        for (double g : {10.0, 111.19492664455873, 1000.0, 5000.0}) {
            const double chord = 2.0 * kR * std::sin(g / kR * 0.5);
            CHECK_NEAR(slantRangeKm(g, 0.0), chord, 1e-9);
            CHECK(slantRangeKm(g, 0.0) < g);
        }

        // THE ISS, one degree of longitude away on the equator and 421 km up.
        // The ground distance is 111.2 km and the distance to the satellite is
        // 436.4 km - the pair the detail block now prints, and the measurement
        // of the defect it was written for.
        {
            const double ground = kKmPerDegree;
            const double d = slantRangeKm(ground, 421.0e3);
            CHECK_NEAR(d, refSlantKm(ground, 421.0e3), 1e-6);
            CHECK_NEAR(d, 436.3737, 1e-3);
            CHECK(d > 3.9 * ground);
        }

        // AND WHY IT IS NOT PYTHAGORAS, stated as a number. With the ISS low on
        // the horizon - 2200 km of ground distance at 421 km up - treating the
        // arc as a straight line answers 2240 km where the triangle answers
        // 2299: 59 km of error on the figure a link budget is computed from.
        {
            const double ground = 2200.0;
            const double d = slantRangeKm(ground, 421.0e3);
            CHECK_NEAR(d, refSlantKm(ground, 421.0e3), 1e-6);
            const double pythagoras = std::sqrt(ground * ground + 421.0 * 421.0);
            CHECK(d - pythagoras > 50.0);
            CHECK_NEAR(d, 2299.13, 0.01);
        }

        // THE WHOLE RANGE OF BOTH ARGUMENTS, against the independent formula:
        // every altitude from a mast to geostationary, at every ground distance
        // from overhead to the far side of the world.
        for (double altKm : {0.0, 0.05, 7.85, 421.0, 861.0, 35786.0}) {
            for (double g = 0.0; g <= 20000.0; g += 137.0) {
                const double d = slantRangeKm(g, altKm * 1000.0);
                CHECK_NEAR(d, refSlantKm(g, altKm * 1000.0), 1e-6);
                // It is a distance: real, finite, non-negative, and never less
                // than the height it has to climb.
                CHECK(std::isfinite(d));
                CHECK(d >= altKm - 1e-9);
            }
        }

        // METRES IN, KILOMETRES OUT, the same contract orbitBandIndex has. An
        // implementation that forgot the divide would answer 421000-odd km for
        // the ISS, which is past the moon.
        CHECK(slantRangeKm(0.0, 421.0e3) < 500.0);

        // AN UNKNOWN ALTITUDE IS NaN OUT, not the ground distance. This is the
        // assertion that stops the confusion coming back by another route: a
        // caller that fell back to the ground figure here would print the
        // distance to the sub-point under the word "slant".
        CHECK(std::isnan(slantRangeKm(111.2, kNaN)));
        CHECK(std::isnan(slantRangeKm(kNaN, 421.0e3)));
        CHECK(std::isnan(slantRangeKm(111.2, std::numeric_limits<double>::infinity())));
    }

    // --- the direct problem: destinationPoint --------------------------------
    //
    // WHY THIS IS NOT TESTED AGAINST ITSELF. A destination formula that is
    // wrong is still self-consistent: it will happily satisfy any property
    // stated in terms of its own output. So the block below anchors on three
    // kinds of evidence that do not come from the function - an EXTERNAL
    // published worked example, ANALYTIC answers on the axes, and an
    // INDEPENDENT vector-form derivation computed here in the test - and only
    // then adds the round-trip properties against greatCircleKm and
    // initialBearingDeg.
    {
        // THE EXTERNAL REFERENCE, and the only number here that comes from
        // outside this repository. It is the worked example published with
        // Chris Veness's Movable Type "destination point given distance and
        // bearing" reference implementation, which uses the same R = 6371 km
        // sphere: start 53 deg 19' 14" N, 001 deg 43' 47" W, travel 124.8 km on
        // a bearing of 096 deg 01' 18", and the published destination is
        // 53 deg 11' 18" N, 000 deg 08' 00" E - that is 53.188333 N,
        // 0.133333 E, quoted to the nearest arcsecond.
        //
        // The tolerance is 0.0005 deg, about 1.8 arcseconds: loose enough for
        // the published value's own rounding (one arcsecond is ~31 m) and
        // still thousands of times tighter than the error any wrong formula
        // produces here. The plate-carree shortcut this replaced answers
        // 53.20295 N, 0.13674 E - 0.0146 deg of latitude out, twenty-nine
        // times the tolerance, so this assertion genuinely discriminates.
        {
            const LatLon d = destinationPoint(53.320556, -1.729722, 96.021667, 124.8);
            CHECK_NEAR(d.latDeg, 53.188333, 0.0005);
            CHECK_NEAR(d.lonDeg, 0.133333, 0.0005);
        }

        // DUE NORTH and DUE SOUTH along a meridian: analytic. Ten degrees of
        // arc is ten degrees of latitude and the longitude does not move.
        {
            const LatLon n = destinationPoint(0.0, 0.0, 0.0, 10.0 * kKmPerDegree);
            CHECK_NEAR(n.latDeg, 10.0, 1e-9);
            CHECK_NEAR(n.lonDeg, 0.0, 1e-9);
            const LatLon s = destinationPoint(-20.0, 30.0, 180.0, 10.0 * kKmPerDegree);
            CHECK_NEAR(s.latDeg, -30.0, 1e-9);
            CHECK_NEAR(s.lonDeg, 30.0, 1e-9);
        }

        // DUE EAST ALONG THE EQUATOR: analytic, and the one case where east is
        // also a great circle, so the latitude stays at zero exactly.
        {
            const LatLon e = destinationPoint(0.0, 0.0, 90.0, 10.0 * kKmPerDegree);
            CHECK_NEAR(e.latDeg, 0.0, 1e-9);
            CHECK_NEAR(e.lonDeg, 10.0, 1e-9);
            const LatLon w = destinationPoint(0.0, 0.0, 270.0, 10.0 * kKmPerDegree);
            CHECK_NEAR(w.latDeg, 0.0, 1e-9);
            CHECK_NEAR(w.lonDeg, -10.0, 1e-9);
        }

        // DUE EAST OFF THE EQUATOR IS NOT A PARALLEL, and this is the single
        // clearest statement that the answer is a great circle rather than a
        // flat-earth offset. By Clairaut's relation a great circle leaving a
        // northern latitude on a bearing of exactly 090 has its NORTHERNMOST
        // point at the departure, so it must run south of the parallel from
        // there on. The plate-carree version holds the latitude fixed - it
        // answers 51.5 for this - so a failure of the first line below is
        // precisely the flat-earth bug.
        {
            const LatLon e = destinationPoint(51.5, -0.12, 90.0, 500.0);
            CHECK(e.latDeg < 51.5 - 0.2);
            CHECK_NEAR(e.latDeg, 51.278824, 1e-5);
            CHECK_NEAR(e.lonDeg, 7.080023, 1e-5);
        }

        // ACROSS THE ANTIMERIDIAN. This is the receiver position the coverage
        // outline streaked across the whole map from, and the reason
        // destinationPoint normalises: 111 km due east of 0.0 / 179.5 is at
        // 180.498 unwrapped, which is not a longitude. The place is
        // -179.50175 E, and the check that |lon| <= 180 is what pins the
        // normalisation rather than merely the arithmetic.
        {
            const LatLon d = destinationPoint(0.0, 179.5, 90.0, 111.0);
            CHECK_NEAR(d.latDeg, 0.0, 1e-9);
            CHECK_NEAR(d.lonDeg, -179.501753, 1e-6);
            CHECK(d.lonDeg >= -180.0);
            CHECK(d.lonDeg <= 180.0);
            // And westwards back over it, from the other side.
            const LatLon w = destinationPoint(0.0, -179.5, 270.0, 111.0);
            CHECK_NEAR(w.lonDeg, 179.501753, 1e-6);
        }

        // SOUTHERN HEMISPHERE, OBLIQUE - no analytic answer, so it is checked
        // against the independent vector form. Sydney, 800 km on 240 true.
        {
            const LatLon d = destinationPoint(-33.87, 151.21, 240.0, 800.0);
            const std::pair<double, double> v = destVectorForm(-33.87, 151.21, 240.0, 800.0);
            CHECK_NEAR(d.latDeg, v.first, 1e-9);
            CHECK_NEAR(d.lonDeg, v.second, 1e-9);
            // It really did go south-west, which no amount of agreement
            // between two derivations of a mirrored formula would show.
            CHECK(d.latDeg < -33.87);
            CHECK(d.lonDeg < 151.21);
        }

        // POLE-ADJACENT, and specifically OVER the pole: from 89.9 N due north
        // for 100 km. 100 km is 0.89927 deg of arc, so the path passes the pole
        // with 0.79927 deg to run and comes down the far side to 89.20068 N -
        // and the far side is the ANTIMERIDIAN of the meridian it went up, so
        // the longitude flips by 180. A formula that just adds the latitude
        // offset answers 90.79927 N, which is not a latitude at all.
        {
            const LatLon d = destinationPoint(89.9, 0.0, 0.0, 100.0);
            CHECK_NEAR(d.latDeg, 89.200678, 1e-5);
            CHECK(d.latDeg <= 90.0);
            CHECK_NEAR(std::fabs(d.lonDeg), 180.0, 1e-9);
            // A bearing that is not exactly polar, so the meridian arithmetic
            // is exercised away from the degenerate case too.
            const LatLon o = destinationPoint(89.9, 0.0, 10.0, 100.0);
            const std::pair<double, double> ov = destVectorForm(89.9, 0.0, 10.0, 100.0);
            CHECK_NEAR(o.latDeg, ov.first, 1e-9);
            CHECK_NEAR(o.lonDeg, ov.second, 1e-9);
            CHECK_NEAR(o.latDeg, 89.198971, 1e-5);
            CHECK_NEAR(o.lonDeg, 168.757933, 1e-5);
        }

        // THE ROUND TRIP, over a spread of bearings and distances: the whole
        // point of putting this beside greatCircleKm is that the two are
        // inverses, so the distance back out has to be the distance that went
        // in, and the initial bearing has to be the bearing that went in.
        //
        // THE SPREAD STOPS AT 20000 km, just short of pi*R = 20015 km. Past the
        // ANTIPODE the round trip stops being an identity for a reason that is
        // a property of the sphere and not of this code: a point 20100 km out -
        // which CoverageMap::record does accept - has come back round and is
        // only 19930 km away by the short path, so greatCircleKm correctly
        // reports 19930. Asserting the identity there would be asserting that
        // the sphere is wrong.
        {
            int checked = 0;
            for (int b = 0; b < 360; b += 7) {
                for (double d : {1.0, 50.0, 300.0, 1000.0, 5000.0, 15000.0, 20000.0}) {
                    const LatLon p =
                        destinationPoint(51.5, -0.12, static_cast<double>(b), d);
                    CHECK_NEAR(greatCircleKm(51.5, -0.12, p.latDeg, p.lonDeg), d, 1e-6);
                    // The bearing comes back too, which the distance alone
                    // cannot show: a formula that went the right distance in
                    // the wrong direction passes a distance-only round trip.
                    const double back =
                        initialBearingDeg(51.5, -0.12, p.latDeg, p.lonDeg);
                    double diff = std::fabs(back - static_cast<double>(b));
                    if (diff > 180.0) { diff = 360.0 - diff; }
                    CHECK_NEAR(diff, 0.0, 1e-6);
                    ++checked;
                }
            }
            // The loop ran the number of times it looks like it ran: 52
            // bearings by 7 distances. Without this a broken range expression
            // would silently reduce the block above to nothing.
            CHECK(checked == 52 * 7);
        }

        // Past the antipode, stated as its own expectation rather than left
        // as a gap: 20100 km out from London is 19930 km back.
        {
            const LatLon p = destinationPoint(51.5, -0.12, 42.5, 20100.0);
            CHECK_NEAR(greatCircleKm(51.5, -0.12, p.latDeg, p.lonDeg),
                       2.0 * kR * kPi - 20100.0, 1e-6);
        }

        // AND THE ERROR THE FIX EXISTS TO REMOVE, measured rather than
        // asserted from memory. The plate-carree offset the outline shipped
        // with is recomputed here and compared against the great-circle
        // destination from the same start and bearing: the header claims 1.1,
        // 9.9, 27.4 and 110 km at 100, 300, 500 and 1000 km from 51.5 N on
        // 042.5, and if a later "tidy-up" reintroduces the shortcut these
        // bounds are what fails.
        {
            const double a = deg2rad(42.5);
            const double cosLat = std::cos(deg2rad(51.5));
            struct Case { double km; double lo; double hi; };
            const Case cases[] = {
                {100.0, 1.0, 1.3}, {300.0, 9.5, 10.3}, {500.0, 27.0, 28.0}, {1000.0, 108.0, 112.0}};
            for (const Case& c : cases) {
                const double flatLat = 51.5 + c.km / 111.32 * std::cos(a);
                const double flatLon = -0.12 + c.km / (111.32 * cosLat) * std::sin(a);
                const LatLon good = destinationPoint(51.5, -0.12, 42.5, c.km);
                const double err =
                    greatCircleKm(flatLat, flatLon, good.latDeg, good.lonDeg);
                CHECK(err > c.lo);
                CHECK(err < c.hi);
            }
        }
    }

    // --- continuous longitude for a connected shape --------------------------
    {
        // THE SHORT WAY ROUND, which is the entire content of the function.
        CHECK_NEAR(lonDeltaDeg(0.0, 10.0), 10.0, 1e-9);
        CHECK_NEAR(lonDeltaDeg(10.0, 0.0), -10.0, 1e-9);
        CHECK_NEAR(lonDeltaDeg(51.5, 51.5), 0.0, 1e-9);
        // ACROSS THE ANTIMERIDIAN, both ways. A raw subtraction answers -359
        // and +359 for these two, which is a line across the world.
        CHECK_NEAR(lonDeltaDeg(179.5, -179.5), 1.0, 1e-9);
        CHECK_NEAR(lonDeltaDeg(-179.5, 179.5), -1.0, 1e-9);
        CHECK_NEAR(lonDeltaDeg(179.9, -179.9), 0.2, 1e-9);
        // NOTHING EVER LEAVES -180..180, whatever it is handed - including a
        // pair that is a whole world apart and one already at the edge.
        for (double from : {-180.0, -179.5, -90.0, 0.0, 90.0, 179.5, 180.0}) {
            for (double to : {-180.0, -179.5, -90.0, 0.0, 90.0, 179.5, 180.0}) {
                const double d = lonDeltaDeg(from, to);
                CHECK(d >= -180.0);
                CHECK(d <= 180.0);
            }
        }
    }

    // --- the coverage outline's vertices -------------------------------------
    //
    // This is the pure half of the drawing fix: the outline is placed by a
    // latitude and a CONTINUOUS longitude offset from the receiver, so the
    // pixel step from the receiver is a plain scale of the offset and no vertex
    // is free to wrap independently of its neighbours.
    {
        // AN ORDINARY RECEIVER, nowhere near the antimeridian: the offset is
        // just the difference, and the vertex is the destination point.
        {
            const CoverageVertex v = coverageVertex(51.5, -0.12, 42.5, 500.0);
            const LatLon d = destinationPoint(51.5, -0.12, 42.5, 500.0);
            CHECK_NEAR(v.latDeg, d.latDeg, 1e-9);
            CHECK_NEAR(v.dLonDeg, d.lonDeg - (-0.12), 1e-9);
            // North-east of London, which is where 042.5 points.
            CHECK(v.latDeg > 51.5);
            CHECK(v.dLonDeg > 0.0);
        }

        // THE ANTIMERIDIAN RECEIVER, which is the reproduction. 0.0 / 179.5
        // with one sighting 111 km due east: the vertex longitude is 180.498,
        // the projection normalises it to -179.502, and the outline used to be
        // drawn from the right-hand edge of the map to the left-hand one. As
        // an OFFSET it is +0.998 degrees and there is nothing to wrap.
        {
            const CoverageVertex v = coverageVertex(0.0, 179.5, 90.0, 111.0);
            CHECK_NEAR(v.latDeg, 0.0, 1e-9);
            // 111 km divided by one degree of arc on this sphere
            // (6371*pi/180 = 111.19493 km) is 0.9982470 degrees.
            CHECK_NEAR(v.dLonDeg, 0.9982470, 1e-6);
            // The bug, stated as the thing that must not happen: a raw
            // subtraction of the normalised longitudes gives -359.0018.
            CHECK(std::fabs(v.dLonDeg) < 2.0);
        }

        // AND ROUND THE WHOLE COMPASS FROM THERE. Every one of the 72 buckets
        // a full CoverageMap would produce has to stay a small offset - one
        // vertex jumping most of a world is one streak, and the fill takes the
        // same vertices the polyline does.
        {
            double widest = 0.0;
            int n = 0;
            for (int i = 0; i < CoverageMap::kBuckets; ++i) {
                const double brg = (static_cast<double>(i) + 0.5) * CoverageMap::kBucketDeg;
                const CoverageVertex v = coverageVertex(0.0, 179.5, brg, 300.0);
                widest = std::max(widest, std::fabs(v.dLonDeg));
                ++n;
            }
            CHECK(n == CoverageMap::kBuckets);
            // 300 km is at most 2.7 degrees of longitude at the equator.
            CHECK(widest < 3.0);
            CHECK(widest > 2.6);
        }

        // NEIGHBOURING VERTICES STAY NEIGHBOURS. The streak is visible as a
        // discontinuity between consecutive buckets, so that is what is
        // measured: no step between adjacent vertices of a smooth outline may
        // be anywhere near a world wide.
        {
            double biggestStep = 0.0;
            for (double homeLon : {179.5, -179.5, 180.0, 0.0, -0.12}) {
                // Start from the LAST bucket, so the wrap from 357.5 back to
                // 2.5 - the closing edge of the polygon - is measured too.
                CoverageVertex prev = coverageVertex(
                    0.0, homeLon,
                    (static_cast<double>(CoverageMap::kBuckets) - 0.5) * CoverageMap::kBucketDeg,
                    400.0);
                for (int i = 0; i < CoverageMap::kBuckets; ++i) {
                    const double brg =
                        (static_cast<double>(i) + 0.5) * CoverageMap::kBucketDeg;
                    const CoverageVertex v = coverageVertex(0.0, homeLon, brg, 400.0);
                    biggestStep = std::max(biggestStep, std::fabs(v.dLonDeg - prev.dLonDeg));
                    prev = v;
                }
            }
            CHECK(biggestStep < 2.0);
        }
    }

    // --- altitude bands ------------------------------------------------------
    {
        // UNKNOWN IS ITS OWN ANSWER, not a band. NaN is the ABI's "the source
        // does not know", and an infinity is what a broken plugin sends.
        CHECK(altitudeBandIndex(kNaN) == -1);
        CHECK(altitudeBandIndex(std::numeric_limits<double>::infinity()) == -1);
        CHECK(altitudeBandIndex(-std::numeric_limits<double>::infinity()) == -1);

        // SEA LEVEL IS A BAND, and specifically not the same answer as unknown:
        // this is the whole distinction the ABI comment on altM exists to make.
        CHECK(altitudeBandIndex(0.0) == 0);
        CHECK(altitudeBandIndex(0.0) != altitudeBandIndex(kNaN));
        // Below sea level is a real place, not a decode error.
        CHECK(altitudeBandIndex(-400.0) == 0);

        // The boundaries, in feet, converted to the metres the ABI uses. Just
        // under each boundary is the lower band, just over it the higher one.
        const double ftToM = 1.0 / 3.28084;
        const double bounds[] = {1000.0, 5000.0, 10000.0, 20000.0, 30000.0};
        for (int i = 0; i < 5; ++i) {
            CHECK(altitudeBandIndex((bounds[i] - 1.0) * ftToM) == i);
            CHECK(altitudeBandIndex((bounds[i] + 1.0) * ftToM) == i + 1);
        }
        // Airliner cruise is the top band; so is anything absurd above it.
        CHECK(altitudeBandIndex(11000.0) == kAltBandCount - 1);
        CHECK(altitudeBandIndex(1.0e9) == kAltBandCount - 1);

        // EVERY BAND HAS A DISTINCT COLOUR. Two bands that render the same
        // would make an approach and a cruise look alike, which is the one
        // thing the colouring exists to prevent.
        for (int i = 0; i < kAltBandCount; ++i) {
            for (int j = i + 1; j < kAltBandCount; ++j) {
                const cascade::gui::AltBandStyle& a = altBandStyle(i);
                const cascade::gui::AltBandStyle& b = altBandStyle(j);
                CHECK(a.r != b.r || a.g != b.g || a.b != b.b);
            }
        }
        // ...and each is bright enough to read over the dark empty map and dark
        // enough to read over a pale OSM raster. A colour whose channels are
        // all near an extreme fails one background or the other.
        for (int i = 0; i < kAltBandCount; ++i) {
            const cascade::gui::AltBandStyle& s = altBandStyle(i);
            const int lum = (299 * s.r + 587 * s.g + 114 * s.b) / 1000;
            CHECK(lum >= 90);
            CHECK(lum <= 210);
            CHECK(s.label != nullptr);
            CHECK(s.label[0] != '\0');
        }

        // BOUNDS-SAFE, including the -1 that altitudeBandIndex itself returns.
        CHECK(altBandStyle(-1).label != nullptr);
        CHECK(altBandStyle(-1000).label != nullptr);
        CHECK(altBandStyle(kAltBandCount).label != nullptr);
        CHECK(altBandStyle(1000000).label != nullptr);
        // Clamping, not wrapping: an out-of-range index lands on an END band.
        CHECK(altBandStyle(-5).r == altBandStyle(0).r);
        CHECK(altBandStyle(-5).g == altBandStyle(0).g);
        CHECK(altBandStyle(999).r == altBandStyle(kAltBandCount - 1).r);
        CHECK(altBandStyle(999).g == altBandStyle(kAltBandCount - 1).g);
    }

    // --- orbital altitude bands ----------------------------------------------
    //
    // WHAT THIS BLOCK IS FOR. The ladder above is an AVIATION ladder: its top
    // band opens at 30 kft, and the ISS at 421 km is 1,381,000 ft. Every
    // satellite the application has ever tracked therefore landed in that one
    // band, drew in one indigo, and sat under a legend reading "> 30 kft" - a
    // unit nothing in orbit is anywhere near. The map could not tell a 421 km
    // orbit from an 861 km one, and nothing on screen said so.
    //
    // THE ASSERTION THAT MATTERS is the one two blocks down: two real satellite
    // altitudes 400 km apart must not share a band. That is the defect stated
    // as a property, and it is what fails if anybody ever collapses the two
    // ladders back into one.
    {
        using cascade::gui::kOrbitBandCount;
        using cascade::gui::orbitBandIndex;
        using cascade::gui::orbitBandStyle;

        static_assert(kOrbitBandCount == 5, "five orbital bands, in kilometres");

        // THE EIGHT TARGETS A STOCK INSTALLATION FOLLOWS, in kilometres, taken
        // from the satellite list in the owner's design handoff. Every claim
        // below is about these rather than about invented altitudes - which is
        // the point: the bands were chosen so that these separate.
        struct Sat { const char* name; double km; };
        const Sat kSats[] = {
            {"ISS (ZARYA)", 421.0},         {"SAUDISAT 1C (SO-50)", 692.0},
            {"NOAA 15", 807.0},             {"METEOR-M2 4", 814.0},
            {"METEOR-M2 2", 818.0},         {"METEOR-M2 3", 822.0},
            {"NOAA 18", 854.0},             {"NOAA 19", 861.0},
        };
        // A compile-time assertion rather than a CHECK, for the reason the
        // bucket-count one above gives: MSVC warns on a constant conditional,
        // and the fact is knowable without running anything.
        static_assert(sizeof kSats / sizeof kSats[0] == 8u, "the eight stock targets");
        const int kSatCount = static_cast<int>(sizeof kSats / sizeof kSats[0]);

        // --- THE DEFECT, as a measurement ------------------------------------
        // Under the aviation ladder all eight are the SAME band. This is not a
        // hypothetical: it is what shipped, and it is asserted here so that the
        // reason the second ladder exists cannot be lost.
        {
            std::vector<int> aviation;
            std::vector<int> orbital;
            for (int i = 0; i < kSatCount; ++i) {
                aviation.push_back(altitudeBandIndex(kSats[i].km * 1000.0));
                orbital.push_back(orbitBandIndex(kSats[i].km * 1000.0));
            }
            CHECK(aviation == std::vector<int>({5, 5, 5, 5, 5, 5, 5, 5}));
            // ...and under the orbital one they are four different bands: the
            // station, SO-50, the 807-822 km sun-synchronous cluster, and
            // NOAA 18 and 19 above it. Compared as a WHOLE VECTOR so a wrong
            // length cannot make the check disappear.
            CHECK(orbital == std::vector<int>({0, 1, 2, 2, 2, 2, 3, 3}));
            // Four bands occupied by real traffic where the aviation ladder
            // occupied one, stated independently of the exact indices above.
            std::vector<int> distinct = orbital;
            std::sort(distinct.begin(), distinct.end());
            distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
            CHECK(distinct.size() == 4u);
        }

        // --- THE ONE THE SUITE EXISTS TO CATCH -------------------------------
        // A real satellite altitude must not land in the same band as another
        // real satellite altitude 400 km away. Checked over every pair of the
        // eight rather than over the one that motivated it, and the pair count
        // is asserted so a mistyped bound cannot silently reduce the loop to
        // nothing.
        {
            int farPairs = 0;
            for (int i = 0; i < kSatCount; ++i) {
                for (int j = i + 1; j < kSatCount; ++j) {
                    if (std::fabs(kSats[i].km - kSats[j].km) < 400.0) { continue; }
                    ++farPairs;
                    CHECK(orbitBandIndex(kSats[i].km * 1000.0) !=
                          orbitBandIndex(kSats[j].km * 1000.0));
                }
            }
            // The ISS against Meteor-M2 3, NOAA 18 and NOAA 19 - 401, 433 and
            // 440 km apart. The other twenty-five pairs are closer together
            // than that and are not what this rule is about.
            CHECK(farPairs == 3);
            // Named explicitly as well, because a count is not a name: the
            // aviation ladder calls the station and NOAA 19 identical and the
            // orbital ladder must not.
            CHECK(altitudeBandIndex(421.0e3) == altitudeBandIndex(861.0e3));
            CHECK(orbitBandIndex(421.0e3) != orbitBandIndex(861.0e3));
            // The two ladders are not the same function, said without leaning
            // on any single altitude's index value.
            CHECK(orbitBandIndex(421.0e3) != altitudeBandIndex(421.0e3));
        }

        // --- and the closer separations the belt actually needs --------------
        // NOAA 19 at 861 km and NOAA 15 at 807 km are 54 km apart and are the
        // pair a watcher most often has both of on screen at once. They are in
        // different bands, which is why the 850 boundary is where it is.
        CHECK(orbitBandIndex(807.0e3) != orbitBandIndex(861.0e3));
        CHECK(orbitBandIndex(692.0e3) != orbitBandIndex(807.0e3));

        // --- every boundary, both sides --------------------------------------
        // ON the boundary is the HIGHER band: the labels read "< 500 km", so
        // 500 is not in that band. The aviation ladder uses the same convention
        // at 1000 ft and the two must not disagree about which side is which.
        {
            const double bounds[] = {500.0, 750.0, 850.0, 1200.0};
            // One boundary fewer than there are bands, checked at compile time:
            // a ladder whose bounds and count disagreed would leave a band
            // unreachable, and no runtime assertion is needed to see it.
            static_assert(sizeof bounds / sizeof bounds[0] ==
                              static_cast<std::size_t>(kOrbitBandCount) - 1u,
                          "one boundary fewer than there are bands");
            const int nBounds = static_cast<int>(sizeof bounds / sizeof bounds[0]);
            for (int i = 0; i < nBounds; ++i) {
                CHECK(orbitBandIndex((bounds[i] - 1.0) * 1000.0) == i);
                CHECK(orbitBandIndex(bounds[i] * 1000.0 - 1.0) == i);
                CHECK(orbitBandIndex(bounds[i] * 1000.0) == i + 1);
                CHECK(orbitBandIndex(bounds[i] * 1000.0 + 1.0) == i + 1);
                CHECK(orbitBandIndex((bounds[i] + 1.0) * 1000.0) == i + 1);
            }
        }

        // --- unknown is its own answer, not a band ---------------------------
        // NaN is the ABI's "the source does not know"; an infinity is what a
        // broken plugin sends. Neither is an altitude and neither may colour a
        // marker as though it were.
        CHECK(orbitBandIndex(kNaN) == -1);
        CHECK(orbitBandIndex(std::numeric_limits<double>::infinity()) == -1);
        CHECK(orbitBandIndex(-std::numeric_limits<double>::infinity()) == -1);
        CHECK(orbitBandIndex(0.0) != orbitBandIndex(kNaN));
        // Zero and a negative value are still values - a decayed object on its
        // last orbit is a real thing to draw, and a decode error is not.
        CHECK(orbitBandIndex(0.0) == 0);
        CHECK(orbitBandIndex(-400.0) == 0);

        // --- METRES IN, KILOMETRES INSIDE ------------------------------------
        // The ABI says altM is metres for every track kind. An implementation
        // that forgot the divide would read the ISS's 421000 as 421000 km and
        // put it in the top band with everything else - which is the aviation
        // ladder's failure wearing a new unit.
        CHECK(orbitBandIndex(421.0e3) == 0);
        CHECK(orbitBandIndex(421.0) == 0);
        CHECK(orbitBandIndex(499.999e3) == 0);
        CHECK(orbitBandIndex(500.001e3) == 1);
        // Geostationary, and something absurd above it, are the top band.
        CHECK(orbitBandIndex(35786.0e3) == kOrbitBandCount - 1);
        CHECK(orbitBandIndex(1.0e12) == kOrbitBandCount - 1);

        // --- the style accessor is bounds-safe -------------------------------
        // Including the -1 that orbitBandIndex itself returns, which the map
        // hands straight back when a plugin reports no altitude.
        CHECK(orbitBandStyle(-1).label != nullptr);
        CHECK(orbitBandStyle(-1000).label != nullptr);
        CHECK(orbitBandStyle(kOrbitBandCount).label != nullptr);
        CHECK(orbitBandStyle(1000000).label != nullptr);
        // Clamping, not wrapping: an out-of-range index lands on an END band.
        CHECK(orbitBandStyle(-5).r == orbitBandStyle(0).r);
        CHECK(orbitBandStyle(-5).g == orbitBandStyle(0).g);
        CHECK(orbitBandStyle(-5).b == orbitBandStyle(0).b);
        CHECK(orbitBandStyle(999).r == orbitBandStyle(kOrbitBandCount - 1).r);
        CHECK(orbitBandStyle(999).g == orbitBandStyle(kOrbitBandCount - 1).g);
        CHECK(orbitBandStyle(999).b == orbitBandStyle(kOrbitBandCount - 1).b);

        // --- THE LABELS STATE THE UNIT ---------------------------------------
        // This is half the defect. "> 30 kft" under a satellite is not merely
        // the wrong band, it is the wrong QUANTITY, and a legend reading
        // "< 500" with no unit would only replace one unreadable label with
        // another.
        {
            std::vector<std::string> labels;
            for (int i = 0; i < kOrbitBandCount; ++i) {
                const char* p = orbitBandStyle(i).label;
                CHECK(p != nullptr);
                const std::string s = (p != nullptr) ? std::string(p) : std::string();
                CHECK(!s.empty());
                // Every one of them ends in the unit.
                CHECK(s.size() > 3u && s.compare(s.size() - 3u, 3u, " km") == 0);
                // ...and none of them carries the aviation unit, in either
                // spelling, which is what the satellite legend used to show.
                CHECK(s.find("ft") == std::string::npos);
                // No two say the same thing: a legend with a repeated entry
                // cannot be used to read a colour off the map.
                CHECK(std::find(labels.begin(), labels.end(), s) == labels.end());
                labels.push_back(s);
            }
            CHECK(labels == std::vector<std::string>({"< 500 km", "500-750 km", "750-850 km",
                                                      "850-1200 km", "> 1200 km"}));
        }

        // --- THE PALETTE, MEASURED -------------------------------------------
        // The aviation palette's own test asserts only that no two bands are
        // byte-identical, which two indistinguishable colours pass. The orbital
        // header states real separations, so they are checked as real
        // separations - see deltaE76 above for why CIE Lab and why the 1976
        // distance is the conservative one here.
        {
            // READABLE OVER BOTH GROUNDS: the map is either a near-black empty
            // field or a pale, busy raster, and a colour near either extreme is
            // lost on one of them. Same window the aviation palette is held to.
            for (int i = 0; i < kOrbitBandCount; ++i) {
                const cascade::gui::AltBandStyle& s = orbitBandStyle(i);
                const int lum = (299 * s.r + 587 * s.g + 114 * s.b) / 1000;
                CHECK(lum >= 90);
                CHECK(lum <= 210);
            }

            // DISTINGUISHABLE FROM EACH OTHER, and specifically no worse than
            // the palette that already shipped. Both floors are measured here
            // rather than remembered, so the comparison is between two numbers
            // this test computed from the two palettes in front of it.
            double minOrbit = 1e9;
            for (int i = 0; i < kOrbitBandCount; ++i) {
                for (int j = i + 1; j < kOrbitBandCount; ++j) {
                    const double d = deltaE76(orbitBandStyle(i), orbitBandStyle(j));
                    if (d < minOrbit) { minOrbit = d; }
                    // Byte-distinct too, which is what the drawing code needs.
                    CHECK(orbitBandStyle(i).r != orbitBandStyle(j).r ||
                          orbitBandStyle(i).g != orbitBandStyle(j).g ||
                          orbitBandStyle(i).b != orbitBandStyle(j).b);
                }
            }
            double minAviation = 1e9;
            for (int i = 0; i < kAltBandCount; ++i) {
                for (int j = i + 1; j < kAltBandCount; ++j) {
                    const double d = deltaE76(altBandStyle(i), altBandStyle(j));
                    if (d < minAviation) { minAviation = d; }
                }
            }
            // The two measurements, pinned, so a later "nicer" palette cannot
            // drift out of the window without saying so.
            CHECK_NEAR(minAviation, 38.8, 0.5);
            CHECK_NEAR(minOrbit, 39.4, 0.5);
            CHECK(minOrbit >= minAviation);
            // An absolute backstop under both, in case the aviation palette is
            // ever retuned downwards: below about 35 two adjacent bands stop
            // being separable on a six-pixel marker.
            CHECK(minOrbit >= 35.0);

            // AND NEVER THE EMERGENCY COLOUR. Red is the kind colour an
            // unknown-altitude target keeps and it is the emergency colour, and
            // both have to win - a band that read as rust would put an ordinary
            // satellite in the same colour as a distress case. The two rust
            // values are theme::kAlarm (B8552F) and theme::kAlarmHot (E07A4E);
            // they are written out here because this header is deliberately
            // free of ImGui and theme.hpp is not.
            double minAlarm = 1e9;
            for (int i = 0; i < kOrbitBandCount; ++i) {
                const double a = deltaE76(orbitBandStyle(i), 0xB8, 0x55, 0x2F);
                const double b = deltaE76(orbitBandStyle(i), 0xE0, 0x7A, 0x4E);
                if (a < minAlarm) { minAlarm = a; }
                if (b < minAlarm) { minAlarm = b; }
            }
            CHECK_NEAR(minAlarm, 41.7, 0.5);
            CHECK(minAlarm >= 35.0);

            // THE TWO BANDS THAT ARE THEME CONSTANTS, pinned by value. The
            // handoff pairs the lowest band with theme::kGold and the next with
            // theme::kPhosphor, and this header cannot include theme.hpp to say
            // so - so the agreement is asserted instead of assumed.
            CHECK(orbitBandStyle(0).r == 0xD9 && orbitBandStyle(0).g == 0xB2 &&
                  orbitBandStyle(0).b == 0x3C);
            CHECK(orbitBandStyle(1).r == 0x8F && orbitBandStyle(1).g == 0xD9 &&
                  orbitBandStyle(1).b == 0xA0);
        }

        // --- the orbital legend is wide enough for ITS OWN labels ------------
        // "850-1200 km" is eleven characters where the widest aviation label is
        // nine, so a satellite legend measured with altLegendWidth clips - the
        // exact defect that made "20-30 kft" read as "20-30 kf", committed a
        // second time. Asserted as a PROPERTY over three per-character
        // advances, so it holds for whatever font the host loads.
        {
            for (const float advance : {6.0f, 7.0f, 13.5f}) {
                const auto measure = [advance](const char* s) {
                    return advance * static_cast<float>(std::strlen(s));
                };
                const float w = cascade::gui::orbitLegendWidth(measure);
                const float fixed = cascade::gui::kAltLegendPad +
                                    cascade::gui::kAltLegendSwatch +
                                    cascade::gui::kAltLegendPad + cascade::gui::kAltLegendPad;
                float longest = 0.0f;
                for (int i = 0; i < kOrbitBandCount; ++i) {
                    const float lw = measure(orbitBandStyle(i).label);
                    CHECK(w >= fixed + lw);
                    if (lw > longest) { longest = lw; }
                }
                CHECK_NEAR(w, fixed + longest, 0.001);
                // WIDER THAN THE AVIATION PANEL, which is the whole reason this
                // is a separate measurement: sizing a satellite legend with the
                // other ladder's width would cut the longest label short.
                CHECK(w > cascade::gui::altLegendWidth(measure));
            }
        }
    }

    // --- coverage: bucketing -------------------------------------------------
    {
        CoverageMap cov;
        CHECK(cov.empty());
        CHECK(cov.filledBuckets() == 0);
        CHECK(cov.peakKm() == 0.0);
        // The geometry every bucket index below is computed from. A compile-
        // time assertion rather than a CHECK: MSVC warns on a constant
        // conditional, and the fact is knowable without running anything.
        static_assert(CoverageMap::kBuckets == 72, "five-degree buckets");
        CHECK_NEAR(CoverageMap::kBucketDeg, 5.0, 1e-9);

        // Due north lands in bucket 0, and so does everything up to but not
        // including five degrees.
        cov.record(0.0, 10.0);
        CHECK(cov.maxKm(0) == 10.0);
        CHECK(cov.filledBuckets() == 1);
        cov.record(4.999, 12.0);
        CHECK(cov.maxKm(0) == 12.0);
        CHECK(cov.filledBuckets() == 1);
        // Five degrees exactly is the NEXT bucket.
        cov.record(5.0, 3.0);
        CHECK(cov.maxKm(1) == 3.0);
        CHECK(cov.filledBuckets() == 2);
        // Due east, south and west land where the compass says.
        cov.record(90.0, 7.0);
        CHECK(cov.maxKm(18) == 7.0);
        cov.record(180.0, 8.0);
        CHECK(cov.maxKm(36) == 8.0);
        cov.record(270.0, 9.0);
        CHECK(cov.maxKm(54) == 9.0);
        CHECK(cov.filledBuckets() == 5);

        // THE WRAP AT 360. 359.9 is the last bucket and 360 is the first, and
        // an unnormalised index would be one past the end of the array.
        cov.record(359.999, 21.0);
        CHECK(cov.maxKm(CoverageMap::kBuckets - 1) == 21.0);
        cov.record(360.0, 30.0);
        CHECK(cov.maxKm(0) == 30.0);
        // Bearings outside 0..360 are normalised, not dropped and not clamped:
        // -90 is due west and 450 is due east.
        cov.record(-90.0, 40.0);
        CHECK(cov.maxKm(54) == 40.0);
        cov.record(450.0, 50.0);
        CHECK(cov.maxKm(18) == 50.0);
        cov.record(-720.0 + 180.0, 60.0);
        CHECK(cov.maxKm(36) == 60.0);

        // BOUNDS-SAFE READS. Nothing here may index the array out of range, and
        // an out-of-range bucket reads as "nothing heard".
        CHECK(cov.maxKm(-1) == 0.0);
        CHECK(cov.maxKm(CoverageMap::kBuckets) == 0.0);
        CHECK(cov.maxKm(1000000) == 0.0);
    }

    // --- coverage: it takes the MAXIMUM ------------------------------------
    {
        CoverageMap cov;
        cov.record(33.0, 120.0);
        CHECK(cov.maxKm(6) == 120.0);
        // A nearer sighting in the same bucket does not lower the record: the
        // question is how far this antenna has EVER heard that way.
        cov.record(33.0, 5.0);
        CHECK(cov.maxKm(6) == 120.0);
        cov.record(31.0, 80.0);
        CHECK(cov.maxKm(6) == 120.0);
        // A further one does raise it.
        cov.record(34.9, 250.0);
        CHECK(cov.maxKm(6) == 250.0);
        CHECK(cov.peakKm() == 250.0);
        // ...and only its own bucket moves.
        CHECK(cov.maxKm(5) == 0.0);
        CHECK(cov.maxKm(7) == 0.0);
        CHECK(cov.filledBuckets() == 1);

        // JUNK IS NOT A MEASUREMENT. A NaN bearing is what initialBearingDeg
        // returns for a target on top of the receiver; a NaN or non-positive
        // range is a broken plugin or an unset receiver position. None of them
        // may create a bucket, and none may destroy one.
        const double before = cov.maxKm(6);
        cov.record(kNaN, 100.0);
        cov.record(33.0, kNaN);
        cov.record(33.0, 0.0);
        cov.record(33.0, -50.0);
        cov.record(33.0, std::numeric_limits<double>::infinity());
        cov.record(std::numeric_limits<double>::infinity(), 100.0);
        // Past half the earth's circumference is not a terrestrial sighting.
        cov.record(33.0, 25000.0);
        CHECK(cov.maxKm(6) == before);
        CHECK(cov.filledBuckets() == 1);
        CHECK(cov.peakKm() == 250.0);
    }

    // --- coverage: what counts, by kind -------------------------------------
    // The report this pins: a receiver near Chicago read "best 17082 km" off
    // its ADS-B map. Every case goes through recordCoverage, the one call the
    // app makes per visible track, so the distance is measured exactly as the
    // app measures it.
    {
        const double rxLat = 41.94287, rxLon = -88.12718;
        // Tokyo is about 10,100 km from Chicago; Perth about 17,900 km.
        const double tokyoLat = 35.68, tokyoLon = 139.69;
        const double perthLat = -31.95, perthLon = 115.86;
        const double tokyoKm = greatCircleKm(rxLat, rxLon, tokyoLat, tokyoLon);
        const double perthKm = greatCircleKm(rxLat, rxLon, perthLat, perthLon);
        CHECK(tokyoKm > 9000.0 && tokyoKm < 11000.0);
        CHECK(perthKm > 17000.0 && perthKm < 19000.0);
        // A real aircraft 150 km west, from the same receiver.
        const double nearLat = 41.94287, nearLon = -89.94;
        const double nearKm = greatCircleKm(rxLat, rxLon, nearLat, nearLon);
        CHECK(nearKm > 140.0 && nearKm < 160.0);

        // AN AIRCRAFT PAST THE RADIO HORIZON IS A MIS-DECODE: refused, and it
        // takes no bucket. A real one counts.
        {
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, perthLat, perthLon, TrackKind::Aircraft);
            recordCoverage(cov, rxLat, rxLon, tokyoLat, tokyoLon, TrackKind::Aircraft);
            CHECK(cov.empty());
            recordCoverage(cov, rxLat, rxLon, nearLat, nearLon, TrackKind::Aircraft);
            CHECK(cov.filledBuckets() == 1);
            CHECK_NEAR(cov.peakKm(), nearKm, 1e-9);
            // ...and a mis-decode arriving after it does not move the record.
            recordCoverage(cov, rxLat, rxLon, perthLat, perthLon, TrackKind::Aircraft);
            CHECK_NEAR(cov.peakKm(), nearKm, 1e-9);
            CHECK(cov.filledBuckets() == 1);
        }
        // The same rule for a vessel.
        {
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, perthLat, perthLon, TrackKind::Vessel);
            CHECK(cov.empty());
        }
        // THE BOUNDARY. 1,000 km counts; just past it does not.
        {
            CHECK(coverageLimitKm(TrackKind::Aircraft) == kLineOfSightCoverageKm);
            CHECK(coverageLimitKm(TrackKind::Vessel) == kLineOfSightCoverageKm);
            const LatLon in = destinationPoint(rxLat, rxLon, 90.0, 999.0);
            const LatLon out = destinationPoint(rxLat, rxLon, 90.0, 1001.0);
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, out.latDeg, out.lonDeg, TrackKind::Aircraft);
            CHECK(cov.empty());
            recordCoverage(cov, rxLat, rxLon, in.latDeg, in.lonDeg, TrackKind::Aircraft);
            CHECK(cov.filledBuckets() == 1);
            CHECK_NEAR(cov.peakKm(), 999.0, 0.5);
        }
        // A SATELLITE NEVER COUNTS, even straight overhead-ish: its position
        // is a prediction, not a reception.
        {
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, nearLat, nearLon, TrackKind::Satellite);
            recordCoverage(cov, rxLat, rxLon, perthLat, perthLon, TrackKind::Satellite);
            CHECK(cov.empty());
            CHECK(coverageLimitKm(TrackKind::Satellite) == 0.0);
        }
        // ANYTHING ELSE keeps the physical limit: an HF station on the other
        // side of the world is a real reception.
        {
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, perthLat, perthLon, TrackKind::Other);
            CHECK(cov.filledBuckets() == 1);
            CHECK_NEAR(cov.peakKm(), perthKm, 1e-9);
        }
        // The bearing is measured from the receiver too: the western aircraft
        // lands in a western bucket (bearing about 270, bucket 53 or 54).
        {
            CoverageMap cov;
            recordCoverage(cov, rxLat, rxLon, nearLat, nearLon, TrackKind::Aircraft);
            CHECK(cov.maxKm(53) > 0.0 || cov.maxKm(54) > 0.0);
        }
    }

    // --- coverage: reset -----------------------------------------------------
    {
        CoverageMap cov;
        for (int i = 0; i < CoverageMap::kBuckets; ++i) {
            cov.record(static_cast<double>(i) * CoverageMap::kBucketDeg + 2.5,
                       10.0 + static_cast<double>(i));
        }
        CHECK(cov.filledBuckets() == CoverageMap::kBuckets);
        CHECK(!cov.empty());
        CHECK(cov.peakKm() == 10.0 + static_cast<double>(CoverageMap::kBuckets - 1));

        cov.reset();
        CHECK(cov.empty());
        CHECK(cov.filledBuckets() == 0);
        CHECK(cov.peakKm() == 0.0);
        // EVERY bucket, not just the counter: a reset that cleared the count
        // and left the distances would redraw the old lobe the moment one new
        // sighting arrived.
        int nonZero = 0;
        for (int i = 0; i < CoverageMap::kBuckets; ++i) {
            if (cov.maxKm(i) != 0.0) { ++nonZero; }
        }
        CHECK(nonZero == 0);

        // And it accumulates again from nothing afterwards.
        cov.record(45.0, 60.0);
        CHECK(cov.filledBuckets() == 1);
        CHECK(cov.maxKm(9) == 60.0);
        CHECK(cov.peakKm() == 60.0);
    }

    // --- the table sort ------------------------------------------------------
    {
        // Five rows whose every column orders them differently, so a sort that
        // ignored its key would fail on all but one column.
        const auto build = []() {
            std::vector<TrackRow> v;
            v.push_back(makeRow("aa1", "DELTA", 3000.0, 200.0, 10.0, 50.0, 350.0, 4000, 0));
            v.push_back(makeRow("bb2", "ALPHA", 1000.0, 100.0, 350.0, 90.0, 10.0, 1000, 1));
            v.push_back(makeRow("cc3", "CHARLIE", 9000.0, 50.0, 180.0, 10.0, 200.0, 3000, 2));
            v.push_back(makeRow("dd4", "BRAVO", 5000.0, 250.0, 90.0, 120.0, 90.0, 2000, 3));
            v.push_back(makeRow("ee5", "ECHO", 200.0, 150.0, 270.0, 70.0, 275.0, 5000, 4));
            return v;
        };

        std::vector<TrackRow> v = build();
        sortTrackRows(v, TrackSortKey::Label, true);
        CHECK(idsOf(v) == std::vector<std::string>({"bb2", "dd4", "cc3", "aa1", "ee5"}));
        sortTrackRows(v, TrackSortKey::Label, false);
        CHECK(idsOf(v) == std::vector<std::string>({"ee5", "aa1", "cc3", "dd4", "bb2"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Id, true);
        CHECK(idsOf(v) == std::vector<std::string>({"aa1", "bb2", "cc3", "dd4", "ee5"}));
        sortTrackRows(v, TrackSortKey::Id, false);
        CHECK(idsOf(v) == std::vector<std::string>({"ee5", "dd4", "cc3", "bb2", "aa1"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Altitude, true);
        CHECK(idsOf(v) == std::vector<std::string>({"ee5", "bb2", "aa1", "dd4", "cc3"}));
        sortTrackRows(v, TrackSortKey::Altitude, false);
        CHECK(idsOf(v) == std::vector<std::string>({"cc3", "dd4", "aa1", "bb2", "ee5"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Speed, true);
        CHECK(idsOf(v) == std::vector<std::string>({"cc3", "bb2", "ee5", "aa1", "dd4"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Course, true);
        CHECK(idsOf(v) == std::vector<std::string>({"aa1", "dd4", "cc3", "ee5", "bb2"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Distance, true);
        CHECK(idsOf(v) == std::vector<std::string>({"cc3", "aa1", "ee5", "bb2", "dd4"}));
        sortTrackRows(v, TrackSortKey::Distance, false);
        CHECK(idsOf(v) == std::vector<std::string>({"dd4", "bb2", "ee5", "aa1", "cc3"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Bearing, true);
        CHECK(idsOf(v) == std::vector<std::string>({"bb2", "dd4", "cc3", "ee5", "aa1"}));

        v = build();
        sortTrackRows(v, TrackSortKey::Age, true);
        CHECK(idsOf(v) == std::vector<std::string>({"bb2", "dd4", "cc3", "aa1", "ee5"}));
        sortTrackRows(v, TrackSortKey::Age, false);
        CHECK(idsOf(v) == std::vector<std::string>({"ee5", "aa1", "cc3", "dd4", "bb2"}));

        // THE SOURCE INDEX RIDES WITH THE ROW. Clicking a sorted row must
        // still select the target it names, which it can only do if the index
        // back into the host's vector moved with the row.
        v = build();
        sortTrackRows(v, TrackSortKey::Altitude, false);
        CHECK(rowAt(v, 0).id == "cc3");
        CHECK(rowAt(v, 0).source == 2u);
        CHECK(rowAt(v, 4).id == "ee5");
        CHECK(rowAt(v, 4).source == 4u);

        // THE THREE KEYS OF 0.99.121 sort like numbers, and a row with no value goes to the bottom in BOTH directions (the rule every key has).
        // vertical rate: the climbers first when descending order is asked, the divers first when ascending; selected altitude and heading by size.
        {
            const auto rowWith = [](const char* id, double vr, double sa, double sh, std::size_t src) {
                TrackRow r = makeRow(id, id, 1000.0, 100.0, 0.0, 1.0, 0.0, 1000, src);
                r.verticalRateMps = vr;
                r.selectedAltM = sa;
                r.selectedHeadingDeg = sh;
                return r;
            };
            const auto mk = [&]() {
                std::vector<TrackRow> w;
                w.push_back(rowWith("a", 5.0, 10000.0, 90.0, 0));
                w.push_back(rowWith("b", kNaN, kNaN, kNaN, 1));          // the source said nothing: bottom, whichever way
                w.push_back(rowWith("c", -8.0, 3000.0, 270.0, 2));
                w.push_back(rowWith("d", 0.0, 0.0, 0.0, 3));             // zero is a reading, not "unknown"
                w.push_back(rowWith("e", 12.0, 12000.0, 180.0, 4));
                return w;
            };
            std::vector<TrackRow> w = mk();
            sortTrackRows(w, TrackSortKey::VerticalRate, true);
            CHECK(idsOf(w) == std::vector<std::string>({"c", "d", "a", "e", "b"}));
            sortTrackRows(w, TrackSortKey::VerticalRate, false);
            CHECK(idsOf(w) == std::vector<std::string>({"e", "a", "d", "c", "b"}));
            w = mk();
            sortTrackRows(w, TrackSortKey::SelectedAltitude, true);
            CHECK(idsOf(w) == std::vector<std::string>({"d", "c", "a", "e", "b"}));
            sortTrackRows(w, TrackSortKey::SelectedAltitude, false);
            CHECK(idsOf(w) == std::vector<std::string>({"e", "a", "c", "d", "b"}));
            w = mk();
            sortTrackRows(w, TrackSortKey::SelectedHeading, true);
            CHECK(idsOf(w) == std::vector<std::string>({"d", "a", "e", "c", "b"}));
            sortTrackRows(w, TrackSortKey::SelectedHeading, false);
            CHECK(idsOf(w) == std::vector<std::string>({"c", "e", "a", "d", "b"}));
            // the source index rides along
            CHECK(rowAt(w, 0).source == 2u);
        }
    }

    // --- the table sort: unknowns go last, both ways -------------------------
    {
        std::vector<TrackRow> v;
        v.push_back(makeRow("known-hi", "H", 9000.0, 90.0, 90.0, 200.0, 90.0, 10, 0));
        v.push_back(makeRow("unknown", "U", kNaN, kNaN, kNaN, kNaN, kNaN, 20, 1));
        v.push_back(makeRow("known-lo", "L", 100.0, 10.0, 10.0, 20.0, 10.0, 30, 2));

        const TrackSortKey keys[] = {TrackSortKey::Altitude, TrackSortKey::Speed,
                                     TrackSortKey::Course, TrackSortKey::Distance,
                                     TrackSortKey::Bearing};
        for (TrackSortKey k : keys) {
            std::vector<TrackRow> asc = v;
            sortTrackRows(asc, k, true);
            CHECK(idsOf(asc) ==
                  std::vector<std::string>({"known-lo", "known-hi", "unknown"}));
            std::vector<TrackRow> desc = v;
            sortTrackRows(desc, k, false);
            CHECK(idsOf(desc) ==
                  std::vector<std::string>({"known-hi", "known-lo", "unknown"}));
        }

        // All-unknown does not crash and does not reorder.
        std::vector<TrackRow> allNaN;
        allNaN.push_back(makeRow("x", "X", kNaN, kNaN, kNaN, kNaN, kNaN, 1, 0));
        allNaN.push_back(makeRow("y", "Y", kNaN, kNaN, kNaN, kNaN, kNaN, 2, 1));
        sortTrackRows(allNaN, TrackSortKey::Distance, true);
        CHECK(idsOf(allNaN) == std::vector<std::string>({"x", "y"}));
        sortTrackRows(allNaN, TrackSortKey::Distance, false);
        CHECK(idsOf(allNaN) == std::vector<std::string>({"x", "y"}));

        // Empty and single-row vectors are not special cases anywhere.
        std::vector<TrackRow> none;
        sortTrackRows(none, TrackSortKey::Age, true);
        CHECK(none.empty());
        std::vector<TrackRow> one;
        one.push_back(makeRow("solo", "S", 1.0, 1.0, 1.0, 1.0, 1.0, 1, 0));
        sortTrackRows(one, TrackSortKey::Age, false);
        CHECK(idsOf(one) == std::vector<std::string>({"solo"}));
    }

    // --- the table sort is STABLE -------------------------------------------
    {
        // Four rows tied on age, in a known order. A stable sort leaves them
        // exactly as they were; an unstable one is free to shuffle rows the
        // user is reading, which is what makes a live table unusable.
        std::vector<TrackRow> v;
        v.push_back(makeRow("p", "P", 1.0, 1.0, 1.0, 1.0, 1.0, 500, 0));
        v.push_back(makeRow("q", "Q", 2.0, 2.0, 2.0, 2.0, 2.0, 500, 1));
        v.push_back(makeRow("r", "R", 3.0, 3.0, 3.0, 3.0, 3.0, 500, 2));
        v.push_back(makeRow("s", "S", 4.0, 4.0, 4.0, 4.0, 4.0, 500, 3));
        sortTrackRows(v, TrackSortKey::Age, true);
        CHECK(idsOf(v) == std::vector<std::string>({"p", "q", "r", "s"}));
        sortTrackRows(v, TrackSortKey::Age, false);
        CHECK(idsOf(v) == std::vector<std::string>({"p", "q", "r", "s"}));
    }

    // --- the altitude legend is WIDE ENOUGH FOR ITS OWN LABELS ---------------
    {
        // The shipped legend used a hard-coded 74 px panel, and three of its
        // six labels drew past it and were clipped by the map's clip rect:
        // "20-30 kft" and "10-20 kft" lost their final "t"s and "> 30 kft" lost
        // its last character. A legend the user cannot read is worse than none,
        // because nothing on screen says it has been truncated.
        //
        // Measured with a fixed-advance stand-in for the font rather than with
        // ImGui, which needs a context and a window: what is under test is the
        // arithmetic that turns label widths into a panel width, and it must
        // hold for ANY font, so the test asserts the PROPERTY - every label
        // fits, whatever the per-character advance - rather than a number.
        for (const float advance : {6.0f, 7.0f, 13.5f}) {
            const auto measure = [advance](const char* s) {
                return advance * static_cast<float>(std::strlen(s));
            };
            const float w = cascade::gui::altLegendWidth(measure);
            // The fixed parts, in the order the legend draws them: pad, swatch,
            // pad, label, pad.
            const float fixed = cascade::gui::kAltLegendPad + cascade::gui::kAltLegendSwatch +
                                cascade::gui::kAltLegendPad + cascade::gui::kAltLegendPad;
            for (int i = 0; i < kAltBandCount; ++i) {
                CHECK(w >= fixed + measure(altBandStyle(i).label));
            }
            // ...and no wider than the longest label needs, so the legend does
            // not creep across the map as bands are renamed.
            float longest = 0.0f;
            for (int i = 0; i < kAltBandCount; ++i) {
                const float lw = measure(altBandStyle(i).label);
                if (lw > longest) { longest = lw; }
            }
            CHECK_NEAR(w, fixed + longest, 0.001);
        }
    }

    // --- the table leaves room for the line drawn under it -------------------
    {
        using cascade::gui::tableHeightReservingLines;
        // Nothing to reserve: zero, which is ImGui's "take what is left" and
        // the behaviour every other table in the app wants.
        CHECK_NEAR(tableHeightReservingLines(200.0f, 18.0f, 0), 0.0f, 1e-6);
        CHECK_NEAR(tableHeightReservingLines(200.0f, 18.0f, -1), 0.0f, 1e-6);
        // One line reserved: exactly that line, off the bottom.
        CHECK_NEAR(tableHeightReservingLines(200.0f, 18.0f, 1), 182.0f, 1e-6);
        CHECK_NEAR(tableHeightReservingLines(200.0f, 18.0f, 2), 164.0f, 1e-6);
        // A PANE TOO SHORT TO HOLD BOTH still returns a positive height. Zero
        // here would mean "use everything left" and would put the reserved line
        // back below the fold - the exact bug this reserves against - so the
        // squeezed case must never produce it.
        CHECK(tableHeightReservingLines(10.0f, 18.0f, 1) > 0.0f);
        CHECK(tableHeightReservingLines(0.0f, 18.0f, 1) > 0.0f);
        CHECK(tableHeightReservingLines(-40.0f, 18.0f, 1) > 0.0f);
        // A degenerate line height cannot make it negative either.
        CHECK(tableHeightReservingLines(200.0f, 0.0f, 1) > 0.0f);
    }

    // --- the three columns fit their own headings ----------------------------
    //
    // THE MEASUREMENTS ARE FROM THE RUNNING APP, not invented: at a 620 px map
    // window the list's table gets 173 px for its columns, the heading
    // "Callsign" measures 51 px, a six-character ICAO identifier measures 42 px
    // and the "Details" button measures 58 px. With ImGui's default four
    // pixels of cell padding those numbers do not fit, and the heading was
    // rendering as "Callsi..." - which is the complaint that started this whole
    // change, reappearing in a three-column table. The pixel figures are what
    // make these cases a regression test rather than an exercise.
    {
        using cascade::gui::trackListFit;
        using cascade::gui::TrackListFit;

        const float kAvail620 = 173.0f;
        const float kCallsign = 51.0f;
        const float kId = 42.0f;
        const float kButton = 58.0f;

        // THE DEFECT, stated as a measurement: four pixels of padding per side
        // does not fit at the width the list actually gets.
        const TrackListFit tight = trackListFit(kAvail620, kCallsign, kId, kButton, 4.0f);
        CHECK(!tight.headingsFit);
        // ...and two pixels does. This is the assertion the fix has to keep
        // true; it is the whole reason the padding was narrowed.
        const TrackListFit ok = trackListFit(kAvail620, kCallsign, kId, kButton, 2.0f);
        CHECK(ok.headingsFit);
        CHECK(ok.callsignW >= kCallsign);
        CHECK(ok.idW >= kId);
        // The button never gives up width - a details button squeezed to
        // nothing is a details button that cannot be pressed.
        CHECK_NEAR(ok.detailsW, kButton, 1e-4);

        // AND WHEN IT STILL DOES NOT FIT, spending less on the button is what
        // buys the room back. This is exactly what the list does at widths
        // below about 600 px: the same call with a compact button fits where
        // the full-width one did not.
        const TrackListFit narrow = trackListFit(150.0f, kCallsign, kId, kButton, 2.0f);
        CHECK(!narrow.headingsFit);
        const TrackListFit narrowCompact = trackListFit(150.0f, kCallsign, kId, 26.0f, 2.0f);
        CHECK(narrowCompact.headingsFit);

        // --- the arithmetic itself ------------------------------------------
        // A WIDE LIST: everything fits, the surplus is split in proportion to
        // what each column needs, and the three widths plus the three columns'
        // padding account for every pixel available. The last of those is what
        // stops the table either overflowing its pane or leaving a gap at the
        // right.
        const TrackListFit wide = trackListFit(400.0f, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(wide.headingsFit);
        CHECK_NEAR(wide.detailsW, 60.0f, 1e-4);
        // 400 - 60 of button - 24 of padding leaves 316; the needs are 50 and
        // 25, so 241 of surplus goes out 50:75 and 25:75.
        CHECK_NEAR(wide.callsignW, 50.0f + 241.0f * (50.0f / 75.0f), 1e-3);
        CHECK_NEAR(wide.idW, 25.0f + 241.0f * (25.0f / 75.0f), 1e-3);
        CHECK_NEAR(wide.callsignW + wide.idW + wide.detailsW + 24.0f, 400.0f, 1e-3);
        // The wider need gets the bigger share, which is the point of splitting
        // by need at all.
        CHECK(wide.callsignW > wide.idW);
        // AND THE TWO STAY IN THE RATIO OF THEIR TEXT whatever the surplus.
        // That is not decoration: these two numbers are handed to ImGui as
        // stretch WEIGHTS, so only their ratio survives, and a surplus split
        // any other way would mean the tested widths and the drawn ones differ.
        CHECK_NEAR(wide.callsignW / wide.idW, 50.0f / 25.0f, 1e-4);

        // EXACTLY ENOUGH: no surplus, no shortfall, and still reported as
        // fitting - the boundary has to land on the fitting side or the list
        // would swap to a compact button one pixel early forever.
        const TrackListFit exact = trackListFit(60.0f + 24.0f + 75.0f, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(exact.headingsFit);
        CHECK_NEAR(exact.callsignW, 50.0f, 1e-4);
        CHECK_NEAR(exact.idW, 25.0f, 1e-4);

        // ONE PIXEL SHORT: reported as not fitting, and the shortfall is shared
        // rather than taken out of one column.
        const TrackListFit short1 = trackListFit(60.0f + 24.0f + 75.0f - 1.0f, 50.0f, 25.0f,
                                                 60.0f, 4.0f);
        CHECK(!short1.headingsFit);
        CHECK(short1.callsignW < 50.0f);
        CHECK(short1.idW < 25.0f);
        CHECK_NEAR(short1.callsignW + short1.idW + short1.detailsW + 24.0f,
                   60.0f + 24.0f + 75.0f - 1.0f, 1e-3);

        // DEGENERATE WIDTHS PRODUCE NO NEGATIVE COLUMN. These numbers become
        // ImGui stretch weights and a negative one lays a table out inside out,
        // so every one of them is checked rather than assumed.
        const TrackListFit tiny = trackListFit(10.0f, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(!tiny.headingsFit);
        CHECK(tiny.callsignW >= 0.0f);
        CHECK(tiny.idW >= 0.0f);
        CHECK(tiny.detailsW > 0.0f);
        const TrackListFit zero = trackListFit(0.0f, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(zero.callsignW >= 0.0f);
        CHECK(zero.idW >= 0.0f);
        const TrackListFit negAvail = trackListFit(-200.0f, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(negAvail.callsignW >= 0.0f);
        CHECK(negAvail.idW >= 0.0f);
        CHECK(!negAvail.headingsFit);
        const TrackListFit negText = trackListFit(400.0f, -50.0f, -25.0f, -60.0f, -4.0f);
        CHECK(negText.callsignW >= 0.0f);
        CHECK(negText.idW >= 0.0f);
        CHECK(negText.detailsW >= 0.0f);
        // NO TEXT AT ALL still divides the width instead of dividing by zero.
        const TrackListFit noText = trackListFit(300.0f, 0.0f, 0.0f, 0.0f, 0.0f);
        CHECK(noText.callsignW >= 0.0f);
        CHECK(noText.idW >= 0.0f);
        CHECK_NEAR(noText.callsignW + noText.idW + noText.detailsW, 300.0f, 1e-3);

        // NaN IN IS NOT NaN OUT. The available width comes from ImGui's layout
        // and the text widths from a font measurement; a NaN reaching a column
        // weight would corrupt the table silently rather than loudly.
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const TrackListFit nanAvail = trackListFit(qnan, 50.0f, 25.0f, 60.0f, 4.0f);
        CHECK(std::isfinite(nanAvail.callsignW));
        CHECK(std::isfinite(nanAvail.idW));
        CHECK(std::isfinite(nanAvail.detailsW));
        CHECK(nanAvail.callsignW >= 0.0f);
        CHECK(nanAvail.idW >= 0.0f);
        CHECK(!nanAvail.headingsFit);
    }

    // --- the menu-to-sort-key mapping and the opening order ------------------
    //
    // It was trackSortKeyForColumn, one key per column of an eight-column
    // table. The table is three things now - callsign, id and a details button
    // - and the eight keys live in a menu above it, because eight headings in
    // the width the list gets were truncated past reading. THE MAPPING IS THE
    // SAME EIGHT KEYS IN THE SAME ORDER, which is the point: the columns went,
    // the questions they could answer did not.
    {
        using cascade::gui::kTrackSortDefaultIndex;
        using cascade::gui::kTrackSortKeyCount;
        using cascade::gui::trackSortKeyForMenuIndex;
        // The eight keys, in the order the menu lists them.
        CHECK(trackSortKeyForMenuIndex(0) == TrackSortKey::Label);
        CHECK(trackSortKeyForMenuIndex(1) == TrackSortKey::Id);
        CHECK(trackSortKeyForMenuIndex(2) == TrackSortKey::Altitude);
        CHECK(trackSortKeyForMenuIndex(3) == TrackSortKey::Speed);
        CHECK(trackSortKeyForMenuIndex(4) == TrackSortKey::Course);
        CHECK(trackSortKeyForMenuIndex(5) == TrackSortKey::Distance);
        CHECK(trackSortKeyForMenuIndex(6) == TrackSortKey::Bearing);
        CHECK(trackSortKeyForMenuIndex(7) == TrackSortKey::Age);
        // ...and, appended in 0.99.121, the three a track source's extra facts fill (a remembered index keeps its key).
        CHECK(trackSortKeyForMenuIndex(8) == TrackSortKey::VerticalRate);
        CHECK(trackSortKeyForMenuIndex(9) == TrackSortKey::SelectedAltitude);
        CHECK(trackSortKeyForMenuIndex(10) == TrackSortKey::SelectedHeading);
        // Out of range answers with the default rather than with whatever the
        // last case happened to be.
        CHECK(trackSortKeyForMenuIndex(-1) == TrackSortKey::Label);
        CHECK(trackSortKeyForMenuIndex(99) == TrackSortKey::Label);

        // THE COUNT IS THE MENU'S BOUND, and the loop that builds the menu runs
        // to it. If it disagreed with the mapping the menu would silently list
        // fewer keys than exist - which is how "sort by distance" would
        // disappear without a line of code saying so.
        // A compile-time check rather than a CHECK: both halves are constants,
        // so a runtime comparison of them is a conditional the compiler folds
        // away and warns about, and this fails louder and earlier anyway.
        static_assert(kTrackSortKeyCount == 11,
                      "the sort menu carries every key the eight columns did, and the three of 0.99.121");
        // EVERY INDEX BELOW THE COUNT REACHES A DISTINCT KEY. Two menu entries
        // answering the same key, or one key unreachable, are both invisible on
        // screen and both mean a question can no longer be asked.
        {
            std::vector<TrackSortKey> seen;
            for (int i = 0; i < kTrackSortKeyCount; ++i) {
                const TrackSortKey k = trackSortKeyForMenuIndex(i);
                CHECK(std::find(seen.begin(), seen.end(), k) == seen.end());
                seen.push_back(k);
            }
            CHECK(seen.size() == static_cast<std::size_t>(kTrackSortKeyCount));
            // DISTANCE AND BEARING SURVIVED THE COLUMNS BEING CUT. Named
            // explicitly rather than left to the count, because they are the
            // two the owner added to answer "what is nearest me" and the two a
            // three-column list would otherwise have quietly dropped.
            CHECK(std::find(seen.begin(), seen.end(), TrackSortKey::Distance) !=
                  seen.end());
            CHECK(std::find(seen.begin(), seen.end(), TrackSortKey::Bearing) !=
                  seen.end());
        }

        // EVERY KEY HAS ITS OWN NAME. The menu shows one key at a time, so the
        // name is the only thing distinguishing them; an empty one or a repeat
        // makes the control unusable in a way nothing else would catch.
        {
            std::vector<std::string> names;
            for (int i = 0; i < kTrackSortKeyCount; ++i) {
                const char* n = cascade::gui::trackSortKeyName(trackSortKeyForMenuIndex(i));
                CHECK(n != nullptr);
                const std::string s = (n != nullptr) ? std::string(n) : std::string();
                CHECK(!s.empty());
                CHECK(std::find(names.begin(), names.end(), s) == names.end());
                names.push_back(s);
            }
            CHECK(names.size() == static_cast<std::size_t>(kTrackSortKeyCount));
            // UNITS IN THE NAME. The columns that carried "Alt ft" and
            // "Dist km" are gone, so the menu is the only place the unit is
            // written down; a bearing read as a distance is exactly the
            // mistake the old headings existed to prevent.
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::Distance)) ==
                  "Distance (km)");
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::Bearing)) ==
                  "Bearing (deg)");
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::Altitude)) ==
                  "Altitude (ft)");
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::VerticalRate)) ==
                  "Vertical rate (ft/min)");
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::SelectedAltitude)) ==
                  "Selected altitude (ft)");
            CHECK(std::string(cascade::gui::trackSortKeyName(TrackSortKey::SelectedHeading)) ==
                  "Selected heading (deg)");
        }

        // THE LIST OPENS SORTED BY CALLSIGN. The window's remembered sort key
        // was once initialised to Distance while the table's DefaultSort column
        // was the callsign, so ImGui reported Label on the first frame and
        // overwrote it: the code said one thing and the screen did another. The
        // two halves are now one constant, and the window seeds itself through
        // this exact call.
        CHECK(trackSortKeyForMenuIndex(kTrackSortDefaultIndex) == TrackSortKey::Label);
    }

    // --- "no altitude" is grey (0.99.74) -------------------------------------
    //
    // A tester (2026-10-12): "instead of highlighting aircraft that are not
    // transmitting the altitude in red, which is the same as <1,000 ft. Maybe
    // color this in grey or black. I would like to be able to distinguish the
    // two." The decision and the colour are pure, so they are pinned here; the
    // map's use of them is read off its draw data in test_map_view.
    {
        using cascade::gui::noAltitudeStyle;
        using cascade::gui::noAltitudeUsesGrey;
        using cascade::gui::TrackKind;

        // ONLY AN AIRCRAFT. A ship or an APRS station that reports no altitude
        // is not an aircraft whose altitude went missing, and the per-kind
        // colour is what tells several kinds on one map apart.
        CHECK(noAltitudeUsesGrey(TrackKind::Aircraft));
        CHECK(!noAltitudeUsesGrey(TrackKind::Vessel));
        CHECK(!noAltitudeUsesGrey(TrackKind::Satellite));
        CHECK(!noAltitudeUsesGrey(TrackKind::Other));

        const cascade::gui::AltBandStyle& g = noAltitudeStyle();
        // NEUTRAL: a grey carrying a hue could be read as a band.
        CHECK(g.r == g.g && g.g == g.b);
        // MID-LUMINANCE, inside the window every band is held to: black - which
        // the request offered - vanishes on the near-black map, and a pale grey
        // washes out on an OSM raster.
        const int lum = (299 * g.r + 587 * g.g + 114 * g.b) / 1000;
        CHECK(lum >= 90);
        CHECK(lum <= 210);
        CHECK(std::string(g.label) == "no altitude");

        // DISTINGUISHABLE FROM EVERY BAND, and specifically no harder to tell
        // from its nearest band than the closest pair of bands are from each
        // other - the standard the palette already set itself.
        double minBand = 1e9;
        double minPair = 1e9;
        for (int i = 0; i < kAltBandCount; ++i) {
            const double d = deltaE76(altBandStyle(i), g.r, g.g, g.b);
            if (d < minBand) { minBand = d; }
            // Byte-distinct, which is what the drawing code needs.
            CHECK(altBandStyle(i).r != g.r || altBandStyle(i).g != g.g ||
                  altBandStyle(i).b != g.b);
            for (int j = i + 1; j < kAltBandCount; ++j) {
                const double p = deltaE76(altBandStyle(i), altBandStyle(j));
                if (p < minPair) { minPair = p; }
            }
        }
        std::printf("  no-altitude grey %d,%d,%d: luma %d, nearest band dE76 %.1f (closest pair of bands %.1f)\n",
                    g.r, g.g, g.b, lum, minBand, minPair);
        CHECK(minBand >= minPair);
        CHECK_NEAR(minBand, 42.1, 0.5);

        // AND NOT THE KIND RED OR THE EMERGENCY RED: the whole point is that it
        // is not read as either.
        const cascade::gui::AltBandStyle kindRed = {235, 40, 40, "kind"};
        const cascade::gui::AltBandStyle emergencyRed = {255, 45, 45, "emergency"};
        CHECK(deltaE76(kindRed, g.r, g.g, g.b) > 50.0);
        CHECK(deltaE76(emergencyRed, g.r, g.g, g.b) > 50.0);

        // THE LEGEND ROW. "no altitude" is longer than any band label, so the
        // plate measured with it is wider than the plate measured without, and
        // it fits the row whatever the font's advance.
        for (const float advance : {6.0f, 7.0f, 13.5f}) {
            const auto measure = [advance](const char* s) {
                return advance * static_cast<float>(std::strlen(s));
            };
            const float fixed = cascade::gui::kAltLegendPad + cascade::gui::kAltLegendSwatch +
                                cascade::gui::kAltLegendPad + cascade::gui::kAltLegendPad;
            const float without = cascade::gui::altLegendWidth(measure);
            const float with = cascade::gui::altLegendWidth(measure, "no altitude");
            CHECK(with >= fixed + measure("no altitude"));
            CHECK(with > without);
            CHECK_NEAR(with, fixed + measure("no altitude"), 0.001);
            // Passing null is the legend without the row, exactly as before.
            CHECK_NEAR(cascade::gui::altLegendWidth(measure, nullptr), without, 0.001);
            // A TRANSLATION LONGER THAN THAT is measured too, and a shorter one
            // never narrows the plate below its widest band.
            CHECK(cascade::gui::altLegendWidth(measure, "keine Hoehenangabe") >=
                  fixed + measure("keine Hoehenangabe"));
            CHECK_NEAR(cascade::gui::altLegendWidth(measure, "n/a"), without, 0.001);
        }
        // The plate is one row taller with the row than without.
        CHECK(cascade::gui::altLegendRowCount(kAltBandCount, false) == kAltBandCount);
        CHECK(cascade::gui::altLegendRowCount(kAltBandCount, true) == kAltBandCount + 1);
        CHECK(cascade::gui::altLegendRowCount(cascade::gui::kOrbitBandCount, false) ==
              cascade::gui::kOrbitBandCount);
    }

    // --- where the map puts a point, and what is on screen (0.99.74) ---------
    //
    // The list's "On screen only" switch asks MapView::isOnScreen, which is
    // mapPointOnScreen on the last frame's geometry; mapPointOnScreen is
    // mapProjectPoint with a bounds test, and mapProjectPoint is toScreen's own
    // arithmetic. All pure, so every edge is pinned here.
    {
        using cascade::gui::mapMercatorY;
        using cascade::gui::mapPointOnScreen;
        using cascade::gui::mapProjectPoint;
        const double kInf = std::numeric_limits<double>::infinity();

        // THE MERCATOR WORLD SQUARE, independently stated: the equator is half
        // way down, the two poles' limits are the top and the bottom, and north
        // and south are mirror images.
        CHECK_NEAR(mapMercatorY(0.0), 0.5, 1e-12);
        CHECK_NEAR(mapMercatorY(85.05112878), 0.0, 1e-6);
        CHECK_NEAR(mapMercatorY(-85.05112878), 1.0, 1e-6);
        CHECK_NEAR(mapMercatorY(40.0) + mapMercatorY(-40.0), 1.0, 1e-12);
        // Beyond the projection's limit the latitude is CLAMPED, as the tiles
        // are: a point at 89 N lands where 85.05 N does.
        CHECK_NEAR(mapMercatorY(89.0), mapMercatorY(85.05112878), 1e-12);
        CHECK_NEAR(mapMercatorY(-89.0), mapMercatorY(-85.05112878), 1e-12);

        // A KNOWN VIEW: 800 x 600 px, centred on 51 N 10 E, 8 degrees of
        // longitude across (100 px per degree), so 6 degrees of latitude fit.
        for (const bool mercator : {false, true}) {
            // The centre is the middle of the map, in both projections.
            const cascade::gui::MapPixel c =
                mapProjectPoint(51.0, 10.0, 8.0, 800.0, 600.0, mercator, 51.0, 10.0);
            CHECK_NEAR(c.x, 400.0, 1e-9);
            CHECK_NEAR(c.y, 300.0, 1e-9);
            CHECK(mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 10.0));
            // Far outside, in every direction.
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 0.0, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 100.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, -33.0, -150.0));
            // A NaN or infinite position is on no map.
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, kNaN, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, kNaN));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, kInf, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, -kInf));
            // A view with no area, no span or no centre has nothing in it.
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 0.0f, 600.0f, mercator, 51.0, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 0.0f, mercator, 51.0, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 0.0, 800.0f, 600.0f, mercator, 51.0, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, -8.0, 800.0f, 600.0f, mercator, 51.0, 10.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, kNaN, 800.0f, 600.0f, mercator, 51.0, 10.0));
            CHECK(!mapPointOnScreen(kNaN, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 10.0));
            // EXACTLY ON THE EAST EDGE (4 degrees out = pixel 800 of 800) counts
            // as inside; a hair beyond does not. Likewise the west edge.
            CHECK(mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 14.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 14.001));
            CHECK(mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 6.0));
            CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, mercator, 51.0, 5.999));
            // THE ANTIMERIDIAN, the short way round: a view centred on 179.5 E
            // and 4 degrees across takes in -179.8 (0.7 degrees east of the
            // centre) and 179.0, and not -177.0 (3.5 degrees east) or 170.0.
            CHECK(mapPointOnScreen(0.0, 179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, -179.8));
            CHECK(mapPointOnScreen(0.0, 179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, 179.0));
            CHECK(!mapPointOnScreen(0.0, 179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, -177.0));
            CHECK(!mapPointOnScreen(0.0, 179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, 170.0));
            // ...and the mirror image, centred on -179.5.
            CHECK(mapPointOnScreen(0.0, -179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, 179.8));
            CHECK(!mapPointOnScreen(0.0, -179.5, 4.0, 800.0f, 600.0f, mercator, 0.0, 177.0));
        }

        // EQUIRECTANGULAR EDGES, north and south: 6 degrees of latitude fit,
        // so 3 each side of the centre, exactly.
        CHECK(mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, false, 54.0, 10.0));
        CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, false, 54.001, 10.0));
        CHECK(mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, false, 48.0, 10.0));
        CHECK(!mapPointOnScreen(51.0, 10.0, 8.0, 800.0f, 600.0f, false, 47.999, 10.0));

        // THE TWO PROJECTIONS PUT THE SAME POINT AT DIFFERENT HEIGHTS: Mercator
        // stretches latitude away from the equator, so 1.4 degrees north of the
        // centre of a 4-degree view is 80 px up equirectangularly and well off
        // the top of a Mercator map. The decision flips with the projection.
        const cascade::gui::MapPixel eq =
            mapProjectPoint(51.0, 0.0, 4.0, 800.0, 600.0, false, 52.4, 0.0);
        const cascade::gui::MapPixel mer =
            mapProjectPoint(51.0, 0.0, 4.0, 800.0, 600.0, true, 52.4, 0.0);
        std::printf("  52.4 N in a 4-degree view centred on 51 N: y = %.1f equirectangular, %.1f Mercator\n",
                    eq.y, mer.y);
        CHECK_NEAR(eq.x, mer.x, 1e-9);
        CHECK(std::fabs(eq.y - mer.y) > 100.0);
        CHECK_NEAR(eq.y, 20.0, 1e-9);
        CHECK(mer.y < 0.0);
        CHECK(mapPointOnScreen(51.0, 0.0, 4.0, 800.0f, 600.0f, false, 52.4, 0.0));
        CHECK(!mapPointOnScreen(51.0, 0.0, 4.0, 800.0f, 600.0f, true, 52.4, 0.0));
        // The conformal check: in Mercator one degree of latitude near the
        // centre is 1 / cos(lat) degrees of longitude tall in pixels, so 0.1
        // degree north of 51 N is 0.1 / cos(51 deg) * (800 / 4) px up.
        const cascade::gui::MapPixel up =
            mapProjectPoint(51.0, 0.0, 4.0, 800.0, 600.0, true, 51.1, 0.0);
        CHECK_NEAR(300.0 - up.y, 0.1 / std::cos(deg2rad(51.05)) * 200.0, 0.2);
    }

    // --- the target detail block ---------------------------------------------
    testTrackDetailLines();

    // --- targets heard without a position (0.99.75) ---------------------------
    //
    // The heading over the target list, and the second line of a row for a target
    // the source hears and cannot place yet. Both take the translator as an
    // argument and are run here with the identity, so what is pinned is the
    // English the catalogues are keyed on.
    {
        const auto english = [](const char* s) { return s; };
        using cascade::gui::targetCountText;
        // NOTHING HEARD UNPLACED: the lines are the ones the list has always had.
        CHECK(targetCountText(0, 0, 0, english) == "0 targets");
        CHECK(targetCountText(1, 1, 0, english) == "1 target");
        CHECK(targetCountText(3, 3, 0, english) == "3 targets");
        CHECK(targetCountText(3, 41, 0, english) == "3 of 41 targets");
        CHECK(targetCountText(0, 12, 0, english) == "0 of 12 targets");
        // SOME HEARD WITHOUT A POSITION: the second number is said, in the wording
        // the owner gave, with the singular and the "N of M" forms as whole strings
        // of their own.
        CHECK(targetCountText(3, 3, 2, english) == "3 targets, 2 heard without a position");
        CHECK(targetCountText(0, 0, 5, english) == "0 targets, 5 heard without a position");
        CHECK(targetCountText(1, 1, 1, english) == "1 target, 1 heard without a position");
        CHECK(targetCountText(3, 41, 2, english) ==
              "3 of 41 targets, 2 heard without a position");
        // THE TRANSLATOR IS APPLIED TO THE WHOLE FORMAT, and the numbers go in after.
        const auto marked = [](const char* s) {
            static std::string held;
            held = std::string("<") + s + ">";
            return held.c_str();
        };
        CHECK(targetCountText(3, 3, 2, marked) == "<3 targets, 2 heard without a position>");
        CHECK(targetCountText(3, 3, 0, marked) == "<3 targets>");

        // THE ROW'S SECOND LINE: the altitude where one is known, then the words.
        using cascade::gui::TrackKind;
        using cascade::gui::unplacedRowNote;
        const double kNaN = std::numeric_limits<double>::quiet_NaN();
        CHECK(unplacedRowNote(kNaN, TrackKind::Aircraft, english) == "no position yet");
        CHECK(unplacedRowNote(10668.0, TrackKind::Aircraft, english) ==
              "35000 ft - no position yet");
        CHECK(unplacedRowNote(0.0, TrackKind::Aircraft, english) == "0 ft - no position yet");
        CHECK(unplacedRowNote(421000.0, TrackKind::Satellite, english) ==
              "421 km - no position yet");
        CHECK(unplacedRowNote(10668.0, TrackKind::Aircraft, marked) == "35000 ft - <no position yet>");
        // THE WORD BESIDE AN ESTIMATED ROW (0.99.78), through the same translator.
        using cascade::gui::estimatedRowNote;
        CHECK(estimatedRowNote(english) == "estimated");
        CHECK(estimatedRowNote(marked) == "<estimated>");

        // THE DETAIL BLOCK: a target with no position says so where the position
        // would be, prints no coordinates and no range or bearing (they have nothing
        // to be measured to), and still says everything else it knows.
        cascade::gui::TrackDetailInput in;
        in.label = "BAW123";
        in.id = "400A1B";
        in.source = "ADS-B";
        in.hasPosition = false;
        in.latDeg = kNaN;
        in.lonDeg = kNaN;
        in.altM = 10668.0;
        in.hasHome = true;
        in.homeLatDeg = 51.0;
        in.homeLonDeg = 0.0;
        in.ageMs = 2500;
        std::string text;
        for (const cascade::gui::TrackDetailLine& l : cascade::gui::buildTrackDetailLines(in)) {
            text += l.text;
            text += '\n';
        }
        std::printf("--- unplaced block ---\n%s", text.c_str());
        CHECK(text.find("pos     no position yet") != std::string::npos);
        CHECK(text.find("nan") == std::string::npos);
        CHECK(text.find("range") == std::string::npos);
        CHECK(text.find("alt     10668 m") != std::string::npos);
        CHECK(text.find("age     2.5 s") != std::string::npos);
        // ...and the same target WITH a position is unchanged: coordinates, range.
        in.hasPosition = true;
        in.latDeg = 52.0;
        in.lonDeg = 1.0;
        text.clear();
        for (const cascade::gui::TrackDetailLine& l : cascade::gui::buildTrackDetailLines(in)) {
            text += l.text;
            text += '\n';
        }
        CHECK(text.find("pos     52.00000, 1.00000") != std::string::npos);
        CHECK(text.find("range   ") != std::string::npos);
        CHECK(text.find("no position yet") == std::string::npos);
        CHECK(text.find("estimated from the last fix") == std::string::npos);
        // ...and an ESTIMATED position (0.99.78) keeps its coordinates and range,
        // and says under them what they are.
        in.estimated = true;
        text.clear();
        for (const cascade::gui::TrackDetailLine& l : cascade::gui::buildTrackDetailLines(in)) {
            text += l.text;
            text += '\n';
        }
        CHECK(text.find("pos     52.00000, 1.00000\n        estimated from the last fix") !=
              std::string::npos);
        CHECK(text.find("range   ") != std::string::npos);
        in.estimated = false;

        // A NaN POSITION NEVER REACHES THE COVERAGE MAP, whatever the caller did:
        // the accumulator refuses a sighting it cannot measure.
        CoverageMap cov;
        recordCoverage(cov, 51.0, 0.0, kNaN, kNaN, cascade::gui::TrackKind::Aircraft);
        recordCoverage(cov, 51.0, 0.0, kNaN, 0.5, cascade::gui::TrackKind::Aircraft);
        recordCoverage(cov, 51.0, 0.0, 51.2, std::numeric_limits<double>::infinity(),
                       cascade::gui::TrackKind::Aircraft);
        CHECK(cov.peakKm() == 0.0);
        CHECK(cov.empty());
        recordCoverage(cov, 51.0, 0.0, 51.2, 0.5, cascade::gui::TrackKind::Aircraft);
        CHECK(cov.peakKm() > 0.0);
        CHECK(cov.filledBuckets() == 1);
    }

    return testSummary("test_track_metrics");
}
