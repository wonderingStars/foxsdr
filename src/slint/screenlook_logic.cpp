// screenlook_logic.cpp - see screenlook_logic.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "screenlook_logic.hpp"

#include "spectrum_extras.hpp"   // kPaletteCount, kSpeedCount: the lists the Display body offers

#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace foxsdr::slintscreen {

namespace {

constexpr std::size_t kTextLimit = 512;     // the loader's cap on the setting (core/config.cpp): a text past it is dropped whole
constexpr std::size_t kZoomLimit = 200;     // a band plan's names are a few dozen bytes
constexpr double kStepMinHz = 1.0, kStepMaxHz = 1.0e7;
constexpr const char* kZoomField = "zoom=";
constexpr std::size_t kNetKindLimit = 16;   // the radio types' ids are short lower-case words

// A radio type's id: lower-case letters and digits, so nothing in it can end its field or look like another.
bool kindId(const std::string& s) {
    if (s.empty() || s.size() > kNetKindLimit) { return false; }
    for (const char ch : s) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9'))) { return false; }
    }
    return true;
}

bool number(const std::string& s, double& out) {
    if (s.empty()) { return false; }
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str() || *end != '\0' || !std::isfinite(v)) { return false; }
    out = v;
    return true;
}

// A whole number 0 .. count-1, or the value is left as it is.
void pick(const std::string& s, int count, int& out) {
    double v = 0.0;
    if (number(s, v) && v == std::floor(v) && v >= 0.0 && v < static_cast<double>(count)) { out = static_cast<int>(v); }
}

}  // namespace

std::string screenChoicesText(const ScreenChoices& c) {
    char head[160];
    std::snprintf(head, sizeof(head), "trace=%d;map=%d;speed=%d;stamps=%d;shape=%d;peaks=%d;step=%.10g", c.traceMode, c.palette, c.speed, c.stamps, c.shape, c.peaks, c.tuneStepHz);
    std::string out = head;
    if (kindId(c.netKind)) { out += ";netkind="; out += c.netKind; }   // before the zoom, which takes the rest of the text
    if (!c.zoom.empty() && c.zoom.size() <= kZoomLimit && out.size() + 1 + 5 + c.zoom.size() <= kTextLimit) { out += ';'; out += kZoomField; out += c.zoom; }
    return out;
}

ScreenChoices parseScreenChoices(const std::string& text, const ScreenChoices& defaults) {
    ScreenChoices c = defaults;
    std::size_t at = 0;
    while (at < text.size()) {
        if (text.compare(at, 5, kZoomField) == 0) {   // the last field: the rest of the text
            const std::string rest = text.substr(at + 5);
            if (rest.size() <= kZoomLimit) { c.zoom = rest; }
            break;
        }
        std::size_t end = text.find(';', at);
        if (end == std::string::npos) { end = text.size(); }
        const std::string piece = text.substr(at, end - at);
        at = end + 1;
        const std::size_t eq = piece.find('=');
        if (eq == std::string::npos) { continue; }
        const std::string key = piece.substr(0, eq), value = piece.substr(eq + 1);
        if (key == "trace") { pick(value, kTraceModeCount, c.traceMode); }
        else if (key == "map") { pick(value, foxsdr::slintextras::kPaletteCount, c.palette); }
        else if (key == "speed") { pick(value, foxsdr::slintextras::kSpeedCount, c.speed); }
        else if (key == "stamps") { pick(value, kStampModeCount, c.stamps); }
        else if (key == "shape") { pick(value, kTraceShapeCount, c.shape); }
        else if (key == "peaks") { pick(value, kPeakChoiceCount, c.peaks); }
        else if (key == "netkind") { if (kindId(value)) { c.netKind = value; } }
        else if (key == "step") { double v = 0.0; if (number(value, v) && v >= kStepMinHz && v <= kStepMaxHz) { c.tuneStepHz = v; } }
    }
    return c;
}

std::string zoomKeyOfBand(const std::string& name) { return "band:" + name; }

std::string zoomKeyAroundTuned(double widthHz) {
    char b[48];
    std::snprintf(b, sizeof(b), "near:%.0f", widthHz);
    return b;
}

int zoomChoiceOf(const std::vector<std::string>& keys, const std::string& saved) {
    if (saved.empty()) { return -1; }
    for (std::size_t i = 0; i < keys.size(); ++i) {
        if (keys[i] == saved) { return static_cast<int>(i); }
    }
    return -1;
}

int ZoomRestore::due(long tick, const std::vector<std::string>& keys) {
    if (saved_.empty()) { return -1; }
    if (first_ < 0) { first_ = tick; }
    if (tick - first_ > kWindowTicks) { saved_.clear(); return -1; }
    const int i = zoomChoiceOf(keys, saved_);
    if (i >= 0) { saved_.clear(); }
    return i;
}

}  // namespace foxsdr::slintscreen
