// The Slint host's pure logic - see host_logic.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "host_logic.hpp"
#include "gui/tuning_reads.hpp"

#include "core/drop_warning.hpp"
#include "core/i18n.hpp"
#include "core/display_number.hpp"
#include "core/source_fallback.hpp"
#include "core/typed_number.hpp"
#include "core/utf8_text.hpp"

#include <vector>
#include <limits>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace foxsdr::slinthost {
namespace {

const char* const kDot = " \xC2\xB7 ";   // the IA's middle dot between clauses

// Into a std::string, never a fixed buffer: a format that comes back from tr() may be longer than the English
// (tests/test_i18n.cpp scans for snprintf into a sizeof-bounded buffer and refuses it).
std::string fmt(const char* f, double v) {
    std::string s;
    cascade::core::formatUtf8(s, f, v);
    return s;
}

std::string joinDot(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& p : parts) {
        if (p.empty()) { continue; }
        if (!out.empty()) { out += kDot; }
        out += p;
    }
    return out;
}

double niceStep(double raw) {
    if (!(raw > 0.0)) { return 0.0; }
    const double base = std::pow(10.0, std::floor(std::log10(raw)));
    for (double m : {1.0, 2.0, 5.0, 10.0}) {
        if (m * base >= raw * (1.0 - 1e-9)) { return m * base; }
    }
    return 10.0 * base;
}

float columnMax(const float* bins, std::size_t n, std::uint32_t x, std::uint32_t width) {
    const std::size_t b0 = static_cast<std::size_t>(x) * n / width;
    const std::size_t b1 = std::max(b0 + 1, static_cast<std::size_t>(x + 1) * n / width);
    float v = -300.0f;
    for (std::size_t b = b0; b < b1 && b < n; ++b) { v = std::max(v, bins[b]); }
    return v;
}

// WHAT THE RECEIVER IS ON, in the window's language. The engine names two things in FoxSDR's own English words (Engine::radioLabel): they are said as the Source list says them.
// A radio's own name is left as it is, whatever it spells.
std::string radioName(const char* deviceName) {
    for (const char* own : {FOX_TR_NOOP("Signal generator"), FOX_TR_NOOP("I/Q file")}) {
        if (std::strcmp(deviceName, own) == 0) { return cascade::i18n::tr(own); }
    }
    return deviceName;
}

}  // namespace

