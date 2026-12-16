// THE SIMPLE VIEW'S PURE RULES (0.99.121, lane SV1; src/slint/simple_view_logic.hpp): which activities the rail offers, the one section a generic face draws, the
// automatic choices (volume steps, signal bars, the stations the FM look found, previous and next), and the aircraft the Aircraft face names, nearest first, in the
// person's own units. No window, no engine.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_logic.hpp"
#include "simple_view_choice.hpp"
#include "view3d_prefs.hpp"
#include "core/plugin_abi.h"
#include "test_check.hpp"
#include "simple_view_names.hpp"
#include "simple_squelch.hpp"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <optional>
#include <string>
#include <cstdio>
// a check that also says what was read
#define CHECKV(cond, ...) do { const bool ok_ = (cond); CHECK(ok_); if (!ok_) { std::printf("      "); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)
#include <vector>

using namespace foxsdr::simpleview;
using foxsdr::slintkit::PluginRow;
using foxsdr::slintkit::Section;
namespace cc = cascade::core;

namespace {

PluginRow row(const char* name, const char* file, const char* runId, std::uint32_t caps, bool loaded = true) {
    PluginRow r;
    r.name = name;
    r.file = file;
    r.runId = runId;
    r.caps = caps;
    r.loaded = loaded;
    r.decoder = (caps & (CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER)) != 0u;
    return r;
}

std::vector<PluginRow> bench() {
    return {row("Pagers", "pocsag-1.0.dll", "pocsag", CASCADE_CAP_DECODER),
            row("Aircraft", "adsb-decoder-1.14.1.dll", "adsb-decoder", CASCADE_CAP_IQ_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PANEL),
            row("Weather pictures", "apt-decoder-1.0.dll", "apt-decoder", CASCADE_CAP_IMAGE_DECODER),
            row("Sound filter", "filter-1.0.dll", "filter", CASCADE_CAP_AUDIO_PROCESSOR),
            row("Broken", "broken-1.0.dll", "broken", CASCADE_CAP_DECODER, false)};
}

void saved() {
    CHECK(simpleOfSaved("1"));
    CHECK(!simpleOfSaved(""));
    CHECK(!simpleOfSaved("0"));
    CHECK(!simpleOfSaved("simple"));
    CHECK(savedOfSimple(true) == "1");
    CHECK(savedOfSimple(false).empty());
    CHECK(simpleOfSaved(savedOfSimple(true)));
    CHECK(!simpleOfSaved(savedOfSimple(false)));
}

void rail() {
    const std::vector<RailItem> r = railOf(bench());
    // the radio always, first; then one per plugin that has a face, by name; a plugin that did not load and one with no window and no text have none
    CHECK(r.size() == 4u);
    CHECK(r[0].id == kRadioId && r[0].kind == FaceKind::Radio && r[0].file.empty());
    CHECK(r[1].label == "Aircraft" && r[1].kind == FaceKind::Aircraft && r[1].id == "plugin:adsb-decoder-1.14.1.dll");
    CHECK(r[2].label == "Pagers" && r[2].kind == FaceKind::Generic);
    CHECK(r[3].label == "Weather pictures");
    for (const RailItem& it : r) { CHECK(it.label != "Broken" && it.label != "Sound filter"); }
    // with nothing installed the rail is the radio alone
    CHECK(railOf({}).size() == 1u);
    CHECK(railOf({})[0].id == kRadioId);
    // a plugin the person STARTED says so (Start pins it); one the engine only woke for a moment (on Auto) does not
    std::vector<PluginRow> rows = bench();
    rows[1].fed = true;
    rows[1].stopped = false;
    rows[1].asleep = false;
    CHECK(!railOf(rows)[1].running);      // awake on Auto: a manual tune wakes five audio decoders for 30 s, and they filled the short list
    rows[1].runMode = 1;
    const std::vector<RailItem> r2 = railOf(rows);
    CHECK(r2[1].running);
    CHECK(!r2[2].running || rows[0].stopped == false);
    // the id round-trips
    std::string f;
    CHECK(isPluginId(railIdOf("a.dll"), &f) && f == "a.dll");
    CHECK(!isPluginId("radio") && !isPluginId("plugin:") && !isPluginId(""));
    // a chosen plugin that is removed while it is open falls back to the radio, never a blank page
    CHECK(railChoiceAfter(r, "plugin:adsb-decoder-1.14.1.dll") == "plugin:adsb-decoder-1.14.1.dll");
    CHECK(railChoiceAfter(r, "plugin:gone.dll") == kRadioId);
    CHECK(railChoiceAfter(r, "") == kRadioId);
}

void faces() {
    const std::vector<PluginRow> rows = bench();
    CHECK(faceKindOf(rows[1]) == FaceKind::Aircraft);
    CHECK(faceKindOf(rows[0]) == FaceKind::Generic);
    CHECK(faceKindOf(row("X", "ADSB-extra.dll", "", CASCADE_CAP_DECODER)) == FaceKind::Aircraft);   // by file when there is no run id, any case
    // the one section: the most of what the plugin shows
    CHECK(faceSectionOf(rows[1]) == Section::Map);        // map before table
    CHECK(faceSectionOf(rows[2]) == Section::Picture);
    CHECK(faceSectionOf(rows[0]) == Section::Output);     // a pager decoder has its decoded text
    CHECK(faceSectionOf(row("T", "t.dll", "t", CASCADE_CAP_PANEL)) == Section::Table);
    CHECK(faceSectionOf(row("I", "i.dll", "i", CASCADE_CAP_INSTRUMENT | CASCADE_CAP_PANEL)) == Section::Instrument);
    CHECK(faceSectionOf(rows[3]) == Section::About);      // nothing to show
    // a face that needs to know where the receiver is: aircraft always, a generic map only
    CHECK(faceNeedsPlace(FaceKind::Aircraft, Section::Map));
    CHECK(faceNeedsPlace(FaceKind::Generic, Section::Map));
    CHECK(!faceNeedsPlace(FaceKind::Generic, Section::Table));
    CHECK(!faceNeedsPlace(FaceKind::Generic, Section::Output));
    CHECK(!faceNeedsPlace(FaceKind::Radio, Section::About));
}

void radioFace() {
    CHECK(frequencyText(98.4e6).value == "98.4" && frequencyText(98.4e6).unit == "MHz");
    CHECK(frequencyText(98.425e6).value == "98.425");
    CHECK(frequencyText(1090e6).value == "1090.0" && frequencyText(1090e6).unit == "MHz");
    CHECK(frequencyText(810e3).value == "810.0" && frequencyText(810e3).unit == "kHz");
    CHECK(frequencyText(0.0).value.empty() && frequencyText(-5.0).value.empty());
    CHECK(frequencyText(std::numeric_limits<double>::quiet_NaN()).value.empty());
    // volume: ten steps, nearest, clamped
    CHECK(volumeStepsOf(0.0) == 0 && volumeStepsOf(1.0) == kVolumeSteps && volumeStepsOf(0.52) == 5 && volumeStepsOf(0.97) == 10);
    CHECK(std::fabs(volumeAfter(0.52, +1) - 0.6) < 1e-9);
    CHECK(std::fabs(volumeAfter(0.52, -1) - 0.4) < 1e-9);
    CHECK(volumeAfter(1.0, +1) == 1.0 && volumeAfter(0.0, -1) == 0.0);
    CHECK(volumeAfter(0.0, +1) > 0.0);   // a press always moves, even from zero: the first step up is audible
}

// A frame of `n` bins covering centre +- span/2 with a flat noise floor and a wide block at each of `hz`
std::vector<float> frame(std::size_t n, double centre, double span, const std::vector<double>& stationsHz, double halfWidthHz = 50e3) {
    std::vector<float> bins(n, -90.0f);
    for (std::size_t i = 0; i < n; ++i) { bins[i] += static_cast<float>((static_cast<int>(i * 2654435761u % 7) - 3) * 0.2); }   // a little roughness, deterministic
    const double binHz = span / static_cast<double>(n);
    const double first = centre - span / 2.0 + binHz / 2.0;
    for (const double s : stationsHz) {
        for (std::size_t i = 0; i < n; ++i) {
            const double f = first + static_cast<double>(i) * binHz;
            if (std::fabs(f - s) <= halfWidthHz) { bins[i] = -50.0f; }   // a block 40 dB above the floor
        }
    }
    return bins;
}

void stations() {
    cc::firstsound::Band band;   // 87.5 - 108 MHz
    StationList list(band);
    const double centre = 98.0e6, span = 2.4e6;
    const std::vector<float> f = frame(2048, centre, span, {97.1e6, 98.4e6});
    list.addFrame(f.data(), f.size(), centre, span);
    // one frame never makes a station
    CHECK(list.listed().empty());
    list.addFrame(f.data(), f.size(), centre, span);
    const std::vector<Station> got = list.listed();
    CHECK(got.size() == 2u);
    if (got.size() == 2u) {
        CHECK(std::fabs(got[0].hz - 97.1e6) < 1.0 && std::fabs(got[1].hz - 98.4e6) < 1.0);   // lowest first
        CHECK(got[0].hits >= 2 && got[0].snrDb > 10.0);
    }
    CHECK(list.count() == 2u);
    // an empty band finds nothing
    StationList quiet(band);
    const std::vector<float> noise = frame(2048, centre, span, {});
    quiet.addFrame(noise.data(), noise.size(), centre, span);
    quiet.addFrame(noise.data(), noise.size(), centre, span);
    CHECK(quiet.listed().empty() && quiet.count() == 0u);
    // bad input is ignored
    quiet.addFrame(nullptr, 0, centre, span);
    quiet.addFrame(noise.data(), 4, centre, span);
    quiet.addFrame(noise.data(), noise.size(), centre, 0.0);
    CHECK(quiet.count() == 0u);
    // more than the face holds (twelve since 0.99.122; it was eight): the strongest of them, still lowest first. Two captures, as a look across the band gives them.
    StationList many(band);
    for (const double c : {98.0e6, 100.4e6}) {
        std::vector<double> nine;
        for (int i = 0; i < 9; ++i) { nine.push_back(c - 0.8e6 + i * 200e3); }
        const std::vector<float> g = frame(4096, c, span, nine);
        many.addFrame(g.data(), g.size(), c, span);
        many.addFrame(g.data(), g.size(), c, span);
    }
    CHECK(many.count() > StationList::kMaxListed);
    CHECK(many.listed().size() == StationList::kMaxListed);
    const std::vector<Station> sorted = many.listed();
    for (std::size_t i = 1; i < sorted.size(); ++i) { CHECK(sorted[i - 1].hz < sorted[i].hz); }
    // a station's skirt is not another station: a block 160 kHz wide leaks into the channels either side of it and one station is listed, the strongest channel
    StationList skirt(band);
    const std::vector<float> wide = frame(2048, centre, span, {98.4e6}, 80e3);
    skirt.addFrame(wide.data(), wide.size(), centre, span);
    skirt.addFrame(wide.data(), wide.size(), centre, span);
    CHECK(skirt.count() == 1u);
    if (skirt.count() == 1u) { CHECK(std::fabs(skirt.listed()[0].hz - 98.4e6) < 1.0); }
    // THE RADIO'S OWN CENTRE IS NOT A STATION (PI1: "94.4" was listed with the radio centred on 94.4): a hump on the capture's centre channel is not believed from that
    // capture; the same channel heard from a capture centred elsewhere (as every step of a look is) is listed
    StationList spike(band);
    const std::vector<float> dc = frame(2048, centre, span, {centre, 98.7e6}, 45e3);
    spike.addFrame(dc.data(), dc.size(), centre, span);
    spike.addFrame(dc.data(), dc.size(), centre, span);
    CHECK(spike.count() == 1u);
    if (spike.count() == 1u) { CHECK(std::fabs(spike.listed()[0].hz - 98.7e6) < 1.0); }
    const std::vector<float> aside = frame(2048, centre + 350e3, span, {centre}, 45e3);
    spike.addFrame(aside.data(), aside.size(), centre + 350e3, span);
    spike.addFrame(aside.data(), aside.size(), centre + 350e3, span);
    CHECK(spike.count() == 2u);
    // a new band forgets the old stations (the person moved country)
    list.setBand(cc::firstsound::fmBandFor("JP"));
    CHECK(list.count() == 0u);
    // clear
    many.clear();
    CHECK(many.count() == 0u);
    CHECK(stationLabel(98.4e6) == "98.4");
}

void tuning() {
    const cc::firstsound::Band band;
    const std::vector<Station> list = {{88.1e6, 20.0, 3}, {93.7e6, 20.0, 3}, {98.4e6, 20.0, 3}};
    CHECK(neighbourStation(list, band, 93.7e6, +1) == 98.4e6);
    CHECK(neighbourStation(list, band, 93.7e6, -1) == 88.1e6);
    CHECK(neighbourStation(list, band, 98.4e6, +1) == 88.1e6);   // wraps round the band
    CHECK(neighbourStation(list, band, 88.1e6, -1) == 98.4e6);
    CHECK(neighbourStation(list, band, 95.0e6, +1) == 98.4e6);   // between two stations
    CHECK(neighbourStation(list, band, 95.0e6, -1) == 93.7e6);
    CHECK(neighbourStation(list, band, 98.42e6, +1) == 88.1e6);  // 20 kHz off a station is on it
    CHECK(neighbourStation(list, band, 93.7e6, 0) == 93.7e6);
    CHECK(stationOn(list, 98.4e6) == 2 && stationOn(list, 98.43e6) == 2 && stationOn(list, 95.0e6) == -1);
    CHECK(stationOn({}, 98.4e6) == -1);
    // no stations found: one channel at a time, wrapping
    const std::vector<Station> none;
    CHECK(neighbourStation(none, band, 98.4e6, +1) == 98.5e6);
    CHECK(neighbourStation(none, band, 98.4e6, -1) == 98.3e6);
    CHECK(neighbourStation(none, band, 107.9e6, +1) == 108.0e6);
    CHECK(neighbourStation(none, band, 108.0e6, +1) == 87.5e6);   // wraps
    CHECK(neighbourStation(none, band, 87.5e6, -1) == 108.0e6);
    CHECK(neighbourStation(none, band, 87.6e6, -1) == 87.5e6);
    // off the band (a person left it tuned to an airband channel): next goes to the band's low end, previous to its high end
    CHECK(neighbourStation(none, band, 121.5e6, +1) == 87.5e6);
    CHECK(neighbourStation(none, band, 121.5e6, -1) == 108.0e6);
}

AircraftIn plane(const char* id, const char* label, double lat, double lon, double altM, double mps, double course, const char* type = "") {
    AircraftIn a;
    a.id = id;
    a.label = label;
    a.typeName = type;
    a.hasPosition = true;
    a.latDeg = lat;
    a.lonDeg = lon;
    a.altM = altM;
    a.speedMps = mps;
    a.courseDeg = course;
    return a;
}

void aircraft() {
    using cc::access::UnitSystem;
    const Home home{true, 51.5, -0.1};
    // known geometry: London to Paris
    CHECK(std::fabs(rangeKm(51.5074, -0.1278, 48.8566, 2.3522) - 343.5) < 1.5);
    CHECK(std::fabs(bearingDeg(51.5074, -0.1278, 48.8566, 2.3522) - 148.1) < 1.0);
    CHECK(std::isnan(bearingDeg(10.0, 20.0, 10.0, 20.0)));
    CHECK(std::fabs(bearingDeg(0.0, 0.0, 1.0, 0.0) - 0.0) < 1e-6 && std::fabs(bearingDeg(0.0, 0.0, 0.0, 1.0) - 90.0) < 1e-6);
    // words for the course
    CHECK(compassWord(0.0) == "north" && compassWord(359.0) == "north");
    CHECK(compassWord(44.0) == "north-east" && compassWord(135.0) == "south-east" && compassWord(181.0) == "south");
    CHECK(compassWord(270.0) == "west" && compassWord(-90.0) == "west" && compassWord(315.0) == "north-west");
    CHECK(compassWord(std::numeric_limits<double>::quiet_NaN()).empty());
    // one aircraft, aviation units (the map's own): feet, knots, nautical miles are the Automatic ones for an aircraft
    const AircraftRow r = aircraftRowOf(plane("4CA123", "RYR4TX", 51.9, 0.5, 11300.0, 427.0, 135.0, "Boeing 737-800"), home, UnitSystem::Automatic);
    CHECK(r.flight == "RYR4TX" && r.type == "Boeing 737-800" && r.id == "4CA123");
    CHECK(r.height == "37073 ft" || r.height.find("ft") != std::string::npos);
    CHECK(r.speed.find("kt") != std::string::npos);
    CHECK(r.direction == "south-east");
    CHECK(r.distanceKm > 40.0 && r.distanceKm < 70.0);
    CHECK(r.distance.find(" km") != std::string::npos);   // Automatic: every range in kilometres, as the map has always printed it
    // the person's units: metric
    const AircraftRow m = aircraftRowOf(plane("4CA123", "RYR4TX", 51.9, 0.5, 11300.0, 427.0, 135.0), home, UnitSystem::Metric);
    CHECK(m.height == "11300 m");
    CHECK(m.speed.find("km/h") != std::string::npos && m.distance.find("km") != std::string::npos);
    // imperial: miles
    CHECK(aircraftRowOf(plane("a", "A", 51.9, 0.5, 100.0, 10.0, 0.0), home, UnitSystem::Imperial).distance.find("mi") != std::string::npos);
    // no callsign: the address names it; no type: empty (nothing invented)
    const AircraftRow a = aircraftRowOf(plane("4D2025", "", 51.6, -0.1, 1000.0, 100.0, 0.0), home, UnitSystem::Metric);
    CHECK(a.flight == "4D2025" && a.type.empty());
    // unknown height and speed: empty, never "nan"
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const AircraftRow u = aircraftRowOf(plane("U", "U1", 51.6, -0.1, nan, nan, nan), home, UnitSystem::Metric);
    CHECK(u.height.empty() && u.speed.empty() && u.direction.empty());
    CHECK(u.height.find("nan") == std::string::npos);
    // no position of the receiver known: no distance
    const AircraftRow h = aircraftRowOf(plane("H", "H1", 51.6, -0.1, 1000.0, 100.0, 90.0), Home{}, UnitSystem::Metric);
    CHECK(h.distance.empty() && h.distanceKm < 0.0);
    // a target the plugin hears and cannot place: listed, no distance
    AircraftIn unplaced = plane("N", "N1", 0.0, 0.0, 1000.0, 100.0, 90.0);
    unplaced.hasPosition = false;
    CHECK(aircraftRowOf(unplaced, home, UnitSystem::Metric).distance.empty());
    // the list: nearest first, unplaced last by name
    const std::vector<AircraftRow> list = aircraftListOf({plane("far", "FAR1", 52.5, 1.5, 9000.0, 200.0, 0.0), unplaced, plane("near", "NEAR1", 51.55, -0.1, 3000.0, 100.0, 0.0), plane("mid", "MID1", 51.9, 0.3, 6000.0, 150.0, 0.0)}, home, UnitSystem::Metric);
    CHECK(list.size() == 4u);
    if (list.size() == 4u) { CHECK(list[0].id == "near" && list[1].id == "mid" && list[2].id == "far" && list[3].id == "N"); }
    CHECK(aircraftListOf({}, home, UnitSystem::Metric).empty());
    // the head and the farthest heard
    // the head counts EVERY aircraft in the list, with a position or without one, and says "near you" only when the person's own position is set
    {
        AircraftRow placedRow, noPlace;
        placedRow.placed = true;
        const std::vector<AircraftRow> none, one{noPlace}, three{placedRow, noPlace, noPlace};
        CHECK(aircraftCountText(none, false) == "No aircraft heard so far" && aircraftCountText(none, true) == "No aircraft heard so far");
        CHECK(aircraftCountText(one, false) == "1 aircraft heard" && aircraftCountText(one, true) == "1 aircraft near you");
        CHECK(aircraftCountText(three, false) == "3 aircraft heard" && aircraftCountText(three, true) == "3 aircraft near you");
        // the line under the map says why it is empty when nothing heard has a position, chosen or not
        const std::string choose = "Choose an aircraft in the list to see its details.";
        const std::string unsent = "No position received from any aircraft heard, so the map shows none.";
        CHECK(aircraftHintText(none, false) == choose);
        CHECK(aircraftHintText(one, false) == unsent && aircraftHintText(one, true) == unsent);
        CHECK(aircraftHintText(three, false) == choose);
        CHECK(aircraftHintText(three, true).empty());
        // WHO it is (job SG1): operator and registration, either alone, nothing when the look-up has neither
        CHECK(aircraftWhoText("Virgin Atlantic", "G-VTST") == "Virgin Atlantic \xC2\xB7 G-VTST");
        CHECK(aircraftWhoText("Virgin Atlantic", "") == "Virgin Atlantic");
        CHECK(aircraftWhoText("", "G-VTST") == "G-VTST");
        CHECK(aircraftWhoText("", "").empty());
    }
    const std::string far = farthestText(list, UnitSystem::Metric);
    CHECK(far.rfind("Farthest heard: ", 0) == 0 && far.find("km") != std::string::npos);
    CHECK(farthestText({}, UnitSystem::Metric).empty());
    CHECK(farthestText({h}, UnitSystem::Metric).empty());
}

// THE AUTOMATIC CHOICES: what each key sends to the engine, as a list of acts the publisher turns into commands. The Standard view's defaults: WFM inside the FM band, the centre moved when the station is
// outside what the radio sees, nothing else.
void acts() {
    using K = ActKind;
    const auto same = [](const std::vector<Act>& a, std::initializer_list<std::pair<K, double>> want) {
        if (a.size() != want.size()) { return false; }
        std::size_t i = 0;
        for (const auto& w : want) {
            if (a[i].kind != w.first || std::fabs(a[i].value - w.second) > 1e-6) { return false; }
            ++i;
        }
        return true;
    };
    // the one play key: starts when stopped, stops when running
    CHECK(same(actsForPlay(false), {{K::Run, 1.0}}));
    CHECK(same(actsForPlay(true), {{K::Run, 0.0}}));
    const cascade::core::firstsound::Band fm{87.5e6, 108.0e6};
    RadioIn in;
    in.running = true; in.centreHz = 98.0e6; in.spanHz = 2.4e6; in.tunedHz = 98.4e6; in.volume = 0.5; in.demod = kDemodWfm;
    // a station near the centre, already WFM: only the tune
    CHECK(same(actsForStation(in, fm, 98.8e6), {{K::Tune, 98.8e6}}));
    // another mode: WFM first
    RadioIn nfm = in;
    nfm.demod = 1u;
    CHECK(same(actsForStation(nfm, fm, 98.8e6), {{K::SetMode, 2.0}, {K::Tune, 98.8e6}}));
    // a station the radio does not see: the centre moves first
    CHECK(same(actsForStation(in, fm, 105.5e6), {{K::SetCentre, 105.5e6}, {K::Tune, 105.5e6}}));
    // outside the band the mode is not ours to choose
    CHECK(same(actsForStation(nfm, fm, 121.5e6), {{K::SetCentre, 121.5e6}, {K::Tune, 121.5e6}}));
    // a stopped radio is tuned the same way (the play key starts it)
    RadioIn stopped = in;
    stopped.running = false;
    CHECK(same(actsForStation(stopped, fm, 98.8e6), {{K::Tune, 98.8e6}}));
    // no span known: the centre is moved, never guessed
    RadioIn nospan = in;
    nospan.spanHz = 0.0;
    CHECK(same(actsForStation(nospan, fm, 98.8e6), {{K::SetCentre, 98.8e6}, {K::Tune, 98.8e6}}));
    // the volume: one tenth a key, never past the ends, nothing sent when nothing changes
    CHECK(same(actsForVolume(in, 1), {{K::Volume, 0.6}}));
    CHECK(same(actsForVolume(in, -1), {{K::Volume, 0.4}}));
    RadioIn loud = in;
    loud.volume = 1.0;
    CHECK(actsForVolume(loud, 1).empty());
    RadioIn quiet = in;
    quiet.volume = 0.0;
    CHECK(actsForVolume(quiet, -1).empty());
}

// THE VIEW SWITCH: moving between the Simple and the Standard view sends the engine nothing, so a radio that plays keeps playing, and what the person chose in the rail is still chosen on the way back.
void session() {
    Session fresh("");
    CHECK(!fresh.simple());   // no saved choice: the Standard view
    CHECK(Session("1").simple());
    CHECK(!Session("yes").simple());
    Session s("1");
    s.choose("plugin:adsb-decoder.dll");
    CHECK(s.chosen() == "plugin:adsb-decoder.dll");
    CHECK(s.setSimple(false).empty());
    CHECK(!s.simple() && s.saved().empty());
    CHECK(s.chosen() == "plugin:adsb-decoder.dll");   // still chosen on the way back
    CHECK(s.setSimple(true).empty());
    CHECK(s.simple() && s.saved() == "1");
    CHECK(s.setSimple(true).empty());   // the same again: still nothing
    // a face that went away while the other view was up falls back to the radio
    CHECK(railChoiceAfter(railOf({}), s.chosen()) == kRadioId);
}

// THE SAVED CHOICE lives in the 3D views' one interface-half text as the raw entry "simpleview" (no new setting), and survives what the other writers of that text do to it.
void savedEntry() {
    namespace v3 = foxsdr::slintview3d;
    v3::ViewPrefs p;
    p.setRaw(v3::kRawSimpleView, savedOfSimple(true));
    const std::string text = p.serialize();
    CHECK(simpleOfSaved(v3::ViewPrefs::parse(text).raw(v3::kRawSimpleView)));
    // another entry written into the same text (the workspace, a camera): this one stays
    v3::ViewPrefs q = v3::ViewPrefs::parse(text);
    q.setRaw(v3::kRawWorkspace, "r=1");
    v3::ViewState cam;
    cam.on = true;
    q.set("radar", cam);
    CHECK(simpleOfSaved(v3::ViewPrefs::parse(q.serialize()).raw(v3::kRawSimpleView)));
    // switching to Standard removes the entry (an empty body)
    q.setRaw(v3::kRawSimpleView, savedOfSimple(false));
    CHECK(v3::ViewPrefs::parse(q.serialize()).raw(v3::kRawSimpleView).empty());
    CHECK(!simpleOfSaved(v3::ViewPrefs::parse(q.serialize()).raw(v3::kRawSimpleView)));
    // an old build's text has none: Standard
    CHECK(!simpleOfSaved(v3::ViewPrefs::parse("radar:on=1").raw(v3::kRawSimpleView)));
}

// THE ONE WRITER OF THE SAVED CHOICE, usable before the window exists (0.99.121 join): the first-run setup writes the person's look BEFORE the main window and its Simple view are made, so the
// write cannot go through SimpleViewPublisher::setSimple; both use withSimpleChoice.
void writeChoice() {
    namespace v3 = foxsdr::slintview3d;
    const std::string on = withSimpleChoice("", true);
    CHECK(simpleOfSaved(v3::ViewPrefs::parse(on).raw(v3::kRawSimpleView)));
    // other entries of the same text stay
    v3::ViewPrefs q = v3::ViewPrefs::parse(on);
    q.setRaw(v3::kRawWorkspace, "r=1");
    v3::ViewState cam;
    cam.on = true;
    q.set("radar", cam);
    const std::string busy = q.serialize();
    const std::string off = withSimpleChoice(busy, false);
    CHECK(!simpleOfSaved(v3::ViewPrefs::parse(off).raw(v3::kRawSimpleView)));
    CHECK(v3::ViewPrefs::parse(off).raw(v3::kRawWorkspace) == "r=1");
    CHECK(v3::ViewPrefs::parse(off).get("radar", v3::ViewState{}).on);
    const std::string again = withSimpleChoice(busy, true);
    CHECK(simpleOfSaved(v3::ViewPrefs::parse(again).raw(v3::kRawSimpleView)));
    CHECK(v3::ViewPrefs::parse(again).raw(v3::kRawWorkspace) == "r=1");
    // nothing to change: the very same text comes back (the caller saves only a change)
    CHECK(withSimpleChoice(again, true) == again);
    CHECK(withSimpleChoice(off, false) == off);
}

// ------------------------------------------------------------------------------------------------ lane SV2 (0.99.122): the short list, the names, the switching
// The first `n` plugins of the real catalogue as installed decoders (every one with a face), asleep as an AUTO plugin no page wants is.
std::vector<PluginRow> fullSet(std::size_t n) {
    std::vector<PluginRow> rows;
    for (std::size_t i = 0; i < n; ++i) {
        const auto& c = foxsdr::simpleviewtest::kCatalogue[i];
        PluginRow r = row(c.name, (std::string(c.id) + "-1.0.0.dll").c_str(), c.id, CASCADE_CAP_DECODER);
        r.asleep = true;
        r.presets.push_back(foxsdr::slintkit::Preset{});   // every decoder here has a channel of its own, so starting one retunes
        rows.push_back(r);
    }
    return rows;
}
const RailItem* byRunId(const std::vector<RailItem>& v, const std::string& id) {
    for (const RailItem& it : v) { if (it.runId == id) { return &it; } }
    return nullptr;
}

void shortList() {
    const std::vector<RailItem> all = railOf(fullSet(60));
    CHECK(all.size() == 61u);
    // nothing running, nothing used yet: the radio, what a beginner knows, "More" - never sixty keys
    const std::vector<RailItem> s = shortRailOf(all, kRadioId, {});
    CHECK(s.size() <= kShortList + 2u);
    CHECK(!s.empty() && s.front().id == kRadioId);
    CHECK(!s.empty() && s.back().id == kMoreId);
    CHECK(byRunId(s, "adsb-decoder") != nullptr);
    CHECK(byRunId(s, "ais-decoder") != nullptr);
    // the chosen one, the running ones and the recent ones are on it, whatever their names
    std::vector<PluginRow> rows = fullSet(60);
    rows[40].asleep = false;   // running: started by the person
    rows[40].runMode = 1;
    const std::string runningId = rows[40].runId, chosenId = rows[50].runId, recentId = rows[55].runId;
    const std::vector<RailItem> all2 = railOf(rows);
    const std::vector<RailItem> s2 = shortRailOf(all2, railIdOf(rows[50].file), {recentId});
    CHECK(s2.size() <= kShortList + 2u);
    CHECK(byRunId(s2, runningId) != nullptr);
    CHECK(byRunId(s2, chosenId) != nullptr);
    CHECK(byRunId(s2, recentId) != nullptr);
    // the order does not move when the choice moves between keys that are already on it
    const std::vector<RailItem> a = shortRailOf(all, railIdOf("adsb-decoder-1.0.0.dll"), {}), b = shortRailOf(all, railIdOf("ais-decoder-1.0.0.dll"), {});
    CHECK(a.size() == b.size());
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) { CHECK(a[i].id == b[i].id); }
    // few enough to show: every one, and no "More"
    for (const std::size_t n : {0u, 3u, 6u}) {
        const std::vector<RailItem> few = shortRailOf(railOf(fullSet(n)), kRadioId, {});
        CHECK(few.size() == n + 1u);
        CHECK(few.empty() || few.back().id != kMoreId);
    }
    // the search: by either name, any case
    CHECK(searchRail(all, "").size() == all.size());
    const std::vector<RailItem> found = searchRail(all, "lojack");
    CHECK(found.size() == 1u && found[0].runId == "companion-trunkfmt");
    CHECK(searchRail(all, "zzzz no such thing").empty());
}

