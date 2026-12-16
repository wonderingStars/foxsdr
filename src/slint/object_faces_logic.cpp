// object_faces_logic.cpp - see object_faces_logic.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "object_faces_logic.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>

namespace foxsdr::slintkit {

namespace {

bool finite(double v) { return std::isfinite(v); }

// numbers with a point whatever the locale: built from std::to_chars, never from the C locale
std::string fixed(double v, int decimals) {
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed, decimals);
    return std::string(buf, r.ptr);
}
std::string general(double v, int digits) {
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general, digits);
    return std::string(buf, r.ptr);
}
const char* const kMinus = "\xE2\x88\x92";   // U+2212, a real minus sign
std::string signedFixed(double v, int decimals, bool plus) {
    const std::string body = fixed(std::fabs(v), decimals);
    if (v < 0.0) { return std::string(kMinus) + body; }
    return (plus ? "+" : "") + body;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------------------
std::string formatDb(double v, int decimals, bool plus, const char* unit) {
    if (!finite(v)) { return {}; }
    return signedFixed(v, decimals, plus) + " " + unit;
}

CounterTubes counterTubes(double hz, bool reading) {
    CounterTubes t;
    t.digits.fill(' ');
    if (!reading || !finite(hz) || hz <= 0.0 || hz >= 1.0e12) { return t; }
    double whole = std::floor(hz + 0.5);
    std::string unit = "MHz";
    if (whole >= 1.0e9) { whole = std::floor(hz / 1000.0 + 0.5); unit = "GHz"; }
    if (whole < 1.0 || whole >= 1.0e9) { return t; }   // under half a hertz, or the last rounding carried past the tubes: not a reading
    long long v = static_cast<long long>(whole);
    for (int i = 8; i >= 0; --i) {
        t.digits[static_cast<std::size_t>(i)] = static_cast<char>('0' + v % 10);
        v /= 10;
    }
    // leading zeros are dark, but the units tube of the first group (the third) always shows
    for (std::size_t i = 0; i < 2 && t.digits[i] == '0'; ++i) { t.digits[i] = ' '; }
    t.unit = unit;
    t.lit = true;
    return t;
}

CounterReadouts counterReadouts(const double values[8], bool reading) {
    CounterReadouts r;
    if (!reading) { return r; }
    const auto val = [&](int i) { return finite(values[i]) ? values[i] : 0.0; };
    const auto hzFigure = [](double v) {
        if (v < 0.001) { return std::string("<0.001"); }
        return v >= 1000.0 ? fixed(v, 0) : general(v, 3);
    };
    if (val(1) > 0.0) { r.cell[0] = std::string("\xC2\xB1 ") + hzFigure(val(1)) + " Hz"; }
    if (val(2) > 0.0) { r.cell[1] = hzFigure(val(2)) + " Hz"; }
    if (val(3) != 0.0) { r.cell[2] = signedFixed(val(3), 0, false) + " dB"; }
    if (val(4) != 0.0) { r.cell[3] = signedFixed(val(4), 0, false) + " dBFS"; }
    if (val(5) != 0.0) { r.cell[4] = signedFixed(val(5), std::fabs(val(5)) < 1.0 ? 2 : 1, true) + " Hz/s"; }
    if (val(6) > 0.0) { r.cell[5] = std::string("\xC2\xB1 ") + general(val(6), 3) + " ppm"; }
    if (val(7) > 0.0) { r.gate = general(val(7), 3) + " s"; }
    return r;
}

// ---------------------------------------------------------------------------------------------------------------------------------
namespace {

const char* codeOf(char c) {
    switch (c) {
        case 'A': return ".-";     case 'B': return "-...";   case 'C': return "-.-.";   case 'D': return "-..";    case 'E': return ".";
        case 'F': return "..-.";   case 'G': return "--.";    case 'H': return "....";   case 'I': return "..";     case 'J': return ".---";
        case 'K': return "-.-";    case 'L': return ".-..";   case 'M': return "--";     case 'N': return "-.";     case 'O': return "---";
        case 'P': return ".--.";   case 'Q': return "--.-";   case 'R': return ".-.";    case 'S': return "...";    case 'T': return "-";
        case 'U': return "..-";    case 'V': return "...-";   case 'W': return ".--";    case 'X': return "-..-";   case 'Y': return "-.--";
        case 'Z': return "--..";
        case '0': return "-----";  case '1': return ".----";  case '2': return "..---";  case '3': return "...--";  case '4': return "....-";
        case '5': return ".....";  case '6': return "-....";  case '7': return "--...";  case '8': return "---..";  case '9': return "----.";
        case '.': return ".-.-.-"; case ',': return "--..--"; case '?': return "..--.."; case '/': return "-..-.";  case '=': return "-...-";
        case '-': return "-....-"; case '(': return "-.--.";  case ')': return "-.--.-"; case '\'': return ".----."; case '"': return ".-..-.";
        case ':': return "---..."; case ';': return "-.-.-."; case '@': return ".--.-."; case '+': return ".-.-.";   case '!': return "-.-.--";
        default: return nullptr;
    }
}

constexpr double kDot = 6.0, kDash = 18.0, kMarkGap = 4.0, kLetterGap = 14.0, kWordGap = 30.0, kBareLetter = 6.0;
constexpr std::size_t kTapeChars = 64;

}  // namespace

MorseTape morseTape(const std::string& text) {
    // the tail that fits: ASCII only (the half of a UTF-8 letter is not a character of the tape), upper case, any white space one word gap
    std::string s;
    for (const char raw : text) {
        const unsigned char u = static_cast<unsigned char>(raw);
        if (u >= 0x80u) { continue; }
        if (u == ' ' || u == '\t' || u == '\n' || u == '\r') { if (!s.empty() && s.back() != ' ') { s += ' '; } continue; }
        if (u < 0x20u || u == 0x7Fu) { continue; }
        s += static_cast<char>(std::toupper(u));
    }
    while (!s.empty() && s.back() == ' ') { s.pop_back(); }
    if (s.size() > kTapeChars) { s.erase(0, s.size() - kTapeChars); }
    while (!s.empty() && s.front() == ' ') { s.erase(0, 1); }

    // laid out left to right from 0, then the right end moved to 0
    MorseTape t;
    double x = 0.0;
    bool wordGap = false;
    bool first = true;
    for (const char c : s) {
        if (c == ' ') { wordGap = true; continue; }
        if (!first) { x += wordGap ? kWordGap : kLetterGap; }
        first = false;
        wordGap = false;
        const double start = x;
        const char* code = codeOf(c);
        if (code == nullptr) {
            x += kBareLetter;
        } else {
            for (const char* p = code; *p != '\0'; ++p) {
                if (p != code) { x += kMarkGap; }
                const double w = *p == '-' ? kDash : kDot;
                t.marks.push_back({x, w});
                x += w;
            }
        }
        t.letters.push_back({(start + x) / 2.0, std::string(1, c)});
    }
    t.length = x;
    for (TapeMark& m : t.marks) { m.x -= x; }
    for (TapeLetter& l : t.letters) { l.x -= x; }
    return t;
}

// ---------------------------------------------------------------------------------------------------------------------------------
void StripHistory::trim(std::int64_t nowMs) {
    for (auto& q : pts_) {
        while (!q.empty() && (q.front().t < nowMs - kSpanMs || q.size() > kMaxPoints)) { q.pop_front(); }
    }
}

void StripHistory::sample(std::int64_t nowMs, const std::array<std::string, kPens>& names, const std::array<double, kPens>& levels) {
    if (names != names_) {
        clear();
        names_ = names;
    }
    if (any_ && (nowMs < last_ || nowMs - last_ < kSampleMs)) { return; }
    bool took = false;
    for (int i = 0; i < kPens; ++i) {
        const std::size_t k = static_cast<std::size_t>(i);
        if (names[k].empty() || !finite(levels[k]) || levels[k] == 0.0) { continue; }
        pts_[k].push_back({nowMs, levels[k]});
        took = true;
    }
    if (took) { last_ = nowMs; any_ = true; }
    trim(nowMs);
}

void StripHistory::clear() {
    for (auto& q : pts_) { q.clear(); }
    names_ = {};
    last_ = -1;
    any_ = false;
}

std::size_t StripHistory::count(int pen) const { return pen >= 0 && pen < kPens ? pts_[static_cast<std::size_t>(pen)].size() : 0u; }
std::int64_t StripHistory::oldest(int pen) const {
    return count(pen) == 0u ? -1 : pts_[static_cast<std::size_t>(pen)].front().t;
}

bool StripHistory::change(int pen, std::int64_t nowMs, double& db) const {
    if (count(pen) == 0u) { return false; }
    const auto& q = pts_[static_cast<std::size_t>(pen)];
    const std::int64_t from = nowMs - kStepWindowMs;
    const Point* old = nullptr;
    for (const Point& p : q) { if (p.t >= from) { old = &p; break; } }
    if (old == nullptr) { return false; }
    const Point& newest = q.back();
    // five minutes of trace: the oldest point of the window lies a full window (less one sample interval) behind the newest, and the newest is recent
    if (newest.t - old->t < kStepWindowMs - kSampleMs) { return false; }
    if (nowMs - newest.t > kStepWindowMs) { return false; }
    db = newest.v - old->v;
    return true;
}

bool StripHistory::step(int pen, std::int64_t nowMs) const {
    double db = 0.0;
    return change(pen, nowMs, db) && std::fabs(db) >= kStepDb;
}

StripScale StripHistory::scale(std::int64_t nowMs) const {
    double lo = 1.0e300, hi = -1.0e300;
    for (const auto& q : pts_) {
        for (const Point& p : q) { if (p.t >= nowMs - kSpanMs) { lo = std::min(lo, p.v); hi = std::max(hi, p.v); } }
    }
    if (lo > hi) { return StripScale{}; }
    lo -= 3.0;
    hi += 3.0;
    if (hi - lo < 12.0) {
        const double mid = (hi + lo) / 2.0;
        lo = mid - 6.0;
        hi = mid + 6.0;
    }
    return StripScale{lo, hi};
}

std::string StripHistory::path(int pen, std::int64_t nowMs, const StripScale& sc, double w, double h) const {
    if (count(pen) < 2u || !(sc.hi > sc.lo)) { return {}; }
    std::string out;
    bool first = true;
    for (const Point& p : pts_[static_cast<std::size_t>(pen)]) {
        const double age = static_cast<double>(nowMs - p.t);
        if (age > static_cast<double>(kSpanMs) || age < 0.0) { continue; }
        const double x = (1.0 - age / static_cast<double>(kSpanMs)) * w;
        const double y = h - std::clamp((p.v - sc.lo) / (sc.hi - sc.lo), 0.0, 1.0) * h;
        out += first ? "M " : " L ";
        out += fixed(x, 1) + " " + fixed(y, 1);
        first = false;
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------------------
std::string formatFigure(double v) {
    if (!finite(v)) { return {}; }
    if (v == 0.0) { return "0"; }
    // six significant digits, but never fewer than the whole-number digits (so a nine-figure frequency keeps every hertz); built from the 64-bit value, never a float
    const int e = static_cast<int>(std::floor(std::log10(std::fabs(v))));
    const int sig = std::min(15, std::max(6, e + 1));
    int decimals = std::max(0, sig - 1 - e);
    decimals = std::min(decimals, 20);
    std::string s = fixed(v, decimals);
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') { s.pop_back(); }
        if (!s.empty() && s.back() == '.') { s.pop_back(); }
    }
    if (s == "-0" || s.empty()) { return "0"; }
    return s;
}

MeterCells meterCells(double reading) {
    MeterCells m;
    if (!(reading >= 0.0)) { return m; }
    if (reading > 99999999.0) { m.over = true; return m; }
    const long long v = static_cast<long long>(reading + 0.5);
    m.cells = v >= 10000000 ? 8 : 7;
    const std::string s = std::to_string(v);
    m.digits = std::string(s.size() < static_cast<std::size_t>(m.cells) ? static_cast<std::size_t>(m.cells) - s.size() : 0, '0') + s;
    return m;
}

std::array<std::string, 8> genericFigures(const double values[8]) {
    std::array<std::string, 8> o;
    for (std::size_t i = 0; i < 8; ++i) { o[i] = formatFigure(values[i]); }
    return o;
}

int radioSegments(double levelDb) {
    if (!finite(levelDb) || levelDb == 0.0) { return -1; }
    const long n = std::lround((levelDb + 70.0) / 60.0 * 20.0);
    return static_cast<int>(std::min(20L, std::max(0L, n)));
}

std::string radioSignalText(double levelDb) {
    if (!finite(levelDb) || levelDb == 0.0) { return {}; }
    return formatDb(levelDb, 0, false, "dBFS");
}

std::string radioSnrNote(double snrDb, bool locked) {
    if (!locked || !finite(snrDb) || snrDb <= 0.0) { return {}; }
    return "SNR " + fixed(std::floor(snrDb + 0.5), 0) + " dB";
}

std::string radioLine(const std::string& block, const std::string& mode, double kbps) {
    std::string out = block;
    const auto add = [&](const std::string& part) { if (!part.empty()) { out += out.empty() ? "" : "  "; out += part; } };
    add(mode);
    if (finite(kbps) && kbps >= 0.5 && kbps < 100000.0) { add(std::to_string(std::llround(kbps)) + " kbit/s"); }
    return out;
}

}  // namespace foxsdr::slintkit