// ---- digits ----
std::array<int, 10> digitsOf(double hz) {
    std::array<int, 10> d{};
    long long n = std::llround(std::clamp(hz, 0.0, 9'999'999'999.0));
    n = std::min(n, 9'999'999'999LL);
    for (int i = 9; i >= 0; --i) { d[static_cast<std::size_t>(i)] = static_cast<int>(n % 10); n /= 10; }
    return d;
}
int leadingZeros(const std::array<int, 10>& d) {
    int n = 0;
    for (int v : d) { if (v != 0) { break; } ++n; }
    return std::min(n, 9);
}
double stepOfDigit(int index) {
    double s = 1.0;
    for (int i = 9; i > index; --i) { s *= 10.0; }
    return s;
}
const char* placeName(int index) {
    static const char* const names[10] = {"GHz", "100 MHz", "10 MHz", "1 MHz", "100 kHz", "10 kHz", "1 kHz", "100 Hz", "10 Hz", "1 Hz"};
    return (index >= 0 && index < 10) ? names[index] : "";
}

// ---- modes ----
const char* modeName(std::uint32_t demod) {
    switch (demod) {
        case FOXAPI_DEMOD_NFM: return "NFM"; case FOXAPI_DEMOD_WFM: return "WFM"; case FOXAPI_DEMOD_AM: return "AM";
        case FOXAPI_DEMOD_DSB: return "DSB"; case FOXAPI_DEMOD_USB: return "USB"; case FOXAPI_DEMOD_CW: return "CW";
        case FOXAPI_DEMOD_LSB: return "LSB"; case FOXAPI_DEMOD_RAW: return "RAW"; default: return "?";
    }
}
int modeIndex(std::uint32_t demod) {
    return (demod >= FOXAPI_DEMOD_NFM && demod <= FOXAPI_DEMOD_RAW) ? static_cast<int>(demod - FOXAPI_DEMOD_NFM) : -1;
}
std::uint32_t demodOfIndex(int index) { return static_cast<std::uint32_t>(FOXAPI_DEMOD_NFM + std::clamp(index, 0, 7)); }
double modeStepHz(std::uint32_t demod) {
    switch (demod) {
        case FOXAPI_DEMOD_NFM: return 12500.0;
        case FOXAPI_DEMOD_WFM: return 100000.0;
        case FOXAPI_DEMOD_AM: return 9000.0;
        default: return 1000.0;
    }
}

// ---- the four lists a radio has of its own ----
bool isPerRadioList(std::uint32_t list) {
    return list == FOXAPI_LIST_GAINS || list == FOXAPI_LIST_ANTENNAS || list == FOXAPI_LIST_SAMPLE_RATES || list == FOXAPI_LIST_DECODERS;
}

std::int32_t readListFor(const FoxEngineApi* api, FoxSession* session, std::uint32_t radio, std::uint32_t list, std::uint32_t index, FoxListItem* out) {
    if (api == nullptr) { return FOXAPI_BAD_ARGUMENT; }
    if (radio >= 1u && isPerRadioList(list) && FOXAPI_HAS(api, read_radio_list)) { return api->read_radio_list(session, radio, list, index, out); }
    return api->read_list(session, list, index, out);
}

// ---- readouts ----
namespace {
cascade::core::access::NumberSymbols g_numSymbols;
bool g_numLocal = false;
cascade::core::access::DigitPolicy g_numPolicy = cascade::core::access::DigitPolicy::Latin;
// a value with `decimals` places in the chosen format, or the plain text (a dot) when no locale is set
std::string locNum(double v, int decimals, const char* plain) { return g_numLocal ? cascade::core::access::formatNumber(v, decimals, g_numSymbols, g_numPolicy) : fmt(plain, v); }
}  // namespace
void setNumberLocale(const cascade::core::access::NumberSymbols* symbols, cascade::core::access::DigitPolicy policy) {
    g_numLocal = symbols != nullptr;
    cascade::core::setDisplayNumberFormat(symbols, policy);   // the units that format a readout without host_logic (signal_logic, s1_meter, lanem) read the same format
    cascade::core::setTypedDecimalComma(symbols != nullptr && symbols->decimal == ",");   // what a typed "14,200" means (core/typed_number.hpp): the same sign the readouts use
    if (symbols != nullptr) { g_numSymbols = *symbols; }
    g_numPolicy = policy;
}
std::string fmtNumber(double v, int decimals) { return locNum(v, decimals, decimals <= 0 ? "%.0f" : decimals == 1 ? "%.1f" : decimals == 2 ? "%.2f" : decimals == 3 ? "%.3f" : "%.6f"); }
std::string fmtMHz(double hz) { return locNum(hz / 1e6, 6, "%.6f") + " MHz"; }
std::string fmtRate(double hz) { return hz > 0.0 ? locNum(hz / 1e6, 3, "%.3f") + " MS/s" : std::string("--"); }
std::string fmtNum(double v, int decimals, bool plus) {
    std::string s = locNum(v, decimals, decimals == 0 ? "%.0f" : decimals == 1 ? "%.1f" : decimals == 2 ? "%.2f" : decimals == 3 ? "%.3f" : decimals == 4 ? "%.4f" : "%.6f");
    if (plus && v >= 0.0) { s = "+" + s; }
    return s;
}
std::string localizeNumber(const std::string& text, double v, int decimals) {
    if (!g_numLocal) { return text; }
    const std::string dotted = fmtNum(v, decimals, false);   // (with no locale set this is the dot form: nothing to replace)
    char b[64];
    std::snprintf(b, sizeof(b), "%.*f", decimals, v);
    const std::size_t at = text.find(b);
    if (at == std::string::npos) { return text; }
    return text.substr(0, at) + dotted + text.substr(at + std::strlen(b));
}
std::string fmtKHz(double hz) { return locNum(hz / 1e3, 1, "%.1f") + " kHz"; }
std::string tallShotWarning(const char* sizeEnv, bool scriptHasShot) {
    if (!scriptHasShot || sizeEnv == nullptr) { return std::string(); }
    unsigned w = 0, h = 0;
    if (std::sscanf(sizeEnv, "%ux%u", &w, &h) != 2 || h <= kMaxShotWindowH) { return std::string(); }
    return "warning: a screenshot step in a window " + std::to_string(h) + " px tall is taller than any screen (" + std::to_string(kMaxShotWindowH) + " px): the window toolkit can fault while painting a picture of it. A shorter window is safe.";
}

std::string wholeDbText(double db) {
    const double r = std::round(db);
    return fmt("%.0f dB", r == 0.0 ? 0.0 : r);
}
std::string spanValueText(double hz) {
    if (hz >= 1e9) { return locNum(hz / 1e9, 3, "%.3f") + " GHz"; }
    if (hz >= 1e6) { return locNum(hz / 1e6, 3, "%.3f") + " MHz"; }
    if (hz >= 1e3) { return locNum(hz / 1e3, 1, "%.1f") + " kHz"; }
    return fmt("%.0f Hz", hz);
}
std::string spanText(double hz) {
    if (hz >= 1e9) { return cascade::core::formatText(cascade::i18n::tr("SPAN %s"), (locNum(hz / 1e9, 3, "%.3f") + " GHz").c_str()); }
    if (hz >= 1e6) { return cascade::core::formatText(cascade::i18n::tr("SPAN %s"), (locNum(hz / 1e6, 3, "%.3f") + " MHz").c_str()); }
    if (hz >= 1e3) { return cascade::core::formatText(cascade::i18n::tr("SPAN %s"), (locNum(hz / 1e3, 1, "%.1f") + " kHz").c_str()); }
    return cascade::core::formatText(cascade::i18n::tr("SPAN %s"), fmt("%.0f Hz", hz).c_str());
}
std::string cursorText(double hz, double db) { return locNum(hz / 1e6, 3, "%.3f") + " MHz" + kDot + locNum(db, 1, "%.1f") + " dB"; }
std::string axisUnit(double) { return "MHz"; }

std::string typedCommaSentence() {
    return cascade::i18n::tr("A comma followed by three digits could be a decimal point or a thousands mark. Type a dot for a decimal point, and leave thousands marks out.");
}

bool parseFrequencyHz(const std::string& text, double& hz) { return parseFrequencyHz(text, hz, nullptr); }

bool parseFrequencyHz(const std::string& text, double& hz, bool* ambiguousComma) {
    // "14,200" on a computer whose decimal sign is a dot could be 14.2 or 14200: refused, and the caller says why (owner decision 73, must-fix lane A)
    if (cascade::core::typedCommaAmbiguous(text)) {
        if (ambiguousComma != nullptr) { *ambiguousComma = true; }
        return false;
    }
    std::string digits;
    std::string unit;
    bool seenDot = false;
    for (char ch : text) {
        if (ch >= '0' && ch <= '9') { digits += ch; }
        else if (ch == '.' && !seenDot) { digits += ch; seenDot = true; }
        else if (ch == ',' && !seenDot) { digits += '.'; seenDot = true; }   // a decimal comma
        else if (ch == ' ' || ch == '\t' || ch == '_' || ch == '\'') { continue; }
        else if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) { unit += static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); }
        else { return false; }
    }
    if (digits.empty() || digits == ".") { return false; }
    const double value = std::strtod(digits.c_str(), nullptr);
    if (!(value >= 0.0)) { return false; }
    double scale = 0.0;
    if (unit.empty()) { scale = value < 100000.0 ? 1e6 : 1.0; }
    else if (unit == "ghz") { scale = 1e9; }
    else if (unit == "mhz" || unit == "m") { scale = 1e6; }
    else if (unit == "khz" || unit == "k") { scale = 1e3; }
    else if (unit == "hz") { scale = 1.0; }
    else { return false; }
    hz = value * scale;
    return hz > 0.0 && hz < 1e11;
}

double snapToStep(double hz, double stepHz, bool shift) {
    if (shift || !(stepHz > 0.0)) { return hz; }
    return std::round(hz / stepHz) * stepHz;
}

ViewWindow zoomAbout(ViewWindow v, double fullCentre, double fullSpan, double factor, double aboutFrac, double minSpan) {
    if (!(fullSpan > 0.0)) { return v; }
    if (!(v.spanHz > 0.0)) { v = {fullCentre, fullSpan}; }
    const double fixedHz = hzAt(std::clamp(aboutFrac, 0.0, 1.0), v.centreHz, v.spanHz);
    double span = std::clamp(v.spanHz / std::max(1e-9, factor), std::max(1.0, minSpan), fullSpan);
    double centre = fixedHz - (std::clamp(aboutFrac, 0.0, 1.0) - 0.5) * span;
    const double lo = fullCentre - fullSpan / 2.0 + span / 2.0, hi = fullCentre + fullSpan / 2.0 - span / 2.0;
    centre = std::clamp(centre, std::min(lo, hi), std::max(lo, hi));
    return {centre, span};
}

ViewWindow panBy(ViewWindow v, double fullCentre, double fullSpan, double dFrac) {
    if (!(fullSpan > 0.0) || !(v.spanHz > 0.0)) { return v; }
    double centre = v.centreHz - dFrac * v.spanHz;
    const double lo = fullCentre - fullSpan / 2.0 + v.spanHz / 2.0, hi = fullCentre + fullSpan / 2.0 - v.spanHz / 2.0;
    centre = std::clamp(centre, std::min(lo, hi), std::max(lo, hi));
    return {centre, v.spanHz};
}

// ---- dials ----
double squelchNorm(double db) { return squelchAuto(db) ? 0.0 : std::clamp((db + 120.0) / 120.0, 0.0, 1.0); }
// The left end of the dial is fully open (-200, "open"): the one way to it now that the AUTO key is the automatic squelch.
double squelchDbFromNorm(double norm) { return norm <= 0.0 ? -200.0 : -120.0 + 120.0 * std::min(norm, 1.0); }
bool squelchAuto(double db) { return db <= -199.0; }
double levelNorm(double db) { return std::clamp((db + 60.0) / 60.0, 0.0, 1.0); }
std::string levelText(double db, bool haveAudio) {
    if (!haveAudio) { return "--"; }
    if (db <= -60.0) { return "-60 dB"; }
    return locNum(db, 1, "%.1f") + " dB";
}
std::string gainText(bool haveStage, bool agcOn, double value, const std::string& unit) {
    if (!haveStage) { return "N/A"; }
    if (agcOn) { return "AUTO"; }
    return fmt("%.0f ", value) + unit;
}
std::string gainHintText(bool agcOn, const std::string& stage, const std::string& device) {
    if (agcOn) { return cascade::i18n::tr("Automatic gain is on. Switch it off to set the gain by hand."); }
    return stage + " stage \xC2\xB7 " + device;
}

// ---- axes ----
std::vector<Tick> frequencyTicks(double centreHz, double spanHz, double widthPx, double targetPx) {
    std::vector<Tick> out;
    if (!(spanHz > 0.0) || !(widthPx > 0.0) || !(targetPx > 0.0)) { return out; }
    const double step = niceStep(spanHz * targetPx / widthPx);
    if (!(step > 0.0)) { return out; }
    const double stepMHz = step / 1e6;
    const int decimals = std::max(0, static_cast<int>(std::ceil(-std::log10(stepMHz) - 1e-9)));
    const double left = centreHz - spanHz / 2.0;
    double hz = std::ceil(left / step - 1e-9) * step;
    char f[16];
    std::snprintf(f, sizeof(f), "%%.%df", decimals);
    for (int guard = 0; guard < 64 && hz <= left + spanHz + step * 1e-9; ++guard, hz += step) {
        out.push_back({(hz - left) / spanHz, fmt(f, hz / 1e6)});
    }
    return out;
}

std::vector<Tick> dbTicks(double dbMin, double dbMax, double heightPx) {
    std::vector<Tick> out;
    if (!(dbMax > dbMin)) { return out; }
    const double range = dbMax - dbMin;
    const double pitch = heightPx * 10.0 / range;
    int labelEvery = pitch < 40.0 ? 20 : 10;
    // A SHORT PLOT (a pane of four on a 1280 x 720 window has about 60 px of trace): two labels are never closer than 14 px, so the labels thin out to every 50 or 100 dB instead of running into
    // one smear (found by the S6 sweep screenshots; before, the rule stopped at 20 dB)
    for (const int every : {50, 100}) { if (heightPx * labelEvery / range < 14.0 && labelEvery < every) { labelEvery = every; } }
    const int top = static_cast<int>(std::floor(dbMax / 10.0)) * 10;
    const int bottom = static_cast<int>(std::ceil(dbMin / 10.0)) * 10;
    for (int db = top; db >= bottom; db -= 10) {
        const bool labelled = (db % labelEvery) == 0;
        out.push_back({(dbMax - db) / range, labelled ? std::to_string(db) : std::string()});
        if (out.size() >= 64) { break; }
    }
    return out;
}

double fracOf(double hz, double centreHz, double spanHz) { return spanHz > 0.0 ? (hz - (centreHz - spanHz / 2.0)) / spanHz : 0.5; }
double hzAt(double frac, double centreHz, double spanHz) { return centreHz - spanHz / 2.0 + frac * spanHz; }

std::vector<Tick> ageTicks(double historySeconds, double heightPx, double minPitchPx) {
    std::vector<Tick> out;
    out.push_back({0.0, cascade::i18n::tr("now")});
    if (!(historySeconds > 0.0) || !(heightPx > 0.0)) { return out; }
    const double minStep = minPitchPx * historySeconds / heightPx;   // the step whose labels are minPitchPx apart
    double step = 0.0;
    for (double s : {1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0, 1800.0, 3600.0}) {
        if (s >= minStep) { step = s; break; }
    }
    if (step == 0.0) { step = 3600.0 * std::ceil(minStep / 3600.0); }
    for (double t = step; t <= historySeconds + 1e-9 && out.size() < 64; t += step) {
        const std::string label = t < 60.0 ? fmt("%.0f s", t) : fmt("%.0f min", t / 60.0);
        out.push_back({t / historySeconds, label});
    }
    return out;
}

// ---- frames ----
bool isNewFrame(std::uint64_t seq, std::uint64_t lastSeq) { return seq > lastSeq; }

// ---- painters ----
Rgba heat(float t) {
    struct Stop { float at; std::uint8_t r, g, b; };
    static const std::array<Stop, 5> stops{{{0.00f, 0x0a, 0x14, 0x30}, {0.30f, 0x1b, 0x3a, 0x6a}, {0.55f, 0x2e, 0x86, 0xc1},
                                            {0.80f, 0xf5, 0xa5, 0x24}, {1.00f, 0xff, 0xff, 0xff}}};
    t = std::clamp(t, 0.0f, 1.0f);
    for (std::size_t i = 1; i < stops.size(); ++i) {
        if (t <= stops[i].at) {
            const float f = (t - stops[i - 1].at) / (stops[i].at - stops[i - 1].at);
            const auto mix = [f](std::uint8_t a, std::uint8_t b) { return static_cast<std::uint8_t>(std::lround(a + (b - a) * f)); };
            return {mix(stops[i - 1].r, stops[i].r), mix(stops[i - 1].g, stops[i].g), mix(stops[i - 1].b, stops[i].b), 255};
        }
    }
    return {255, 255, 255, 255};
}

void resetTrace(TraceState& s) {
    s.peak.clear();
    s.average.clear();
    s.density.clear();
    s.minHold.clear();
    s.byHz.clear();
    s.cellHz = 0.0;
    s.heldMode = -1;
    s.shownLoHz = s.shownHiHz = 0.0;
    s.shownW = 0;
}

namespace {

// WHAT IS HELD BELONGS TO A FREQUENCY (TraceState::byHz). True when the shown view moved since the last frame (zoom, pan, retune, width); records the view shown now.
bool viewMoved(TraceState& s, double loHz, double hiHz, std::uint32_t w) {
    const double tol = (hiHz - loHz) * 1.0e-6;
    const bool moved = s.shownHiHz > s.shownLoHz && (s.shownW != w || std::fabs(loHz - s.shownLoHz) > tol || std::fabs(hiHz - s.shownHiHz) > tol);
    s.shownLoHz = loHz;
    s.shownHiHz = hiHz;
    s.shownW = w;
    return moved;
}

// Before a frame is drawn: rebuild the column arrays from the cells when the view moved, then put this frame's bins into the cells. A view that does not move leaves the columns exactly as they were.
void followHeld(TraceState& s, TraceMode mode, const float* bins, std::size_t n, double loHz, double hiHz, std::uint32_t w) {
    constexpr long long kMaxCells = 1LL << 19;   // 2 MB: a retune far away starts again instead of holding the whole spectrum
    const double cell = (hiHz - loHz) / static_cast<double>(n);
    const float never = std::numeric_limits<float>::quiet_NaN();
    bool fresh = s.heldMode != static_cast<int>(mode) || !(s.cellHz > 0.0) || std::fabs(cell - s.cellHz) > cell * 1.0e-6;
    const long long k0 = static_cast<long long>(std::floor((loHz + 0.5 * cell) / (fresh ? cell : s.cellHz)));
    const long long k1 = k0 + static_cast<long long>(n);
    if (!fresh && (std::max(k1, s.firstCell + static_cast<long long>(s.byHz.size())) - std::min(k0, s.firstCell) > kMaxCells)) { fresh = true; }
    if (fresh) {
        // another bin width (sample rate, detector), another mode, or too far: everything held starts again
        if (s.cellHz > 0.0) { s.peak.assign(s.peak.size(), -300.0f); s.average.assign(s.average.size(), -300.0f); s.minHold.assign(s.minHold.size(), 300.0f); }
        s.byHz.assign(n, never);
        s.cellHz = cell;
        s.firstCell = k0;
        s.heldMode = static_cast<int>(mode);
        (void)viewMoved(s, loHz, hiHz, w);
    } else {
        if (k0 < s.firstCell) { s.byHz.insert(s.byHz.begin(), static_cast<std::size_t>(s.firstCell - k0), never); s.firstCell = k0; }
        if (k1 > s.firstCell + static_cast<long long>(s.byHz.size())) { s.byHz.resize(static_cast<std::size_t>(k1 - s.firstCell), never); }
    }
    float* cells = s.byHz.data() + (k0 - s.firstCell);
    if (!fresh && viewMoved(s, loHz, hiHz, w)) {
        std::vector<float>& col = mode == TraceMode::PeakHold ? s.peak : mode == TraceMode::MinHold ? s.minHold : s.average;
        const float none = mode == TraceMode::MinHold ? 300.0f : -300.0f;
        for (std::uint32_t x = 0; x < w && x < col.size(); ++x) {
            const std::size_t b0 = static_cast<std::size_t>(x) * n / w, b1 = std::max(b0 + 1, static_cast<std::size_t>(x + 1) * n / w);   // as columnMax
            float v = never;
            for (std::size_t b = b0; b < b1 && b < n; ++b) { if (!std::isnan(cells[b])) { v = std::isnan(v) ? cells[b] : std::max(v, cells[b]); } }
            col[x] = std::isnan(v) ? none : v;
        }
    }
    const float a = std::clamp(s.averageAlpha, 0.001f, 1.0f);
    for (std::size_t b = 0; b < n; ++b) {
        float& c = cells[b];
        if (std::isnan(c)) { c = bins[b]; }
        else if (mode == TraceMode::PeakHold) { c = std::max(c, bins[b]); }
        else if (mode == TraceMode::MinHold) { c = std::min(c, bins[b]); }
        else { c = a * bins[b] + (1.0f - a) * c; }
    }
}

// THE PERSISTENCE (phosphor) PICTURE: the trace of the last seconds as a density, brighter where the trace spent more of them. One float a cell, decayed and added to every frame, mapped through a 256-step
// ramp (the strength key's heat() with an alpha that rises with the density) so the picture sits over the spectrum's background like the plain trace does. Cells under 2 % are not drawn.
void paintPersistence(Rgba* px, std::uint32_t w, std::uint32_t h, const float* bins, std::size_t n, double dbMin, double dbMax, TraceState& st) {
    const std::size_t cells = static_cast<std::size_t>(w) * h;
    if (st.density.size() != cells) { st.density.assign(cells, 0.0f); }
    const float decay = std::clamp(st.decay, 0.5f, 0.999f);
    float* d = st.density.data();
    for (std::size_t i = 0; i < cells; ++i) { d[i] *= decay; }
    const double range = std::max(1.0, dbMax - dbMin);
    int last = -1;
    for (std::uint32_t x = 0; x < w; ++x) {
        const float v = columnMax(bins, n, x, w);
        const int y = static_cast<int>((1.0 - std::clamp((v - dbMin) / range, 0.0, 1.0)) * (h - 1));
        const int y0 = last < 0 ? y : std::min(last, y), y1 = last < 0 ? y : std::max(last, y);
        for (int yy = y0; yy <= y1; ++yy) { d[static_cast<std::size_t>(yy) * w + x] += 1.0f; }
        last = y;
    }
    static const std::array<Rgba, 256> ramp = [] {
        std::array<Rgba, 256> r{};
        for (std::size_t i = 0; i < r.size(); ++i) {
            const float t = static_cast<float>(i) / 255.0f;
            const Rgba c = heat(std::min(1.0f, 0.25f + 0.75f * t));
            r[i] = Rgba{c.r, c.g, c.b, static_cast<std::uint8_t>(std::lround(255.0 * std::min(1.0, 0.18 + 0.82 * std::sqrt(static_cast<double>(t)))))};
        }
        return r;
    }();
    const float scale = (1.0f - decay) * 255.0f;
    for (std::size_t i = 0; i < cells; ++i) {
        const float t = d[i] * scale;
        px[i] = t < 5.1f ? Rgba{0, 0, 0, 0} : ramp[static_cast<std::size_t>(std::min(255.0f, t))];
    }
}

// THE REFERENCE TRACE (lane B, S22): the saved trace as a thin violet line, one level per column, drawn behind the live trace (NaN columns are gaps).
void paintReference(Rgba* px, std::uint32_t w, std::uint32_t h, const std::vector<float>& ref, double dbMin, double dbMax) {
    if (ref.size() != w) { return; }
    const double range = std::max(1.0, dbMax - dbMin);
    int last = -1;
    for (std::uint32_t x = 0; x < w; ++x) {
        const float v = ref[x];
        if (std::isnan(v)) { last = -1; continue; }
        const int y = static_cast<int>((1.0 - std::clamp((v - dbMin) / range, 0.0, 1.0)) * (h - 1));
        const int y0 = last < 0 ? y : std::min(last, y), y1 = last < 0 ? y : std::max(last, y);
        for (int yy = y0; yy <= y1; ++yy) { px[static_cast<std::size_t>(yy) * w + x] = Rgba{0xc4, 0x8b, 0xff, 230}; }
        last = y;
    }
}

}  // namespace

void paintTrace(Rgba* px, std::uint32_t w, std::uint32_t h, const float* bins, std::size_t n, double dbMin, double dbMax,
                TraceState& st, TraceMode mode, Rgba live, Rgba held, Rgba average, double loHz, double hiHz) {
    if (px == nullptr || w == 0 || h == 0) { return; }
    std::fill(px, px + static_cast<std::size_t>(w) * h, Rgba{0, 0, 0, 0});
    if (mode == TraceMode::Persistence) {
        if (bins == nullptr || n == 0) { return; }
        st.peak.clear();
        st.average.clear();
        st.byHz.clear();
        st.cellHz = 0.0;
        if (hiHz > loHz && viewMoved(st, loHz, hiHz, w)) { st.density.clear(); }   // the glow is of the old view: it builds up again within seconds
        paintPersistence(px, w, h, bins, n, dbMin, dbMax, st);
        if (st.showReference) { paintReference(px, w, h, st.reference, dbMin, dbMax); }
        return;
    }
    st.density.clear();
    if (bins == nullptr || n == 0) { return; }
    const double range = std::max(1.0, dbMax - dbMin);
    const auto yOf = [&](float db) { return static_cast<int>((1.0 - std::clamp((db - dbMin) / range, 0.0, 1.0)) * (h - 1)); };
    const auto put = [&](int x, int y, Rgba c) {
        if (x >= 0 && y >= 0 && x < static_cast<int>(w) && y < static_cast<int>(h)) { px[static_cast<std::size_t>(y) * w + static_cast<std::size_t>(x)] = c; }
    };
    const auto vline = [&](int x, int y0, int y1, Rgba c) { for (int y = std::min(y0, y1); y <= std::max(y0, y1); ++y) { put(x, y, c); } };

    if (st.showReference) { paintReference(px, w, h, st.reference, dbMin, dbMax); }
    if (mode == TraceMode::MinHold && st.minHold.size() != w) { st.minHold.assign(w, 300.0f); }
    if (mode != TraceMode::MinHold) { st.minHold.clear(); }
    if (mode == TraceMode::PeakHold && st.peak.size() != w) { st.peak.assign(w, -300.0f); }
    if (mode == TraceMode::Average && st.average.size() != w) { st.average.assign(w, -300.0f); }
    if (mode != TraceMode::PeakHold) { st.peak.clear(); }
    if (mode != TraceMode::Average) { st.average.clear(); }
    if (mode == TraceMode::Normal) { st.byHz.clear(); st.cellHz = 0.0; st.shownHiHz = st.shownLoHz = 0.0; }
    else if (hiHz > loHz) { followHeld(st, mode, bins, n, loHz, hiHz, w); }

    // the live trace, joined column to column
    int last = -1;
    std::vector<int> heldY;
    if (mode != TraceMode::Normal) { heldY.assign(w, -1); }
    for (std::uint32_t x = 0; x < w; ++x) {
        const float v = columnMax(bins, n, x, w);
        const int y = yOf(v);
        if (st.shape == 1) {   // FILL (S6): the area under the trace, the trace's colour at about a quarter
            const Rgba f{live.r, live.g, live.b, 72};
            for (int yy = y + 1; yy < static_cast<int>(h); ++yy) { put(static_cast<int>(x), yy, f); }
        }
        if (st.shape == 2) {   // BARS (S6): a histogram of 4-column groups (3 wide, 1 gap), each as high as its strongest column
            const std::uint32_t g0 = x - (x % 4);
            float gv = v;
            for (std::uint32_t k = g0; k < std::min<std::uint32_t>(w, g0 + 4); ++k) { gv = std::max(gv, columnMax(bins, n, k, w)); }
            if (x % 4 != 3) {
                const int yb = yOf(gv);
                const Rgba f{live.r, live.g, live.b, 150};
                for (int yy = yb + 1; yy < static_cast<int>(h); ++yy) { put(static_cast<int>(x), yy, f); }
                put(static_cast<int>(x), yb, live);
            }
        } else if (last >= 0) { vline(static_cast<int>(x), last, y, live); } else { put(static_cast<int>(x), y, live); }
        last = y;
        if (mode == TraceMode::MinHold) {
            st.minHold[x] = std::min(st.minHold[x], v);
            heldY[x] = yOf(st.minHold[x]);
        } else if (mode == TraceMode::PeakHold) {
            st.peak[x] = std::max(st.peak[x], v);
            heldY[x] = yOf(st.peak[x]);
        } else if (mode == TraceMode::Average) {
            const float a = std::clamp(st.averageAlpha, 0.001f, 1.0f);
            st.average[x] = st.average[x] <= -299.0f ? v : (a * v + (1.0f - a) * st.average[x]);
            heldY[x] = yOf(st.average[x]);
        }
    }
    // the bold held trace over it
    if (mode != TraceMode::Normal) {
        const Rgba c = mode == TraceMode::PeakHold ? held : average;   // (min hold takes the average's colour: the held lines are told apart by the label in the header)
        int prev = -1;
        for (std::uint32_t x = 0; x < w; ++x) {
            const int y = heldY[x];
            if (prev >= 0) { vline(static_cast<int>(x), prev, y, c); vline(static_cast<int>(x), prev - 1, y - 1, c); }
            else { put(static_cast<int>(x), y, c); put(static_cast<int>(x), y - 1, c); }
            prev = y;
        }
    }
}

void keepRow(WaterfallHistory& s, const Rgba* picture, std::uint32_t w, std::uint32_t h, double loHz, double hiHz) {
    if (picture == nullptr || w == 0 || h == 0 || !(hiHz > loHz)) { return; }
    if (s.w != w || s.h != h) {
        s.clear();
        s.w = w;
        s.h = h;
        s.rows.resize(static_cast<std::size_t>(w) * h);
        s.span.resize(h);
    }
    if (!(s.shownHiHz > s.shownLoHz)) { s.shownLoHz = loHz; s.shownHiHz = hiHz; }
    s.head = (s.head + h - 1) % h;
    std::copy(picture, picture + w, s.rows.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(s.head) * w));
    s.span[s.head] = {loHz, hiHz};
    s.count = std::min(s.count + 1, h);
}