void shortNames() {
    CHECK(shortPluginName("Signal Identifier (MIL-STD-188-110, STANAG 4285, PACTOR and reference table)") == "Signal Identifier");
    CHECK(shortPluginName("Radiosondes: RS92, MRZ, LMS6, MK2A - rs1729 radiosonde decoders companion") == "Radiosondes: RS92, MRZ, LMS6, MK2A");
    CHECK(shortPluginName("POCSAG Pager Decoder") == "POCSAG Pager");
    CHECK(shortPluginName("Decoder") == "Decoder");
    CHECK(shortPluginName("(odd)") == "(odd)");
    const std::vector<RailItem> r = railOf(fullSet(60));
    const RailItem* air = byRunId(r, "adsb-decoder");
    const RailItem* sea = byRunId(r, "ais-decoder");
    CHECK(air != nullptr && air->label == "Aircraft" && air->full == "ADS-B Aircraft Decoder");
    CHECK(sea != nullptr && sea->label == "Ships" && sea->full == "AIS Ship Tracking Decoder");
    // two plugins never get the same words on their keys
    for (std::size_t i = 1; i < r.size(); ++i) {
        for (std::size_t j = i + 1; j < r.size(); ++j) { CHECK(r[i].label != r[j].label); }
    }
    const std::vector<RailItem> twins = railOf({row("Pager (UK)", "a.dll", "a", CASCADE_CAP_DECODER), row("Pager (US)", "b.dll", "b", CASCADE_CAP_DECODER)});
    CHECK(twins.size() == 3u && twins[1].label != twins[2].label);
}

