// THE SIMPLE VIEW'S WATERFALL, its rules (0.99.122, lane WF1): the bands and their grids, what a click, a drag, the wheel, the arrow keys and the FM and AM keys send, what a radio that cannot
// receive AM answers, what happens when the radio stops or another radio is chosen, and what one line of the picture holds. No window and no engine: a stand-in radio carries the acts out.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "simple_waterfall_logic.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using namespace foxsdr::swf;

namespace {

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);             \
            std::printf("\n");                    \
        }                                         \
    } while (0)

constexpr double kW = 1000.0;   // the picture is 1000 px wide in these checks
constexpr double kRate = 2048000.0;

const ReachIn kAnyRadio{};                                                     // publishes nothing (the test radio)
ReachIn rangeOf(double lo, double hi, int direct = -1) { ReachIn r; r.hasRange = true; r.rangeLoHz = lo; r.rangeHiHz = hi; r.directChoice = direct; return r; }
const ReachIn kBlogV4 = rangeOf(500000.0, 1766000000.0);
const ReachIn kB200 = rangeOf(70.0e6, 6.0e9);

// A radio that does what it is told and hears the stations it is given.
struct Radio {
    Input in;
    std::vector<std::pair<double, float>> air;   // (frequency, level) of what is on the air
    std::vector<float> bins = std::vector<float>(2048, -80.0f);
    std::vector<Act> log;
    explicit Radio(double tunedHz, double offsetHz = 300000.0, unsigned demod = kDemodWfm) {
        in.running = true;
        in.tunedHz = tunedHz;
        in.centreHz = tunedHz - offsetHz;
        in.sampleRateHz = kRate;
        in.bandwidthHz = demod == kDemodAm ? 9000.0 : kFmFilterHz;
        in.demod = demod;
    }
    void apply(const std::vector<Act>& acts) {
        for (const Act& a : acts) {
            log.push_back(a);
            const double offset = in.tunedHz - in.centreHz;
            switch (a.kind) {
                case ActKind::SetMode: in.demod = static_cast<unsigned>(a.value); break;
                case ActKind::SetBandwidth: in.bandwidthHz = a.value; break;
                // (the engine moves such a radio's VFO instead: tuneWithFixedCentre)
                case ActKind::SetCentre: if (refusesCentre) { break; } if (fixedCentre) { in.tunedHz = a.value; } else { in.centreHz = a.value; in.tunedHz = a.value + offset; } break;
                case ActKind::SetOffset: in.tunedHz = in.centreHz + std::clamp(a.value, -in.sampleRateHz / 2.0, in.sampleRateHz / 2.0); break;
            }
        }
    }
    void frame() {
        std::fill(bins.begin(), bins.end(), -80.0f);
        const double lo = in.centreHz - in.sampleRateHz / 2.0, bin = in.sampleRateHz / static_cast<double>(bins.size());
        for (const auto& s : air) {
            const double half = s.first < 5.0e6 ? 1500.0 : 75000.0;
            for (std::size_t i = 0; i < bins.size(); ++i) {
                const double hz = lo + (static_cast<double>(i) + 0.5) * bin;
                if (std::fabs(hz - s.first) <= std::max(half, bin)) { bins[i] = std::max(bins[i], s.second); }
            }
        }
        in.bins = bins.data();
        in.binCount = bins.size();
        in.frameCentreHz = in.centreHz;
        in.frameSpanHz = in.sampleRateHz;
    }
    // `seconds` of the page being shown, 20 ticks a second.
    void run(Controller& c, double seconds) {
        for (int i = 0; i < static_cast<int>(seconds * 20.0 + 0.5); ++i) {
            in.nowS += 0.05;
            if (in.running) { frame(); } else { in.bins = nullptr; in.binCount = 0; }
            apply(c.tick(in, kW));
        }
    }
    bool refusesCentre = false;   // a tune the radio will not do (out of its range, a gap): the centre stays, the offset still applies inside the span, as the engine's does
    bool fixedCentre = false;   // a sound card: the centre stays where the hardware is, whatever it is told
    bool sent(ActKind k) const { return std::any_of(log.begin(), log.end(), [&](const Act& a) { return a.kind == k; }); }
    double lastSent(ActKind k) const {
        for (auto it = log.rbegin(); it != log.rend(); ++it) { if (it->kind == k) { return it->value; } }
        return -1.0;
    }
};

double fracFor(const Controller& c, double hz) { return c.view().window.fracOf(hz); }
bool hasTick(const Controller& c, const std::string& label, bool major) {
    return std::any_of(c.view().ticks.begin(), c.view().ticks.end(), [&](const Tick& t) { return t.label == label && t.major == major; });
}

// ---------------------------------------------------------------------------------------------------------------------------------
void bandsAndGrids() {
    const Region gb = regionFor("GB"), us = regionFor("US"), jp = regionFor("JP"), none = regionFor("");
    CHECK(gb.fm.loHz == 87.5e6 && gb.fm.hiHz == 108.0e6);
    CHECK(gb.amStepHz == 9000.0 && gb.amLoHz == 531000.0 && gb.amHiHz == 1602000.0);
    CHECK(us.amStepHz == 10000.0 && us.amLoHz == 530000.0 && us.amHiHz == 1700000.0);
    CHECK(regionFor("CA").amStepHz == 10000.0 && regionFor("BR").amStepHz == 10000.0 && regionFor("MX").amStepHz == 10000.0);
    CHECK(regionFor("AU").amStepHz == 9000.0 && regionFor("DE").amStepHz == 9000.0);
    CHECK(jp.fm.loHz == 76.0e6 && jp.fm.hiHz == 95.0e6 && jp.amStepHz == 9000.0);
    CHECK(none.amStepHz == 9000.0);
    CHECK(bandAt(94.8e6, gb) == BandKind::Fm);
    CHECK(bandAt(909000.0, gb) == BandKind::Am);
    CHECK(bandAt(125.0e6, gb) == BandKind::None);
    CHECK(bandAt(108.0e6, gb) == BandKind::Fm);
    CHECK(bandAt(531000.0, gb) == BandKind::Am);
    // the grid
    CHECK_NEAR(snapChannel(94.7449e6, BandKind::Fm, gb), 94.7e6, 1.0);
    CHECK_NEAR(snapChannel(94.7551e6, BandKind::Fm, gb), 94.8e6, 1.0);
    CHECK_NEAR(snapChannel(905000.0, BandKind::Am, gb), 909000.0, 1.0);
    CHECK_NEAR(snapChannel(906000.0, BandKind::Am, us), 910000.0, 1.0);
    CHECK_NEAR(snapChannel(81.04e6, BandKind::Fm, jp), 81.0e6, 1.0);
    // the ends
    CHECK_NEAR(snapChannel(86.0e6, BandKind::Fm, gb), 87.5e6, 1.0);
    CHECK_NEAR(snapChannel(110.0e6, BandKind::Fm, gb), 108.0e6, 1.0);
    CHECK_NEAR(snapChannel(100000.0, BandKind::Am, gb), 531000.0, 1.0);
    CHECK_NEAR(snapChannel(3.0e6, BandKind::Am, gb), 1602000.0, 1.0);
    CHECK_NEAR(snapChannel(125.0012e6, BandKind::None, gb), 125.0e6, 1.0);
    // one channel at a time
    CHECK_NEAR(stepChannel(94.8e6, 1, BandKind::Fm, gb), 94.9e6, 1.0);
    CHECK_NEAR(stepChannel(94.8e6, -3, BandKind::Fm, gb), 94.5e6, 1.0);
    CHECK_NEAR(stepChannel(108.0e6, 1, BandKind::Fm, gb), 108.0e6, 1.0);
    CHECK_NEAR(stepChannel(87.5e6, -1, BandKind::Fm, gb), 87.5e6, 1.0);
    CHECK_NEAR(stepChannel(909000.0, 1, BandKind::Am, gb), 918000.0, 1.0);
    CHECK_NEAR(stepChannel(910000.0, -1, BandKind::Am, us), 900000.0, 1.0);
    CHECK_NEAR(stepChannel(94.8e6, 0, BandKind::Fm, gb), 94.8e6, 1.0);
}