bool showRows(WaterfallHistory& s, Rgba* picture, std::uint32_t w, std::uint32_t h, double loHz, double hiHz, Rgba fill) {
    if (picture == nullptr || s.w != w || s.h != h || s.count == 0 || !(hiHz > loHz)) { return false; }
    const double col = (hiHz - loHz) / w;
    if (std::fabs(loHz - s.shownLoHz) < 0.001 * col && std::fabs(hiHz - s.shownHiHz) < 0.001 * col) { return false; }   // (a skipped half column was MAIN's 1.2 pixel error)
    s.shownLoHz = loHz;
    s.shownHiHz = hiHz;
    const auto light = [](const Rgba& c) { return 2 * c.r + 5 * c.g + c.b; };
    const double dw = static_cast<double>(w);
    const auto edge = [dw](double v) { return static_cast<std::uint32_t>(v <= 0.0 ? 0.0 : (v >= dw ? dw : v)); };
    for (std::uint32_t y = 0; y < h; ++y) {
        Rgba* out = picture + static_cast<std::size_t>(y) * w;
        if (y >= s.count) { std::fill(out, out + w, fill); continue; }
        const std::uint32_t at = (s.head + y) % h;
        const Rgba* line = s.rows.data() + static_cast<std::size_t>(at) * w;
        const double per = (s.span[at].second - s.span[at].first) / dw;   // the line's Hz per column
        const double step = col / per, a0 = (loHz - s.span[at].first) / per;   // the line's columns per column shown, and where column 0 starts in it
        // the columns shown that can see this line at all
        const std::uint32_t x0 = edge(std::floor(-a0 / step) - 1.0), x1 = std::max(x0, edge(std::ceil((dw - a0) / step) + 1.0));
        std::fill(out, out + x0, fill);
        std::fill(out + x1, out + w, fill);
        if (step <= 1.0) {                                   // stretched: the column under the middle
            for (std::uint32_t x = x0; x < x1; ++x) {
                const double mid = a0 + (x + 0.5) * step;
                out[x] = mid >= 0.0 && mid < dw ? line[static_cast<std::uint32_t>(mid)] : fill;
            }
        } else {                                             // squeezed: the brightest of those that fall together
            std::uint32_t o = edge(a0 + x0 * step + 0.5);
            for (std::uint32_t x = x0; x < x1; ++x) {
                const std::uint32_t end = edge(a0 + (x + 1) * step + 0.5);
                if (o >= end) { out[x] = fill; continue; }
                std::uint32_t best = o;
                int bright = light(line[o]);
                for (++o; o < end; ++o) { const int l = light(line[o]); if (l > bright) { bright = l; best = o; } }
                out[x] = line[best];
            }
        }
    }
    return true;
}