void memory() {
    Memory m;
    m.recent = {"ais-decoder", "adsb-decoder"};
    m.started = {{"acars-decoder", 0, false}, {"dab", 2, true}};
    m.haveRadio = true;
    m.tunedHz = 98.4e6;
    m.centreHz = 98.2e6;
    m.bandwidthHz = 180e3;
    m.demod = 2;
    const Memory b = memoryOf(memoryText(m));
    CHECK(b.recent == m.recent);
    CHECK(b.started.size() == 2u && b.started[0].runId == "acars-decoder" && b.started[0].modeBefore == 0 && !b.started[0].wasRunning && b.started[1].modeBefore == 2 && b.started[1].wasRunning);
    CHECK(b.haveRadio && b.tunedHz == 98.4e6 && b.centreHz == 98.2e6 && b.bandwidthHz == 180e3 && b.demod == 2u);
    CHECK(memoryOf("").recent.empty() && memoryOf("garbage;;=:").started.empty() && !memoryOf("radio=nan,1,2,3").haveRadio);
    CHECK(memoryText(m).size() < 512u);
    for (const char* id : {"a", "b", "c", "d", "e", "f", "g", "h", "b"}) { noteRecent(m, id); }
    CHECK(m.recent.size() == kShortList && m.recent[0] == "b" && m.recent[1] == "h");
}

// The radio as it stands on an FM station, and the three kinds of plugin a switch meets.
RadioIn onFm(bool running = true) {
    RadioIn r;
    r.running = running;
    r.tunedHz = 98.4e6;
    r.centreHz = 98.2e6;
    r.spanHz = 2.4e6;
    r.demod = kDemodWfm;
    r.bandwidthHz = 180e3;
    return r;
}
std::string opsText(const SwitchPlan& p) {
    std::string out;
    for (const PluginOp& o : p.ops) {
        out += o.kind == PluginOpKind::Stop ? "stop " : o.kind == PluginOpKind::Start ? "start " : "mode ";
        out += o.file;
        if (o.kind == PluginOpKind::RunMode) { out += " " + std::to_string(o.mode); }
        if (o.endMute) { out += " unmute"; }
        out += ";";
    }
    return out;
}

// DECODERS THE ENGINE ONLY WOKE (seen on the real program: every manual tune wakes the audio decoders for 30 s) push nothing off the short list
void wokenDoNotCrowd() {
    std::vector<PluginRow> rows = fullSet(60);
    for (const std::size_t i : {10u, 11u, 12u, 13u, 14u, 15u, 16u}) { rows[i].asleep = false; }
    const std::vector<RailItem> s = shortRailOf(railOf(rows), kRadioId, {});
    CHECK(byRunId(s, "adsb-decoder") != nullptr && byRunId(s, "ais-decoder") != nullptr);
    for (const std::size_t i : {10u, 11u, 12u, 13u, 14u, 15u, 16u}) {
        const RailItem* it = byRunId(s, rows[i].runId);
        CHECK(it == nullptr || !it->running);
    }
}

// A PLUGIN PUT AWAY A MOMENT AGO IS STILL AWAKE: chosen again it is not one the person had playing, so leaving it must stop it (it kept the sound, on the real program)
void chosenAgainWhileAwake() {
    std::vector<PluginRow> rows = fullSet(8);
    const std::string acars = rows[2].file;
    RadioIn onAcars = onFm();
    onAcars.tunedHz = 131.725e6;
    onAcars.demod = 0;
    rows[2].asleep = false;                                       // awake, holding nothing
    Memory m;
    (void)planSwitch(m, rows, {}, onFm(), railIdOf(acars));
    rows[2].runMode = 1;
    SwitchPlan p = planSwitch(m, rows, {acars}, onAcars, kRadioId);
    CHECK(opsText(p) == "stop " + acars + " unmute;mode " + acars + " 0;");
    bool tuned = false;
    for (const Act& a : p.last) { tuned = tuned || (a.kind == ActKind::Tune && a.value == 98.4e6); }
    CHECK(tuned);
    // ...one that already HELD the sound when it was chosen was the person's: it keeps it, and the page says so
    rows[2].runMode = 0;
    m = Memory{};
    (void)planSwitch(m, rows, {acars}, onAcars, railIdOf(acars));
    Memory again = memoryOf(memoryText(m));                        // and that survives a restart
    rows[2].runMode = 1;
    p = planSwitch(again, rows, {acars}, onAcars, kRadioId);
    CHECK(opsText(p) == "mode " + acars + " 0;");
}

