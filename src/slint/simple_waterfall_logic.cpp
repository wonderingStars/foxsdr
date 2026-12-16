// simple_waterfall_logic.cpp - see simple_waterfall_logic.hpp. THE SIMPLE VIEW'S WATERFALL, its rules (0.99.122, lane WF1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_waterfall_logic.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::swf {

namespace cc = cascade::core;

namespace {

constexpr double kFmStepHz = 100000.0;
constexpr double kFmWidestHz = 4.0e6;        // wider than this a station is too narrow to click
constexpr double kOtherWidthHz = 2.0e6;      // the picture outside both broadcast bands
constexpr double kPictureShare = 0.8;        // of the capture: room to move the radio's centre under the picture
constexpr double kInnerShare = 0.04;         // the tuned channel this near an edge of the picture moves the picture
constexpr double kReachNeededHz = 100000.0;  // this much of the AM band must be tunable
constexpr double kDirectLoHz = 100000.0, kDirectHiHz = 14.4e6;   // the RTL-SDR's direct-sampling range (source/rtlsdr_source.hpp kDirectLoHz, kDirectHiHz)
constexpr double kSameHz = 1000.0;           // two tunes closer than this are the same channel
constexpr double kAskedForS = 0.6;           // how long what was asked for stands before the radio's own word is taken again
constexpr double kCentreMovesByS = 2.0;      // a tuner has moved its centre by now (the engine paces tunes; a slow radio takes longer than kAskedForS)
constexpr double kRememberAfterS = 2.0;      // a channel listened to this long is the band's last frequency
constexpr double kSeekWaitS = 1.5;           // a band key with nothing to go by: how long the band is listened to before the strongest is taken
constexpr double kSeekGivesUpS = 6.0;
constexpr double kEdgeEveryS = 0.2;          // a drag held at an edge moves the picture this often
constexpr double kEdgeShare = 0.06;

double centreGuard(BandKind b) { return b == BandKind::Am ? 20000.0 : b == BandKind::Fm ? 100000.0 : 10000.0; }

}  // namespace

Region regionFor(std::string_view iso) {
    Region r;
    r.fm = cc::firstsound::fmBandFor(iso);
    // ITU region 2 (the Americas and their islands, Greenland included) spaces medium wave 10 kHz apart up to 1700 kHz; regions 1 and 3 use 9 kHz up to 1602 kHz.
    static constexpr const char* kRegion2[] = {"AG", "AI", "AR", "AW", "BB", "BL", "BM", "BO", "BQ", "BR", "BS", "BZ", "CA", "CL", "CO", "CR", "CU", "CW", "DM", "DO", "EC", "FK", "GD",
                                               "GF", "GL", "GP", "GT", "GY", "HN", "HT", "JM", "KN", "KY", "LC", "MF", "MQ", "MS", "MX", "NI", "PA", "PE", "PM", "PR", "PY", "SR", "SV",
                                               "SX", "TC", "TT", "US", "UY", "VC", "VE", "VG", "VI"};
    for (const char* c : kRegion2) {
        if (iso == c) {
            r.amStepHz = 10000.0;
            r.amLoHz = 530000.0;
            r.amHiHz = 1700000.0;
            break;
        }
    }
    return r;
}

BandKind bandAt(double hz, const Region& r) {
    if (hz >= r.fm.loHz - kFmStepHz / 2 && hz <= r.fm.hiHz + kFmStepHz / 2) { return BandKind::Fm; }
    if (hz >= r.amLoHz - r.amStepHz / 2 && hz <= r.amHiHz + r.amStepHz / 2) { return BandKind::Am; }
    return BandKind::None;
}

double channelStep(BandKind b, const Region& r) { return b == BandKind::Fm ? kFmStepHz : b == BandKind::Am ? r.amStepHz : 25000.0; }

double snapChannel(double hz, BandKind b, const Region& r) {
    if (b == BandKind::Fm) { return std::clamp(std::round(hz / kFmStepHz) * kFmStepHz, r.fm.loHz, r.fm.hiHz); }
    if (b == BandKind::Am) { return std::clamp(r.amLoHz + std::round((hz - r.amLoHz) / r.amStepHz) * r.amStepHz, r.amLoHz, r.amHiHz); }
    return std::round(hz / 5000.0) * 5000.0;
}

double stepChannel(double hz, int steps, BandKind b, const Region& r) {
    if (steps == 0) { return hz; }
    return snapChannel(snapChannel(hz, b, r) + static_cast<double>(steps) * channelStep(b, r), b, r);
}

// ---------------------------------------------------------------------------------------------------------------------------------

Reach reachOf(const ReachIn& in) {
    Reach out;
    bool has = in.hasRange;
    double lo = in.rangeLoHz, hi = in.rangeHiHz;
    const bool antenna = in.directChoice >= 0;
    const bool forced = in.directChoice == 2 || in.directChoice == 3;
    if (forced) {
        // The two forced branches reach 100 kHz by the direct-sampling input. AUTOMATIC does not: the driver refuses any tune below the range it publishes before its
        // own "below 24 MHz, sample directly" rule is reached (source/rtlsdr_source.cpp setCenterFrequencyHz; seen on a real radio), so only the published range counts.
        lo = std::min(has ? lo : kDirectLoHz, kDirectLoHz);
        hi = std::max(has ? hi : kDirectHiHz, kDirectHiHz);
        has = true;
    }
    double airLo = 0.0, airHi = 0.0;
    if (cc::airRangeHz(in.converter, has, lo, hi, airLo, airHi)) {
        out.known = has || cc::converterActive(in.converter);
        out.loHz = airLo;
        out.hiHz = airHi;
    }
    if (antenna && !cc::converterActive(in.converter)) {
        out.directSampling = forced;
    }
    return out;
}