void scrollWaterfallRow(Rgba* px, std::uint32_t w, std::uint32_t h, const float* bins, std::size_t n, double dbMin, double dbMax, const Rgba* lut) {
    if (px == nullptr || w == 0 || h == 0) { return; }
    if (h > 1) { std::memmove(px + w, px, sizeof(Rgba) * static_cast<std::size_t>(w) * (h - 1)); }
    const double range = std::max(1.0, dbMax - dbMin);
    for (std::uint32_t x = 0; x < w; ++x) {
        const float v = (bins != nullptr && n > 0) ? columnMax(bins, n, x, w) : -300.0f;
        const float t = static_cast<float>((v - dbMin) / range);
        px[x] = lut != nullptr ? lut[t <= 0.0f ? 0 : t >= 1.0f ? 255 : static_cast<std::size_t>(t * 255.0f + 0.5f)] : heat(t);
    }
}

// ---- status cards ----
RadioTrouble selectedRadioTrouble(int radio, const std::function<bool(const char* key, std::string& value)>& fact) {
    RadioTrouble t;
    std::string standIn, line;
    if (radio > 1) {
        const std::string pre = "fact.radio." + std::to_string(radio) + ".";
        if (fact((pre + "fault").c_str(), line)) { t.fault = line; }
        if (fact((pre + "refusal").c_str(), line) && cascade::gui::standInSentence(line)) { t.standIn = line; }
        return t;
    }
    if (fact("fact.status.deviceFault", line)) { t.fault = line; }
    if (fact("fact.source.standin", standIn) && standIn == "1") {
        if (fact("fact.status.sourceError", line)) { t.standIn = line; }
        if (t.standIn.empty() && fact("fact.status.soundCardMissing", line)) { t.standIn = line; }
    }
    return t;
}