void whatARadioCanReceive() {
    const Region gb = regionFor("GB");
    {   // nothing published: nothing refused
        const Reach r = reachOf(kAnyRadio);
        CHECK(!r.known && amReachable(r, gb) && amRefusal(r, gb).empty());
    }
    {   // a Blog V4 (its own up-converter: the driver's range starts at 500 kHz)
        const Reach r = reachOf(kBlogV4);
        CHECK(r.known && amReachable(r, gb) && !r.directSampling && amRefusal(r, gb).empty());
    }
    {   // a USRP B200 starts at 70 MHz
        const Reach r = reachOf(kB200);
        CHECK(!amReachable(r, gb));
        const std::string why = amRefusal(r, gb);
        CHECKV(why == "This radio cannot receive AM.", "%s", why.c_str());   // plain: no frequencies or driver words in Simple
    }
    {   // a HackRF starts at 1 MHz: the top of the AM band is reachable
        const Reach r = reachOf(rangeOf(1.0e6, 6.0e9));
        CHECK(amReachable(r, gb));
    }
    {   // an RTL-SDR that is not a V4, direct sampling left automatic: the driver REFUSES a tune below 24 MHz (rtlsdr_source.cpp setCenterFrequencyHz; seen on a real Blog V4L, 15 Dec 2026)
        const Reach r = reachOf(rangeOf(24.0e6, 1766.0e6, 0));
        CHECK(!amReachable(r, gb) && !r.directSampling);
        const std::string why = amRefusal(r, gb);
        CHECKV(why == "This radio cannot receive AM.", "%s", why.c_str());
    }
    {   // ...switched to the Q branch by hand (the driver's range is then 100 kHz to 14.4 MHz)
        const Reach r = reachOf(rangeOf(100000.0, 14.4e6, 3));
        CHECK(amReachable(r, gb) && r.directSampling);
    }
    {   // ...forced on, whatever range the fact still shows
        const Reach r = reachOf(rangeOf(24.0e6, 1766.0e6, 2));
        CHECK(amReachable(r, gb) && r.directSampling);
    }
    {   // ...and switched off: it cannot, and the sentence says what would change that
        const Reach r = reachOf(rangeOf(24.0e6, 1766.0e6, 1));
        CHECK(!amReachable(r, gb));
        const std::string why = amRefusal(r, gb);
        CHECKV(why == "This radio cannot receive AM.", "%s", why.c_str());
    }
    {   // a 125 MHz up-converter in front of a radio that starts at 24 MHz: the whole AM band is on the air for it
        ReachIn in = rangeOf(24.0e6, 1766.0e6, 1);
        in.converter.mode = cascade::core::ConverterMode::Up;
        in.converter.loHz = 125.0e6;
        const Reach r = reachOf(in);
        CHECK(amReachable(r, gb) && !r.directSampling);
    }
}

void thePicturesPartOfTheBand() {
    const Region gb = regionFor("GB");
    const Reach any = reachOf(kAnyRadio);
    const Window fmLim = bandLimits(BandKind::Fm, gb, any), amLim = bandLimits(BandKind::Am, gb, any);
    CHECK(fmLim.loHz <= 87.5e6 && fmLim.loHz >= 87.3e6 && fmLim.hiHz >= 108.0e6 && fmLim.hiHz <= 108.2e6);
    CHECK(amLim.loHz <= 531000.0 && amLim.loHz >= 510000.0 && amLim.hiHz >= 1602000.0 && amLim.hiHz <= 1625000.0);
    CHECK(!bandLimits(BandKind::None, gb, any).valid());
    CHECK_NEAR(windowWidth(BandKind::Fm, kRate, fmLim), 0.8 * kRate, 1.0);
    CHECK_NEAR(windowWidth(BandKind::Fm, 10.0e6, fmLim), 4.0e6, 1.0);      // never so wide that a station cannot be clicked
    CHECK_NEAR(windowWidth(BandKind::Am, kRate, amLim), amLim.widthHz(), 1.0);   // the whole AM band at once
    CHECK_NEAR(windowWidth(BandKind::Fm, 250000.0, fmLim), 200000.0, 1.0);
    {   // held inside the band at both ends
        const Window lo = windowAround(87.6e6, 1.6e6, fmLim), hi = windowAround(108.0e6, 1.6e6, fmLim);
        CHECK_NEAR(lo.loHz, fmLim.loHz, 1.0);
        CHECK_NEAR(hi.hiHz, fmLim.hiHz, 1.0);
        CHECK_NEAR(lo.widthHz(), 1.6e6, 1.0);
    }
    {   // the picture follows the tuned channel only when it nears an edge
        const Window w{94.0e6, 95.6e6};
        const Window same = followTuned(w, 94.8e6, fmLim);
        CHECK_NEAR(same.loHz, w.loHz, 1.0);
        const Window up = followTuned(w, 95.7e6, fmLim);
        CHECK(up.loHz > w.loHz && up.fracOf(95.7e6) > 0.6 && up.fracOf(95.7e6) < 0.95);
        CHECK_NEAR(up.widthHz(), w.widthHz(), 1.0);
        const Window down = followTuned(w, 93.9e6, fmLim);
        CHECK(down.loHz < w.loHz && down.fracOf(93.9e6) > 0.05 && down.fracOf(93.9e6) < 0.4);
    }
}

void theRadiosOwnCentre() {
    const Region gb = regionFor("GB");
    const Window w{93.9e6, 95.5e6};
    // the centre the radio already has serves: it is left alone
    CHECK_NEAR(chooseCentre(94.8e6, 94.5e6, kRate, w, BandKind::Fm, gb, kAnyRadio), 94.5e6, 1.0);
    // tuned onto the radio's own centre spike: the centre moves, the picture stays inside the capture
    {
        const double c = chooseCentre(94.5e6, 94.5e6, kRate, w, BandKind::Fm, gb, kAnyRadio);
        CHECKV(std::fabs(94.5e6 - c) >= 100000.0 && std::fabs(94.5e6 - c) <= 0.4 * kRate, "centre %.0f", c);
        CHECKV(w.loHz >= c - kRate / 2 - 60000.0 && w.hiHz <= c + kRate / 2 + 60000.0, "centre %.0f", c);
    }
    // tuned outside the capture: the centre follows
    {
        const double c = chooseCentre(101.3e6, 94.5e6, kRate, Window{100.5e6, 102.1e6}, BandKind::Fm, gb, kAnyRadio);
        CHECKV(std::fabs(101.3e6 - c) <= 0.4 * kRate && std::fabs(101.3e6 - c) >= 100000.0, "centre %.0f", c);
    }
    // never outside the radio's own range (a V4 tunes its centre from 500 kHz)
    {
        const Window am{522000.0, 1611000.0};
        const double c = chooseCentre(540000.0, 94.5e6, kRate, am, BandKind::Am, gb, kBlogV4);
        CHECKV(c >= 500000.0 && std::fabs(540000.0 - c) >= 20000.0 && std::fabs(540000.0 - c) <= 0.4 * kRate, "centre %.0f", c);
    }
}