bool amReachable(const Reach& reach, const Region& r) {
    if (!reach.known) { return true; }
    const double lo = std::max(reach.loHz, r.amLoHz), hi = std::min(reach.hiHz, r.amHiHz);
    return hi - lo >= kReachNeededHz;
}

std::string amRefusal(const Reach& reach, const Region& r) {
    if (amReachable(reach, r)) { return {}; }
    // One plain sentence (MAIN, 16 Dec 2026): the frequencies and the driver's words mean nothing to the person this view is for, and there is no step here that is certain to work.
    return cascade::i18n::tr("This radio cannot receive AM.");
}

// ---------------------------------------------------------------------------------------------------------------------------------

Window bandLimits(BandKind b, const Region& r, const Reach& reach) {
    if (b == BandKind::None) { return {}; }
    const double lo = b == BandKind::Fm ? r.fm.loHz : r.amLoHz, hi = b == BandKind::Fm ? r.fm.hiHz : r.amHiHz;
    const double margin = channelStep(b, r);
    const Window w{lo - margin, hi + margin};
    if (reach.known) {
        const Window cut{std::max(w.loHz, reach.loHz), std::min(w.hiHz, reach.hiHz)};
        if (cut.widthHz() >= kReachNeededHz) { return cut; }
    }
    return w;
}

double windowWidth(BandKind b, double sampleRateHz, const Window& limits) {
    if (!(sampleRateHz > 0.0)) { return 0.0; }
    double w = kPictureShare * sampleRateHz;
    if (b == BandKind::Fm) { w = std::min(w, kFmWidestHz); }
    if (b == BandKind::None) { w = std::min(w, kOtherWidthHz); }
    if (limits.valid()) { w = std::min(w, limits.widthHz()); }
    return w;
}

Window windowAround(double centreHz, double widthHz, const Window& limits) {
    if (!(widthHz > 0.0)) { return {}; }
    if (limits.valid() && widthHz >= limits.widthHz()) { return limits; }
    double lo = centreHz - widthHz / 2.0;
    if (limits.valid()) { lo = std::clamp(lo, limits.loHz, limits.hiHz - widthHz); }
    return {lo, lo + widthHz};
}

Window followTuned(const Window& w, double hz, const Window& limits) {
    if (!w.valid()) { return w; }
    const double width = w.widthHz(), margin = kInnerShare * width;
    if (hz >= w.loHz + margin && hz <= w.hiHz - margin) { return w; }
    // far outside (a jump): in the middle; near an edge (a step, a drag): moved along so that there is more band ahead
    const bool jump = hz < w.loHz - width / 2.0 || hz > w.hiHz + width / 2.0;
    const double lo = jump ? hz - width / 2.0 : hz > w.hiHz - margin ? hz - 0.85 * width : hz - 0.15 * width;
    return windowAround(lo + width / 2.0, width, limits);
}

double chooseCentre(double tunedHz, double centreHz, double sampleRateHz, const Window& w, BandKind b, const Region& r, const ReachIn& radio) {
    if (!(sampleRateHz > 0.0)) { return centreHz; }
    const double guard = std::min(centreGuard(b), 0.1 * sampleRateHz), most = 0.4 * sampleRateHz, half = sampleRateHz / 2.0;
    const double slack = 0.03 * sampleRateHz;   // the outermost columns may fall just outside the capture
    double rangeLo = radio.rangeLoHz;
    const double rangeHi = radio.rangeHiHz;
    if (radio.directChoice == 2 || radio.directChoice == 3) { rangeLo = std::min(rangeLo, kDirectLoHz); }
    // the limits are the radio's own; the dial is on the air
    const auto inRange = [&](double c) {
        if (!radio.hasRange) { return true; }
        const double at = cc::radioFromAir(radio.converter, c);
        return at >= rangeLo - 1.0 && at <= rangeHi + 1.0;
    };
    const auto serves = [&](double c) {
        const double off = std::fabs(tunedHz - c);
        if (off > most || off < guard || !inRange(c)) { return false; }
        if (w.valid() && w.widthHz() <= sampleRateHz && (w.loHz < c - half - slack || w.hiHz > c + half + slack)) { return false; }
        return true;
    };
    if (serves(centreHz)) { return centreHz; }
    const double middle = w.valid() ? (w.loHz + w.hiHz) / 2.0 : tunedHz;
    // between two channels, so the radio's centre spike is on none of them
    const double grid = b == BandKind::None ? 0.0 : channelStep(b, r);
    const auto between = [&](double c) { return grid > 0.0 ? std::floor(c / grid) * grid + grid / 2.0 : c; };
    double best = 0.0, bestAway = 1.0e18;
    for (const double c : {between(middle), middle, between(tunedHz - 1.5 * guard), between(tunedHz + 1.5 * guard), tunedHz - 1.5 * guard, tunedHz + 1.5 * guard,
                           between(tunedHz - 0.3 * sampleRateHz), between(tunedHz + 0.3 * sampleRateHz)}) {
        if (!serves(c)) { continue; }
        const double away = std::fabs(c - middle);
        if (away < bestAway) { bestAway = away; best = c; }
    }
    if (bestAway < 1.0e18) { return best; }
    // nothing serves both: the tuned channel first
    double c = tunedHz - 1.5 * guard;
    if (!inRange(c)) { c = tunedHz + 1.5 * guard; }
    if (!inRange(c)) { c = tunedHz; }
    return c;
}

// ---------------------------------------------------------------------------------------------------------------------------------

std::string frequencyLabel(double hz, BandKind b) {
    char out[32];
    if (b == BandKind::Am || hz < 3.0e6) {
        std::snprintf(out, sizeof(out), "%.0f", hz / 1000.0);
        return out;
    }
    std::snprintf(out, sizeof(out), "%.3f", hz / 1.0e6);
    std::string s = out;
    while (s.size() > 2 && s.back() == '0' && s[s.size() - 2] != '.') { s.pop_back(); }
    return s;
}