// The "losing signal" sentence is the chosen radio's and nobody else's, and goes when the episode does
void chosenRadioTrouble() {
    std::map<std::string, std::string> facts{{"fact.radio.2.dropNote", "3 busy radio"}};
    const auto read = [&](const std::string& key, std::string& out) {
        const auto it = facts.find(key);
        if (it == facts.end()) { return false; }
        out = it->second;
        return true;
    };
    // Simple says it in its own words: no sample rate (there is no such control), no word for the device (some languages say "SDR" for it), and main's sentence for every unexplained loss
    namespace dw = cascade::core::dropwarn;
    const std::string usb = "FoxSDR is losing part of the signal. Try another USB port, or close other programs.";
    for (const char* v : {"3 busy radio", "3 other radio", "3 link radio"}) {
        facts["fact.radio.2.dropNote"] = v;
        CHECKV(radioTroubleLine(2, read) == usb, "%s: '%s'", v, radioTroubleLine(2, read).c_str());
    }
    facts["fact.radio.2.dropNote"] = "4 saver radio";
    CHECK(radioTroubleLine(2, read) == "FoxSDR is losing part of the signal. " + dw::adviceLine(dw::Advice::BatterySaver, false));
    facts["fact.radio.2.dropNote"] = "4 clock radio";
    CHECK(radioTroubleLine(2, read) == "FoxSDR is losing part of the signal. " + dw::adviceLine(dw::Advice::SlowClock, false));
    facts["fact.radio.2.dropNote"] = "5 busy signal";   // the built-in test signal has no USB port: Standard's own words for it, never the sample rate
    CHECK(radioTroubleLine(2, read) == dw::sentence(dw::Advice::Other, true));
    for (const auto& lang : cascade::i18n::languages()) {
        cascade::i18n::setLanguage(lang.code);
        for (const char* v : {"3 link radio", "4 saver radio", "4 clock radio"}) {
            facts["fact.radio.2.dropNote"] = v;
            std::string line = radioTroubleLine(2, read);
            const std::size_t name = line.find("FoxSDR");
            if (name != std::string::npos) { line.erase(name, 6); }
            CHECKV(!line.empty() && line.find("SDR") == std::string::npos, "%s %s: '%s'", std::string(lang.code).c_str(), v, line.c_str());
        }
        facts["fact.radio.2.dropNote"] = "3 link radio";
        if (std::string(lang.code) != "en") { CHECKV(radioTroubleLine(2, read).find("Try another") == std::string::npos && radioTroubleLine(2, read).find("is losing part") == std::string::npos, "%s: untranslated", std::string(lang.code).c_str()); }
    }
    cascade::i18n::setLanguage("en");
    facts["fact.radio.2.dropNote"] = "0 link radio";
    CHECK(radioTroubleLine(2, read).empty());
    facts["fact.radio.2.dropNote"] = "3 busy radio";
    CHECK(radioTroubleLine(1, read).empty());          // the other radio's warning is not this one's
    facts["fact.radio.2.dropNote"] = "0 busy radio";   // no episode
    CHECK(radioTroubleLine(2, read).empty());
}

// the amber line is for a page that is NOT the holder's own
void soundNotePlace() {
    CHECK(!soundNoteWanted(railIdOf("adsb.dll"), {"adsb.dll"}));
    CHECK(soundNoteWanted(kRadioId, {"adsb.dll"}));
    CHECK(soundNoteWanted(railIdOf("ais.dll"), {"adsb.dll"}));                    // a different plugin holds it
    CHECK(soundNoteWanted(railIdOf("adsb.dll"), {"adsb.dll", "acars.dll"}));      // ...or one as well
    CHECK(soundNoteWanted(railIdOf("adsb.dll"), {}));                             // not a plugin that holds it
}

// the word for the radio a person listens to, in every language: never the device's "SDR"
void everydayWords() {
    for (const auto& l : cascade::i18n::languages()) {
        cascade::i18n::setLanguage(l.code);
        CHECKV(everydayRadio().find("SDR") == std::string::npos, "%s says %s", std::string(l.code).c_str(), everydayRadio().c_str());
        CHECKV(std::string(cascade::i18n::tr("%s has the sound, so the radio is silent.")).find("SDR") == std::string::npos, "%s: the sound note says SDR", std::string(l.code).c_str());
    }
    cascade::i18n::setLanguage("de");
    CHECK(everydayRadio() == "Radio" && railOf({})[0].label == "Radio");
    cascade::i18n::setLanguage("en");
    CHECK(everydayRadio() == "Radio" && railOf({})[0].label == "Radio");
}

// a tool that runs by itself is under More, not among the things a person listens to or watches (on the real program: Effect chain and Fox hunt on the short list)
void toolsUnderMore() {
    std::vector<PluginRow> rows = fullSet(8);
    PluginRow fx = row("Effect chain", "effect-chain-0.3.1.dll", "effect-chain", CASCADE_CAP_PANEL | CASCADE_CAP_AUDIO_PROCESSOR);
    fx.runMode = 1;
    fx.stopped = false;
    fx.asleep = false;
    rows.push_back(fx);
    CHECK(byRunId(shortRailOf(railOf(rows), kRadioId, {"effect-chain"}), "effect-chain") == nullptr);
    CHECK(byRunId(shortRailOf(railOf(rows), railIdOf(fx.file), {}), "effect-chain") != nullptr);       // chosen, it keeps its key
    const std::vector<PluginRow> few = {rows[0], fx};                                                 // ...and with a few plugins it is still under More
    const std::vector<RailItem> s = shortRailOf(railOf(few), kRadioId, {});
    CHECK(byRunId(s, "effect-chain") == nullptr && byRunId(s, "adsb-decoder") != nullptr && s.back().id == kMoreId);
}

// WHICH PAGE each plugin gets, from what it declares (the capability words read from the 111 modules of the test set, the categories from the catalogue)
void pagePerPlugin() {
    using foxsdr::slintkit::Section;
    constexpr std::uint32_t D = CASCADE_CAP_DECODER, Q = CASCADE_CAP_IQ_DECODER, I = CASCADE_CAP_IMAGE_DECODER, M = CASCADE_CAP_TRACK_SOURCE, P = CASCADE_CAP_PANEL, G = CASCADE_CAP_INSTRUMENT, A = CASCADE_CAP_AUDIO_OUT;
    struct Want { const char* id; std::uint32_t caps; const char* category; Section page; };
    const Want wants[] = {
        {"adsb-decoder", Q | M, "aircraft", Section::Map},          {"uat-978", Q | M, "aircraft", Section::Map},
        {"ais-decoder", Q | M | P, "marine", Section::Map},         {"radiosonde-decoder", Q | M | P, "satellites-weather", Section::Map},
        {"radar-sweep", Q | M | P, "aircraft", Section::Map},       {"satellites", M | P, "satellites-weather", Section::Map},
        {"radiosonde-decoder", Q | M | P, "", Section::Map},        // no catalogue record (a hand-fitted module)
        {"dab", Q | I | M | P | A, "broadcast", Section::Table},    {"dab", Q | I | M | P | A, "", Section::Table},
        {"pocsag-decoder", D | M | P, "meters-paging", Section::Table}, {"ft8-decoder", D | M | P, "broadcast", Section::Table},
        {"gsm-broadcast", Q | M | P, "broadcast", Section::Table},  {"lora-monitor", Q | M | P, "meters-paging", Section::Table},
        {"acars-decoder", D | Q | M | G, "aircraft", Section::Instrument}, {"navtex-dsc-decoder", D | M | G, "marine", Section::Instrument},
        {"apt-decoder", I, "satellites-weather", Section::Picture}, {"sstv-decoder", I, "broadcast", Section::Picture},
        {"ccir-selcall", D, "marine", Section::Output},             {"m17-decoder", D | M, "broadcast", Section::Output},
        {"lte-cell-search", Q, "broadcast", Section::Output},
    };
    for (const Want& w : wants) {
        PluginRow r = row(w.id, (std::string(w.id) + "-1.0.0.dll").c_str(), w.id, w.caps);
        r.category = w.category;
        const Section got = faceSectionOf(r);
        CHECKV(got == w.page, "%s (%s): page %s, want %s", w.id, w.category, foxsdr::slintkit::sectionWord(got), foxsdr::slintkit::sectionWord(w.page));
    }
}

// the Decoder output's filter comes back as it was found: page open and unfiltered, page open with the person's own filter, page closed (nothing to restore but nothing)
void filterGivenBack() {
    for (const std::string found : {std::string(), std::string("AIS decoder"), std::string()}) {
        foxsdr::slintkit::FilterLoan loan;
        std::string filter = found;
        filter = loan.take(filter, "ACARS");
        CHECK(filter == "ACARS");
        filter = loan.take(filter, "ACARS");            // asked again every tick: what was found is not forgotten
        filter = loan.giveBack(filter);
        CHECKV(filter == found, "given back '%s', found '%s'", filter.c_str(), found.c_str());
        CHECK(loan.giveBack("the person's next choice") == "the person's next choice");   // nothing held: nothing touched
        filter = loan.take("AIS", "ACARS");
        CHECK(loan.giveBack(filter) == "AIS");          // ...and a second loan is its own
    }
}

// the station search's refusal asks for nothing Simple cannot do, in every language; the other sentences pass as they are
void lookRefusal() {
    for (const auto& lang : cascade::i18n::languages()) {
        cascade::i18n::setLanguage(lang.code);
        const std::string standard = cascade::i18n::tr("The chosen source cannot look for stations. Choose a radio that receives FM, then look again.");
        const std::string said = simpleLookNote(standard);
        CHECKV(said != standard && !said.empty() && said.find(cascade::i18n::tr("Show all controls")) != std::string::npos, "%s: '%s'", std::string(lang.code).c_str(), said.c_str());
        if (std::string(lang.code) != "en") { CHECKV(said.find("No radio that") == std::string::npos, "%s: untranslated", std::string(lang.code).c_str()); }
        const std::string other = cascade::i18n::tr("This radio does not receive the FM band, so it cannot look for FM stations.");
        CHECK(simpleLookNote(other) == other);
        CHECK(simpleLookNote("").empty());
    }
    cascade::i18n::setLanguage("en");
}