// ---------------------------------------------------------------------------------------------------------------------------------
void theFirstPicture() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    const View& v = c.view();
    CHECK(v.band == BandKind::Fm && v.lit == 1 && !v.stopped && v.amOk);
    CHECK(v.window.valid() && v.window.fracOf(94.8e6) > 0.1 && v.window.fracOf(94.8e6) < 0.9);
    CHECK_NEAR(v.window.widthHz(), 0.8 * kRate, 1.0);
    CHECK(v.vfoShown);
    CHECK_NEAR(v.vfoPos, v.window.fracOf(94.8e6), 1e-6);
    CHECK_NEAR(v.vfoHalf, kFmFilterHz / 2.0 / v.window.widthHz(), 1e-6);
    CHECKV(v.value == "Tuned to 94.8 megahertz, FM", "%s", v.value.c_str());
    CHECK(hasTick(c, "95 MHz", true) || hasTick(c, "94 MHz", true));
    CHECK(std::any_of(v.ticks.begin(), v.ticks.end(), [](const Tick& t) { return !t.major && t.label.empty(); }));
    CHECK(r.log.empty());   // looking at the page retunes nothing
    CHECK(v.note.empty());
}

void aClickTunes() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    const Window before = c.view().window;
    r.apply(c.click(fracFor(c, 95.23e6), kW));
    CHECKV(std::fabs(r.in.tunedHz - 95.2e6) < 1.0, "tuned %.0f", r.in.tunedHz);
    CHECK(!r.sent(ActKind::SetMode));   // already WFM
    r.run(c, 0.3);
    CHECK_NEAR(c.view().window.loHz, before.loHz, 1.0);   // the picture did not move under the pointer
    CHECK_NEAR(c.view().vfoPos, c.view().window.fracOf(95.2e6), 1e-6);
    // a station near the click is taken exactly: a click on its signal (36 px, 60 kHz off) is near, 90 px off is not
    Controller c2(regionFor("GB"));
    Radio r2(94.8e6);
    r2.air = {{94.0e6, -30.0f}};
    r2.in.fmStations = {Known{94.0e6, 40.0, "", false}};
    r2.run(c2, 0.5);
    const double px = c2.view().window.widthHz() / kW;
    r2.apply(c2.click(fracFor(c2, 94.0e6 + 12.0 * px + 40000.0), kW));
    CHECKV(std::fabs(r2.in.tunedHz - 94.0e6) < 1.0, "tuned %.0f", r2.in.tunedHz);
    r2.apply(c2.click(fracFor(c2, 94.0e6 + 90.0 * px), kW));
    CHECKV(std::fabs(r2.in.tunedHz - 94.1e6) < 1.0 || std::fabs(r2.in.tunedHz - 94.2e6) < 1.0, "tuned %.0f", r2.in.tunedHz);
    // a bookmark off the grid is landed on exactly
    Controller c3(regionFor("GB"));
    Radio r3(94.8e6);
    r3.in.bookmarks = {Known{94.437e6, 0.0, "Pirate", true}};
    r3.run(c3, 0.5);
    r3.apply(c3.click(fracFor(c3, 94.445e6), kW));
    CHECKV(std::fabs(r3.in.tunedHz - 94.437e6) < 1.0, "tuned %.0f", r3.in.tunedHz);
}

void aClickInTheWrongModeSetsIt() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6, 300000.0, 1);   // NFM, as the Standard view may have left it
    r.in.bandwidthHz = 12500.0;
    r.run(c, 0.3);
    CHECK(c.view().lit == 0);
    r.apply(c.click(fracFor(c, 95.2e6), kW));
    CHECK(r.in.demod == kDemodWfm);
    CHECK_NEAR(r.in.bandwidthHz, kFmFilterHz, 1.0);
}

void aDragMovesTheTuning() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    const Window before = c.view().window;
    double last = r.in.tunedHz;
    for (const double hz : {94.9e6, 95.0e6, 95.1e6, 95.04e6, 94.6e6}) {
        r.apply(c.drag(before.fracOf(hz), kW));
        const double want = snapChannel(hz, BandKind::Fm, c.region());
        CHECKV(std::fabs(r.in.tunedHz - want) < 1.0, "dragged to %.0f, tuned %.0f", hz, r.in.tunedHz);
        r.run(c, 0.1);
        last = want;
    }
    CHECK_NEAR(c.view().window.loHz, before.loHz, 1.0);
    c.dragEnd();
    r.run(c, 0.5);
    CHECK_NEAR(r.in.tunedHz, last, 1.0);
    // the same channel again asks the radio for nothing
    r.log.clear();
    r.apply(c.drag(c.view().window.fracOf(last), kW));
    r.apply(c.drag(c.view().window.fracOf(last + 2000.0), kW));
    CHECK(r.log.empty());
    c.dragEnd();
}

void aDragToTheEdgeMovesAlongTheBand() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    const double lo0 = c.view().window.loHz;
    const double tuned0 = r.in.tunedHz;
    r.apply(c.drag(0.985, kW));
    r.run(c, 2.0);                       // the pointer held at the right edge
    CHECKV(c.view().window.loHz > lo0 + 500000.0, "window %.0f from %.0f", c.view().window.loHz, lo0);
    CHECKV(r.in.tunedHz > tuned0 + 500000.0, "tuned %.0f", r.in.tunedHz);
    CHECK_NEAR(r.in.tunedHz, snapChannel(c.view().window.hzAt(0.985), BandKind::Fm, c.region()), 100001.0);
    c.dragEnd();
    const double lo1 = c.view().window.loHz;
    r.run(c, 1.0);
    CHECK_NEAR(c.view().window.loHz, lo1, 1.0);   // let go: it stands still
    // and on to the end of the band, where it stops
    r.apply(c.drag(0.995, kW));
    r.run(c, 40.0);
    CHECK_NEAR(c.view().window.hiHz, bandLimits(BandKind::Fm, c.region(), reachOf(kAnyRadio)).hiHz, 1.0);
    CHECKV(r.in.tunedHz <= 108.0e6 + 1.0 && r.in.tunedHz > 107.8e6, "tuned %.0f", r.in.tunedHz);
    c.dragEnd();
    // and back down the other way
    r.apply(c.drag(0.01, kW));
    r.run(c, 2.0);
    CHECK(r.in.tunedHz < 107.0e6);
    c.dragEnd();
}

