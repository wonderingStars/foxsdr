// simple_view_logic.cpp - THE SIMPLE VIEW'S PURE RULES (simple_view_logic.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_view_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#include "core/utf8_text.hpp"
#include "core/i18n.hpp"

namespace foxsdr::simpleview {

namespace cc = cascade::core;
using slintkit::PluginRow;
using slintkit::Section;

namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kDeg = kPi / 180.0;
constexpr double kEarthKm = 6371.0;
constexpr double kStationNearHz = 50e3;   // a tuned frequency this close to a station is on it
constexpr double kGridHz = 100e3;         // the FM look's grid (core/first_sound.cpp kGridHz)
}  // namespace

// ---- the saved choice ----
bool simpleOfSaved(const std::string& body) { return body == "1"; }
std::string savedOfSimple(bool simple) { return simple ? "1" : std::string(); }

// ---- the rail ----
std::string railIdOf(const std::string& file) { return "plugin:" + file; }

bool isPluginId(const std::string& id, std::string* file) {
    const std::string prefix = "plugin:";
    if (id.size() <= prefix.size() || id.compare(0, prefix.size(), prefix) != 0) { return false; }
    if (file != nullptr) { *file = id.substr(prefix.size()); }
    return true;
}

bool hasFace(const PluginRow& r) {
    if (!r.loaded) { return false; }
    for (const Section s : slintkit::sectionsOf(r, false)) { if (s != Section::About && s != Section::Settings) { return true; } }
    return false;
}

FaceKind faceKindOf(const PluginRow& r) {
    std::string id = !r.runId.empty() ? r.runId : r.file;
    std::transform(id.begin(), id.end(), id.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return id.rfind("adsb", 0) == 0 ? FaceKind::Aircraft : FaceKind::Generic;
}

Section faceSectionOf(const PluginRow& r) {
    const std::vector<Section> have = slintkit::sectionsOf(r, false);
    for (const Section want : {Section::Map, Section::Picture, Section::Instrument, Section::Table, Section::Output}) {
        if (std::find(have.begin(), have.end(), want) != have.end()) { return want; }
    }
    return Section::About;
}

std::vector<RailItem> railOf(const std::vector<PluginRow>& rows) {
    std::vector<RailItem> out;
    RailItem radio;
    radio.id = kRadioId;
    radio.label = cascade::i18n::tr("Radio");
    radio.kind = FaceKind::Radio;
    out.push_back(std::move(radio));
    std::vector<RailItem> plugins;
    for (const PluginRow& r : rows) {
        if (!hasFace(r)) { continue; }
        RailItem it;
        it.id = railIdOf(r.file);
        it.label = r.name.empty() ? r.file : r.name;
        it.kind = faceKindOf(r);
        it.file = r.file;
        it.running = slintkit::simpleKey(r) == slintkit::SimpleKey::Stop;
        plugins.push_back(std::move(it));
    }
    std::stable_sort(plugins.begin(), plugins.end(), [](const RailItem& a, const RailItem& b) {
        std::string x = a.label, y = b.label;
        std::transform(x.begin(), x.end(), x.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        std::transform(y.begin(), y.end(), y.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return x < y;
    });
    for (RailItem& p : plugins) { out.push_back(std::move(p)); }
    return out;
}

std::string railChoiceAfter(const std::vector<RailItem>& rail, const std::string& chosen) {
    for (const RailItem& it : rail) { if (it.id == chosen) { return chosen; } }
    return kRadioId;
}

bool faceNeedsPlace(FaceKind k, Section s) {
    if (k == FaceKind::Aircraft) { return true; }
    return k == FaceKind::Generic && s == Section::Map;
}

// ---- the Radio face ----
FrequencyText frequencyText(double hz) {
    FrequencyText out;
    if (!std::isfinite(hz) || hz <= 0.0) { return out; }
    char buf[64];
    if (hz < 1e6) {
        std::snprintf(buf, sizeof buf, "%.1f", hz / 1e3);
        out.unit = "kHz";
    } else {
        std::snprintf(buf, sizeof buf, "%.3f", hz / 1e6);
        out.unit = "MHz";
    }
    std::string v = buf;
    // trim trailing zeros but keep one decimal ("98.400" -> "98.4"); a whole number keeps none only when it is a thousand or more of a unit
    while (v.size() > 2 && v.back() == '0' && v[v.size() - 2] != '.') { v.pop_back(); }
    out.value = v;
    return out;
}

int signalBars(double sMeter01, bool playing) {
    if (!playing || !std::isfinite(sMeter01)) { return 0; }
    return static_cast<int>(std::lround(std::clamp(sMeter01, 0.0, 1.0) * kSignalBars));
}

int volumeStepsOf(double volume01) {
    if (!std::isfinite(volume01)) { return 0; }
    return static_cast<int>(std::lround(std::clamp(volume01, 0.0, 1.0) * kVolumeSteps));
}

double volumeAfter(double volume01, int stepDelta) {
    const int now = volumeStepsOf(volume01);
    const int next = std::clamp(now + stepDelta, 0, kVolumeSteps);
    return static_cast<double>(next) / kVolumeSteps;
}

void StationList::addFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz) {
    if (binsDb == nullptr || n < 16 || !(spanHz > 0.0)) { return; }
    const double lo = std::max(band_.loHz, centreHz - spanHz / 2.0);
    const double hi = std::min(band_.hiHz, centreHz + spanHz / 2.0);
    for (double f = std::ceil(lo / kGridHz) * kGridHz; f <= hi + 1.0; f += kGridHz) {
        // one channel at a time through the look's own judge: a band of one grid point
        cc::firstsound::Station one;
        cc::firstsound::Band single;
        single.loHz = f - 1000.0;
        single.hiHz = f + 1000.0;
        cc::firstsound::scoreFrame(binsDb, n, centreHz, spanHz, single, one);
        if (!one.found) { continue; }
        Station& s = seen_[static_cast<std::int64_t>(std::llround(f))];
        s.hz = f;
        s.snrDb = std::max(s.snrDb, one.snrDb);
        ++s.hits;
    }
}

std::vector<Station> StationList::listedAll() const {
    std::vector<Station> all;
    for (const auto& kv : seen_) {
        if (kv.second.hits < kMinHits) { continue; }
        // a station's skirt is not another station: of two found channels side by side only the stronger is listed (the lower one when they are level)
        bool skirt = false;
        for (const std::int64_t off : {-static_cast<std::int64_t>(kGridHz), static_cast<std::int64_t>(kGridHz)}) {
            const auto nb = seen_.find(kv.first + off);
            if (nb == seen_.end() || nb->second.hits < kMinHits) { continue; }
            if (nb->second.snrDb > kv.second.snrDb || (nb->second.snrDb == kv.second.snrDb && off < 0)) { skirt = true; }
        }
        if (!skirt) { all.push_back(kv.second); }
    }
    std::sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.hz < b.hz; });
    return all;
}