// A PERSON ALWAYS KNOWS WHETHER A REAL RADIO IS THERE (main, from UT1's picture: a new person with no radio read "Playing 100.3 MHz", a full signal meter and "Stations found near you",
// all of it the built-in test signal)
void realRadioOrNot() {
    std::map<std::string, std::string> facts;
    const auto read = [&](const std::string& key, std::string& out) {
        const auto it = facts.find(key);
        if (it == facts.end()) { return false; }
        out = it->second;
        return true;
    };
    CHECK(sourceOf(1, read) == SourceKind::Radio);   // nothing known yet: nothing is claimed
    for (const char* kind : {"rtlsdr", "soapy", "kiwisdr", "rtltcp", "airspy"}) {
        facts["fact.radio.1.source"] = kind;
        CHECKV(sourceOf(1, read) == SourceKind::Radio, "%s", kind);
    }
    facts["fact.radio.1.source"] = "siggen";
    facts["fact.source.standin"] = "0";
    facts["fact.source.opening"] = "";
    CHECK(sourceOf(1, read) == SourceKind::Test);
    facts["fact.source.standin"] = "1";
    CHECK(sourceOf(1, read) == SourceKind::StandIn);   // a radio was chosen and did not open
    facts["fact.source.opening"] = "RTL-SDR";
    CHECK(sourceOf(1, read) == SourceKind::Radio);     // one is opening this moment: nothing flashes up
    facts["fact.radio.2.source"] = "siggen";
    CHECK(sourceOf(2, read) == SourceKind::Test);      // "opening" and "standin" are the first radio's
    facts["fact.source.opening"] = "";
    facts["fact.radio.1.source"] = "file";
    CHECK(sourceOf(1, read) == SourceKind::Recording);
    facts["fact.radio.1.source"] = "soundcard";
    CHECK(sourceOf(1, read) == SourceKind::SoundCard);

    for (const auto& lang : cascade::i18n::languages()) {
        cascade::i18n::setLanguage(lang.code);
        const std::string code(lang.code);
        const SourceFace real = sourceFace(SourceKind::Radio);
        CHECK(real.note.empty() && real.key.empty() && real.playing.empty() && real.stations && real.search && real.steps);
        for (const SourceKind k : {SourceKind::Test, SourceKind::StandIn}) {
            const SourceFace f = sourceFace(k);
            CHECKV(!f.note.empty() && !f.key.empty() && !f.playing.empty(), "%s: a line, a key, and no plain 'Playing'", code.c_str());
            CHECKV(!f.stations && !f.search && !f.steps, "%s: no station is offered on the test signal", code.c_str());
            if (code != "en") { CHECKV(f.note.find("test signal") == std::string::npos && f.key != "Set up a radio" && f.playing != "Playing the test signal", "%s: untranslated", code.c_str()); }
        }
        CHECKV(sourceFace(SourceKind::Test).note != sourceFace(SourceKind::StandIn).note, "%s: a radio that did not open says so", code.c_str());
        for (const SourceKind k : {SourceKind::Recording, SourceKind::SoundCard}) {
            const SourceFace f = sourceFace(k);
            CHECKV(!f.note.empty() && f.key.empty() && f.playing.empty(), "%s: said, with no setup key", code.c_str());
            CHECKV(f.stations && !f.search && f.steps, "%s: nothing is looked for 'near you'", code.c_str());
            if (code != "en") { CHECKV(f.note.find("recording played") == std::string::npos && f.note.find("sound card") == std::string::npos, "%s: untranslated '%s'", code.c_str(), f.note.c_str()); }
        }
    }
    cascade::i18n::setLanguage("en");
    CHECK(sourceFace(SourceKind::Test).note == "No radio is in use. What you see and hear is FoxSDR's own test signal, not a real station.");
}

void switching() {
    std::vector<PluginRow> rows = fullSet(8);   // [0] ADS-B, [1] AIS, [2] ACARS, all AUTO and asleep
    const std::string adsb = rows[0].file, acars = rows[2].file;
    Memory m;
    // choosing ACARS starts it, and remembers where the radio was
    SwitchPlan p = planSwitch(m, rows, {}, onFm(), railIdOf(acars));
    CHECK(opsText(p) == "start " + acars + ";");
    CHECK(p.first.empty() && p.last.empty());
    CHECK(m.started.size() == 1u && m.haveRadio && m.tunedHz == 98.4e6);
    // now it runs, pinned by the start, and holds the sound; choosing the radio stops it, hands it back AUTO and puts the station back
    rows[2].asleep = false;
    rows[2].runMode = 1;
    RadioIn onAcars = onFm();
    onAcars.tunedHz = 131.725e6;
    onAcars.demod = 0;
    p = planSwitch(m, rows, {acars}, onAcars, kRadioId);
    CHECK(opsText(p) == "stop " + acars + " unmute;mode " + acars + " 0;");
    bool tuned = false, mode = false;
    for (const Act& a : p.last) { tuned = tuned || (a.kind == ActKind::Tune && a.value == 98.4e6); mode = mode || (a.kind == ActKind::SetMode && a.value == kDemodWfm); }
    CHECK(tuned && mode);
    CHECK(m.started.empty() && !m.haveRadio);
    // from one activity to another: the first stops, the second starts, and the remembered station is still the FM one
    rows = fullSet(8);
    m = Memory{};
    (void)planSwitch(m, rows, {}, onFm(), railIdOf(acars));
    rows[2].asleep = false;
    rows[2].runMode = 1;
    p = planSwitch(m, rows, {acars}, onAcars, railIdOf(adsb));
    CHECK(opsText(p) == "stop " + acars + " unmute;mode " + acars + " 0;start " + adsb + ";");
    CHECK(p.last.empty() && m.tunedHz == 98.4e6 && m.started.size() == 1u);
    // A STOPPED RADIO is started first for a decoder
    m = Memory{};
    p = planSwitch(m, fullSet(8), {}, onFm(false), railIdOf(adsb));
    CHECK(p.first.size() == 1u && p.first[0].kind == ActKind::Run && p.first[0].value == 1.0);
    // WHAT THE PERSON STARTED IS NEVER STOPPED: pinned in Standard (run mode 1), holding the sound, and the radio is chosen
    rows = fullSet(8);
    rows[2].asleep = false;
    rows[2].runMode = 1;
    m = Memory{};
    p = planSwitch(m, rows, {acars}, onAcars, kRadioId);
    CHECK(p.ops.empty() && p.first.empty() && p.last.empty());
    // ...and choosing it, then leaving it, does not stop it either
    p = planSwitch(m, rows, {acars}, onFm(), railIdOf(acars));
    CHECK(m.started.empty());
    p = planSwitch(m, rows, {acars}, onAcars, kRadioId);
    for (const PluginOp& o : p.ops) { CHECK(o.kind != PluginOpKind::Stop); }
    // one that was already being fed on AUTO is handed back AUTO, not stopped
    rows = fullSet(8);
    rows[1].asleep = false;
    m = Memory{};
    (void)planSwitch(m, rows, {}, onFm(), railIdOf(rows[1].file));
    rows[1].runMode = 1;
    p = planSwitch(m, rows, {}, onFm(), kRadioId);
    CHECK(opsText(p) == "mode " + rows[1].file + " 0;");
    // one the person had STOPPED goes back to stopped
    rows = fullSet(8);
    rows[1].asleep = false;
    rows[1].stopped = true;
    rows[1].runMode = 2;
    m = Memory{};
    p = planSwitch(m, rows, {}, onFm(), railIdOf(rows[1].file));
    CHECK(opsText(p) == "start " + rows[1].file + ";");
    rows[1].stopped = false;
    rows[1].runMode = 1;
    p = planSwitch(m, rows, {}, onFm(), kRadioId);
    CHECK(opsText(p) == "stop " + rows[1].file + ";");
    // a tool with nothing to run, and a plugin switched off, are not started
    rows = {row("Map pictures", "calc.dll", "calc", CASCADE_CAP_BASEMAP)};   // nothing that runs
    m = Memory{};
    CHECK(planSwitch(m, rows, {}, onFm(), railIdOf("calc.dll")).ops.empty());
    rows = fullSet(1);
    rows[0].switchedOff = true;
    CHECK(planSwitch(m, rows, {}, onFm(), railIdOf(rows[0].file)).ops.empty());
}

}  // namespace

// LEAVING AN ACTIVITY GIVES THE SOUND BACK AT ONCE (MAIN, 16 Dec 2026: the next page said "ACARS has the sound" for 30 s). The engine knows only what was last REPORTED to it: a plugin
// handed back to AUTO while its page still counts as open is woken again, and ACARS takes the sound while awake.
void leavingGivesTheSoundBack() {
    std::vector<PluginRow> rows = fullSet(20);
    const std::string acars = rows[2].file, adsb = rows[1].file;
    rows[2].asleep = true;
    rows[1].asleep = true;
    Memory m;
    (void)planSwitch(m, rows, {}, onFm(), railIdOf(acars));
    rows[2].asleep = false;
    rows[2].runMode = 1;
    const SwitchPlan leave = planSwitch(m, rows, {acars}, onFm(), railIdOf(adsb));
    bool pageOpen = true, engineThinksOpen = true, wokenAgain = false;
    std::string order;
    SwitchSteps steps;
    steps.closePages = [&] { pageOpen = false; order += "close;"; };
    steps.reportPages = [&] { engineThinksOpen = pageOpen; order += "report;"; };
    steps.act = [&](const std::vector<Act>&) { order += "act;"; };
    steps.run = [&](const PluginOp& o) {
        order += o.kind == PluginOpKind::Stop ? (o.endMute ? "stop-sound;" : "stop;") : o.kind == PluginOpKind::Start ? "start;" : "mode;";
        if (o.kind == PluginOpKind::RunMode && o.mode == 0 && o.file == acars && engineThinksOpen) { wokenAgain = true; }
    };
    runSwitch(leave, steps);
    CHECK(!wokenAgain);
    CHECK(order.rfind("close;report;", 0) == 0);
    CHECK(order.find("stop-sound;mode;start;") != std::string::npos);   // the same command as the key "Stop ACARS and resume sound", then handed back
    // a plugin the person started elsewhere (pinned before Simple came to it) is left alone
    Memory other;
    std::vector<PluginRow> theirs = fullSet(20);
    theirs[2].asleep = false;
    theirs[2].runMode = 1;
    (void)planSwitch(other, theirs, {theirs[2].file}, onFm(), railIdOf(theirs[2].file));
    order.clear();
    runSwitch(planSwitch(other, theirs, {theirs[2].file}, onFm(), railIdOf(theirs[1].file)), steps);
    CHECK(order.find("stop") == std::string::npos && order.find("mode") == std::string::npos);
    // no page to close: nothing to report, and the steps still run
    SwitchSteps bare;
    int ran = 0, told = 0;
    bare.run = [&](const PluginOp&) { ++ran; };
    bare.reportPages = [&] { ++told; };
    runSwitch(leave, bare);
    CHECK(ran == 3);
}

// THE KEYS OF A PLUGIN'S PAGE: presets and command keys, the grant question, and the rate (made-up plugin)
void pluginKeys() {
    PluginRow r = fullSet(20)[3];
    r.loaded = true;
    r.stopped = false;
    r.presets.clear();
    r.commands.clear();
    const FaceKeys none = faceKeysOf(r, 100e6, 100e6);
    CHECK(none.keys.empty() && !none.askTune);   // a plugin with neither looks as it did
    foxsdr::slintkit::Preset a;
    a.hz = 225.648e6;
    a.deviceCentre = true;
    a.label = "DAB 12B";
    foxsdr::slintkit::Preset b = a;
    b.hz = 227.36e6;
    b.label = "DAB 12C";
    r.presets = {a, b};
    cascade::core::HostCommand scan;
    scan.id = 1;
    scan.label = "SCAN BAND III";
    cascade::core::HostCommand next;
    next.id = 2;
    next.label = "NEXT STATION";
    r.commands = {scan, next};
    r.caps |= CASCADE_CAP_HOST_CLIENT;
    r.tuneAllowed = false;
    const FaceKeys k = faceKeysOf(r, 227.36e6, 227.36e6);
    CHECK(k.keys.size() == 4u);
    if (k.keys.size() == 4u) {
        CHECK(k.keys[0].preset && k.keys[0].index == 0 && k.keys[0].label == "DAB 12B" && !k.keys[0].lit);
        CHECK(k.keys[1].preset && k.keys[1].index == 1 && k.keys[1].lit);
        CHECK(!k.keys[2].preset && k.keys[2].index == 0 && k.keys[2].label == "SCAN BAND III");
        CHECK(!k.keys[3].preset && k.keys[3].index == 1 && k.keys[3].label == "NEXT STATION");
    }
    CHECK(k.askTune);   // not granted: the question is there, and nothing is granted by asking
    r.tuneAllowed = true;
    CHECK(!faceKeysOf(r, 0.0, 0.0).askTune);
    r.tuneAllowed = false;
    r.stopped = true;   // stopped: the presets stay (pressing one starts it, as in Standard), the plugin's own keys are gone
    const FaceKeys stopped = faceKeysOf(r, 0.0, 0.0);
    CHECK(stopped.keys.size() == 2u && !stopped.askTune);
    r.stopped = false;
    r.commands.clear();
    CHECK(!faceKeysOf(r, 0.0, 0.0).askTune);   // presets need no grant: the person presses them
    r.caps &= ~static_cast<std::uint32_t>(CASCADE_CAP_HOST_CLIENT);
    r.commands = {scan};
    CHECK(!faceKeysOf(r, 0.0, 0.0).askTune);
    // the rate
    CHECK(faceRateToSet(r, {1.024e6, 2.048e6}) == 0.0);   // nothing waited for
    r.wantRateHz = 2.048e6;
    CHECK(faceRateToSet(r, {1.024e6, 2.048e6, 2.4e6}) == 2.048e6);
    CHECK(faceRateToSet(r, {2.5e6, 10e6}) == 0.0);   // a radio without the rate is left as it is
    CHECK(faceRateToSet(r, {}) == 0.0);
}