void theWheelAndTheArrowKeys() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    r.apply(c.step(1));
    CHECK_NEAR(r.in.tunedHz, 94.9e6, 1.0);
    r.apply(c.step(-2));
    CHECK_NEAR(r.in.tunedHz, 94.7e6, 1.0);
    // several turns before the radio has said anything add up
    Controller c2(regionFor("GB"));
    Radio r2(94.8e6);
    r2.run(c2, 0.5);
    const std::vector<Act> a1 = c2.step(1), a2 = c2.step(1), a3 = c2.step(1);
    r2.apply(a1); r2.apply(a2); r2.apply(a3);
    CHECKV(std::fabs(r2.in.tunedHz - 95.1e6) < 1.0, "tuned %.0f", r2.in.tunedHz);
    // past the edge of the picture: the picture comes with it
    for (int i = 0; i < 20; ++i) { r2.apply(c2.step(1)); r2.run(c2, 0.05); }
    CHECK_NEAR(r2.in.tunedHz, 97.1e6, 1.0);
    CHECK(c2.view().window.fracOf(97.1e6) > 0.0 && c2.view().window.fracOf(97.1e6) < 1.0);
    // off the end of the band it stays on the last channel and asks for nothing more
    Controller c3(regionFor("GB"));
    Radio r3(108.0e6);
    r3.run(c3, 0.5);
    r3.log.clear();
    r3.apply(c3.step(1));
    CHECK(r3.log.empty());
    // AM: one 9 kHz channel
    Controller c4(regionFor("GB"));
    Radio r4(909000.0, 0.0, kDemodAm);
    r4.in.centreHz = 1066500.0;
    r4.in.tunedHz = 909000.0;
    r4.run(c4, 0.5);
    r4.apply(c4.step(1));
    CHECK_NEAR(r4.in.tunedHz, 918000.0, 1.0);
}

// THE ARROW KEYS (job SG1; owner, 16 Dec: "go forward and back"): half of what the picture shows, to a whole channel, picture, marker and sound together, and they stop at the band's ends.
void theArrowKeysMoveByHalfThePicture() {
    for (const bool am : {false, true}) {
        Controller c(regionFor("GB"));
        const double start = am ? 909.0e3 : 94.8e6, step = am ? 9000.0 : 100000.0;
        const double lo = am ? c.region().amLoHz : c.region().fm.loHz, hi = am ? c.region().amHiHz : c.region().fm.hiHz;
        Radio r(start, 300000.0, am ? kDemodAm : kDemodWfm);
        r.run(c, 0.5);
        const double width = c.view().window.widthHz(), at = c.view().vfoPos, was = c.view().window.loHz;
        const double want = snapChannel(start + width / 2.0, am ? BandKind::Am : BandKind::Fm, c.region());
        CHECK(want > start + step);
        CHECK(c.view().canDown && c.view().canUp);
        r.apply(c.page(1));
        CHECK_NEAR(c.view().tunedHz, want, 1.0);
        CHECK_NEAR(c.view().window.widthHz(), width, 1.0);
        r.run(c, 1.0);
        CHECK_NEAR(r.in.tunedHz, want, 1.0);        // what is heard is the marker
        CHECK_NEAR(c.view().tunedHz, want, 1.0);
        CHECK_NEAR(std::remainder(want - (am ? 531.0e3 : 0.0), step), 0.0, 1.0);
        if (!am) {   // the picture moved with it and the marker stayed where it was (the AM picture can already be the whole band)
            CHECK_NEAR(c.view().window.loHz - was, want - start, 1.0);
            CHECK_NEAR(c.view().vfoPos, at, 0.001);
        }
        for (const Mark& m : c.view().marks) { CHECK(std::fabs(m.pos - c.view().window.fracOf(m.hz)) < 1.0e-6 && m.pos >= 0.0 && m.pos <= 1.0); }
        for (const int dir : {1, -1}) {
            int presses = 0;
            while ((dir > 0 ? c.view().canUp : c.view().canDown) && presses < 80) { r.apply(c.page(dir)); r.run(c, 0.6); ++presses; }
            CHECKV(presses < 80, "%s %d: %d presses", am ? "AM" : "FM", dir, presses);
            CHECK_NEAR(r.in.tunedHz, dir > 0 ? hi : lo, 1.0);
            CHECK(c.page(dir).empty());             // no wrap to the other end
            CHECK(!(dir > 0 ? c.view().canUp : c.view().canDown) && (dir > 0 ? c.view().canDown : c.view().canUp));
            CHECK(c.view().window.fracOf(r.in.tunedHz) >= 0.0 && c.view().window.fracOf(r.in.tunedHz) <= 1.0);
        }
    }
    // a station found where the picture was is not drawn where the picture now is
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.fmStations = {Known{94.6e6, 30.0, "Old", false}};
    r.run(c, 0.5);
    CHECK(!c.view().marks.empty());
    for (int i = 0; i < 4; ++i) { r.apply(c.page(1)); r.run(c, 0.6); }
    for (const Mark& m : c.view().marks) { CHECKV(m.label != "Old", "the old name is still drawn at %.3f", m.pos); }
}

void theAmAndFmKeys() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.reach = kBlogV4;
    r.run(c, 3.0);   // 94.8 has been heard long enough to be remembered
    CHECK_NEAR(c.lastFmHz(), 94.8e6, 1.0);
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.3);
    CHECK(r.in.demod == kDemodAm);
    CHECK_NEAR(r.in.bandwidthHz, 9000.0, 1.0);
    CHECKV(std::fabs(r.in.tunedHz - 909000.0) < 1.0, "tuned %.0f", r.in.tunedHz);   // nothing to go by yet: a sensible channel
    CHECK(c.view().band == BandKind::Am && c.view().lit == 2);
    CHECK(c.view().window.loHz <= 531000.0 && c.view().window.hiHz >= 1602000.0);
    CHECKV(c.view().value == "Tuned to 909 kilohertz, AM", "%s", c.view().value.c_str());
    CHECK(hasTick(c, "600 kHz", true) && hasTick(c, "1500 kHz", true));
    CHECK(c.view().note.empty());
    // tune a station, give it time to be remembered, go to FM and come back
    r.apply(c.click(fracFor(c, 1215000.0), kW));
    CHECK_NEAR(r.in.tunedHz, 1215000.0, 1.0);
    r.run(c, 3.0);
    r.apply(c.chooseBand(BandKind::Fm));
    r.run(c, 0.3);
    CHECK(r.in.demod == kDemodWfm);
    CHECK_NEAR(r.in.bandwidthHz, kFmFilterHz, 1.0);
    CHECK_NEAR(r.in.tunedHz, 94.8e6, 1.0);
    CHECK(c.view().lit == 1);
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.3);
    CHECK_NEAR(r.in.tunedHz, 1215000.0, 1.0);
}

