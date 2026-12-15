// THE SIMPLE VIEW'S PURE RULES (0.99.121, lane SV1; src/slint/simple_view_logic.hpp): which activities the rail offers, the one section a generic face draws, the
// automatic choices (volume steps, signal bars, the stations the FM look found, previous and next), and the aircraft the Aircraft face names, nearest first, in the
// person's own units. No window, no engine.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_logic.hpp"
#include "simple_view_choice.hpp"
#include "view3d_prefs.hpp"
#include "core/plugin_abi.h"
#include "test_check.hpp"

#include <cmath>
#include <limits>
#include <string>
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
    // a plugin that is being run says so (its one key reads Stop)
    std::vector<PluginRow> rows = bench();
    rows[1].fed = true;
    rows[1].stopped = false;
    rows[1].asleep = false;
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
    // signal bars: none when nothing plays; full at 1
    CHECK(signalBars(0.5, false) == 0);
    CHECK(signalBars(0.0, true) == 0);
    CHECK(signalBars(1.0, true) == kSignalBars);
    CHECK(signalBars(0.5, true) == kSignalBars / 2);
    CHECK(signalBars(7.0, true) == kSignalBars && signalBars(-3.0, true) == 0);
    CHECK(signalBars(std::numeric_limits<double>::quiet_NaN(), true) == 0);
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
    // more than eight: the eight strongest, still lowest first
    StationList many(band);
    std::vector<double> nine;
    for (int i = 0; i < 9; ++i) { nine.push_back(97.1e6 + i * 200e3); }
    const std::vector<float> g = frame(4096, centre, span, nine);
    many.addFrame(g.data(), g.size(), centre, span);
    many.addFrame(g.data(), g.size(), centre, span);
    CHECK(many.count() == 9u);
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
    CHECK(aircraftCountText(0) == "No aircraft heard so far" && aircraftCountText(1) == "1 aircraft near you" && aircraftCountText(7) == "7 aircraft near you");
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

}  // namespace

int main() {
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
    return testSummary("test_slint_host_simple_view");
}