// WHERE THE AIRCRAFT MAP OPENS (the first "+" zooms round this centre, so it must not be the middle of the world)
void framing() {
    const auto heardAt = [](double lat, double lon) { cascade::core::HostTrack h; h.t.latDeg = lat; h.t.lonDeg = lon; return h; };
    double lat = 20.0, lon = 0.0, span = 360.0;
    CHECK(frameFaceView(true, 64.15, -21.94, {}, 1.6, lat, lon, span));          // a saved position (made up)
    CHECK(lat == 64.15 && lon == -21.94 && span == kFaceSpanHomeDeg);
    lat = 20.0, lon = 0.0, span = 360.0;
    CHECK(frameFaceView(true, 64.15, -21.94, {heardAt(10.0, 10.0)}, 1.6, lat, lon, span));
    CHECK(lat == 64.15 && lon == -21.94);                                        // the saved position, not the far aircraft
    lat = 20.0, lon = 0.0, span = 360.0;
    CHECK(!frameFaceView(false, 0.0, 0.0, {}, 1.6, lat, lon, span));             // neither yet: untouched, asked again
    CHECK(lat == 20.0 && lon == 0.0 && span == 360.0);
    cascade::core::HostTrack nowhere = heardAt(1.0, 2.0);
    nowhere.t.flags = CASCADE_TRACK_FLAG_NO_POSITION;
    CHECK(!frameFaceView(false, 0.0, 0.0, {nowhere}, 1.6, lat, lon, span));
    CHECK(frameFaceView(false, 0.0, 0.0, {nowhere, heardAt(51.0, -3.0)}, 1.6, lat, lon, span));
    CHECK(std::fabs(lat - 51.0) < 1e-9 && std::fabs(lon + 3.0) < 1e-9 && span == kFaceSpanHeardDeg);   // one aircraft: not zoomed to a street
}

// THE AM BAND (WF1's list drives the keys)
void amBand() {
    CHECK(kiloText(1089e3) == "1089" && kiloText(1089.5e3) == "1089.5" && kiloText(198e3) == "198");
    CHECK(kiloText(0.0).empty() && kiloText(-1.0).empty() && kiloText(std::numeric_limits<double>::quiet_NaN()).empty());
    const std::vector<BandStation> list = {{909e3, ""}, {1089e3, "Made Up"}, {1215e3, ""}};
    CHECK(bandStationOn(list, 1089e3) == 1 && bandStationOn(list, 1089.4e3) == 1);
    CHECK(bandStationOn(list, 1100e3) == -1 && bandStationOn({}, 1089e3) == -1);
    CHECK(bandNeighbour(list, 1089e3, 1) == 1215e3 && bandNeighbour(list, 1089e3, -1) == 909e3);
    CHECK(bandNeighbour(list, 1215e3, 1) == 909e3 && bandNeighbour(list, 909e3, -1) == 1215e3);   // round the ends
    CHECK(bandNeighbour(list, 1000e3, 1) == 1089e3 && bandNeighbour(list, 1000e3, -1) == 909e3);  // from between two
    CHECK(bandNeighbour({}, 1000e3, 1) == 1000e3 && bandNeighbour(list, 1000e3, 0) == 1000e3);
    RadioIn radio;
    radio.centreHz = 1.0e6;
    radio.spanHz = 2.0e6;
    radio.demod = 2;   // whatever AM is: it is not to be touched
    const std::vector<Act> near = actsForBandStation(radio, 1089e3);
    CHECK(near.size() == 1u && near[0].kind == ActKind::Tune && near[0].value == 1089e3);
    radio.centreHz = 95.5e6;
    const std::vector<Act> far = actsForBandStation(radio, 1089e3);
    CHECK(far.size() == 2u && far[0].kind == ActKind::SetCentre && far[1].kind == ActKind::Tune);
    CHECK(actsForBandStation(radio, 0.0).empty());
}

// noise as a radio gives it (the power in a bin is exponentially distributed), with a station of `aboveDb` over its mean at `atHz`; deterministic
std::vector<float> air(unsigned seed, double centre, double span, double atHz = 0.0, double aboveDb = 0.0, double halfWidthHz = 75e3) {
    std::vector<float> bins(2048);
    unsigned x = seed * 2654435761u + 1u;
    for (std::size_t i = 0; i < bins.size(); ++i) {
        x = x * 1664525u + 1013904223u;
        const double u = (static_cast<double>(x >> 8) + 1.0) / 16777218.0;
        double p = -std::log(u);
        const double f = centre - span / 2.0 + (static_cast<double>(i) + 0.5) * span / static_cast<double>(bins.size());
        if (atHz > 0.0 && std::fabs(f - atHz) <= halfWidthHz) { p += std::pow(10.0, aboveDb / 10.0); }
        bins[i] = static_cast<float>(-90.0 + 10.0 * std::log10(p));
    }
    return bins;
}

// a channel filled by stations 40 dB over the noise, several of them
std::vector<float> stationsOnAir(unsigned seed, double centre, double span, std::initializer_list<double> at, double halfWidthHz = 75e3) {
    std::vector<float> all = air(seed, centre, span);
    for (const double hz : at) {
        const std::vector<float> one = air(seed, centre, span, hz, 40.0, halfWidthHz);
        for (std::size_t i = 0; i < all.size(); ++i) { all[i] = std::max(all[i], one[i]); }
    }
    return all;
}

// A CAPTURE HARDLY WIDER THAN THE CHANNEL (240 kS/s and below) HAS NO NOISE TO COMPARE WITH: a station that plays must not read as nothing
void meterOnNarrowCaptures() {
    const double c = 95.5e6;
    const auto shown = [&](const std::vector<float>& f, double span, double tuned, double width, double level) {
        return meterBars(channelSnrDb(f.data(), f.size(), c, span, tuned, width), level, true);
    };
    for (const double span : {192e3, 240e3, 250e3}) {
        const std::vector<float> full = stationsOnAir(5, c, span, {c}, 0.5 * span);
        CHECKV(!channelSnrDb(full.data(), full.size(), c, span, c, 180e3), "a %.0f kHz capture claims to know its noise", span / 1e3);
        const int bars = shown(full, span, c, 180e3, 0.75);
        CHECKV(bars == signalBars(0.75, true), "a strong FM station filling %.0f kHz reads %d bars", span / 1e3, bars);
        const int offCentre = shown(full, span, c + 60e3, 180e3, 0.75);      // the channel reaches past the capture
        CHECKV(offCentre == signalBars(0.75, true), "the same, tuned off centre, reads %d bars", offCentre);
    }
    const std::vector<float> three = stationsOnAir(5, c, 1.0e6, {95.25e6, 95.5e6, 95.75e6});
    const int crowded = shown(three, 1.0e6, c, 180e3, 0.75);
    CHECKV(crowded >= 6, "a strong station between two others in 1 MHz reads %d bars", crowded);
    const std::vector<float> am = stationsOnAir(5, 1.0e6, 192e3, {1.0e6 + 30e3}, 4e3);
    const std::optional<double> amSnr = channelSnrDb(am.data(), am.size(), 1.0e6, 192e3, 1.0e6 + 30e3, 8e3);
    CHECKV(amSnr && signalBarsAbove(*amSnr, true) >= 6, "an AM station in 192 kHz reads %.1f dB", amSnr ? *amSnr : -999.0);
    CHECK(meterBars(std::nullopt, 0.75, false) == 0);
    CHECK(meterBars(std::nullopt, 0.0, true) == 1);                             // playing is never flat
    CHECK(meterBars(std::optional<double>(0.0), 0.75, true) == 0);              // a known empty channel is
}

// THE SIGNAL METER (WF1's picture: six bars of eight on an empty channel)
void meter() {
    const double c = 95.5e6, span = 2.048e6, tuned = 95.8e6, wide = 180e3;
    const auto bars = [&](const std::vector<float>& f, double width) {
        const std::optional<double> snr = channelSnrDb(f.data(), f.size(), c, span, tuned, width);
        return snr ? signalBarsAbove(*snr, true) : -1;
    };
    int loudest = 0, narrow = 0, quietest = kSignalBars;
    for (unsigned seed = 1; seed <= 40; ++seed) {
        loudest = std::max(loudest, bars(air(seed, c, span), wide));
        quietest = std::min(quietest, bars(air(seed, c, span), wide));
        narrow = std::max(narrow, bars(air(seed, c, span), 8e3));
    }
    CHECKV(quietest >= 0 && loudest <= 1, "noise alone reads %d to %d bars", quietest, loudest);
    CHECKV(narrow <= 1, "noise alone on a narrow channel reads up to %d bars", narrow);
    const int weak = bars(air(3, c, span, tuned, 10.0), wide);
    const int clear = bars(air(3, c, span, tuned, 25.0), wide);
    const int strong = bars(air(3, c, span, tuned, 40.0), wide);
    CHECKV(weak >= 1 && weak <= 3, "a weak station reads %d bars", weak);
    CHECKV(clear >= 6, "a clear station reads %d bars", clear);
    CHECKV(strong == kSignalBars, "a strong station reads %d bars", strong);
    CHECK(bars(air(3, c, span, tuned - 300e3, 40.0), wide) <= 1);      // the neighbour's signal does not light the empty channel
    const std::vector<float> f = air(1, c, span);
    CHECK(!channelSnrDb(f.data(), f.size(), c, span, 99.0e6, wide));   // not in the capture
    CHECK(!channelSnrDb(nullptr, 0, c, span, tuned, wide));
    CHECK(!channelSnrDb(f.data(), f.size(), c, 0.0, tuned, wide));
    CHECK(signalBarsAbove(40.0, false) == 0);
    CHECK(signalBarsAbove(std::numeric_limits<double>::quiet_NaN(), true) == 0);
    CHECK(signalBarsAbove(-20.0, true) == 0 && signalBarsAbove(200.0, true) == kSignalBars);
}

// THE EDGES OF THE CAPTURE while only listening (WF1: "94.7" listed at the very edge of what the radio saw, with nothing there)
void edges() {
    const cascade::core::firstsound::Band band{};
    const double centre = 95.5e6, span = 2.0e6;   // WF1's picture: 94.7 to 96.3 on screen, centred on 95.5
    const std::vector<float> g = frame(2048, centre, span, {94.7e6, 95.9e6}, 50e3);
    StationList listening(band);
    listening.addFrame(g.data(), g.size(), centre, span);
    listening.addFrame(g.data(), g.size(), centre, span);
    CHECK(listening.count() == 1u);
    if (listening.count() == 1u) { CHECK(std::fabs(listening.listed()[0].hz - 95.9e6) < 1.0); }
    // a look's step needs the channel at its edge: its neighbour step is just as far from it
    StationList sweeping(band);
    sweeping.addFrame(g.data(), g.size(), centre, span, true);
    sweeping.addFrame(g.data(), g.size(), centre, span, true);
    CHECK(sweeping.count() == 2u);
}

// LOOKING AROUND LEAVES NOTHING RUNNING (UT1: three plugins before, fourteen after). The ops are applied to the rows as the engine would, every activity is chosen in
// turn, and at no step does anything run but the one being looked at; the radio at the end leaves every plugin as it was found.
void lookingAround() {
    std::vector<PluginRow> rows = fullSet(60);
    Memory m;
    const auto apply = [&](const SwitchPlan& p) {
        for (const PluginOp& op : p.ops) {
            for (PluginRow& r : rows) {
                if (r.file != op.file) { continue; }
                if (op.kind == PluginOpKind::Start) { r.runMode = 1; r.stopped = false; r.asleep = false; }
                else if (op.kind == PluginOpKind::Stop) { r.runMode = 2; r.stopped = true; r.asleep = false; }
                else { r.runMode = op.mode; r.stopped = op.mode == 2; r.asleep = op.mode == 0; }
            }
        }
    };
    const auto running = [&] {
        int n = 0;
        for (const PluginRow& r : rows) { n += (!r.stopped && !r.asleep) ? 1 : 0; }
        return n;
    };
    for (PluginRow& r : rows) { r.asleep = true; r.stopped = false; r.runMode = 0; }
    CHECK(running() == 0);
    int most = 0, looked = 0;
    for (const RailItem& it : railOf(rows)) {
        if (it.id == kRadioId) { continue; }
        apply(planSwitch(m, rows, {}, onFm(), it.id));
        most = std::max(most, running());
        ++looked;
    }
    CHECK(looked >= 50);
    CHECK(most == 1);
    CHECK(m.started.size() <= 1u);
    apply(planSwitch(m, rows, {}, onFm(), kRadioId));
    CHECK(running() == 0);
    int changed = 0;
    for (const PluginRow& r : rows) { changed += r.runMode != 0 ? 1 : 0; }
    CHECK(changed == 0);
}