void aBandKeyTakesTheStrongestFound() {
    {   // stations the FM look already found
        Controller c(regionFor("GB"));
        Radio r(125.0e6, 300000.0, 3);
        r.in.fmStations = {Known{94.0e6, 20.0, "", false}, Known{96.5e6, 38.0, "", false}, Known{99.1e6, 25.0, "", false}};
        r.run(c, 0.3);
        CHECK(c.view().lit == 0 && c.view().band == BandKind::None);
        r.apply(c.chooseBand(BandKind::Fm));
        CHECKV(std::fabs(r.in.tunedHz - 96.5e6) < 1.0, "tuned %.0f", r.in.tunedHz);
    }
    {   // nothing found yet: a middle channel first, then the strongest that shows itself, once
        Controller c(regionFor("GB"));
        Radio r(909000.0, -157500.0, kDemodAm);
        r.air = {{909000.0, -50.0f}, {1215000.0, -25.0f}};
        r.run(c, 0.3);
        Controller c2(regionFor("GB"));
        Radio f(125.0e6, 300000.0, 3);
        f.air = {{98.4e6, -30.0f}};
        f.run(c2, 0.3);
        f.apply(c2.chooseBand(BandKind::Fm));
        CHECK_NEAR(f.in.tunedHz, 98.0e6, 1.0);
        f.in.fmStations = {Known{98.4e6, 40.0, "", false}};   // the look hears it
        f.run(c2, 2.5);
        CHECKV(std::fabs(f.in.tunedHz - 98.4e6) < 1.0, "tuned %.0f", f.in.tunedHz);
        f.in.fmStations = {Known{99.0e6, 60.0, "", false}};
        f.run(c2, 2.0);
        CHECK_NEAR(f.in.tunedHz, 98.4e6, 1.0);   // once only
    }
    {   // AM finds its own
        Controller c(regionFor("GB"));
        Radio r(125.0e6, 300000.0, 3);
        r.air = {{720000.0, -45.0f}, {1215000.0, -25.0f}};
        r.run(c, 0.3);
        r.apply(c.chooseBand(BandKind::Am));
        r.run(c, 2.5);
        CHECKV(std::fabs(r.in.tunedHz - 1215000.0) < 1.0, "tuned %.0f", r.in.tunedHz);
    }
    {   // a person who has tuned meanwhile is left where they are
        Controller c(regionFor("GB"));
        Radio r(125.0e6, 300000.0, 3);
        r.air = {{1215000.0, -25.0f}};
        r.run(c, 0.3);
        r.apply(c.chooseBand(BandKind::Am));
        r.run(c, 0.3);
        r.apply(c.click(fracFor(c, 600000.0), kW));
        const double mine = r.in.tunedHz;
        r.run(c, 3.0);
        CHECK_NEAR(r.in.tunedHz, mine, 1.0);
    }
}

void aRadioWithoutAm() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.reach = kB200;
    r.run(c, 0.5);
    CHECK(!c.view().amOk && c.view().note.empty());   // nothing is said until AM is asked for
    const Window before = c.view().window;
    r.log.clear();
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.5);
    CHECK(r.log.empty());                             // the radio is left alone
    CHECK(r.in.demod == kDemodWfm && std::fabs(r.in.tunedHz - 94.8e6) < 1.0);
    CHECK(c.view().band == BandKind::Fm && c.view().lit == 1);
    CHECK_NEAR(c.view().window.loHz, before.loHz, 1.0);
    CHECKV(c.view().note == "This radio cannot receive AM.", "%s", c.view().note.c_str());
    CHECK(c.chooseBand(BandKind::Fm).empty() && c.view().note.empty());   // already on FM: the sentence goes at once, not at the next tick
    r.apply(c.chooseBand(BandKind::Am));
    r.apply(c.chooseBand(BandKind::Fm));
    r.run(c, 0.2);
    CHECK(c.view().note.empty());
    // the same radio with a plain click afterwards also clears it
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.2);
    r.apply(c.click(0.3, kW));
    r.run(c, 0.2);
    CHECK(c.view().note.empty());
}

void amByDirectSamplingSaysSo() {
    Controller c(regionFor("GB"));
    Radio r(7.1e6);
    r.in.reach = rangeOf(100000.0, 14.4e6, 3);   // direct sampling switched on by hand
    r.run(c, 0.5);
    CHECK(c.view().amOk && c.view().note.empty());
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.5);
    CHECK(c.view().band == BandKind::Am);
    CHECKV(c.view().note == "If you hear only hiss, this radio cannot receive AM.", "%s", c.view().note.c_str());
    CHECK(r.in.centreHz >= 100000.0 && r.in.centreHz <= 14.4e6);
    // left on automatic the driver refuses the whole AM band: the key says so and nothing is tuned
    Controller c2(regionFor("GB"));
    Radio r2(94.8e6);
    r2.in.reach = rangeOf(24.0e6, 1766.0e6, 0);
    r2.run(c2, 0.5);
    CHECK(!c2.view().amOk);
    CHECK(c2.chooseBand(BandKind::Am).empty());
    CHECKV(c2.view().note == "This radio cannot receive AM.", "%s", c2.view().note.c_str());
}

void theRadioStops() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.air = {{94.0e6, -30.0f}};
    r.run(c, 1.0);
    const Window w = c.view().window;
    r.in.running = false;
    r.log.clear();
    r.run(c, 3.0);
    CHECK(c.view().stopped);
    CHECK(r.log.empty());
    CHECK_NEAR(c.view().window.loHz, w.loHz, 1.0);
    CHECK(c.view().vfoShown);
    r.apply(c.click(fracFor(c, 95.2e6), kW));       // a stopped radio is still tuned
    CHECK_NEAR(r.in.tunedHz, 95.2e6, 1.0);
    r.in.running = true;
    r.run(c, 0.5);
    CHECK(!c.view().stopped);
    // a radio with no rate at all (no frame has ever come): no picture, no crash, no acts
    Controller c2(regionFor("GB"));
    Input none;
    none.tunedHz = 94.8e6;
    CHECK(c2.tick(none, kW).empty());
    CHECK(c2.step(1).empty() || c2.view().window.valid());
    CHECK(c2.click(0.5, kW).empty() || c2.view().window.valid());
}

void anotherRadioIsChosen() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    r.apply(c.drag(0.99, kW));
    Radio second(104.2e6);
    second.in.radio = 1;
    second.in.nowS = r.in.nowS;
    second.run(c, 1.0);                                 // the page now shows the second radio
    CHECK(c.view().window.fracOf(104.2e6) > 0.0 && c.view().window.fracOf(104.2e6) < 1.0);
    CHECK(second.log.empty());                          // the drag did not carry over to it
    CHECKV(c.view().value == "Tuned to 104.2 megahertz, FM", "%s", c.view().value.c_str());
}

void tuningFromElsewhereIsFollowed() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    r.in.tunedHz = 101.3e6;           // the Next station key, the Standard view, a plugin
    r.in.centreHz = 101.0e6;
    r.run(c, 0.5);
    CHECK(c.view().window.fracOf(101.3e6) > 0.05 && c.view().window.fracOf(101.3e6) < 0.95);
    CHECKV(c.view().value == "Tuned to 101.3 megahertz, FM", "%s", c.view().value.c_str());
}