std::vector<Station> StationList::listed() const {
    std::vector<Station> all = listedAll();
    if (all.size() > kMaxListed) {
        std::stable_sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.snrDb > b.snrDb; });
        all.resize(kMaxListed);
        std::sort(all.begin(), all.end(), [](const Station& a, const Station& b) { return a.hz < b.hz; });
    }
    return all;
}

std::size_t StationList::count() const {
    return listedAll().size();
}

std::string stationLabel(double hz) { return frequencyText(hz).value; }

double neighbourStation(const std::vector<Station>& listed, const cc::firstsound::Band& band, double hz, int dir) {
    if (dir == 0) { return hz; }
    if (!listed.empty()) {
        if (dir > 0) {
            for (const Station& s : listed) { if (s.hz > hz + kStationNearHz) { return s.hz; } }
            return listed.front().hz;
        }
        for (auto it = listed.rbegin(); it != listed.rend(); ++it) { if (it->hz < hz - kStationNearHz) { return it->hz; } }
        return listed.back().hz;
    }
    const double lo = std::ceil(band.loHz / kGridHz) * kGridHz;
    const double hi = std::floor(band.hiHz / kGridHz) * kGridHz;
    const double step = dir > 0 ? kGridHz : -kGridHz;
    // from the nearest grid channel, whatever the dial was on
    const double here = std::round(hz / kGridHz) * kGridHz;
    double next = here + step;
    if (hz > here + 1.0 && dir > 0) { next = here + kGridHz; }
    if (hz < here - 1.0 && dir < 0) { next = here - kGridHz; }
    if (hz > hi || hz < lo) { return dir > 0 ? lo : hi; }   // off the band: next goes to its low end, previous to its high end
    if (next > hi) { next = lo; }
    if (next < lo) { next = hi; }
    return next;
}

int stationOn(const std::vector<Station>& listed, double tunedHz) {
    int best = -1;
    double bestD = kStationNearHz + 1.0;
    for (std::size_t i = 0; i < listed.size(); ++i) {
        const double d = std::fabs(listed[i].hz - tunedHz);
        if (d <= kStationNearHz && d < bestD) { best = static_cast<int>(i); bestD = d; }
    }
    return best;
}

// ---- the Aircraft face ----
double rangeKm(double lat1, double lon1, double lat2, double lon2) {
    const double p1 = lat1 * kDeg, p2 = lat2 * kDeg;
    const double dp = (lat2 - lat1) * kDeg, dl = (lon2 - lon1) * kDeg;
    double a = std::sin(dp * 0.5) * std::sin(dp * 0.5) + std::cos(p1) * std::cos(p2) * std::sin(dl * 0.5) * std::sin(dl * 0.5);
    a = std::clamp(a, 0.0, 1.0);
    return 2.0 * kEarthKm * std::atan2(std::sqrt(a), std::sqrt(1.0 - a));
}