// the sound given back by stopping a plugin that had moved the radio: it ends on a station, audible, not on 1090 MHz
void afterSoundStop() {
    const cascade::core::firstsound::Band band{};
    CHECK(returnAfterSoundStop(band, 1090.0e6, 94.8e6) == 94.8e6);
    CHECK(returnAfterSoundStop(band, 121.5e6, 104.9e6) == 104.9e6);
    CHECK(returnAfterSoundStop(band, 99.1e6, 94.8e6) == 0.0);      // already in the band: left alone
    CHECK(returnAfterSoundStop(band, 1090.0e6, 0.0) == 0.0);       // no station heard yet: left alone
    CHECK(returnAfterSoundStop(band, 0.0, 94.8e6) == 0.0);         // nothing tuned
}

// THE AIRCRAFT PAGE READS BOTH OF THE HOST'S LISTS. The host keeps an aircraft without a position apart from the others; a publisher that reads tracks() alone says "No
// aircraft heard so far" beside a list that shows one, and every test of the rules above stays green (they are fed made rows). This test cannot link the publisher (it needs
// the whole window), so it reads its source; the words were proved against the compiled publisher when the fault was repaired (0.99.122).
void bothTrackListsAreRead() {
    const std::string here = __FILE__;
    std::ifstream in(here.substr(0, here.find_last_of("/\\")) + "/../simple_view_publish.cpp", std::ios::binary);
    const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!src.empty());
    CHECK(src.find("aircraftHeard(plugins_.tracks(), plugins_.unplacedTracks(), row.name, typeOf)") != std::string::npos);
    CHECK(src.find("for (const cascade::core::HostTrack& tr : unplaced) { add(tr); }") != std::string::npos);
}

// SIMPLE'S SQUELCH IS OPEN (0.99.122): Simple has no squelch control, so it must not be silenced by one.
void squelchIsOpen() {
    using namespace foxsdr::simplesquelch;
    const auto is = [](const std::vector<Send>& got, const std::vector<Send>& want) {
        if (got.size() != want.size()) { return false; }
        for (std::size_t i = 0; i < got.size(); ++i) { if (got[i].what != want[i].what || got[i].radio != want[i].radio || got[i].db != want[i].db) { return false; } }
        return true;
    };
    const auto reads = [](Now n) { return [n](int) { return std::optional<Now>(n); }; };
    {   // a high threshold is opened, and given back on leaving
        Keeper k;
        CHECK(is(k.open(1, {0.0, false}), {{What::Threshold, 1, -200.0}}));
        k.saw(1, {-200.0, false});
        CHECK(k.holds());
        CHECK(is(k.leave(reads({-200.0, false})), {{What::Threshold, 1, 0.0}}));
        CHECK(!k.holds());
        CHECK(is(k.leave(reads({-200.0, false})), {}));
    }
    {   // open already: nothing is sent and nothing is kept
        Keeper k;
        CHECK(is(k.open(1, {-200.0, false}), {}));
        CHECK(!k.holds());
    }
    {   // AUTO on: off first, then open (even when its threshold happens to read open); AUTO comes back on leaving, after the threshold
        Keeper k;
        CHECK(is(k.open(1, {-60.0, true}), {{What::AutoOff, 1}, {What::Threshold, 1, -200.0}}));
        // the next trigger arrives before the radio has taken it: what is kept stays what the session came with
        CHECK(is(k.open(1, {-60.0, false}), {{What::Threshold, 1, -200.0}}));
        k.saw(1, {-200.0, false});
        CHECK(is(k.leave(reads({-200.0, false})), {{What::Threshold, 1, -60.0}, {What::AutoOn, 1}}));
        CHECK(is(k.open(1, {-200.0, true}), {{What::AutoOff, 1}, {What::Threshold, 1, -200.0}}));
        k.saw(1, {-200.0, false});
        CHECK(is(k.leave(reads({-200.0, false})), {{What::AutoOn, 1}}));
    }
    {   // somebody else set it since (a knob, a web page): theirs stays
        Keeper k;
        k.open(1, {0.0, false});
        k.saw(1, {-200.0, false});
        CHECK(is(k.leave(reads({-40.0, false})), {}));
        k.open(1, {0.0, false});
        k.saw(1, {-200.0, false});
        CHECK(is(k.leave(reads({-200.0, true})), {}));
        // ...and if a station is then picked in Simple, their value is the one given back
        k.open(1, {0.0, false});
        k.saw(1, {-200.0, false});
        CHECK(is(k.open(1, {-40.0, false}), {{What::Threshold, 1, -200.0}}));
        k.saw(1, {-200.0, false});
        CHECK(is(k.leave(reads({-200.0, false})), {{What::Threshold, 1, -40.0}}));
    }
    {   // a second radio: each is opened and each given back; one that is gone is left alone
        Keeper k;
        k.open(1, {0.0, false});
        k.open(2, {-60.0, false});
        k.saw(1, {-200.0, false});
        k.saw(2, {-200.0, false});
        CHECK(is(k.leave([](int r) { return r == 2 ? std::optional<Now>(Now{-200.0, false}) : std::nullopt; }), {{What::Threshold, 2, -60.0}}));
    }
    {   // when it acts: on starting to play, and on another radio - not again while the same radio plays (a knob stays the person's hand)
        Keeper k;
        CHECK(!k.newlyPlaying(false, 1));
        CHECK(k.newlyPlaying(true, 1));
        CHECK(!k.newlyPlaying(true, 1));
        CHECK(k.newlyPlaying(true, 2));
        CHECK(!k.newlyPlaying(false, 2));
        CHECK(k.newlyPlaying(true, 2));
    }
}

// THE GAIN ROW (job SG1; the owner, 0.99.122: "on the simple view they is no gain")
namespace sg = foxsdr::simplegain;

static sg::Dev rtl(double db = 29.7, bool autoOn = false) {
    sg::Dev d;
    d.radio = 1;
    d.stage = "TUNER";
    d.lo = 0.0;
    d.hi = 49.6;
    d.step = 0.1;
    d.db = db;
    d.autoHas = true;
    d.autoOn = autoOn;
    return d;
}
// what the radio does with what was sent
static void radioDoes(sg::Dev& d, const std::vector<sg::Send>& sends) {
    for (const sg::Send& s : sends) {
        if (s.isAuto) { d.autoOn = s.on; }
        else { d.db = s.db; }
    }
}
// ticks until nothing more is asked
static int run(sg::Keeper& k, const std::optional<sg::Page>& page, sg::Dev& d, const std::vector<sg::Choice>& chosen) {
    int sent = 0;
    for (int i = 0; i < 6; ++i) {
        const std::vector<sg::Send> s = k.tick(page, d, chosen);
        sent += static_cast<int>(s.size());
        radioDoes(d, s);
    }
    return sent;
}
static bool near(double a, double b) { return std::fabs(a - b) < 0.05; }
static const sg::Page kRadioPage{"radio", false};
static const sg::Page kAirPage{"adsb-decoder", true};
static const sg::Page kPagerPage{"pocsag", false};
static const sg::Page kNoPage{"", false};

void gainPages() {
    const PluginRow air = row("Aircraft", "adsb-decoder-1.14.1.dll", "adsb-decoder", CASCADE_CAP_IQ_DECODER | CASCADE_CAP_TRACK_SOURCE);
    const PluginRow pager = row("Pagers", "pocsag-1.0.dll", "pocsag", CASCADE_CAP_DECODER);
    const PluginRow apt = row("Weather pictures", "apt-decoder-1.0.dll", "apt-decoder", CASCADE_CAP_IMAGE_DECODER);
    const PluginRow mapOnly = row("Satellites", "sat-1.0.dll", "sat", CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PANEL);
    const auto id = [](const std::optional<sg::Page>& p) { return p ? p->id : std::string("?"); };
    CHECK(id(gainPageOf(kRadioId, nullptr, SourceKind::Radio)) == "radio");
    const auto a = gainPageOf(railIdOf(air.file), &air, SourceKind::Radio);
    CHECK(a && a->id == "adsb-decoder" && a->aircraft);
    const auto p = gainPageOf(railIdOf(pager.file), &pager, SourceKind::Radio);
    CHECK(p && p->id == "pocsag" && !p->aircraft);
    CHECK(id(gainPageOf(railIdOf(apt.file), &apt, SourceKind::Radio)) == "apt-decoder");
    CHECK(id(gainPageOf(railIdOf(mapOnly.file), &mapOnly, SourceKind::Radio)) == "");   // it receives nothing from the radio
    CHECK(id(gainPageOf("plugin:gone.dll", nullptr, SourceKind::Radio)) == "");
    // no real radio: nothing to turn up
    for (const SourceKind s : {SourceKind::Test, SourceKind::StandIn, SourceKind::Recording, SourceKind::SoundCard}) {
        CHECK(id(gainPageOf(kRadioId, nullptr, s)) == "");
        CHECK(id(gainPageOf(railIdOf(air.file), &air, s)) == "");
    }
    CHECK(!gainPageOf(kMoreId, nullptr, SourceKind::Radio).has_value());   // looking through "More" changes nothing
    // a radio with nothing to adjust shows no row
    CHECK(sg::adjustable(rtl()));
    sg::Dev none = rtl();
    none.stage.clear();
    CHECK(!sg::adjustable(none));
    sg::Dev flat = rtl();
    flat.lo = flat.hi = 20.0;
    CHECK(!sg::adjustable(flat));
}

void gainSteps() {
    const sg::Dev d = rtl();
    CHECK(sg::barsOf(d) == 10);
    CHECK(near(sg::levelDb(d, 0), 0.0) && near(sg::levelDb(d, 10), 49.6));   // the top bar is the radio's highest
    CHECK(sg::litOf(d, 29.7) == 6 && sg::litOf(d, 49.6) == 10 && sg::litOf(d, 0.0) == 0);
    const auto up = sg::nextDb(d, 29.7, 1);
    CHECK(up && near(*up, 34.7));
    const auto down = sg::nextDb(d, 29.7, -1);
    CHECK(down && near(*down, 24.8));
    CHECK(!sg::nextDb(d, 49.6, 1) && !sg::nextDb(d, 0.0, -1));               // the limits
    const auto last = sg::nextDb(d, 48.0, 1);
    CHECK(last && near(*last, 49.6));
    // a coarse radio steps by its own steps (HackRF LNA: 0..40 by 8)
    sg::Dev h = rtl(16.0);
    h.stage = "LNA";
    h.hi = 40.0;
    h.step = 8.0;
    CHECK(sg::barsOf(h) == 5 && near(sg::nextDb(h, 16.0, 1).value_or(-1), 24.0) && near(sg::nextDb(h, 16.0, -1).value_or(-1), 8.0));
    // one single step
    sg::Dev one = rtl(0.0);
    one.hi = 24.0;
    one.step = 24.0;
    CHECK(sg::adjustable(one) && sg::barsOf(one) == 1 && near(sg::nextDb(one, 0.0, 1).value_or(-1), 24.0) && near(sg::nextDb(one, 24.0, -1).value_or(-1), 0.0) && !sg::nextDb(one, 24.0, 1));
    // an attenuator: the top bar is no attenuation at all
    sg::Dev att = rtl(10.0);
    att.stage = "Attenuator";
    att.hi = 31.0;
    att.step = 1.0;
    CHECK(near(sg::levelDb(att, sg::barsOf(att)), 0.0) && sg::litOf(att, 0.0) == sg::barsOf(att));
    CHECK(sg::nextDb(att, 10.0, 1).value_or(99) < 10.0);
    // which stage: the radio's first, but an RX888 above the HF range has its VHF one
    const std::vector<sg::Stage> rx888{{"HF ATT", -31.5, 0.0, 0.5, 0.0}, {"HF IF", -10.0, 30.0, 0.5, 0.0}, {"VHF RF", 0.0, 49.0, 0.5, 0.0}};
    CHECK(sg::stageFor(rx888, 7.1e6) == 0 && sg::stageFor(rx888, 1090e6) == 2);
    CHECK(sg::stageFor({{"TUNER", 0.0, 49.6, 0.1, 29.7}}, 1090e6) == 0);
    CHECK(sg::stageFor({}, 1090e6) == -1);
}