void theCentreMovesUnderABlankPicture() {
    // the Standard view left the radio 0.9 MHz below the tuned station: a picture around the station would be half empty
    Controller c(regionFor("GB"));
    Radio r(94.8e6, 900000.0);
    r.run(c, 0.5);
    CHECKV(std::fabs(r.in.tunedHz - 94.8e6) < 1.0, "tuned %.0f", r.in.tunedHz);   // what is heard does not change
    const Window w = c.view().window;
    CHECKV(w.loHz >= r.in.centreHz - kRate / 2 - 100000.0 && w.hiHz <= r.in.centreHz + kRate / 2 + 100000.0, "window %.0f-%.0f centre %.0f", w.loHz, w.hiHz, r.in.centreHz);
}

// The words under the picture stay inside it and apart from each other at every width the window has.
void theMarksNeverPrintOverEachOther() {
    const Window am{522000.0, 1611000.0}, fm{93.6e6, 97.6e6}, narrow{94.0e6, 95.6e6};
    const struct { Window w; BandKind b; } cases[] = {{am, BandKind::Am}, {fm, BandKind::Fm}, {narrow, BandKind::Fm}};
    for (const auto& c : cases) {
        for (const double width : {420.0, 560.0, 650.0, 1000.0, 1700.0}) {
            double from = 0.0;
            int words = 0;
            for (const Tick& t : frequencyMarks(c.w, c.b, width)) {
                if (t.label.empty()) { continue; }
                const double half = static_cast<double>(t.label.size()) * 7.0 / 2.0, at = t.pos * width;
                CHECKV(at - half >= from && at + half <= width, "'%s' at %.0f of %.0f (last word ended at %.0f)", t.label.c_str(), at, width, from);
                from = at + half + 3.0;
                ++words;
            }
            CHECKV(words >= (width >= 560.0 && (c.b == BandKind::Am || c.w.widthHz() > 3.0e6) ? 3 : 1), "%d words at %.0f px", words, width);
        }
    }
}

void aRadioWhoseCentreDoesNotMove() {
    Controller c(regionFor("GB"));
    Radio r(909000.0, 59000.0, kDemodAm);
    r.fixedCentre = true;
    r.in.sampleRateHz = 192000.0;
    r.in.centreHz = 850000.0;
    r.run(c, 0.5);
    r.apply(c.click(c.view().window.fracOf(855000.0), kW));   // next to the fixed centre: a tuner would be moved away
    r.run(c, 3.0);
    CHECKV(std::fabs(r.in.tunedHz - 855000.0) < 1.0, "tuned %.0f", r.in.tunedHz);
    r.log.clear();
    r.apply(c.step(1));
    CHECKV(std::fabs(r.in.tunedHz - 864000.0) < 1.0, "tuned %.0f", r.in.tunedHz);
    CHECK(!r.sent(ActKind::SetCentre));   // learnt: from then on only the VFO moves
    // a radio that is merely slow to move its centre is not taken for one that cannot
    Controller c2(regionFor("GB"));
    Radio r2(94.8e6);
    r2.run(c2, 0.5);
    const std::vector<Act> acts = c2.click(c2.view().window.fracOf(95.2e6), kW);
    r2.run(c2, 0.5);
    r2.apply(acts);       // half a second late
    r2.run(c2, 3.0);
    r2.log.clear();
    r2.apply(c2.click(c2.view().window.fracOf(95.3e6), kW));
    for (int i = 0; i < 12; ++i) { r2.apply(c2.step(1)); r2.run(c2, 0.05); }
    CHECK(r2.sent(ActKind::SetCentre));
}

void aTuneTheRadioRefuses() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.run(c, 0.5);
    r.refusesCentre = true;
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 3.0);
    CHECKV(std::fabs(r.in.tunedHz - 94.8e6) < 1.0, "left at %.0f", r.in.tunedHz);   // back where it was, not somewhere nobody chose
    // one refusal does not mark the radio as one whose centre cannot move
    r.refusesCentre = false;
    r.apply(c.chooseBand(BandKind::Fm));
    r.run(c, 3.0);
    r.log.clear();
    r.apply(c.click(c.view().window.fracOf(95.4e6), kW));
    r.run(c, 3.0);
    r.apply(c.drag(1.0, kW));
    r.run(c, 2.0);
    c.dragEnd();
    CHECK(r.sent(ActKind::SetCentre));
}

void theStationsOnThePicture() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.fmStations = {Known{94.0e6, 30.0, "", false}, Known{94.8e6, 30.0, "", false}, Known{95.3e6, 25.0, "Radio Two", false}};
    r.in.bookmarks = {Known{94.8e6, 0.0, "Home", true}};
    r.run(c, 0.5);
    const auto find = [&](double hz) -> const Mark* {
        for (const Mark& m : c.view().marks) { if (std::fabs(m.hz - hz) < 50000.0) { return &m; } }
        return nullptr;
    };
    CHECK(c.view().marks.size() == 3);   // the bookmark and the found station on 94.8 are one mark
    CHECK(find(94.0e6) != nullptr && find(94.0e6)->label == "94.0");
    CHECK(find(94.8e6) != nullptr && find(94.8e6)->label == "Home");
    CHECK(find(95.3e6) != nullptr && find(95.3e6)->label == "Radio Two");
    CHECK_NEAR(find(94.0e6)->pos, c.view().window.fracOf(94.0e6), 1e-6);
    // the name the radio hears now is learnt and stays
    r.in.tunedHz = 94.0e6;
    r.in.heardName = "Kerrang";
    r.run(c, 3.0);
    r.in.heardName = "";
    r.in.tunedHz = 94.8e6;
    r.run(c, 0.5);
    CHECK(find(94.0e6) != nullptr && find(94.0e6)->label == "Kerrang");
    // labels in the same row never overlap; one that does not fit keeps its line and loses its words
    std::vector<Known> crowd;
    for (int i = 0; i < 16; ++i) { crowd.push_back(Known{94.0e6 + i * 100000.0, 20.0 + i, "A long station name", false}); }
    const std::vector<Mark> marks = layoutMarks(crowd, Window{93.9e6, 95.5e6}, 700.0, 7.0, BandKind::Fm);
    CHECK(marks.size() == 16);
    for (std::size_t i = 0; i < marks.size(); ++i) {
        for (std::size_t j = i + 1; j < marks.size(); ++j) {
            if (marks[i].row < 0 || marks[i].row != marks[j].row) { continue; }
            const double need = (static_cast<double>(marks[i].label.size()) + static_cast<double>(marks[j].label.size())) * 7.0 / 2.0;
            CHECKV(std::fabs(marks[i].pos - marks[j].pos) * 700.0 >= need, "%zu and %zu overlap", i, j);
        }
    }
    CHECK(std::any_of(marks.begin(), marks.end(), [](const Mark& m) { return m.row < 0; }));
}