double bearingDeg(double lat1, double lon1, double lat2, double lon2) {
    if (lat1 == lat2 && lon1 == lon2) { return std::numeric_limits<double>::quiet_NaN(); }
    const double p1 = lat1 * kDeg, p2 = lat2 * kDeg, dl = (lon2 - lon1) * kDeg;
    const double y = std::sin(dl) * std::cos(p2);
    const double x = std::cos(p1) * std::sin(p2) - std::sin(p1) * std::cos(p2) * std::cos(dl);
    double b = std::atan2(y, x) / kDeg;
    if (b < 0.0) { b += 360.0; }
    return b >= 360.0 ? b - 360.0 : b;
}

std::string compassWord(double courseDeg) {
    if (!std::isfinite(courseDeg)) { return {}; }
    double d = std::fmod(courseDeg, 360.0);
    if (d < 0.0) { d += 360.0; }
    const int octant = static_cast<int>(std::floor((d + 22.5) / 45.0)) % 8;
    switch (octant) {
        case 0: return cascade::i18n::tr("north");
        case 1: return cascade::i18n::tr("north-east");
        case 2: return cascade::i18n::tr("east");
        case 3: return cascade::i18n::tr("south-east");
        case 4: return cascade::i18n::tr("south");
        case 5: return cascade::i18n::tr("south-west");
        case 6: return cascade::i18n::tr("west");
        default: return cascade::i18n::tr("north-west");
    }
}

AircraftRow aircraftRowOf(const AircraftIn& in, const Home& home, cc::access::UnitSystem units) {
    using namespace cc::access;
    AircraftRow r;
    r.id = in.id;
    r.flight = !in.label.empty() ? in.label : in.id;
    r.type = in.typeName;
    r.placed = in.hasPosition;
    r.height = text(quantify(units, ObjectKind::Aircraft, Quantity::Altitude, in.altM));
    r.speed = text(quantify(units, ObjectKind::Aircraft, Quantity::Speed, in.speedMps));
    r.direction = compassWord(in.courseDeg);
    if (in.hasPosition && home.known) {
        r.distanceKm = rangeKm(home.latDeg, home.lonDeg, in.latDeg, in.lonDeg);
        r.distance = text(quantify(units, ObjectKind::Aircraft, Quantity::Distance, r.distanceKm * 1000.0));
    }
    return r;
}

std::vector<AircraftRow> aircraftListOf(const std::vector<AircraftIn>& in, const Home& home, cc::access::UnitSystem units) {
    std::vector<AircraftRow> rows;
    rows.reserve(in.size());
    for (const AircraftIn& a : in) { rows.push_back(aircraftRowOf(a, home, units)); }
    std::stable_sort(rows.begin(), rows.end(), [](const AircraftRow& a, const AircraftRow& b) {
        const bool ad = a.distanceKm >= 0.0, bd = b.distanceKm >= 0.0;
        if (ad != bd) { return ad; }
        if (ad) { return a.distanceKm < b.distanceKm; }
        return a.flight < b.flight;
    });
    return rows;
}

std::string aircraftCountText(std::size_t placed) {
    if (placed == 0) { return cascade::i18n::tr("No aircraft heard so far"); }
    if (placed == 1) { return cascade::i18n::tr("1 aircraft near you"); }
    return cc::formatText(cascade::i18n::tr("%zu aircraft near you"), placed);
}

std::string farthestText(const std::vector<AircraftRow>& rows, cc::access::UnitSystem units) {
    using namespace cc::access;
    double far = -1.0;
    for (const AircraftRow& r : rows) { far = std::max(far, r.distanceKm); }
    if (far < 0.0) { return {}; }
    const std::string d = text(quantify(units, ObjectKind::Aircraft, Quantity::Distance, far * 1000.0));
    return cc::formatText(cascade::i18n::tr("Farthest heard: %s"), d.c_str());
}

std::vector<Act> actsForPlay(bool runningNow) { return {Act{ActKind::Run, runningNow ? 0.0 : 1.0}}; }

std::vector<Act> actsForStation(const RadioIn& radio, const cc::firstsound::Band& band, double hz) {
    std::vector<Act> out;
    if (!(hz > 0.0) || !std::isfinite(hz)) { return out; }
    if (hz >= band.loHz && hz <= band.hiHz && radio.demod != kDemodWfm) { out.push_back({ActKind::SetMode, static_cast<double>(kDemodWfm)}); }
    const bool seen = radio.spanHz > 0.0 && std::fabs(hz - radio.centreHz) <= 0.4 * radio.spanHz;
    if (!seen) { out.push_back({ActKind::SetCentre, hz}); }
    out.push_back({ActKind::Tune, hz});
    return out;
}

std::vector<Act> actsForVolume(const RadioIn& radio, int stepDelta) {
    const double next = volumeAfter(radio.volume, stepDelta);
    if (volumeStepsOf(next) == volumeStepsOf(radio.volume)) { return {}; }
    return {Act{ActKind::Volume, next}};
}

}  // namespace foxsdr::simpleview
