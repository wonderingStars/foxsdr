// object_faces_logic.hpp - WHAT THE OBJECT FACES ARE FED (lane OB1, 0.99.121): the pure parts of the COUNTER, MORSE, STRIP_CHART and RADIO instrument faces. A face
// is drawn by src/slint/ui/instruments.slint from plain values; everything that needs a rule - the nine tubes of a counter, the dots and dashes of a tape, the
// strip chart's history and its STEP judgement, the radio's bars - is stated here once, over plain data, and tested without a window
// (tests/test_slint_host_object_faces.cpp). No Slint type and no engine header appears here.
//
// THE RULES (each is a test):
//   - a value the plugin has no reading for arrives as 0 (a text as ""), and the face shows it BLANK, never as a zero;
//   - nothing the plugin did not say is drawn: a refusal leaves the tubes dark, a pen with no name has no trace, a clock nobody stated is not a number;
//   - the strip chart's history is the HOST's: sampled against an injected clock (so the tests need no waiting), bounded to an hour and 720 points a pen, cleared
//     when the plugin stops (it has nothing to say) and when the pens are renamed (a trace belongs to its name), and a STEP is judged by the host: a move of
//     3 dB or more between now and the oldest point of the last five minutes, with no judgement before there are five minutes of trace.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace foxsdr::slintkit {

// ---- shared ----
// A figure with a unit, a real minus sign and an optional plus: formatDb(-38, 0, false, "dBFS") = "-38 dBFS" (the sign is U+2212), formatDb(4.06, 1, true, "dB") = "+4.1 dB".
// A value that is not a number is "" (the face draws dashes).
std::string formatDb(double v, int decimals, bool plus, const char* unit);

// ---- COUNTER (kind 9) ----
// The nine tubes: one character each, '0'..'9' lit or ' ' dark. A frequency below 1 GHz reads MHz . kHz . Hz (the integer Hz, nine digits); from 1 GHz it reads GHz . MHz . kHz.
// Leading zeros are dark except the units tube of the first group. No reading, a refusal, NaN, infinity, zero, a negative figure or one past 1 THz: all nine dark, no unit.
struct CounterTubes {
    std::array<char, 9> digits{};
    std::string unit;        // "MHz", "GHz" or "" while dark
    bool lit = false;
};
CounterTubes counterTubes(double hz, bool reading);

// The six readouts (precision, scatter, C/N, level, drift, clock) and the gate, as the face prints them, from the ABI's value slots (counter slot map: values[1] precision Hz,
// [2] scatter Hz, [3] C/N dB, [4] level dBFS, [5] drift Hz/s, [6] stated clock tolerance ppm, [7] gate s). A slot of 0, a NaN or an infinity is "" (the face draws dashes).
struct CounterReadouts {
    std::array<std::string, 6> cell;
    std::string gate;
};
CounterReadouts counterReadouts(const double values[8], bool reading);

// ---- MORSE (kind 11) ----
// The tape, laid out in pixels from its RIGHT end (the newest letter ends at x = 0, everything older lies at x < 0): every dot and dash, and the letter under its own marks.
struct TapeMark { double x = 0.0; double w = 0.0; };
struct TapeLetter { double x = 0.0; std::string text; };   // x: the middle of the letter's marks
struct MorseTape {
    std::vector<TapeMark> marks;
    std::vector<TapeLetter> letters;
    double length = 0.0;     // from the first mark to the right end
};
MorseTape morseTape(const std::string& text);

// ---- STRIP_CHART (kind 12) ----
struct StripScale { double lo = -60.0; double hi = -20.0; };
class StripHistory {
public:
    static constexpr int kPens = 4;
    static constexpr std::int64_t kSpanMs = 3600 * 1000;       // one hour is kept and shown
    static constexpr std::int64_t kSampleMs = 5000;            // at most one point in five seconds (so at most 720 in an hour)
    static constexpr std::size_t kMaxPoints = 720;
    static constexpr std::int64_t kStepWindowMs = 5 * 60 * 1000;
    static constexpr double kStepDb = 3.0;

    // One sample of the four pens at nowMs (the injected clock). A pen with no name, a level of 0 ("none yet") or a level that is not a number has no point.
    // Different names than before clear the trace first. A sample earlier than the last one kept, or within kSampleMs of it, is dropped.
    void sample(std::int64_t nowMs, const std::array<std::string, kPens>& names, const std::array<double, kPens>& levels);
    void clear();
    std::size_t count(int pen) const;
    std::int64_t oldest(int pen) const;                            // the time of the oldest point kept, -1 when none
    // The move of the pen's level between now and the oldest point of the last five minutes; false (no figure) before there are five minutes of trace or when the pen has nothing recent.
    bool change(int pen, std::int64_t nowMs, double& db) const;
    bool step(int pen, std::int64_t nowMs) const;                  // change() true and |change| >= 3 dB
    StripScale scale(std::int64_t nowMs) const;                    // the level range of the hour shown, padded by 3 dB, never narrower than 12 dB
    // The pen as an SVG path ("M x y L x y ..."), x across `w` for the hour ending at nowMs, y down `h` by `sc`; "" with fewer than two points. Numbers use a point.
    std::string path(int pen, std::int64_t nowMs, const StripScale& sc, double w, double h) const;

private:
    struct Point { std::int64_t t; double v; };
    std::array<std::string, kPens> names_{};
    std::array<std::deque<Point>, kPens> pts_{};
    std::int64_t last_ = -1;
    bool any_ = false;
    void trim(std::int64_t nowMs);
};

// ---- GENERIC readout (the Expert panel) ----
// A slot's figure as text, made from the 64-bit value (the window's own float arithmetic lost a nine-figure frequency by 19 Hz: 0.99.121, lane OB3): at least six significant
// digits and never fewer than the integer digits, no exponent, no trailing zeros, a point whatever the locale; "0" for zero; "" for a value that is not a number.
std::string formatFigure(double v);
std::array<std::string, 8> genericFigures(const double values[8]);

// ---- METER (kind 7, the Expert face) ----
// The register as the cells the face shows, made from the 64-bit reading: seven cells, eight from 10 000 000, zero padded; past eight figures it is OVER and no figure.
// A negative reading or one that is not a number: no figure. (0.99.122: the face took a 32-bit float, so a count above 16 777 216 was shown rounded.)
struct MeterCells {
    std::string digits;
    int cells = 7;
    bool over = false;
};
MeterCells meterCells(double reading);

// ---- RADIO (kind 10) ----
// THE SIGNAL METER (owner, 9 Dec 2026: "make it prominent"): the received level in dBFS (slot values[3], measured before any lock) lit as 0..20 segments over the
// engraving -70 to -10 dBFS (an engraving, not a calibrated measurement). -1 = no level (the plugin's 0 = "not measured", or not a number).
int radioSegments(double levelDb);
// The meter's figure, "-31 dBFS" with a real minus sign; "" when there is no level.
std::string radioSignalText(double levelDb);
// The SNR, a different figure that exists only once locked: "SNR 22 dB"; "" before the lock or when it is not a number (never made up).
std::string radioSnrNote(double snrDb, bool locked);
// "12B  DAB+  96 kbit/s": the block, the mode and the bit rate, two spaces apart, a part the plugin did not give left out.
std::string radioLine(const std::string& block, const std::string& mode, double kbps);

}  // namespace foxsdr::slintkit