void amStationsAreFound() {
    const Region gb = regionFor("GB");
    AmFinder f;
    std::vector<float> bins(2048, -80.0f);
    const double centre = 1066500.0, lo = centre - kRate / 2, bin = kRate / 2048.0;
    const auto put = [&](std::vector<float>& v, double hz, float db) { v[static_cast<std::size_t>((hz - lo) / bin)] = db; };
    const auto feed = [&](AmFinder& to, const std::vector<float>& v, int frames) { for (int i = 0; i < frames; ++i) { to.addFrame(v.data(), v.size(), centre, kRate, gb); } };
    put(bins, 720000.0, -45.0f);
    put(bins, 1215000.0, -30.0f);
    feed(f, bins, 44);
    CHECK(f.listed().empty());                 // a second and a half is listened to before anything is called a station
    feed(f, bins, 1);
    const std::vector<Known> k = f.listed();
    CHECKV(k.size() == 2, "%zu", k.size());
    CHECK(!k.empty() && std::fabs(k.front().hz - 720000.0) < 1.0 && std::fabs(k.back().hz - 1215000.0) < 1.0);
    CHECK(k.size() == 2 && k[1].snrDb > k[0].snrDb);
    AmFinder quiet;
    feed(quiet, std::vector<float>(2048, -80.0f), 90);
    CHECK(quiet.listed().empty());
    f.addFrame(nullptr, 0, centre, kRate, gb);
    // INTERFERENCE, as a real Blog V4L showed it on 16 Dec 2026: the top of the band is noisier than the rest and carries a comb that comes and goes. None of it is a
    // station; a steady carrier elsewhere still is.
    AmFinder dirty;
    for (int frame = 0; frame < 90; ++frame) {
        std::vector<float> v(2048, -80.0f);
        for (std::size_t i = 0; i < v.size(); ++i) {
            const double at = lo + static_cast<double>(i) * bin;   // the noisy part is the top of the band only
            if (at > 1380000.0 && at < 1630000.0) { v[i] = -64.0f + static_cast<float>((i * 7919u + static_cast<unsigned>(frame) * 104729u) % 9u); }
        }
        /* present in the last frame of each block, so one frame alone would be fooled */ if (frame % 3 == 2) { for (double hz = 1386000.0; hz <= 1602000.0; hz += 18000.0) { put(v, hz, -38.0f); } }
        put(v, 909000.0, -55.0f);
        dirty.addFrame(v.data(), v.size(), centre, kRate, gb);
    }
    const std::vector<Known> found = dirty.listed();
    CHECKV(found.size() == 1, "%zu", found.size());
    CHECK(found.size() == 1 && std::fabs(found[0].hz - 909000.0) < 1.0);
    // one strong signal spills into the channel beside it: that is one station, not two
    AmFinder spill;
    std::vector<float> wide(2048, -80.0f);
    put(wide, 1368000.0, -30.0f);
    put(wide, 1359000.0, -52.0f);
    put(wide, 1377000.0, -55.0f);
    feed(spill, wide, 45);
    const std::vector<Known> one = spill.listed();
    CHECKV(one.size() == 1, "%zu", one.size());
    CHECK(one.size() == 1 && std::fabs(one[0].hz - 1368000.0) < 1.0);
    // two stations of like strength on neighbouring channels stay two
    AmFinder two;
    std::vector<float> pair(2048, -80.0f);
    put(pair, 1359000.0, -40.0f);
    put(pair, 1368000.0, -38.0f);
    feed(two, pair, 45);
    CHECKV(two.listed().size() == 2, "%zu", two.listed().size());
    f.clear();
    CHECK(f.listed().empty());
}

// THE STATION KEYS FOLLOW THE BAND (MAIN, 16 Dec 2026: on AM the keys still showed the FM stations while the picture marked the AM ones).
void stationsOfTheAmBand() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.reach = rangeOf(500000.0, 1766.0e6, -1);
    r.in.fmStations = {Known{94.6e6, 20.0, "", false}, Known{95.5e6, 30.0, "BBC Lanc", false}};
    r.air = {{810000.0, -40.0f}, {909000.0, -35.0f}, {1089000.0, -20.0f}};
    r.run(c, 0.5);
    CHECK(!c.onAm() && c.amStations().empty());   // on FM the AM keys are not offered
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 5.0);
    CHECK(c.onAm());
    const std::vector<Known> am = c.amStations();
    CHECKV(am.size() == 3, "%zu", am.size());
    CHECK(am.size() == 3 && std::fabs(am[0].hz - 810000.0) < 1.0 && std::fabs(am[2].hz - 1089000.0) < 1.0);
    // each band keeps its own: back to FM the keys are the page's own again, and returning to AM the stations are still there
    r.apply(c.chooseBand(BandKind::Fm));
    r.run(c, 1.0);
    CHECK(!c.onAm() && c.amStations().empty());
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.2);                                // sooner than the second and a half a new finding takes
    CHECKV(c.onAm() && c.amStations().size() == 3, "%zu", c.amStations().size());
}

// THE TEST SIGNAL IS NOT STATIONS (MAIN, 16 Dec 2026: the picture found and labelled the test signal's lines, on FM and on AM).
void nothingOnATestSignalIsAStation() {
    Controller c(regionFor("GB"));
    Radio r(94.8e6);
    r.in.reach = rangeOf(500000.0, 1766.0e6, -1);
    r.in.fmStations = {Known{94.0e6, 30.0, "", false}, Known{95.3e6, 25.0, "Radio Two", false}};
    r.in.bookmarks = {Known{94.8e6, 0.0, "Home", true}};
    r.run(c, 0.5);
    r.in.tunedHz = 94.2e6;
    r.in.heardName = "Kerrang";
    r.run(c, 3.0);   // a real radio: the found ones, the one it heard the name of, and the person's own
    r.in.heardName = "";
    r.in.tunedHz = 94.8e6;
    r.run(c, 0.5);
    CHECKV(c.view().marks.size() == 4, "%zu marks on a real radio", c.view().marks.size());
    r.in.source = 1;   // the test signal
    r.in.realStations = false;
    r.run(c, 0.5);
    // a click lands on the channel clicked, never on a station that is not there; the person's own bookmark still takes it
    r.apply(c.click(fracFor(c, 95.29e6), kW));
    CHECKV(std::fabs(r.in.tunedHz - 95.3e6) < 1.0 && c.view().marks.size() == 1, "clicked: %.0f", r.in.tunedHz);
    r.in.tunedHz = 94.8e6;
    r.run(c, 2.0);
    CHECKV(c.view().marks.size() == 1 && c.view().marks[0].label == "Home", "%zu marks on the test signal (FM)", c.view().marks.size());
    r.air = {{810000.0, -40.0f}, {909000.0, -35.0f}, {1089000.0, -20.0f}};
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 5.0);
    CHECK(c.onAm());
    CHECKV(c.amStations().empty(), "%zu AM station keys from the test signal", c.amStations().size());
    CHECKV(c.view().marks.empty(), "%zu marks on the test signal (AM)", c.view().marks.size());
    r.in.source = 0;   // and a real radio again: what is on the air is found as before, and nothing from before the change comes back
    r.in.realStations = true;
    r.in.fmStations.clear();   // (the publisher clears its own list on the change)
    r.run(c, 5.0);
    CHECKV(c.amStations().size() == 3, "%zu AM stations on a real radio", c.amStations().size());
    r.apply(c.chooseBand(BandKind::Fm));
    r.in.tunedHz = 94.8e6;
    r.run(c, 1.0);
    CHECKV(c.view().marks.size() == 1, "%zu marks: a name heard before the source changed came back", c.view().marks.size());
    // another real source (a recording): what was found on the radio is not the recording's
    r.in.source = 2;
    r.air.clear();
    r.apply(c.chooseBand(BandKind::Am));
    r.run(c, 0.2);
    CHECKV(c.amStations().empty(), "%zu AM stations carried over to another source", c.amStations().size());
}