void gainKeeping() {
    const std::vector<sg::Choice> none;
    // THE AIRCRAFT PAGE starts at the radio's highest gain, and gives back what was there
    sg::Keeper k;
    sg::Dev d = rtl(29.7);
    CHECK(run(k, kRadioPage, d, none) == 0 && near(d.db, 29.7));               // FM and AM start exactly as before
    CHECK(run(k, kPagerPage, d, none) == 0 && near(d.db, 29.7));               // ...and every other page
    (void)run(k, kAirPage, d, none);
    CHECK(near(d.db, 49.6) && k.held().has_value() && near(k.held().value_or(sg::Held{}).was.db, 29.7));
    CHECK(run(k, kAirPage, d, none) == 0);                                     // once
    (void)run(k, kRadioPage, d, none);                                         // leaving the page
    CHECK(near(d.db, 29.7) && !k.held().has_value());
    // leaving Simple
    (void)run(k, kAirPage, d, none);
    (void)run(k, kNoPage, d, none);
    CHECK(near(d.db, 29.7) && !k.held().has_value());
    // looking through "More" changes nothing
    (void)run(k, kAirPage, d, none);
    CHECK(run(k, std::nullopt, d, none) == 0 && near(d.db, 49.6));
    // closing
    radioDoes(d, k.closing(d));
    CHECK(near(d.db, 29.7));
    // automatic gain on: the Aircraft page switches it off, and it comes back
    sg::Keeper ka;
    sg::Dev a = rtl(20.0, true);
    (void)run(ka, kAirPage, a, none);
    CHECK(!a.autoOn && near(a.db, 49.6));
    (void)run(ka, kRadioPage, a, none);
    CHECK(a.autoOn && !ka.held().has_value());
    // back and forth before the radio has answered: what is given back is still what was there first
    sg::Keeper kq;
    sg::Dev q = rtl(29.7);
    const auto first = kq.tick(kAirPage, q, none);
    (void)kq.tick(kRadioPage, q, none);   // (not yet applied)
    (void)kq.tick(kAirPage, q, none);
    radioDoes(q, first);
    (void)run(kq, kAirPage, q, none);
    CHECK(near(q.db, 49.6) && near(kq.held().value_or(sg::Held{}).was.db, 29.7));
    (void)run(kq, kRadioPage, q, none);
    CHECK(near(q.db, 29.7));
    // A PERSON'S OWN CHOICE on a page is applied there and given back on leaving
    sg::Keeper kc;
    sg::Dev c = rtl(29.7);
    const std::vector<sg::Choice> mine{{"adsb-decoder", "TUNER", {false, 36.4}}, {"radio", "TUNER", {false, 14.4}}};
    (void)run(kc, kAirPage, c, mine);
    CHECK(near(c.db, 36.4));                                                   // never overwritten by the aircraft rule
    (void)run(kc, kRadioPage, c, mine);
    CHECK(near(c.db, 14.4) && near(kc.held().value_or(sg::Held{}).was.db, 29.7));   // page to page: the first value is kept
    (void)run(kc, kPagerPage, c, mine);
    CHECK(near(c.db, 29.7) && !kc.held().has_value());
    // a choice made for another radio's stage is not this one's
    sg::Keeper ks;
    sg::Dev s = rtl(29.7);
    CHECK(run(ks, kRadioPage, s, {{"radio", "LNA", {false, 40.0}}}) == 0);
    // somebody else sets the gain while Simple holds one: it is theirs and stays
    sg::Keeper ko;
    sg::Dev o = rtl(29.7);
    (void)run(ko, kAirPage, o, none);
    o.db = 12.5;
    CHECK(run(ko, kAirPage, o, none) == 0);
    CHECK(run(ko, kRadioPage, o, none) == 0 && near(o.db, 12.5));
    // the radio goes away and comes back: still given back
    sg::Keeper kg;
    sg::Dev g = rtl(29.7);
    (void)run(kg, kAirPage, g, none);
    CHECK(kg.tick(kRadioPage, std::nullopt, none).empty() && kg.held().has_value());
    (void)run(kg, kRadioPage, g, none);
    CHECK(near(g.db, 29.7));
    // after a restart (or a crash): what was remembered as "before" goes back
    sg::Keeper kr;
    kr.load(sg::Held{1, "TUNER", {false, 29.7}});
    sg::Dev r = rtl(49.6);
    (void)run(kr, kRadioPage, r, none);
    CHECK(near(r.db, 29.7) && !kr.held().has_value());
}

void gainPresses() {
    sg::Dev d = rtl(29.7);
    const auto up = sg::pressed("radio", d, {false, 29.7}, 1);
    CHECK(up && up->page == "radio" && up->stage == "TUNER" && !up->set.autoOn && near(up->set.db, 34.7));
    CHECK(!sg::pressed("radio", d, {false, 49.6}, 1));                         // at the top already
    // Auto on, and off again
    const auto on = sg::pressed("radio", d, {false, 29.7}, 0);
    CHECK(on && on->set.autoOn);
    sg::Dev a = rtl(20.0, true);
    const auto off = sg::pressed("radio", a, {true, 20.0}, 0);
    CHECK(off && !off->set.autoOn && near(off->set.db, 20.0));
    const auto minus = sg::pressed("radio", a, {true, 20.0}, -1);             // a minus or plus under Auto takes over by hand
    CHECK(minus && !minus->set.autoOn && minus->set.db < 20.0);
    d.autoHas = false;
    CHECK(!sg::pressed("radio", d, {false, 29.7}, 0));                         // no Auto where the radio has none
    // pressed, applied, given back
    sg::Keeper k;
    sg::Dev r = rtl(29.7);
    std::vector<sg::Choice> chosen;
    (void)run(k, kRadioPage, r, chosen);
    chosen = {sg::pressed("radio", r, k.shown(r), 1).value_or(sg::Choice{})};
    const auto sent = k.tick(kRadioPage, r, chosen);
    CHECK(near(k.shown(r).db, 34.7));                                          // the row shows it at once, before the radio has answered
    radioDoes(r, sent);
    (void)run(k, kRadioPage, r, chosen);
    CHECK(near(r.db, 34.7));
    chosen = {{"radio", "TUNER", {true, 0.0}}};
    (void)run(k, kRadioPage, r, chosen);
    CHECK(r.autoOn);
    (void)run(k, kNoPage, r, chosen);
    CHECK(!r.autoOn && near(r.db, 29.7));
}

void gainMemory() {
    Memory m;
    noteGain(m, {"radio", "TUNER", {false, 34.7}});
    noteGain(m, {"adsb-decoder", "VHF RF", {true, 0.0}});
    noteGain(m, {"radio", "IF", {false, -40.0}});                              // replaces the page's
    CHECK(m.gains.size() == 2u && !m.gains.empty() && m.gains[0].page == "radio");
    m.gainHeld = sg::Held{2, "TUNER", {true, 29.7}};
    const Memory b = memoryOf(memoryText(m));
    CHECK(b.gains.size() == 2u);
    if (b.gains.size() == 2u) { CHECK(b.gains[0].stage == "IF" && near(b.gains[0].set.db, -40.0) && b.gains[1].set.autoOn && b.gains[1].stage == "VHF RF"); }
    CHECK(b.gainHeld && b.gainHeld->radio == 2 && b.gainHeld->stage == "TUNER" && b.gainHeld->was.autoOn && near(b.gainHeld->was.db, 29.7));
    // older settings have none; a damaged entry is skipped
    CHECK(memoryOf("recent=pocsag").gains.empty() && !memoryOf("recent=pocsag").gainHeld);
    CHECK(memoryOf("gain=radio:TUNER:x,:TUNER:1,radio::1;gainheld=1:TUNER").gains.empty());
    CHECK(memoryOf("gain=radio:TUNER:297;recent=pocsag").recent.size() == 1u);
    // the config file drops a text over 1024 characters whole: many pages must not cost the rest
    for (int i = 0; i < 80; ++i) { noteGain(m, {"a-rather-long-plugin-run-identifier-" + std::to_string(i), "LINEARITY", {false, 21.0}}); }
    CHECK(memoryText(m).size() <= 1024u);
    const Memory many = memoryOf(memoryText(m));
    CHECK(!many.gains.empty() && many.gains.front().page == "a-rather-long-plugin-run-identifier-79");
}

// THE VOLUME ROW (job SG1; owner, 16 Dec: "there also need to be the voulme as a basic control"): on every page with sound, on none without
void volumePages() {
    foxsdr::slintkit::PluginRow r{};
    r.file = "x.dll";
    r.loaded = true;
    r.decoder = true;
    r.mutes = true;                                                 // an IQ decoder: the receiver is silent beside it
    CHECK(soundOnPage(kRadioId, nullptr));
    CHECK(!soundOnPage(kMoreId, nullptr));
    CHECK(!soundOnPage("x", nullptr));
    CHECK(!soundOnPage("x", &r));                                   // the Aircraft page: no sound to set
    r.caps = CASCADE_CAP_AUDIO_OUT;
    CHECK(soundOnPage("x", &r));                                    // DAB, a voice plugin
    r.caps = 0;
    r.mutes = false;
    CHECK(soundOnPage("x", &r));                                    // the receiver's sound stays on: the airband monitor, an audio decoder, "Mute" unticked
}

void silentPages() {
    foxsdr::slintkit::PluginRow r{};
    r.loaded = true;
    r.decoder = true;
    r.caps = CASCADE_CAP_DECODER;                                  // POCSAG, APRS: fed with sound, audible today
    CHECK(pageSilences(&r, true));
    CHECK(!pageSilences(&r, false));                                // stopped: the sound is back
    CHECK(!pageSilences(nullptr, true));                            // the Radio page, More
    r.caps = CASCADE_CAP_IMAGE_DECODER;                            // SSTV, APT
    CHECK(pageSilences(&r, true));
    r.caps = CASCADE_CAP_IQ_DECODER;                               // ADS-B, on or off its preset
    r.mutes = true;
    CHECK(pageSilences(&r, true));
    r.mutes = false;                                                // the person unticked "Mute audio while running"
    CHECK(!pageSilences(&r, true));
    r.caps = CASCADE_CAP_IQ_DECODER | CASCADE_CAP_AUDIO_OUT;       // DAB, a voice plugin
    r.mutes = true;
    CHECK(!pageSilences(&r, true));
    r.caps = CASCADE_CAP_PANEL;                                    // hears nothing: a map, a predictor
    r.mutes = false;
    CHECK(!pageSilences(&r, true));
    r.caps = CASCADE_CAP_DECODER;                                  // an audio decoder the person ticked "Mute audio" on: the engine's own rule, not the page's
    r.mutes = true;
    CHECK(!pageSilences(&r, true));
    // switching quickly: asked once a change, given back each time
    Silencer s;
    CHECK(s.tick("aprs.dll") == std::optional<std::string>("aprs.dll"));
    CHECK(!s.tick("aprs.dll").has_value());
    CHECK(s.tick("") == std::optional<std::string>(""));            // DAB, Radio, Stop
    CHECK(!s.tick("").has_value());
    CHECK(s.tick("adsb.dll") == std::optional<std::string>("adsb.dll"));
    CHECK(s.tick("aprs.dll") == std::optional<std::string>("aprs.dll"));   // another page
    CHECK(s.tick("") == std::optional<std::string>(""));            // leaving Simple
}

int main() {
    bothTrackListsAreRead();
    savedEntry();
    writeChoice();
    saved();
    rail();
    faces();
    radioFace();
    stations();
    tuning();
    aircraft();
    acts();
    session();
    shortList();
    shortNames();
    memory();
    switching();
    wokenDoNotCrowd();
    chosenAgainWhileAwake();
    chosenRadioTrouble();
    soundNotePlace();
    everydayWords();
    toolsUnderMore();
    pagePerPlugin();
    lookRefusal();
    realRadioOrNot();
    filterGivenBack();
    lookingAround();
    meter();
    meterOnNarrowCaptures();
    edges();
    framing();
    amBand();
    afterSoundStop();
    leavingGivesTheSoundBack();
    pluginKeys();
    squelchIsOpen();
    gainPages();
    gainSteps();
    gainKeeping();
    gainPresses();
    gainMemory();
    volumePages();
    silentPages();
    return testSummary("test_slint_host_simple_view");
}