std::vector<StatusCardModel> statusCards(const FoxReceiverState& s, const HostExtras& x) {
    std::vector<StatusCardModel> cards;
    const bool running = (s.flags & FOXAPI_RX_RUNNING) != 0;
    const bool faulted = (s.flags & FOXAPI_RX_FAULTED) != 0;

    {   // RECEIVER
        StatusCardModel c;
        c.key = cascade::i18n::tr("RECEIVER");
        c.lampShown = true;
        if (faulted) { c.value = cascade::i18n::tr("FAULT"); c.tone = CardTone::Err; c.lampLit = true; c.lampRed = true; }
        else if (running && !x.standInSentence.empty()) { c.value = cascade::i18n::tr("GENERATOR"); c.tone = CardTone::Err; c.lampLit = true; c.lampRed = true; }   // a radio did not open: the generator runs in its place (hw-findings item 4)
        else if (running && !x.dropSentence.empty()) { c.value = cascade::core::dropwarn::chipValue(); c.tone = CardTone::Warn; c.lampLit = true; }   // samples are being dropped (core/drop_warning.hpp): amber, and the detail says why
        else if (running) { c.value = cascade::i18n::tr("RUNNING"); c.tone = CardTone::Good; c.lampLit = true; }
        else { c.value = cascade::i18n::tr("STOPPED"); }
        const std::string ant = x.antenna.empty() ? std::string() : cascade::core::formatText(cascade::i18n::tr("ANT %s"), x.antenna.c_str());
        const std::string gain = x.gainText.empty() ? std::string() : cascade::core::formatText(cascade::i18n::tr("GAIN %s"), x.gainText.c_str());
        const std::string ppm = x.havePpm ? "PPM " + locNum(x.ppm, 1, "%.1f") : std::string();
        c.detail = joinDot({radioName(s.deviceName), ant, gain, ppm, fmtRate(s.sampleRateHz)});
        if (!faulted && running && !x.standInSentence.empty()) { c.detail = x.standInSentence; }   // the one line beside the chip says why (which radio did not open, and that the generator runs)
        else if (!faulted && running && !x.dropSentence.empty()) { c.detail = x.dropSentence; }    // ...or that samples are being dropped, in the person's words
        if (faulted && !x.faultSentence.empty()) { c.detail = x.faultSentence; }
        c.lines = {radioName(s.deviceName)};
        if (!x.antenna.empty()) { c.lines.push_back(cascade::core::formatText(cascade::i18n::tr("ANTENNA %s"), x.antenna.c_str())); }
        // x.gainText is compared with the English "AUTO" (and main.cpp compares gainText() with "N/A"): those two words stay English upstream
        if (!x.gainText.empty()) { c.lines.push_back(x.gainText == "AUTO" ? std::string(cascade::i18n::tr("GAIN AUTO")) : cascade::core::formatText(cascade::i18n::tr("GAIN %s"), x.gainText.c_str())); }
        if (x.havePpm) { c.lines.push_back(ppm); }
        c.lines.push_back(fmtRate(s.sampleRateHz));
        if (faulted && !x.faultSentence.empty()) { c.lines.push_back(x.faultSentence); }
        else if (faulted && s.faultMessage[0] != '\0') { c.lines.push_back(s.faultMessage); }
        if (!faulted && !x.standInSentence.empty()) { c.lines.push_back(x.standInSentence); }   // the engine's own sentence: which radio, why, and that the generator is running
        else if (!faulted && running && !x.dropSentence.empty()) { c.lines.push_back(x.dropSentence); }
        cards.push_back(c);
    }
    {   // DECODERS
        StatusCardModel c;
        c.key = cascade::i18n::tr("DECODERS");
        const unsigned fitted = s.decodersFitted, runningN = s.decodersRunning, matched = s.decodersMatched;
        const auto z = [](unsigned v) { return static_cast<std::size_t>(v); };
        if (runningN > 0) {
            c.value = cascade::core::formatText(cascade::i18n::tr("%zu running"), z(runningN));
            c.tone = CardTone::Good;
            const unsigned idle = matched > runningN ? matched - runningN : 0;
            c.detail = idle > 0 ? cascade::core::formatText(cascade::i18n::tr("of %zu fitted, %zu idle"), z(fitted), z(idle)) : cascade::core::formatText(cascade::i18n::tr("of %zu fitted"), z(fitted));
        } else {
            c.value = cascade::core::formatText(cascade::i18n::tr("%zu ready"), z(matched));
            if (!running) { c.detail = cascade::core::formatText(cascade::i18n::tr("of %zu fitted - receiver stopped"), z(fitted)); }
            else { c.detail = matched > 0 ? cascade::core::formatText(cascade::i18n::tr("of %zu fitted, %zu not fed"), z(fitted), z(matched)) : cascade::core::formatText(cascade::i18n::tr("of %zu fitted"), z(fitted)); }
        }
        c.lines = {c.detail};
        cards.push_back(c);
    }
    {   // OUTPUT
        StatusCardModel c;
        c.key = cascade::i18n::tr("OUTPUT");
        if (!running) { c.value = "--"; c.detail = cascade::i18n::tr("the receiver is stopped"); }
        else if (s.decodersRunning == 0) { c.value = "--"; c.detail = cascade::i18n::tr("no decoder is running"); }
        else if (!x.outputMeasured) { c.value = "--"; c.detail = cascade::i18n::tr("measuring"); }
        else { c.value = locNum(x.outputRate, 1, "%.1f") + " /s"; c.detail = localizeNumber(cascade::core::formatText(cascade::i18n::tr("output lines, %.1f s mean"), x.outputMeanS), x.outputMeanS, 1); c.tone = CardTone::Warn; }
        c.lines = {c.detail};
        cards.push_back(c);
    }
    {   // SINK
        StatusCardModel c;
        c.key = cascade::i18n::tr("SINK");
        const bool open = (s.flags & FOXAPI_RX_SINK_OPEN) != 0;
        const bool muted = cascade::gui::masterMuteLamp(s);     // the user's own Mute key
        const bool held = cascade::gui::pluginMuteDown(s);      // a plugin has the sound and plays none (lane MU1): said as HELD, never as a mute the key cannot undo
        const cascade::gui::MuteHolders holders = cascade::gui::muteHolders(s, x.muteOwnSoundFact, x.muteDataOnlyFact);   // ...or as OFF when only data decoders hold it: their silence is how things are (lane MU2)
        const bool opening = (s.audioFlags & FOXAPI_AUDIO_OPENING) != 0;
        const bool everOpened = (s.audioFlags & FOXAPI_AUDIO_EVER_OPENED) != 0;
        if (opening) { c.value = cascade::i18n::tr("OPENING"); c.detail = cascade::i18n::tr("waiting for the output device"); c.lines = {c.detail}; }
        else if (open) {
            c.value = muted ? cascade::i18n::tr("MUTED") : held ? cascade::gui::pluginHoldWord(holders) : cascade::i18n::tr("OPEN");
            c.tone = (muted || (held && !cascade::gui::holdersAreDataOnly(holders))) ? CardTone::Warn : held ? CardTone::Neutral : CardTone::Good;
            const std::string playing = s.audioPlayingPlugin[0] != '\0' ? cascade::core::formatText(cascade::i18n::tr("playing: %s"), s.audioPlayingPlugin) : cascade::core::formatText(cascade::i18n::tr("playing %s"), modeName(s.demodMode));
            c.detail = joinDot({s.sinkName, playing});
            c.lines = {s.sinkName};
            if (cascade::gui::pluginMuteDown(s)) { c.lines.push_back(cascade::core::formatText(cascade::i18n::tr("by %s"), s.audioMutedBy)); }
            if (s.audioPlayingPlugin[0] != '\0') { c.lines.push_back(cascade::core::formatText(cascade::i18n::tr("for %s"), s.audioPlayingPlugin)); }
            c.lines.push_back(playing);
        } else if (!running) { c.value = cascade::i18n::tr("STOPPED"); c.detail = s.sinkName; c.lines = {s.sinkName}; }
        else if (everOpened) { c.value = cascade::i18n::tr("STOPPED"); c.tone = CardTone::Err; c.detail = cascade::i18n::tr("the output stream stopped"); c.lines = {c.detail}; }
        else { c.value = cascade::i18n::tr("NO DEVICE"); c.tone = CardTone::Err; c.detail = cascade::i18n::tr("no output device was opened"); c.lines = {c.detail}; }
        cards.push_back(c);
    }
    {   // RECORDER
        StatusCardModel c;
        c.key = cascade::i18n::tr("RECORDER");
        const bool iq = (s.flags & FOXAPI_RX_RECORDING_IQ) != 0, audio = (s.flags & FOXAPI_RX_RECORDING_AUDIO) != 0;
        if (iq || audio) {
            c.value = !x.recorderValue.empty() ? x.recorderValue : (iq && audio ? cascade::i18n::tr("IQ + AUDIO") : iq ? "IQ" : cascade::i18n::tr("AUDIO"));   // "IQ" is radio vocabulary, not translated
            c.detail = x.recorderDetail;
            c.tone = CardTone::Err;
        } else { c.value = cascade::i18n::tr("off"); c.detail = cascade::i18n::tr("no file open"); }
        c.lines = {c.detail};
        cards.push_back(c);
    }
    {   // WEB
        StatusCardModel c;
        c.key = cascade::i18n::tr("WEB");
        if (!x.webRefused.empty()) { c.value = cascade::i18n::tr("REFUSED"); c.detail = x.webRefused; c.tone = CardTone::Err; }
        else if (s.flags & FOXAPI_RX_WEB_LISTENING) { c.value = cascade::core::formatText(cascade::i18n::tr("port %d"), x.webPort); c.detail = x.webBind; }
        else { c.value = cascade::i18n::tr("off"); c.detail = cascade::i18n::tr("not listening"); }
        c.lines = {c.detail};
        cards.push_back(c);
    }
    {   // UNDERRUNS
        StatusCardModel c;
        c.key = cascade::i18n::tr("UNDERRUNS");
        c.value = std::to_string(s.audioUnderruns);
        if (s.audioUnderruns == 0) { c.detail = cascade::i18n::tr("no callback has starved"); c.lines = {c.detail}; }
        else {
            c.tone = CardTone::Err;
            c.detail = cascade::i18n::tr("starved callbacks, since start");
            c.lines = {c.detail};
            if (s.audioRateHz > 0.0 && s.audioRingCapacityFrames > 0) {
                c.lines.push_back(cascade::core::formatText(cascade::i18n::tr("ring %.0f of %.0f ms"), 1000.0 * static_cast<double>(s.audioRingFrames) / s.audioRateHz,
                                      1000.0 * static_cast<double>(s.audioRingCapacityFrames) / s.audioRateHz));
            }
            if (s.audioPluginGaps > 0 || s.audioPlayingPlugin[0] != '\0') {
                c.lines.push_back(cascade::core::formatText(cascade::i18n::tr("plugin gaps %llu, %llu frames"), static_cast<unsigned long long>(s.audioPluginGaps), static_cast<unsigned long long>(s.audioPluginGapFrames)));
            }
        }
        cards.push_back(c);
    }
    return cards;
}