// twelve keys at most: the strongest, still lowest first
void twelveAmKeysAtMost() {
    Controller c(regionFor("GB"));
    Radio r(909000.0, 0.0, kDemodAm);
    r.in.reach = rangeOf(500000.0, 1766.0e6, -1);
    for (int i = 0; i < 15; ++i) { r.air.push_back({531000.0 + 72000.0 * i, -50.0f + static_cast<float>(i)}); }
    r.run(c, 5.0);
    const std::vector<Known> am = c.amStations();
    CHECKV(am.size() == 12, "%zu", am.size());
    CHECK(am.size() == 12 && std::fabs(am.front().hz - 747000.0) < 1.0 && std::fabs(am.back().hz - 1539000.0) < 1.0);
}

void whatIsRemembered() {
    Controller c(regionFor("GB"));
    c.loadMemory("f=94800000,a=909000");
    CHECK_NEAR(c.lastFmHz(), 94.8e6, 1.0);
    CHECK_NEAR(c.lastAmHz(), 909000.0, 1.0);
    CHECK(c.memory() == "f=94800000,a=909000");
    Controller bad(regionFor("GB"));
    bad.loadMemory("f=abc,a=12,zz=4,,=");
    CHECK(bad.lastFmHz() == 0.0 && bad.lastAmHz() == 0.0 && bad.memory().empty());
    bad.loadMemory("f=915000000");   // not an FM frequency
    CHECK(bad.lastFmHz() == 0.0);
    // a channel passed over is not remembered, one that is listened to is
    Radio r(94.8e6);
    Controller d(regionFor("GB"));
    r.run(d, 0.5);
    CHECK(d.lastFmHz() == 0.0);
    r.run(d, 3.0);
    CHECK_NEAR(d.lastFmHz(), 94.8e6, 1.0);
}

void oneLineOfThePicture() {
    std::vector<float> bins(1000, -80.0f);
    const double centre = 100.0e6, span = 1.0e6;   // 1 kHz a bin from 99.5 MHz
    bins[100] = -20.0f;                            // 99.6 MHz
    bins[500] = -5.0f;                             // the radio's own centre spike
    bins[499] = -40.0f;
    std::vector<float> row;
    windowRow(bins.data(), bins.size(), centre, span, Window{99.0e6, 101.0e6}, 2000, row);
    CHECK(row.size() == 2000);                     // 1 kHz a column
    CHECK(row[0] == kNoData && row[499] == kNoData && row[1500] == kNoData && row[1999] == kNoData);
    CHECK_NEAR(row[600], -20.0, 0.01);
    CHECKV(row[1000] <= -60.0f, "the spike is bridged: %.1f", row[1000]);
    CHECK_NEAR(row[900], -80.0, 0.01);
    // fewer columns than bins: the strongest under each
    windowRow(bins.data(), bins.size(), centre, span, Window{99.5e6, 100.5e6}, 10, row);
    CHECK_NEAR(row[1], -20.0, 0.01);
    windowRow(nullptr, 0, centre, span, Window{99.5e6, 100.5e6}, 10, row);
    CHECK(row.size() == 10 && row[0] == kNoData);
    windowRow(bins.data(), bins.size(), centre, 0.0, Window{99.5e6, 100.5e6}, 10, row);
    CHECK(row[0] == kNoData);
}

void theColoursFollowTheSignal() {
    Levels l;
    std::vector<float> row(1000, -80.0f);
    for (int i = 100; i < 140; ++i) { row[static_cast<std::size_t>(i)] = -40.0f; }
    for (int i = 0; i < 100; ++i) { row[static_cast<std::size_t>(i)] = kNoData; }
    for (int i = 0; i < 40; ++i) { l.feed(row); }
    CHECK(l.have);
    CHECKV(l.floorDb >= -86.0 && l.floorDb <= -78.0, "floor %.1f", l.floorDb);
    CHECKV(l.ceilDb >= -55.0 && l.ceilDb <= -35.0, "ceiling %.1f", l.ceilDb);
    Levels quiet;
    std::vector<float> noise(1000, -90.0f);
    quiet.feed(noise);
    CHECK(quiet.ceilDb - quiet.floorDb >= 25.0);   // noise alone is not stretched to full brightness
    Levels none;
    std::vector<float> blank(100, kNoData);
    none.feed(blank);
    CHECK(!none.have);
}

void theHistoryMovesWithTheWindow() {
    const Window a{94.0e6, 95.6e6};
    CHECK(shiftColumns(a, a, 1024) == 0);
    CHECK(shiftColumns(a, Window{94.1e6, 95.7e6}, 1600) == 100);    // the window moved up: the content moves left
    CHECK(shiftColumns(a, Window{93.9e6, 95.5e6}, 1600) == -100);
    CHECK(shiftColumns(Window{}, a, 1600) == 1600);                 // no picture before: clear it all
    CHECK(shiftColumns(a, Window{94.0e6, 95.0e6}, 1600) == 1600);   // another width: clear
    std::vector<Pixel> px(4 * 2, Pixel{1, 1, 1, 255});
    for (int i = 0; i < 8; ++i) { px[static_cast<std::size_t>(i)].r = static_cast<std::uint8_t>(10 + i); }
    const Pixel fill{9, 9, 9, 255};
    std::vector<Pixel> p = px;
    shiftPicture(p.data(), 4, 2, 1, fill);
    CHECK(p[0].r == 11 && p[2].r == 13 && p[3].r == 9 && p[4].r == 15 && p[7].r == 9);
    p = px;
    shiftPicture(p.data(), 4, 2, -2, fill);
    CHECK(p[0].r == 9 && p[1].r == 9 && p[2].r == 10 && p[3].r == 11 && p[6].r == 14);
    p = px;
    shiftPicture(p.data(), 4, 2, 7, fill);
    CHECK(p[0].r == 9 && p[7].r == 9);
}

}  // namespace

int main() {
    bandsAndGrids();
    whatARadioCanReceive();
    thePicturesPartOfTheBand();
    theRadiosOwnCentre();
    theFirstPicture();
    aClickTunes();
    aClickInTheWrongModeSetsIt();
    aDragMovesTheTuning();
    aDragToTheEdgeMovesAlongTheBand();
    theWheelAndTheArrowKeys();
    theArrowKeysMoveByHalfThePicture();
    theAmAndFmKeys();
    aBandKeyTakesTheStrongestFound();
    aRadioWithoutAm();
    amByDirectSamplingSaysSo();
    theRadioStops();
    anotherRadioIsChosen();
    tuningFromElsewhereIsFollowed();
    theCentreMovesUnderABlankPicture();
    theMarksNeverPrintOverEachOther();
    aRadioWhoseCentreDoesNotMove();
    aTuneTheRadioRefuses();
    theStationsOnThePicture();
    amStationsAreFound();
    stationsOfTheAmBand();
    nothingOnATestSignalIsAStation();
    twelveAmKeysAtMost();
    whatIsRemembered();
    oneLineOfThePicture();
    theColoursFollowTheSignal();
    theHistoryMovesWithTheWindow();
    return testSummary("test_slint_host_simple_waterfall");
}
