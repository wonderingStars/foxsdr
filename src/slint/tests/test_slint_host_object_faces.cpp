// The object faces' pure logic (src/slint/object_faces_logic.cpp, lane OB1 of 0.99.121): what the COUNTER, MORSE, STRIP_CHART and RADIO faces are fed.
//   - the counter's nine tubes (leading zeros dark, the decimal groups, GHz past 1 GHz, nothing for a refusal) and its six readouts (a value the plugin
//     has no reading for is blank, never a zero),
//   - the Morse tape (every letter's dots and dashes, a word gap, a character with no code, bytes that are not ASCII),
//   - the strip chart's history (bounded to an hour and 720 points a pen, sampled on an injected clock, cleared on stop and when the pens are renamed, the
//     STEP judged over five minutes at 3 dB, the path the pen is drawn with),
//   - the radio's bars and its block / mode / bit-rate line.
// No Slint and no engine: plain functions over plain data.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "object_faces_logic.hpp"
#include "test_check.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace foxsdr::slintkit;

namespace {

#define CHECK_EQ(a, b) do { ++g_checksRun; const long long va_ = static_cast<long long>(a), vb_ = static_cast<long long>(b); if (va_ != vb_) { ++g_checksFailed; std::printf("FAIL %s:%d  %s = %lld, wanted %lld\n", __FILE__, __LINE__, #a, va_, vb_); } } while (0)
#define EQS(a, b) do { ++g_checksRun; const std::string got_ = (a); if (got_ != std::string(b)) { ++g_checksFailed; std::printf("FAIL %s:%d  %s\n      got:  [%s]\n      want: [%s]\n", __FILE__, __LINE__, #a, got_.c_str(), std::string(b).c_str()); } } while (0)

std::string digitsOf(const CounterTubes& t) { return std::string(t.digits.begin(), t.digits.end()); }

void counter() {
    // a reading: nine tubes, MHz . kHz . Hz, leading zeros dark
    CounterTubes t = counterTubes(145500012.0, true);
    EQS(digitsOf(t), "145500012");
    EQS(t.unit, "MHz");
    CHECK(t.lit);
    // below 100 MHz the leading tubes are dark, but the units-of-MHz tube is always lit
    EQS(digitsOf(counterTubes(7100000.0, true)), "  7100000");
    EQS(digitsOf(counterTubes(455000.0, true)), "  0455000");
    EQS(digitsOf(counterTubes(10.0, true)), "  0000010");
    // the Hz rounds
    EQS(digitsOf(counterTubes(14074000.4, true)), " 14074000");
    EQS(digitsOf(counterTubes(14074000.6, true)), " 14074001");
    // from 1 GHz the tubes read GHz . MHz . kHz
    t = counterTubes(1296000500.0, true);
    EQS(digitsOf(t), "  1296001");
    EQS(t.unit, "GHz");
    // a refusal, nothing heard, NaN, infinity, a negative frequency and absurd ones: no tube lit, no unit
    for (const double bad : {0.0, -5.0, std::nan(""), HUGE_VAL, -HUGE_VAL, 1.0e12, 1.0e300}) {
        const CounterTubes b = counterTubes(bad, true);
        EQS(digitsOf(b), "         ");
        CHECK(!b.lit);
        EQS(b.unit, "");
    }
    // no reading at all (the plugin has nothing to say, or it refused): the same
    EQS(digitsOf(counterTubes(145500012.0, false)), "         ");
    CHECK(!counterTubes(145500012.0, false).lit);
}

void readouts() {
    const double v[8] = {145500012.0, 0.4, 0.6, 38.0, -42.0, 0.1, 5.0, 1.0};
    CounterReadouts r = counterReadouts(v, true);
    EQS(r.cell[0], "\xC2\xB1 0.4 Hz");              // PRECISION: the fit-only 1 sigma
    EQS(r.cell[1], "0.6 Hz");                       // SCATTER
    EQS(r.cell[2], "38 dB");                        // C/N
    EQS(r.cell[3], "\xE2\x88\x92" "42 dBFS");       // LEVEL: a real minus sign
    EQS(r.cell[4], "+0.10 Hz/s");                   // DRIFT: signed
    EQS(r.cell[5], "\xC2\xB1 5 ppm");               // CLOCK: the tolerance the user stated
    EQS(r.gate, "1 s");
    // a value the plugin has no reading for stays 0 and is BLANK: scatter before the third reading, a clock tolerance nobody stated, a gate not known
    const double none[8] = {145500012.0, 0.4, 0.0, 38.0, -42.0, 0.0, 0.0, 0.0};
    r = counterReadouts(none, true);
    EQS(r.cell[0], "\xC2\xB1 0.4 Hz");
    EQS(r.cell[1], "");
    EQS(r.cell[4], "");
    EQS(r.cell[5], "");
    EQS(r.gate, "");
    // a negative drift
    const double down[8] = {1e6, 0.4, 0.6, 38.0, -42.0, -3.26, 0.0, 0.5};
    r = counterReadouts(down, true);
    EQS(r.cell[4], "\xE2\x88\x92" "3.3 Hz/s");
    EQS(r.gate, "0.5 s");
    // large and tiny precisions
    const double big[8] = {1e6, 1234.0, 0.0004, 0, 0, 0, 0, 10.0};
    r = counterReadouts(big, true);
    EQS(r.cell[0], "\xC2\xB1 1234 Hz");
    EQS(r.cell[1], "<0.001 Hz");
    EQS(r.gate, "10 s");
    // without a held reading nothing is shown, whatever the slots hold
    r = counterReadouts(v, false);
    for (const std::string& c : r.cell) { EQS(c, ""); }
    EQS(r.gate, "");
    // garbage in a slot is blank, never "nan"
    const double junk[8] = {std::nan(""), HUGE_VAL, -HUGE_VAL, std::nan(""), HUGE_VAL, std::nan(""), HUGE_VAL, std::nan("")};
    r = counterReadouts(junk, true);
    for (const std::string& c : r.cell) { EQS(c, ""); }
    EQS(r.gate, "");
}

void morse() {
    // C Q: -.-. --.-
    MorseTape t = morseTape("CQ");
    CHECK_EQ(t.letters.size(), static_cast<std::size_t>(2));
    CHECK_EQ(t.marks.size(), static_cast<std::size_t>(8));
    EQS(t.letters[0].text, "C");
    EQS(t.letters[1].text, "Q");
    // the newest letter ends at the right edge (x = 0), everything older lies to its left (x < 0), nothing overlaps
    CHECK_NEAR(t.marks.back().x + t.marks.back().w, 0.0, 1e-9);
    for (std::size_t i = 1; i < t.marks.size(); ++i) { CHECK(t.marks[i].x >= t.marks[i - 1].x + t.marks[i - 1].w); }
    // a dash is three dots long
    CHECK_NEAR(t.marks[0].w, 3.0 * t.marks[1].w, 1e-9);
    // letters sit under their own marks
    for (const TapeLetter& l : t.letters) { CHECK(l.x < 1.0); CHECK(l.x > -t.length - 1.0); }
    CHECK(t.letters[0].x < t.letters[1].x);
    CHECK(t.length > 0.0);

    // a word gap is wider than a letter gap
    const MorseTape two = morseTape("E E");
    CHECK_EQ(two.marks.size(), static_cast<std::size_t>(2));
    const MorseTape adj = morseTape("EE");
    const double wordGap = two.marks[1].x - (two.marks[0].x + two.marks[0].w);
    const double letterGap = adj.marks[1].x - (adj.marks[0].x + adj.marks[0].w);
    CHECK(wordGap > letterGap);
    CHECK(letterGap > 0.0);
    // lower case is the same, digits and punctuation have codes
    CHECK_EQ(morseTape("cq").marks.size(), static_cast<std::size_t>(8));
    CHECK_EQ(morseTape("0").marks.size(), static_cast<std::size_t>(5));
    CHECK_EQ(morseTape("5").marks.size(), static_cast<std::size_t>(5));
    CHECK_EQ(morseTape("?").marks.size(), static_cast<std::size_t>(6));
    CHECK_EQ(morseTape("/").marks.size(), static_cast<std::size_t>(5));
    CHECK_EQ(morseTape("AR").marks.size(), static_cast<std::size_t>(2 + 3));
    // a character with no code keeps its place on the tape as a bare letter; a space, a tab or a newline is a gap and nothing else
    MorseTape odd = morseTape("A#B");
    CHECK_EQ(odd.letters.size(), static_cast<std::size_t>(3));
    CHECK_EQ(odd.marks.size(), static_cast<std::size_t>(2 + 4));
    CHECK_EQ(morseTape(" \t\n ").letters.size(), static_cast<std::size_t>(0));
    // bytes that are not ASCII (the half of a UTF-8 letter) are dropped, not drawn as garbage
    CHECK_EQ(morseTape("A\xC3\xA9" "B").letters.size(), static_cast<std::size_t>(2));
    // nothing decoded yet: an empty tape
    const MorseTape empty = morseTape("");
    CHECK(empty.marks.empty() && empty.letters.empty());
    CHECK_NEAR(empty.length, 0.0, 1e-9);
    // the tail is bounded: the text is at most 63 bytes, so at most 63 letters
    CHECK_EQ(morseTape(std::string(200, 'E')).letters.size(), static_cast<std::size_t>(64));
}

constexpr std::int64_t kMin = 60 * 1000;

void history() {
    StripHistory h;
    const std::array<std::string, 4> names = {"A", "B", "", ""};
    // no pen is named: nothing is kept
    h.sample(0, {"", "", "", ""}, {-40, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(0));
    // a level of 0 is "none yet": a gap, not a point
    h.sample(0, names, {0, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(0));
    CHECK_EQ(h.count(1), static_cast<std::size_t>(1));
    // a pen without a name has no trace even if the plugin left a level in its slot
    h.sample(5000, names, {-40, -41, -50, -50});
    CHECK_EQ(h.count(2), static_cast<std::size_t>(0));
    CHECK_EQ(h.count(0), static_cast<std::size_t>(1));
    // sampled on the injected clock, at most one point per five seconds
    h.sample(6000, names, {-40, -41, 0, 0});
    h.sample(9999, names, {-40, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(1));
    h.sample(10000, names, {-40, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(2));
    // garbage is not a point
    h.sample(20000, names, {std::nan(""), HUGE_VAL, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(2));
    // time going backwards (the injected clock jumped) is not a point and does not corrupt the trace
    h.sample(1000, names, {-40, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(2));
    // the pens renamed: the old trace is gone
    h.sample(30000, {"A", "C", "", ""}, {-40, -41, 0, 0});
    CHECK_EQ(h.count(0), static_cast<std::size_t>(1));
    CHECK_EQ(h.count(1), static_cast<std::size_t>(1));
    // stopped: cleared
    h.clear();
    CHECK_EQ(h.count(0), static_cast<std::size_t>(0));
    CHECK_EQ(h.count(1), static_cast<std::size_t>(0));
}

void bounds() {
    StripHistory h;
    const std::array<std::string, 4> names = {"A", "", "", ""};
    // one sample every five seconds for three hours: at most 720 points, none older than an hour
    std::int64_t now = 0;
    for (int i = 0; i < 3 * 720; ++i) { now = static_cast<std::int64_t>(i) * 5000; h.sample(now, names, {-40.0, 0, 0, 0}); }
    CHECK(h.count(0) <= static_cast<std::size_t>(720));
    CHECK(h.count(0) >= static_cast<std::size_t>(719));
    CHECK(h.oldest(0) >= now - 3600 * 1000);
    // and one sample a second does not fill it faster than the five-second rule allows
    StripHistory fast;
    for (int i = 0; i < 4000; ++i) { fast.sample(static_cast<std::int64_t>(i) * 1000, names, {-40.0, 0, 0, 0}); }
    CHECK(fast.count(0) <= static_cast<std::size_t>(720));
}

void step() {
    const std::array<std::string, 4> names = {"A", "B", "C", ""};
    // a flat trace for ten minutes: no step; carrier B rises 4 dB in the last minute; C falls 2 dB
    StripHistory h;
    for (std::int64_t t = 0; t <= 10 * kMin; t += 5000) {
        const double b = t > 9 * kMin ? -41.0 + 4.0 * static_cast<double>(t - 9 * kMin) / static_cast<double>(kMin) : -41.0;
        h.sample(t, names, {-40.0, b, -50.0 - 2.0 * static_cast<double>(t) / static_cast<double>(10 * kMin), 0});
    }
    const std::int64_t now = 10 * kMin;
    double db = 0;
    CHECK(h.change(0, now, db)); CHECK_NEAR(db, 0.0, 1e-9); CHECK(!h.step(0, now));
    CHECK(h.change(1, now, db)); CHECK_NEAR(db, 4.0, 0.05); CHECK(h.step(1, now));
    CHECK(h.change(2, now, db)); CHECK(db < 0.0); CHECK(!h.step(2, now));   // -2 dB over 10 min, about -1 dB over the last five
    // a pen with no name has nothing to judge
    CHECK(!h.change(3, now, db)); CHECK(!h.step(3, now));

    // before five minutes of trace there is no judgement, however big the move
    StripHistory young;
    for (std::int64_t t = 0; t <= 4 * kMin; t += 5000) { young.sample(t, names, {-40.0 + 10.0 * static_cast<double>(t) / static_cast<double>(4 * kMin), 0, 0, 0}); }
    CHECK(!young.change(0, 4 * kMin, db));
    CHECK(!young.step(0, 4 * kMin));
    // at exactly five minutes it can judge
    young.sample(5 * kMin, names, {-30.0, 0, 0, 0});
    CHECK(young.change(0, 5 * kMin, db));
    CHECK_NEAR(db, 10.0, 0.01);
    CHECK(young.step(0, 5 * kMin));

    // a drop of 3 dB is a step too (the sign is the card's), and 2.9 dB is not
    StripHistory d;
    for (std::int64_t t = 0; t <= 6 * kMin; t += 5000) { d.sample(t, names, {t >= 5 * kMin ? -43.0 : -40.0, t >= 5 * kMin ? -42.9 : -40.0, 0, 0}); }
    CHECK(d.step(0, 6 * kMin)); CHECK(d.change(0, 6 * kMin, db)); CHECK_NEAR(db, -3.0, 0.01);
    CHECK(!d.step(1, 6 * kMin)); CHECK(d.change(1, 6 * kMin, db)); CHECK_NEAR(db, -2.9, 0.01);

    // a trace that goes stale (no sample for a long time) is not judged against a clock that has moved on
    CHECK(!h.step(1, now + 30 * kMin));
    // cleared on stop: no judgement
    h.clear();
    CHECK(!h.step(1, now));
}

void paths() {
    StripHistory h;
    const std::array<std::string, 4> names = {"A", "B", "", ""};
    for (std::int64_t t = 0; t <= 30 * kMin; t += 30000) { h.sample(t, names, {-40.0, -50.0 + static_cast<double>(t) / static_cast<double>(kMin) * 0.2, 0, 0}); }
    const std::int64_t now = 30 * kMin;
    const StripScale sc = h.scale(now);
    CHECK(sc.hi - sc.lo >= 12.0);                 // never a span so small that noise fills the chart
    CHECK(sc.lo <= -50.0 && sc.hi >= -40.0);      // both pens fit
    const std::string a = h.path(0, now, sc, 1000.0, 300.0);
    CHECK(a.size() > 10);
    CHECK(a.rfind("M ", 0) == 0);
    CHECK(a.find(" L ") != std::string::npos);
    // the newest point is at the right edge (the chart ends at "now"), and the 30 minutes shown start half way along
    const std::size_t lastL = a.rfind("L ");
    CHECK(lastL != std::string::npos);
    const double lastX = std::atof(a.c_str() + lastL + 2);
    CHECK_NEAR(lastX, 1000.0, 0.5);
    const double firstX = std::atof(a.c_str() + 2);
    CHECK_NEAR(firstX, 500.0, 1.0);
    // a pen that has nothing, or one point only, draws nothing
    CHECK(h.path(2, now, sc, 1000.0, 300.0).empty());
    StripHistory one;
    one.sample(0, names, {-40.0, 0, 0, 0});
    CHECK(one.path(0, 0, one.scale(0), 1000.0, 300.0).empty());
    // the numbers use a point, whatever the locale
    CHECK(a.find(',') == std::string::npos);
    // an empty history still has a usable scale
    StripHistory none;
    const StripScale s0 = none.scale(0);
    CHECK(s0.hi > s0.lo);
}

void formatting() {
    EQS(formatDb(-38.0, 0, false, "dBFS"), "\xE2\x88\x92" "38 dBFS");
    EQS(formatDb(4.06, 1, true, "dB"), "+4.1 dB");
    EQS(formatDb(0.0, 1, true, "dB"), "+0.0 dB");   // a real zero change is a figure; the caller decides when 0 means "none"
    EQS(formatDb(24.0, 0, false, "dB"), "24 dB");
    EQS(formatDb(std::nan(""), 1, true, "dB"), "");
    EQS(formatDb(HUGE_VAL, 1, true, "dB"), "");
}

// The GENERIC readout's figure (the Expert panel). THE FAULT: the figures went to the window as 32-bit floats and were printed by the window's own arithmetic, so a
// frequency counter's 145500012.0 Hz read 145499993.08912116 (19 Hz wrong). oldWindowFigure() is that arithmetic, kept here as the proof of the cause.
std::string oldWindowFigure(double v) {
    const float f = static_cast<float>(v);                                            // the slot crossed into the window as a float
    if (f == 0.0f) { return "0"; }
    const float scale = std::pow(10.0f, 5.0f - std::floor(std::log10(std::fabs(f))));   // g6 in instruments.slint: Math.pow(10, 5 - floor(log10|v|))
    const float r = std::round(f * scale) / scale;
    char b[64];
    std::snprintf(b, sizeof b, "%.8f", static_cast<double>(r));
    return b;
}

void figures() {
    // THE CAUSE, reproduced: the window's own way of printing is wrong for a nine-figure frequency, and a 32-bit float cannot even hold it
    CHECK(oldWindowFigure(145500012.0).rfind("145500012", 0) != 0);
    CHECK(static_cast<double>(static_cast<float>(145500012.0)) != 145500012.0);
    // THE FIX: the figure is made from the 64-bit value and handed over as text. Integer digits are never dropped; at least six significant digits
    EQS(formatFigure(145500012.0), "145500012");
    EQS(formatFigure(145500012.4), "145500012");
    EQS(formatFigure(-145500012.0), "-145500012");
    EQS(formatFigure(1234567890123.0), "1234567890123");
    EQS(formatFigure(14074000.0), "14074000");
    EQS(formatFigure(12.3456789), "12.3457");
    EQS(formatFigure(-38.25), "-38.25");
    EQS(formatFigure(0.5), "0.5");
    EQS(formatFigure(0.000123456789), "0.000123457");
    EQS(formatFigure(100.0), "100");
    EQS(formatFigure(0.0), "0");
    EQS(formatFigure(-0.0), "0");
    EQS(formatFigure(999999.5), "1000000");                       // a rounding that carries
    EQS(formatFigure(std::nan("")), "");
    EQS(formatFigure(HUGE_VAL), "");
    EQS(formatFigure(-HUGE_VAL), "");
    CHECK(formatFigure(1.5).find(',') == std::string::npos);      // a point, whatever the locale
    // every slot, as the publisher feeds the window
    const double v[8] = {145500012.0, 0.4, 0.0, 38.0, -42.0, 0.1, 5.0, 1.0};
    const std::array<std::string, 8> f = genericFigures(v);
    EQS(f[0], "145500012");
    EQS(f[1], "0.4");
    EQS(f[2], "0");
    EQS(f[4], "-42");
    EQS(f[7], "1");
}

void radio() {
    // THE SIGNAL METER (owner, 9 Dec 2026): the received LEVEL in dBFS lights 0..20 segments over the engraving -70 to -10 dBFS (an engraving, not a measurement); -1 = no level
    CHECK_EQ(radioSegments(-70.0), 0);
    CHECK_EQ(radioSegments(-10.0), 20);
    CHECK_EQ(radioSegments(-40.0), 10);
    CHECK_EQ(radioSegments(-31.0), 13);
    CHECK_EQ(radioSegments(-120.0), 0);       // far below the engraving: a level, no segment lit
    CHECK_EQ(radioSegments(-1.0), 20);        // pinned to the last segment
    CHECK_EQ(radioSegments(0.0), -1);         // 0 is the plugin's "not measured", never a figure
    CHECK_EQ(radioSegments(std::nan("")), -1);
    CHECK_EQ(radioSegments(HUGE_VAL), -1);
    EQS(radioSignalText(-31.0), "\xE2\x88\x92" "31 dBFS");
    EQS(radioSignalText(-31.4), "\xE2\x88\x92" "31 dBFS");
    EQS(radioSignalText(-6.0), "\xE2\x88\x92" "6 dBFS");
    EQS(radioSignalText(0.0), "");
    EQS(radioSignalText(std::nan("")), "");
    // the SNR is its own figure, only once locked, never made up
    EQS(radioSnrNote(22.4, true), "SNR 22 dB");
    EQS(radioSnrNote(22.4, false), "");
    EQS(radioSnrNote(0.0, true), "");
    EQS(radioSnrNote(std::nan(""), true), "");
    EQS(radioLine("12B", "DAB+", 96.0), "12B  DAB+  96 kbit/s");
    EQS(radioLine("12B", "DAB", 128.0), "12B  DAB  128 kbit/s");
    EQS(radioLine("", "DAB+", 96.0), "DAB+  96 kbit/s");
    EQS(radioLine("12B", "", 0.0), "12B");
    EQS(radioLine("", "", 0.0), "");
    EQS(radioLine("12B", "DAB+", 0.0), "12B  DAB+");
    EQS(radioLine("12B", "DAB+", std::nan("")), "12B  DAB+");
    EQS(radioLine("12B", "DAB+", 72.5), "12B  DAB+  73 kbit/s");
}

}  // namespace

// THE METER'S DRUM (0.99.122): the count the plugin sent, to the last figure.
void meterDrum() {
    EQS(meterCells(48213.0).digits, "0048213");
    CHECK(meterCells(48213.0).cells == 7 && !meterCells(48213.0).over);
    EQS(meterCells(0.0).digits, "0000000");
    EQS(meterCells(2850500.0).digits, "2850500");
    EQS(meterCells(16777217.0).digits, "16777217");       // a 32-bit float has no such number
    CHECK(meterCells(16777217.0).cells == 8);
    EQS(meterCells(33554431.0).digits, "33554431");
    EQS(meterCells(99999999.0).digits, "99999999");
    CHECK(!meterCells(99999999.0).over);
    CHECK(meterCells(100000000.0).over && meterCells(100000000.0).digits.empty());
    CHECK(meterCells(-1.0).digits.empty() && !meterCells(-1.0).over);
    CHECK(meterCells(std::nan("")).digits.empty());
}

int main() {
    meterDrum();
    figures();
    counter();
    readouts();
    morse();
    history();
    bounds();
    step();
    paths();
    formatting();
    radio();
    return testSummary("test_slint_host_object_faces");
}