std::vector<Mark> layoutMarks(std::vector<Known> known, const Window& w, double widthPx, double charPx, BandKind b) {
    std::vector<Mark> out;
    if (!w.valid() || !(widthPx > 0.0)) { return out; }
    // the ones that get words first: the person's own, then named ones, then the strongest
    std::stable_sort(known.begin(), known.end(), [](const Known& a, const Known& c) {
        if (a.bookmark != c.bookmark) { return a.bookmark; }
        if (a.name.empty() != c.name.empty()) { return !a.name.empty(); }
        return a.snrDb > c.snrDb;
    });
    std::vector<std::pair<double, double>> taken[2];   // (from, to) in pixels, per row
    for (const Known& k : known) {
        if (k.hz < w.loHz || k.hz > w.hiHz) { continue; }
        Mark m;
        m.pos = w.fracOf(k.hz);
        m.hz = k.hz;
        m.label = k.name.empty() ? frequencyLabel(k.hz, b) : k.name;
        const double width = static_cast<double>(cc::utf8Count(m.label.c_str())) * charPx + 8.0;
        const double from = std::clamp(m.pos * widthPx - width / 2.0, 0.0, std::max(0.0, widthPx - width)), to = from + width;
        for (int row = 0; row < 2 && m.row < 0; ++row) {
            const bool free = std::none_of(taken[row].begin(), taken[row].end(), [&](const std::pair<double, double>& t) { return from < t.second && to > t.first; });
            if (free) {
                m.row = row;
                taken[row].push_back({from, to});
            }
        }
        out.push_back(std::move(m));
    }
    std::sort(out.begin(), out.end(), [](const Mark& a, const Mark& c) { return a.hz < c.hz; });
    return out;
}

constexpr double kSpillDb = 12.0;
constexpr double kAmStandsDb = 6.0;            // above the neighbourhood's middle value
constexpr double kAmNeighbourhoodHz = 40000.0; // either side

void AmFinder::addFrame(const float* bins, std::size_t n, double centreHz, double spanHz, const Region& r) {
    if (bins == nullptr || n < 64 || !(spanHz > 0.0)) { return; }
    const double lo = centreHz - spanHz / 2.0, bin = spanHz / static_cast<double>(n);
    const auto indexOf = [&](double hz) { return static_cast<long long>(std::floor((hz - lo) / bin)); };
    const long long from = std::max<long long>(0, indexOf(r.amLoHz - kAmNeighbourhoodHz)), to = std::min<long long>(static_cast<long long>(n), indexOf(r.amHiHz + kAmNeighbourhoodHz) + 1);
    if (to - from < 32) { return; }
    const double heldLo = lo + static_cast<double>(from) * bin;
    if (frames_ > 0 && (to - from != heldBins_ || std::fabs(heldLo - heldLoHz_) > 1.0 || std::fabs(bin - heldBinHz_) > 0.01)) {   // the radio moved: start listening again
        held_.clear();
        frames_ = 0;
    }
    heldBins_ = to - from;
    heldLoHz_ = heldLo;
    heldBinHz_ = bin;
    heldCentreHz_ = centreHz;
    held_.insert(held_.end(), bins + from, bins + to);
    if (++frames_ < kFrames) { return; }
    judge(r);
    held_.clear();
    frames_ = 0;
}

void AmFinder::judge(const Region& r) {
    const std::size_t w = static_cast<std::size_t>(heldBins_);
    std::vector<float> middle(w), column(static_cast<std::size_t>(frames_));
    for (std::size_t i = 0; i < w; ++i) {
        for (int f = 0; f < frames_; ++f) { column[static_cast<std::size_t>(f)] = held_[static_cast<std::size_t>(f) * w + i]; }
        std::nth_element(column.begin(), column.begin() + frames_ / 2, column.end());
        middle[i] = column[static_cast<std::size_t>(frames_ / 2)];
    }
    const auto indexOf = [&](double hz) { return static_cast<long long>(std::floor((hz - heldLoHz_) / heldBinHz_)); };
    const auto span = [&](double fromHz, double toHz) {
        const long long a = std::max<long long>(0, indexOf(fromHz)), z = std::min<long long>(static_cast<long long>(w) - 1, indexOf(toHz));
        return std::make_pair(a, z);
    };
    const auto peakAt = [&](double hz) {
        if (std::fabs(hz - heldCentreHz_) < 3000.0) { return -1000.0; }   // the radio's own centre spike is not a station
        const auto [a, z] = span(hz - 1500.0, hz + 1500.0);
        double peak = -1000.0;
        for (long long i = a; i <= z; ++i) { peak = std::max(peak, static_cast<double>(middle[static_cast<std::size_t>(i)])); }
        return peak;
    };
    std::vector<float> near;
    for (double hz = r.amLoHz; hz <= r.amHiHz + 1.0; hz += r.amStepHz) {
        const double peak = peakAt(hz);
        const auto [a, z] = span(hz - kAmNeighbourhoodHz, hz + kAmNeighbourhoodHz);
        if (z - a < 8 || peak <= -999.0) { continue; }
        near.assign(middle.begin() + static_cast<std::ptrdiff_t>(a), middle.begin() + static_cast<std::ptrdiff_t>(z) + 1);
        std::nth_element(near.begin(), near.begin() + static_cast<std::ptrdiff_t>(near.size() / 2), near.end());
        const double stands = peak - static_cast<double>(near[near.size() / 2]);
        if (stands < kAmStandsDb) { continue; }
        // what a much stronger signal next door spills into this channel is that station again, not one of its own
        if (std::max(peakAt(hz - r.amStepHz), peakAt(hz + r.amStepHz)) > peak + kSpillDb) { continue; }
        double& best = seen_[static_cast<std::int64_t>(std::llround(hz))];
        best = std::max(best, stands);
    }
}