// ---- the output rate ----
void OutputRate::add(std::uint64_t total, std::int64_t nowMs) {
    samples_.push_back({total, nowMs});
    // drop the oldest while the window without it still spans at least two seconds (never below two samples)
    while (samples_.size() > 2 && (samples_.back().ms - samples_[1].ms) >= kWindowMs) { samples_.pop_front(); }
}
bool OutputRate::measured() const { return samples_.size() >= 2 && (samples_.back().ms - samples_.front().ms) >= kWindowMs; }
double OutputRate::perSecond() const {
    if (samples_.size() < 2) { return 0.0; }
    const double span = static_cast<double>(samples_.back().ms - samples_.front().ms) / 1000.0;
    if (!(span > 0.0)) { return 0.0; }
    const double lines = static_cast<double>(samples_.back().total) - static_cast<double>(samples_.front().total);
    return std::max(0.0, lines / span);
}
double OutputRate::meanSeconds() const {
    if (samples_.size() < 2) { return 0.0; }
    return static_cast<double>(samples_.back().ms - samples_.front().ms) / 1000.0;
}
void OutputRate::reset() { samples_.clear(); }

// ---- lines and hints ----
std::string rateLine(const FoxReceiverState& s) {
    return joinDot({fmtRate(s.sampleRateHz), cascade::core::formatText(cascade::i18n::tr("ch %s"), fmtKHz(s.channelRateHz).c_str()), cascade::core::formatText(cascade::i18n::tr("underruns %llu"), static_cast<unsigned long long>(s.audioUnderruns))});
}
std::string sourceLine(const FoxReceiverState& s, const std::string& band) { return joinDot({radioName(s.deviceName), band}); }
std::string modeHint(const FoxReceiverState& s) {
    return joinDot({cascade::core::formatText(cascade::i18n::tr("Passband %s"), fmtKHz(s.bandwidthHz).c_str()), cascade::core::formatText(cascade::i18n::tr("step %s"), fmtKHz(modeStepHz(s.demodMode)).c_str()), cascade::i18n::tr("more in Signal \xE2\x80\xBA Radio")});
}
std::string tuneHint(bool converterActive) {
    return converterActive ? std::string(cascade::i18n::tr("Scroll a digit to tune \xC2\xB7 click to type (T)"))
                           : std::string(cascade::i18n::tr("Scroll a digit to tune \xC2\xB7 click to type (T) \xC2\xB7 no converter"));
}
std::string biasHint(bool present, bool on) {
    if (!present) { return cascade::i18n::tr("No bias tee on this radio"); }
    return on ? std::string(cascade::i18n::tr("On \xC2\xB7 4.5 V on the cable")) : std::string(cascade::i18n::tr("Off \xC2\xB7 4.5 V on the cable \xC2\xB7 asks first"));
}
std::vector<int> bookmarkNameRows(const std::vector<BookmarkName>& marks, double widthPx, double charPx, int rows) {
    std::vector<int> out(marks.size(), -1);
    if (rows < 1) { rows = 1; }
    if (rows > kBookmarkNameMaxRows) { rows = kBookmarkNameMaxRows; }
    std::vector<std::vector<std::pair<double, double>>> placedByRow(static_cast<std::size_t>(rows));
    // favourites first (pass 0), then the rest, as AppWindow::drawBookmarkMarkers walks them
    for (int pass = 0; pass < 2; ++pass) {
        for (std::size_t i = 0; i < marks.size(); ++i) {
            const BookmarkName& b = marks[i];
            if ((pass == 0) != b.favourite || b.label.empty()) { continue; }
            const double x = b.pos * widthPx;
            const double a = x + 3.0, e = a + charPx * static_cast<double>(b.label.size());
            if (e > widthPx) { continue; }   // it would run off the right edge
            for (std::size_t r = 0; r < placedByRow.size(); ++r) {
                bool clash = false;
                for (const auto& p : placedByRow[r]) {
                    if (a < p.second + kBookmarkNameGapPx && e + kBookmarkNameGapPx > p.first) { clash = true; break; }
                }
                if (!clash) {
                    out[i] = static_cast<int>(r);
                    placedByRow[r].emplace_back(a, e);
                    break;
                }
            }
        }
    }
    return out;
}

std::string waterfallFootRight(const FoxReceiverState& s, const std::string& decoder) {
    if (!(s.flags & FOXAPI_RX_RUNNING)) { return cascade::i18n::tr("STOPPED"); }
    return joinDot({modeName(s.demodMode), decoder.empty() ? std::string(cascade::i18n::tr("receiving")) : cascade::core::formatText(cascade::i18n::tr("decoding: %s"), decoder.c_str())});
}

}  // namespace foxsdr::slinthost