std::vector<Known> AmFinder::listed() const {
    std::vector<Known> out;
    for (const auto& [hz, stands] : seen_) { out.push_back(Known{static_cast<double>(hz), stands, "", false}); }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------------------

void windowRow(const float* bins, std::size_t n, double centreHz, double spanHz, const Window& w, std::size_t cols, std::vector<float>& out) {
    out.assign(cols, kNoData);
    if (bins == nullptr || n == 0 || !(spanHz > 0.0) || !w.valid() || cols == 0) { return; }
    const double lo = centreHz - spanHz / 2.0, bin = spanHz / static_cast<double>(n), col = w.widthHz() / static_cast<double>(cols);
    // the radio's own centre spike: the few bins at the middle are replaced by their neighbours' mean
    const long long mid = static_cast<long long>(n / 2), reach = 2;
    const long long left = mid - reach - 1, right = mid + reach + 1;
    const bool bridge = left >= 0 && right < static_cast<long long>(n);
    const float across = bridge ? (bins[left] + bins[right]) / 2.0f : 0.0f;
    for (std::size_t x = 0; x < cols; ++x) {
        const double from = w.loHz + static_cast<double>(x) * col, to = from + col;
        long long a = static_cast<long long>(std::floor((from - lo) / bin + 1e-6)), z = static_cast<long long>(std::ceil((to - lo) / bin - 1e-6)) - 1;
        if (z < a) { z = a; }
        if (z < 0 || a >= static_cast<long long>(n)) { continue; }
        a = std::max<long long>(a, 0);
        z = std::min<long long>(z, static_cast<long long>(n) - 1);
        float peak = kNoData;
        for (long long i = a; i <= z; ++i) { peak = std::max(peak, bridge && std::llabs(i - mid) <= reach ? std::min(bins[i], across) : bins[i]); }
        out[x] = peak;
    }
}

void Levels::feed(const std::vector<float>& row) {
    std::vector<float> in;
    in.reserve(row.size());
    for (const float v : row) {
        if (v > kNoData + 1.0f && std::isfinite(v)) { in.push_back(v); }
    }
    if (in.size() < 8) { return; }
    const auto at = [&](double share) {
        const std::size_t i = static_cast<std::size_t>(share * static_cast<double>(in.size() - 1));
        std::nth_element(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(i), in.end());
        return static_cast<double>(in[i]);
    };
    const double noise = at(0.30), top = at(0.98);
    const double wantFloor = noise - 2.0, wantCeil = std::clamp(top + 3.0, wantFloor + 30.0, wantFloor + 55.0);
    if (!have) {
        floorDb = wantFloor;
        ceilDb = wantCeil;
        have = true;
        return;
    }
    floorDb += 0.12 * (wantFloor - floorDb);
    ceilDb += 0.12 * (wantCeil - ceilDb);
}

int shiftColumns(const Window& before, const Window& after, int cols) {
    if (!before.valid() || !after.valid() || std::fabs(before.widthHz() - after.widthHz()) > 1.0) { return cols; }
    const double d = (after.loHz - before.loHz) / after.widthHz() * static_cast<double>(cols);
    return static_cast<int>(std::clamp(std::round(d), -static_cast<double>(cols), static_cast<double>(cols)));
}

void shiftPicture(Pixel* px, int width, int height, int columns, Pixel fill) {
    if (px == nullptr || width <= 0 || height <= 0 || columns == 0) { return; }
    for (int y = 0; y < height; ++y) {
        Pixel* row = px + static_cast<std::ptrdiff_t>(y) * width;
        if (columns >= width || -columns >= width) {
            std::fill(row, row + width, fill);
        } else if (columns > 0) {
            std::memmove(row, row + columns, sizeof(Pixel) * static_cast<std::size_t>(width - columns));
            std::fill(row + width - columns, row + width, fill);
        } else {
            std::memmove(row - columns, row, sizeof(Pixel) * static_cast<std::size_t>(width + columns));
            std::fill(row, row - columns, fill);
        }
    }
}

std::vector<Tick> frequencyMarks(const Window& w, BandKind b, double widthPx) {
    std::vector<Tick> out;
    if (!w.valid()) { return out; }
    double minor = 100000.0, major = 1.0e6;
    const bool khz = b == BandKind::Am || w.hiHz < 3.0e6;
    if (khz) {
        minor = 0.0;
        major = w.widthHz() > 0.4e6 ? 100000.0 : 50000.0;
    } else if (b == BandKind::None) {
        major = w.widthHz() > 1.2e6 ? 500000.0 : w.widthHz() > 0.4e6 ? 100000.0 : 50000.0;
        minor = 0.0;
    } else if (w.widthHz() < 1.0e6) {
        major = 200000.0;   // a narrow radio's picture still has two marks to read it by
    }
    const double step = minor > 0.0 ? minor : major;
    for (double i = std::ceil(w.loHz / step - 1e-9); i * step <= w.hiHz + 1.0; i += 1.0) {
        const double hz = i * step;
        Tick t;
        t.pos = w.fracOf(hz);
        t.major = std::fabs(hz / major - std::round(hz / major)) < 1e-6;
        if (t.major) {
            if (khz) {
                t.label = frequencyLabel(hz, BandKind::Am) + " kHz";
            } else {
                std::string mhz = frequencyLabel(hz, b == BandKind::None ? BandKind::None : BandKind::Fm);
                if (mhz.size() > 2 && mhz.compare(mhz.size() - 2, 2, ".0") == 0) { mhz.erase(mhz.size() - 2); }
                t.label = mhz + " MHz";
            }
        }
        out.push_back(std::move(t));
    }
    // The words stay inside the picture and apart. Where they are too long for the space between two marks, the unit is said once, on the first; a word that would still not fit is left out.
    const auto wide = [](const std::string& s) { return static_cast<double>(s.size()) * 7.0; };
    double longest = 0.0;
    for (const Tick& t : out) { longest = std::max(longest, wide(t.label)); }
    const bool bare = w.widthHz() > 0.0 && major / w.widthHz() * widthPx < longest + 6.0;
    double from = 0.0;
    bool unitSaid = false;
    for (Tick& t : out) {
        if (t.label.empty()) { continue; }
        if (bare && unitSaid) { t.label.erase(t.label.find(' ')); }
        const double half = wide(t.label) / 2.0, at = t.pos * widthPx;
        if (at - half < from || at + half > widthPx) {
            t.label.clear();
            continue;
        }
        from = at + half + 3.0;
        unitSaid = true;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// the page
// ---------------------------------------------------------------------------------------------------------------------------------

std::string Controller::memory() const {
    std::string out;
    if (lastFm_ > 0.0) { out = "f=" + std::to_string(static_cast<long long>(std::llround(lastFm_))); }
    if (lastAm_ > 0.0) { out += (out.empty() ? "" : ",") + std::string("a=") + std::to_string(static_cast<long long>(std::llround(lastAm_))); }
    return out;
}

void Controller::loadMemory(const std::string& text) {
    std::size_t i = 0;
    while (i < text.size()) {
        std::size_t end = text.find(',', i);
        if (end == std::string::npos) { end = text.size(); }
        const std::string part = text.substr(i, end - i);
        i = end + 1;
        if (part.size() < 3 || part[1] != '=') { continue; }
        const double hz = std::strtod(part.c_str() + 2, nullptr);
        if (part[0] == 'f' && bandAt(hz, region_) == BandKind::Fm) { lastFm_ = hz; }
        if (part[0] == 'a' && bandAt(hz, region_) == BandKind::Am) { lastAm_ = hz; }
    }
}

double Controller::askedTunedHz() const { return in_.nowS - askedAt_ < kAskedForS ? askedTuned_ : in_.tunedHz; }

std::vector<Known> Controller::knownNow(BandKind b) const {
    std::vector<Known> out;
    const auto merge = [&](const Known& k) {
        const double near = b == BandKind::Am ? region_.amStepHz / 2.0 : kFmStepHz / 2.0;
        for (Known& have : out) {
            if (std::fabs(have.hz - k.hz) < near) {
                if (k.bookmark) {
                    have = Known{k.hz, have.snrDb, k.name, true};
                } else if (have.name.empty()) {
                    have.name = k.name;
                }
                return;
            }
        }
        out.push_back(k);
    };
    if (b == BandKind::Fm && in_.realStations) {
        for (Known k : in_.fmStations) {
            const auto it = names_.find(std::llround(k.hz / kFmStepHz));
            if (it != names_.end()) { k.name = it->second; }
            if (bandAt(k.hz, region_) == b) { merge(k); }
        }
        // a station that has been heard and named is a station, found by the look or not
        for (const auto& [channel, name] : names_) {
            const double hz = static_cast<double>(channel) * kFmStepHz;
            if (bandAt(hz, region_) == b) { merge(Known{hz, 0.0, name, false}); }
        }
    } else if (b == BandKind::Am) {
        for (const Known& k : am_.listed()) { merge(k); }
    }
    for (const Known& k : in_.bookmarks) {
        if (b == BandKind::None || bandAt(k.hz, region_) == b) { merge(k); }
    }
    return out;
}

void Controller::placeWindow(bool force) {
    const double tuned = askedTunedHz();
    const BandKind b = bandAt(tuned, region_);
    const Window limits = bandLimits(b, region_, reachOf(in_.reach));
    const double width = windowWidth(b, in_.sampleRateHz, limits);
    if (!(width > 0.0)) { return; }   // no rate yet: the picture stays as it is
    const bool same = !force && view_.window.valid() && b == view_.band && std::fabs(view_.window.widthHz() - width) < 1.0;
    view_.band = b;
    if (same) {
        // nothing moves under a pointer that has just chosen a channel: the picture follows a tune from anywhere else
        const bool chosenHere = std::fabs(tuned - holdHz_) < kSameHz && tuned >= view_.window.loHz && tuned <= view_.window.hiHz;
        if (!dragging_ && !chosenHere) { view_.window = followTuned(view_.window, tuned, limits); }
        return;
    }
    // A new picture: around what the radio captures (so that looking at the page retunes nothing), else around the tuned channel.
    const double centre = in_.nowS - askedAt_ < kAskedForS ? askedCentre_ : in_.centreHz;
    Window w = windowAround(centre, width, limits);
    const double margin = 0.1 * w.widthHz();
    if (tuned < w.loHz + margin || tuned > w.hiHz - margin) { w = windowAround(tuned, width, limits); }
    view_.window = w;
}

std::vector<Act> Controller::tuneTo(double hz, BandKind b) {
    std::vector<Act> out;
    const bool asked = in_.nowS - askedAt_ < kAskedForS;
    const double centre = asked ? askedCentre_ : in_.centreHz;
    const unsigned demod = asked ? askedDemod_ : in_.demod;
    if (b == BandKind::Fm && demod != kDemodWfm) {
        out.push_back({ActKind::SetMode, static_cast<double>(kDemodWfm)});
        out.push_back({ActKind::SetBandwidth, kFmFilterHz});
    } else if (b == BandKind::Am && demod != kDemodAm) {
        out.push_back({ActKind::SetMode, static_cast<double>(kDemodAm)});
        out.push_back({ActKind::SetBandwidth, region_.amStepHz});
    }
    if (out.empty() && std::fabs(hz - askedTunedHz()) < kSameHz) { return out; }
    const double next = centreFixed_ ? centre : chooseCentre(hz, centre, in_.sampleRateHz, view_.window, b, region_, in_.reach);
    if (std::fabs(next - centre) > 1.0) {
        if (!checkCentre_) { offsetBefore_ = in_.tunedHz - in_.centreHz; }
        out.push_back({ActKind::SetCentre, next});
        centreBefore_ = in_.centreHz;
        checkCentre_ = true;
    }
    out.push_back({ActKind::SetOffset, hz - next});
    askedTuned_ = hz;
    askedCentre_ = next;
    askedDemod_ = b == BandKind::Fm ? kDemodWfm : b == BandKind::Am ? kDemodAm : demod;
    askedAt_ = in_.nowS;
    lastSeenTuned_ = hz;
    amRefused_ = false;
    return out;
}

void Controller::rebuild(double widthPx) {
    const double tuned = askedTunedHz();
    const Reach reach = reachOf(in_.reach);
    const unsigned demod = in_.nowS - askedAt_ < kAskedForS ? askedDemod_ : in_.demod;
    view_.amOk = amReachable(reach, region_);
    view_.tunedHz = tuned;
    view_.stopped = !in_.running;
    const BandKind b = view_.band;
    view_.lit = b == BandKind::Fm && demod == kDemodWfm ? 1 : b == BandKind::Am && demod == kDemodAm ? 2 : 0;
    const Window& w = view_.window;
    const double at = w.valid() ? w.fracOf(tuned) : 0.5;
    view_.vfoShown = w.valid() && at >= 0.0 && at <= 1.0;
    view_.vfoPos = at;
    view_.canDown = std::fabs(pageTarget(-1) - tuned) >= kSameHz;
    view_.canUp = std::fabs(pageTarget(1) - tuned) >= kSameHz;
    const double filter = b == BandKind::Fm ? kFmFilterHz : b == BandKind::Am ? region_.amStepHz : in_.bandwidthHz;
    view_.vfoHalf = w.valid() ? filter / 2.0 / w.widthHz() : 0.0;
    view_.ticks = frequencyMarks(w, b, widthPx);
    view_.marks = layoutMarks(knownNow(b), w, widthPx, 7.5, b);
    char num[32];
    if (b == BandKind::Am) {
        std::snprintf(num, sizeof(num), "%.0f", tuned / 1000.0);
        view_.value = cc::formatText(cascade::i18n::tr("Tuned to %s kilohertz, AM"), num);
    } else {
        const std::string mhz = frequencyLabel(tuned, BandKind::Fm);
        view_.value = cc::formatText(b == BandKind::Fm ? cascade::i18n::tr("Tuned to %s megahertz, FM") : cascade::i18n::tr("Tuned to %s megahertz"), mhz.c_str());
    }
    view_.note.clear();
    if (amRefused_) {
        view_.note = amRefusal(reach, region_);
    } else if (b == BandKind::Am && reach.directSampling) {
        view_.note = cascade::i18n::tr("If you hear only hiss, this radio cannot receive AM.");
    }
}

std::vector<Act> Controller::tick(const Input& in, double widthPx) {
    const bool changedRadio = in.radio != in_.radio;
    const bool newReach = in.reach.hasRange != in_.reach.hasRange || in.reach.rangeLoHz != in_.reach.rangeLoHz || in.reach.directChoice != in_.reach.directChoice;
    const bool changedSource = in.source != in_.source || in.realStations != in_.realStations;
    const float* bins = in.bins;
    in_ = in;
    in_.bins = nullptr;
    // what was found on one source is not the next one's; and THE TEST SIGNAL IS NOT STATIONS: nothing found on it is marked, keyed or kept
    if (changedSource || !in.realStations) { am_.clear(); }
    if (changedSource) { names_.clear(); }
    if (!in.realStations) { in_.fmStations.clear(); }
    if (changedRadio) {
        view_ = View();
        am_.clear();
        askedAt_ = -1.0e9;
        dragging_ = false;
        seek_ = BandKind::None;
        amRefused_ = false;
        lastSeenTuned_ = 0.0;
        steadyHz_ = 0.0;
        holdHz_ = 0.0;
        centreFixed_ = false;
        checkCentre_ = false;
    }
    if (newReach) { amRefused_ = false; }
    widthPx_ = widthPx > 0.0 ? widthPx : widthPx_;
    // what the radio now says it is, once it has had time to take what was asked
    if (in.nowS - askedAt_ >= kAskedForS && std::fabs(in.tunedHz - lastSeenTuned_) > kSameHz) {
        lastSeenTuned_ = in.tunedHz;   // tuned from somewhere else: the Previous and Next keys, the Standard view, a plugin
        seek_ = BandKind::None;
        amRefused_ = false;
    }
    if (bins != nullptr && in.running && in.realStations) { am_.addFrame(bins, in.binCount, in.frameCentreHz, in.frameSpanHz, region_); }
    // the band's last frequency: what has been listened to for a while
    const BandKind heard = bandAt(in.tunedHz, region_);
    if (std::fabs(in.tunedHz - steadyHz_) > kSameHz) {
        steadyHz_ = in.tunedHz;
        steadySince_ = in.nowS;
    } else if (in.running && in.nowS - steadySince_ >= kRememberAfterS && seek_ == BandKind::None) {
        if (heard == BandKind::Fm && in.demod == kDemodWfm) { lastFm_ = in.tunedHz; }
        if (heard == BandKind::Am && in.demod == kDemodAm) { lastAm_ = in.tunedHz; }
    }
    // a station's own name, learnt once it has been listened to long enough to be this channel's and not the last one's
    if (!in.heardName.empty() && in.running && in.realStations && heard == BandKind::Fm && in.nowS - askedAt_ >= kAskedForS && in.nowS - steadySince_ >= 1.0) {
        names_[std::llround(in.tunedHz / kFmStepHz)] = in.heardName;
    }

    placeWindow(changedRadio);
    std::vector<Act> out;
    const auto add = [&](const std::vector<Act>& acts) { out.insert(out.end(), acts.begin(), acts.end()); };
    // a centre that was asked to move and did not: this radio's stays where it is, and the offset alone reaches the channel
    if (checkCentre_ && in.nowS - askedAt_ >= kCentreMovesByS) {
        checkCentre_ = false;
        if (in.running && std::fabs(in.centreHz - centreBefore_) < 1.0 && std::fabs(askedCentre_ - centreBefore_) > 1.0 && std::fabs(in.tunedHz - askedTuned_) > kSameHz) {
            // (within the span, the offset alone can reach the channel; beyond it the radio simply refused the tune, and the dial goes back to where it was)
            const bool reachable = std::fabs(askedTuned_ - in.centreHz) <= 0.5 * in.sampleRateHz;
            centreFixed_ = reachable;
            centreBefore_ = in.centreHz;
            out.push_back({ActKind::SetOffset, reachable ? askedTuned_ - in.centreHz : offsetBefore_});
            askedCentre_ = in.centreHz;
            askedAt_ = in.nowS;
        }
    } else if (centreFixed_ && std::fabs(in.centreHz - centreBefore_) > 1.0) {
        centreFixed_ = false;   // it has moved after all (a lock taken off, another source in the same slot)
    }
    // a drag held at an edge walks along the band
    if (dragging_ && view_.window.valid() && (dragFrac_ >= 1.0 - kEdgeShare || dragFrac_ <= kEdgeShare) && in.nowS - edgeAt_ >= kEdgeEveryS) {
        edgeAt_ = in.nowS;
        const BandKind b = view_.band;
        const Window limits = bandLimits(b, region_, reachOf(in_.reach));
        const double move = (b == BandKind::Am ? 5.0 * region_.amStepHz : 2.0 * kFmStepHz) * (dragFrac_ > 0.5 ? 1.0 : -1.0);
        view_.window = windowAround((view_.window.loHz + view_.window.hiHz) / 2.0 + move, view_.window.widthHz(), limits);
        holdHz_ = snapChannel(view_.window.hzAt(dragFrac_), b, region_);
        add(tuneTo(holdHz_, b));
    }
    // a band key with nothing to go by: the strongest found, once
    if (seek_ != BandKind::None && in.nowS >= seekUntil_ - (kSeekGivesUpS - kSeekWaitS)) {
        const std::vector<Known> found = seek_ == BandKind::Fm ? in_.fmStations : am_.listed();
        const Known* best = nullptr;
        for (const Known& k : found) {
            if (bandAt(k.hz, region_) == seek_ && (best == nullptr || k.snrDb > best->snrDb)) { best = &k; }
        }
        if (best != nullptr) {
            const BandKind b = seek_;
            seek_ = BandKind::None;
            add(tuneTo(best->hz, b));
        } else if (in.nowS >= seekUntil_) {
            seek_ = BandKind::None;
        }
    }
    // the radio's centre under the picture: a broadcast band's picture is not left half empty
    if (out.empty() && !centreFixed_ && !dragging_ && in.running && view_.band != BandKind::None && view_.window.valid() && in.nowS - askedAt_ >= kAskedForS && in.sampleRateHz > 0.0
        && view_.window.widthHz() <= in.sampleRateHz) {
        const double half = in.sampleRateHz / 2.0;
        const double blank = std::max(0.0, (in.centreHz - half) - view_.window.loHz) + std::max(0.0, view_.window.hiHz - (in.centreHz + half));
        if (blank > 0.1 * view_.window.widthHz()) {
            const double c = chooseCentre(in.tunedHz, in.centreHz, in.sampleRateHz, view_.window, view_.band, region_, in_.reach);
            if (std::fabs(c - in.centreHz) > 1.0) {
                out.push_back({ActKind::SetCentre, c});
                out.push_back({ActKind::SetOffset, in.tunedHz - c});
                askedTuned_ = in.tunedHz;
                askedCentre_ = c;
                askedDemod_ = in.demod;
                askedAt_ = in.nowS;
            }
        }
    }
    rebuild(widthPx_);
    return out;
}

void Controller::hidden() {
    dragging_ = false;
    seek_ = BandKind::None;
    amRefused_ = false;
}

double Controller::firstFrequency(BandKind b) const {
    const Window reachable = bandLimits(b, region_, reachOf(in_.reach));
    const auto fits = [&](double hz) { return bandAt(hz, region_) == b && hz >= reachable.loHz - 1.0 && hz <= reachable.hiHz + 1.0; };
    const double last = b == BandKind::Fm ? lastFm_ : lastAm_;
    if (fits(last)) { return last; }
    const std::vector<Known> found = b == BandKind::Fm ? in_.fmStations : am_.listed();
    const Known* best = nullptr;
    for (const Known& k : found) {
        if (fits(k.hz) && (best == nullptr || k.snrDb > best->snrDb)) { best = &k; }
    }
    if (best != nullptr) { return best->hz; }
    const double middle = b == BandKind::Fm ? (region_.fm.loHz < 80.0e6 ? 85.0e6 : 98.0e6) : region_.amStepHz == 10000.0 ? 1000000.0 : 909000.0;
    return snapChannel(std::clamp(middle, reachable.loHz, reachable.hiHz), b, region_);
}

std::vector<Act> Controller::chooseBand(BandKind b) {
    if (b == BandKind::None) { return {}; }
    if (b == BandKind::Am && !amReachable(reachOf(in_.reach), region_)) {
        amRefused_ = true;
        seek_ = BandKind::None;
        rebuild(widthPx_);
        return {};
    }
    amRefused_ = false;
    const double now = askedTunedHz();
    const unsigned demod = in_.nowS - askedAt_ < kAskedForS ? askedDemod_ : in_.demod;
    const bool already = bandAt(now, region_) == b;
    if (already && demod == (b == BandKind::Fm ? kDemodWfm : kDemodAm)) {
        rebuild(widthPx_);   // nothing to tune; a sentence about the other band goes now
        return {};
    }
    bool nothingToGoBy = !already && (b == BandKind::Fm ? lastFm_ : lastAm_) <= 0.0;
    if (nothingToGoBy) { nothingToGoBy = b == BandKind::Fm ? in_.fmStations.empty() : am_.listed().empty(); }
    const double hz = already ? snapChannel(now, b, region_) : firstFrequency(b);
    // the picture of the new band first: the radio's centre is chosen for it
    const Window limits = bandLimits(b, region_, reachOf(in_.reach));
    const double width = windowWidth(b, in_.sampleRateHz, limits);
    if (width > 0.0) {
        view_.window = windowAround(hz, width, limits);
        view_.band = b;
    }
    const std::vector<Act> out = tuneTo(hz, b);
    seek_ = nothingToGoBy ? b : BandKind::None;
    seekUntil_ = in_.nowS + kSeekGivesUpS;
    rebuild(widthPx_);
    return out;
}

std::vector<Act> Controller::click(double frac, double widthPx) {
    if (!view_.window.valid() || !(widthPx > 0.0)) { return {}; }
    seek_ = BandKind::None;
    amRefused_ = false;
    widthPx_ = widthPx;
    const BandKind b = view_.band;
    const double raw = view_.window.hzAt(std::clamp(frac, 0.0, 1.0));
    double hz = snapChannel(raw, b, region_);
    // a station is as wide as its signal on the picture (FM) or a finger's worth of it (AM, where a channel is a few pixels)
    double nearest = b == BandKind::Fm ? std::max(0.75 * kFmStepHz, 16.0 / widthPx * view_.window.widthHz()) : 12.0 / widthPx * view_.window.widthHz();
    for (const Known& k : knownNow(b)) {
        if (std::fabs(k.hz - raw) <= nearest) {
            nearest = std::fabs(k.hz - raw);
            hz = k.hz;
        }
    }
    const std::vector<Act> out = tuneTo(hz, b);
    holdHz_ = hz;
    rebuild(widthPx_);
    return out;
}

std::vector<Act> Controller::drag(double frac, double widthPx) {
    if (!view_.window.valid() || !(widthPx > 0.0)) { return {}; }
    seek_ = BandKind::None;
    amRefused_ = false;
    widthPx_ = widthPx;
    if (!dragging_) { edgeAt_ = in_.nowS; }
    dragging_ = true;
    dragFrac_ = std::clamp(frac, 0.0, 1.0);
    const BandKind b = view_.band;
    holdHz_ = snapChannel(view_.window.hzAt(dragFrac_), b, region_);
    const std::vector<Act> out = tuneTo(holdHz_, b);
    rebuild(widthPx_);
    return out;
}

void Controller::dragEnd() { dragging_ = false; }

std::vector<Known> Controller::amStations() const {
    if (!onAm()) { return {}; }
    std::vector<Known> out = knownNow(BandKind::Am);
    constexpr std::size_t kAmKeys = 12;   // as many station keys as the page shows (simple_view_logic.hpp kMaxListed)
    if (out.size() > kAmKeys) {           // the person's own bookmarks first, then the strongest
        std::stable_sort(out.begin(), out.end(), [](const Known& a, const Known& b) { return a.bookmark != b.bookmark ? a.bookmark : a.snrDb > b.snrDb; });
        out.resize(kAmKeys);
    }
    std::sort(out.begin(), out.end(), [](const Known& a, const Known& b) { return a.hz < b.hz; });
    return out;
}

// Where an arrow key takes the tuning: half of what the picture shows, to a whole channel, held inside the band. Where it is now when there is no band left that way (never the other end).
double Controller::pageTarget(int dir) const {
    const double now = askedTunedHz();
    if (dir == 0 || !view_.window.valid()) { return now; }
    const double hz = snapChannel(now + (dir > 0 ? 0.5 : -0.5) * view_.window.widthHz(), view_.band, region_);
    return (hz - now) * dir > kSameHz ? hz : now;
}

// The picture moves with the tuning, by the same amount, so the marker stays where it was; at a band's end the picture stops first and the marker runs on to the last channel.
std::vector<Act> Controller::page(int dir) {
    const double now = askedTunedHz();
    const double hz = pageTarget(dir);
    if (std::fabs(hz - now) < kSameHz) { return {}; }
    seek_ = BandKind::None;
    amRefused_ = false;
    const BandKind b = view_.band;
    const Window limits = bandLimits(b, region_, reachOf(in_.reach));
    const Window moved = windowAround((view_.window.loHz + view_.window.hiHz) / 2.0 + (hz - now), view_.window.widthHz(), limits);
    view_.window = followTuned(moved, hz, limits);
    holdHz_ = hz;
    const std::vector<Act> out = tuneTo(hz, b);
    rebuild(widthPx_);
    return out;
}

std::vector<Act> Controller::step(int steps) {
    if (steps == 0 || !view_.window.valid()) { return {}; }
    seek_ = BandKind::None;
    amRefused_ = false;
    const double now = askedTunedHz();
    const BandKind b = view_.band;
    const double hz = stepChannel(now, steps, b, region_);
    if (std::fabs(hz - now) < kSameHz) { return {}; }
    view_.window = followTuned(view_.window, hz, bandLimits(b, region_, reachOf(in_.reach)));
    const std::vector<Act> out = tuneTo(hz, b);
    rebuild(widthPx_);
    return out;
}

}  // namespace foxsdr::swf
