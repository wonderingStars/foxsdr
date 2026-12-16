// FI4: SOUND IN UNDER 30 SECONDS. core/first_sound.hpp is pure, so every path is driven here with plain values: a made-up radio that obeys the controller's
// commands and answers with made-up spectrum frames holding FM stations (wide humps), a narrow spur and a noise floor.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "core/app_commands.hpp"
#include "core/first_sound.hpp"
#include "core/first_sound_host.hpp"
#include "core/setup_flow.hpp"
#include "core/signal_judge.hpp"
#include "test_check.hpp"

namespace fsn = cascade::core::firstsound;

namespace {

struct Signal {
    double hz;
    double db;       // level across its width
    double halfHz;   // half width
};

// One frame of dB, lowest frequency first, as the engine publishes it.
std::vector<float> frame(double centreHz, double spanHz, const std::vector<Signal>& signals, std::size_t n = 2048, unsigned seed = 1) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> noise(-2.0f, 2.0f);
    std::vector<float> out(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double f = centreHz - spanHz / 2.0 + (static_cast<double>(i) + 0.5) * spanHz / static_cast<double>(n);
        float v = -100.0f + noise(rng);
        for (const Signal& s : signals) {
            if (std::fabs(f - s.hz) <= s.halfHz) { v = std::max(v, static_cast<float>(s.db) + noise(rng)); }
        }
        // every radio's own centre spike
        if (std::fabs(f - centreHz) < spanHz / static_cast<double>(n)) { v = -20.0f; }
        out[i] = v;
    }
    return out;
}

// A radio that does what it is told, one tick at a time, at 30 ticks a second.
struct Radio {
    std::vector<Signal> air;
    std::vector<double> offered{250000.0, 1024000.0, 1800000.0, 2048000.0, 2400000.0, 3200000.0};
    std::set<double> refuses;
    int openTicks = 15;          // half a second
    bool openFails = false;
    bool listedFromStart = true;
    double listedAtS = 0.0;
    bool open = false, opening = false, running = true, wfm = false;
    double rate = 2048000.0, centre = 100.0e6, tuned = 100.0e6;
    int opensLeft = -1;
    std::uint64_t seq = 0;
    std::uint64_t picks = 0;     // sources chosen since the engine started (fact.source.picks), ours among them
    std::vector<float> bins;
    std::vector<std::string> log;
    // 0.99.121 (lane NS1): what a real radio does that the first model did not.
    std::vector<Signal> airLate;          // stations that are only there from airLateAtS seconds into the run (a first look that came back empty: gain still settling)
    double airLateAtS = 0.0;
    int frameEveryTicks = 1;              // a frame is new only every N ticks (a busy computer's late frames); the other ticks hand over no bins, as the host does
    bool nativeListed = true;             // false: no native radio is listed (a USRP-only desk)
    std::string soapyId;                  // a SoapySDR radio, listed once the whole search was asked for
    bool soapyScanned = false;
    bool rangeKnown = false;
    double rangeLo = 0.0, rangeHi = 0.0;
    std::function<std::vector<float>(double centre, double span, std::uint64_t seq)> frames;   // overrides the made-up air: a recorded one
    double stallFromS = -1.0, stallToS = -1.0;   // no new frame between these seconds into the run (the computer fell behind: the radio's frames stopped coming)
    double firstViewS = -1.0;
    int ticks = 0;

    void apply(const fsn::Action& a) {
        switch (a.op) {
            case fsn::Op::ScanDevices: log.push_back("scan"); break;
            case fsn::Op::ScanAll: log.push_back("scanall"); soapyScanned = true; break;
            case fsn::Op::OpenRadio: log.push_back("open " + a.text); ++picks; opening = true; opensLeft = openTicks; break;
            case fsn::Op::SetRate: log.push_back("rate " + std::to_string(static_cast<long long>(a.hz))); if (refuses.count(a.hz) == 0) { rate = a.hz; } break;
            case fsn::Op::Run: running = true; log.push_back("run"); break;
            case fsn::Op::SetModeWfm: wfm = true; log.push_back("wfm"); break;
            case fsn::Op::SetCentre: centre = a.hz; tuned = a.hz; log.push_back("centre"); break;
            case fsn::Op::Tune: centre = a.hz; tuned = a.hz; log.push_back("tune " + std::to_string(static_cast<long long>(a.hz))); break;
        }
    }
    fsn::View view(double nowS) {
        if (opening && --opensLeft <= 0) {
            opening = false;
            open = !openFails;
        }
        fsn::View v;
        v.nowS = nowS;
        if (firstViewS < 0.0) { firstViewS = nowS; }
        ++ticks;
        v.radioId = nativeListed && (listedFromStart || (listedAtS > 0 && nowS >= listedAtS)) ? "rtlsdr:serial=00000001" : "";
        v.soapyId = soapyScanned ? soapyId : "";
        v.rangeKnown = open && rangeKnown;
        v.rangeLoHz = rangeLo;
        v.rangeHiHz = rangeHi;
        v.deviceOpen = open;
        v.opening = opening;
        v.running = running;
        v.wfm = wfm;
        v.sampleRateHz = rate;
        v.centreHz = centre;
        v.tunedHz = tuned;
        v.sourcePicks = picks;
        if (open) { v.rates = offered; }
        ++seq;
        const bool stalled = stallFromS >= 0.0 && nowS - firstViewS >= stallFromS && nowS - firstViewS < stallToS;
        if (ticks % frameEveryTicks == 0 && !stalled) {
            if (frames) {
                bins = frames(centre, rate, seq);
            } else {
                std::vector<Signal> now = air;
                if (nowS - firstViewS >= airLateAtS) { now.insert(now.end(), airLate.begin(), airLate.end()); }
                bins = frame(centre, rate, now, 2048, static_cast<unsigned>(seq));
            }
            v.frameSeq = seq;
            v.frameCentreHz = centre;
            v.frameSpanHz = rate;
            v.bins = bins.data();
            v.binCount = bins.size();
        }
        return v;
    }
};

// Runs until the controller ends or `limitS` passes; returns the seconds it took.
double drive(fsn::Controller& c, Radio& r, double limitS = 40.0, const std::function<void(Radio&, double)>& meddle = {}) {
    double t = 1000.0;
    const double t0 = t;
    while (!c.finished() && t - t0 < limitS) {
        if (meddle) { meddle(r, t - t0); }
        for (const fsn::Action& a : c.tick(r.view(t))) { r.apply(a); }
        t += 1.0 / 30.0;
    }
    return t - t0;
}

bool logged(const Radio& r, const std::string& what) {
    for (const std::string& s : r.log) {
        if (s.rfind(what, 0) == 0) { return true; }
    }
    return false;
}

void testWhenItRuns() {
    CHECK(fsn::shouldStart(true, false, false, false, false));
    CHECK(!fsn::shouldStart(false, false, false, false, false));  // a profile with settings: a saved radio is never touched
    CHECK(!fsn::shouldStart(true, false, false, true, false));    // a radio is remembered
    CHECK(!fsn::shouldStart(true, false, false, false, true));    // a radio is open already
    CHECK(!fsn::shouldStart(true, true, false, false, false));    // a bounded run does it only when asked
    CHECK(fsn::shouldStart(true, true, true, false, false));
}

void testBandRadioAndRates() {
    CHECK_NEAR(fsn::fmBandFor("JP").loHz, 76.0e6, 1.0);
    CHECK_NEAR(fsn::fmBandFor("JP").hiHz, 95.0e6, 1.0);
    CHECK_NEAR(fsn::fmBandFor("jp").hiHz, 95.0e6, 1.0);
    CHECK_NEAR(fsn::fmBandFor("GB").loHz, 87.5e6, 1.0);
    CHECK_NEAR(fsn::fmBandFor("US").hiHz, 108.0e6, 1.0);
    CHECK_NEAR(fsn::fmBandFor("").loHz, 87.5e6, 1.0);
    const std::string cc = fsn::systemCountry();
    std::printf("      this computer's region: \"%s\"\n", cc.c_str());
    CHECK(cc.empty() || cc.size() == 2);

    for (const char* k : {"rtlsdr", "airspy", "airspyhf", "hackrf", "sdrplay", "mirisdr", "hydrasdr"}) { CHECK(fsn::hearsFmBroadcast(k)); }
    for (const char* k : {"pluto", "rtltcp", "kiwisdr", "soundcard", "file", "siggen", "soapy", "sdriq", "g33ddc", ""}) { CHECK(!fsn::hearsFmBroadcast(k)); }

    const std::vector<double> rtl = fsn::safeRateOrder({250000.0, 1024000.0, 1800000.0, 2048000.0, 2400000.0, 3200000.0});
    CHECK(rtl.size() == 5 && rtl[0] == 2048000.0 && rtl[1] == 2400000.0);
    for (double r : rtl) { CHECK(r >= 1.0e6); }
    const std::vector<double> airspy = fsn::safeRateOrder({10.0e6, 2.5e6});
    CHECK(airspy.size() == 2 && airspy[0] == 2.5e6);
    CHECK(fsn::safeRateOrder({192000.0, 384000.0}).empty());
    CHECK(fsn::safeRateOrder({}).empty());
}

void testTheScanPlanCoversTheBand() {
    for (const double span : {1024000.0, 2048000.0, 2400000.0, 10.0e6}) {
        for (const char* country : {"GB", "JP"}) {
            const fsn::Band band = fsn::fmBandFor(country);
            const std::vector<double> centres = fsn::scanCentres(band, span);
            CHECK(!centres.empty());
            for (double f = band.loHz; f <= band.hiHz + 1.0; f += 100000.0) {
                bool covered = false;
                for (double c : centres) { covered = covered || std::fabs(f - c) <= 0.4 * span; }
                if (!covered) { std::printf("      not covered: %.1f MHz at span %.0f\n", f / 1e6, span); }
                CHECK(covered);
            }
            for (double c : centres) {  // never on a 100 kHz channel: the centre spike would sit on a station
                const double off = std::fabs(c / 100000.0 - std::round(c / 100000.0)) * 100000.0;
                CHECK(off > 20000.0);
            }
        }
    }
    CHECK(fsn::scanCentres(fsn::Band{}, 0.0).empty());
    CHECK(fsn::scanCentres(fsn::Band{}, 2048000.0).size() <= 16);   // quick
}

void testTheScorePicksTheStrongestStationNotASpur() {
    const fsn::Band band;
    fsn::Station best;
    const double centre = 98.25e6, span = 2048000.0;
    const std::vector<float> f = frame(centre, span, {{97.7e6, -62.0, 80000.0}, {98.8e6, -45.0, 80000.0}, {98.2e6, -25.0, 2000.0} /* a spur */});
    fsn::scoreFrame(f.data(), f.size(), centre, span, band, best);
    CHECK(best.found);
    CHECK_NEAR(best.hz, 98.8e6, 1.0);
    CHECK(best.snrDb > 30.0);
    // noise alone: nothing
    fsn::Station none;
    const std::vector<float> quiet = frame(centre, span, {});
    fsn::scoreFrame(quiet.data(), quiet.size(), centre, span, band, none);
    CHECK(!none.found);
    // a later, weaker station does not replace a stronger one
    const std::vector<float> weak = frame(103.0e6 + 50000.0, span, {{103.0e6, -70.0, 80000.0}});
    fsn::scoreFrame(weak.data(), weak.size(), 103.0e6 + 50000.0, span, band, best);
    CHECK_NEAR(best.hz, 98.8e6, 1.0);
    fsn::scoreFrame(nullptr, 0, centre, span, band, best);  // no frame: no change, no crash
    CHECK_NEAR(best.hz, 98.8e6, 1.0);
}

void testTheWholeRunPlaysTheStrongestStation() {
    Radio r;
    r.rate = 250000.0;  // opens at a rate too narrow to scan with
    r.air = {{89.1e6, -66.0, 80000.0}, {95.8e6, -48.0, 80000.0}, {104.9e6, -57.0, 80000.0}};
    fsn::Controller c;
    const double took = drive(c, r);
    std::printf("      played after %.1f s of a made-up radio (30 ticks a second)\n", took);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(c.station().hz, 95.8e6, 1.0);
    CHECK_NEAR(r.tuned, 95.8e6, 1.0);
    CHECK(r.wfm && r.running && r.open);
    CHECK_NEAR(r.rate, 2048000.0, 1.0);
    CHECK(logged(r, "open rtlsdr:serial=00000001"));
    CHECK(c.line() == "Playing the strongest FM station found. Tune anywhere.");
    CHECK(took < 15.0);
    CHECK(c.elapsedS() > 0.0 && c.elapsedS() < 15.0);
}

void testNoStationSaysSo() {
    Radio r;
    r.air = {{98.2e6, -20.0, 2000.0}};  // a spur and nothing else
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::NoStation);
    CHECK(c.line() == "No FM station was found. Check that an antenna is connected, then tune anywhere.");
    CHECK(r.wfm);
    CHECK(r.tuned >= 87.5e6 && r.tuned <= 108.0e6);  // left somewhere sensible to tune from
}

void testARefusedRateFallsBack() {
    Radio r;
    r.rate = 250000.0;
    r.refuses = {2048000.0};
    r.air = {{101.3e6, -50.0, 80000.0}};
    fsn::Controller c;
    drive(c, r);
    CHECK_NEAR(r.rate, 2400000.0, 1.0);
    CHECK(c.result() == fsn::Result::Playing);
    // every rate refused: it scans at the rate the radio opened with, if that is wide enough
    Radio all;
    all.rate = 1024000.0;
    all.refuses = {2048000.0, 2400000.0, 1800000.0, 3200000.0};
    all.air = {{101.3e6, -50.0, 80000.0}};
    fsn::Controller c2;
    drive(c2, all);
    CHECK_NEAR(all.rate, 1024000.0, 1.0);
    CHECK(c2.result() == fsn::Result::Playing);
}

void testNoRadioDoesNothing() {
    Radio r;
    r.listedFromStart = false;
    fsn::Controller c;
    const double took = drive(c, r);
    CHECK(c.result() == fsn::Result::NoRadio);
    CHECK(c.line().empty());
    CHECK(took >= fsn::Controller::kRadioWaitS - 0.1);
    CHECK(took < 25.0);
    // one request for the native scan, one for the whole search (which finds a SoapySDR radio, and opens nothing), and nothing else was touched
    CHECK((r.log == std::vector<std::string>{"scan", "scanall"}));
    // a radio that appears in the list late is still taken
    Radio late;
    late.listedFromStart = false;
    late.listedAtS = 1000.0 + 4.0;
    late.air = {{99.5e6, -50.0, 80000.0}};
    fsn::Controller c2;
    drive(c2, late);
    CHECK(c2.result() == fsn::Result::Playing);
}

void testAFailedOpenIsLeftToTheProgramsOwnWords() {
    Radio r;
    r.openFails = true;
    fsn::Controller c;
    const double took = drive(c, r);
    CHECK(c.result() == fsn::Result::OpenFailed);
    CHECK(c.line().empty());
    CHECK(took < 3.0);
    CHECK(!logged(r, "centre") && !logged(r, "wfm"));
}

// A SLOW OPEN IS WAITED FOR. On a busy computer the engine has taken 15 s to have a radio open (seen in the end-to-end test, whose radio itself opens in 0.6 s), and a
// real one can wait behind a driver scan. Giving up would leave a radio open on whatever it opened on, in silence.
void testASlowOpenIsWaitedFor() {
    Radio r;
    r.openTicks = 30 * 20;  // twenty seconds
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    drive(c, r, 60.0);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(r.tuned, 95.8e6, 1.0);
    // ...but not for ever
    Radio never;
    never.openTicks = 30 * 120;
    fsn::Controller c2;
    const double took = drive(c2, never, 60.0);
    CHECK(c2.result() == fsn::Result::OpenFailed);
    CHECK(took < 28.0);
}

void testThePersonWins() {
    // they tune during the look: it lets go and does not tune back
    Radio r;
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    bool meddled = false;
    drive(c, r, 40.0, [&](Radio& radio, double t) {
        if (t > 2.0) {
            radio.centre = 145.5e6;
            meddled = true;
        }
    });
    CHECK(meddled);
    CHECK(c.result() == fsn::Result::UserTookOver);
    CHECK_NEAR(r.centre, 145.5e6, 1.0);
    CHECK(!logged(r, "tune"));
    CHECK(c.line().empty());
    // they close the radio
    Radio r2;
    fsn::Controller c2;
    drive(c2, r2, 40.0, [&](Radio& radio, double t) {
        if (t > 2.0) { radio.open = false; }
    });
    CHECK(c2.result() == fsn::Result::UserTookOver);
    // they open a radio of their own before it can
    Radio r3;
    r3.open = true;
    fsn::Controller c3;
    drive(c3, r3);
    CHECK(c3.result() == fsn::Result::UserTookOver);
    CHECK(r3.log.empty());
    // a centre that goes back to one of ours (the first-run setup adds bookmarks by tuning and puts the tuning back) is not the person leaving
    Radio r4;
    r4.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c4;
    double saved = 0.0;
    int blips = 0;
    drive(c4, r4, 40.0, [&](Radio& radio, double t) {
        if (t > 2.0 && blips == 0) { saved = radio.centre; radio.centre = 145.5e6; blips = 1; }
        else if (blips == 1) { radio.centre = saved; blips = 2; }
    });
    CHECK(c4.result() == fsn::Result::Playing);
    CHECK_NEAR(c4.station().hz, 95.8e6, 1.0);
}

// "LOOK FOR STATIONS AGAIN" (0.99.122). The Simple view's key is pressed with the radio open and playing; in 0.99.121 the look ended at once ("the person took over": a radio was
// already open), no sweep ever ran, and the list held only what was within the tuned span.
std::size_t centresAsked(const Radio& r) {
    std::size_t n = 0;
    for (const std::string& s : r.log) { n += s == "centre" ? 1u : 0u; }
    return n;
}

void testLookAgainSweepsTheBandWithTheOpenRadio() {
    Radio r;
    r.open = true;
    r.picks = 3;                      // the person chose sources before; none during the look
    r.wfm = true;
    r.rate = 2400000.0;
    r.centre = r.tuned = 94.8e6;
    r.air = {{89.1e6, -66.0, 80000.0}, {94.8e6, -55.0, 80000.0}, {104.9e6, -48.0, 80000.0}};
    fsn::Controller c;
    c.lookAgain();
    drive(c, r);
    std::printf("      a look asked for again ended: %s, %zu centres asked\n", fsn::resultName(c.result()), centresAsked(r));
    CHECK(c.result() == fsn::Result::Playing);
    CHECK(centresAsked(r) >= 10);
    CHECK(!logged(r, "open") && !logged(r, "rate") && !logged(r, "scan"));
    CHECK_NEAR(r.tuned, 94.8e6, 1.0);          // back where the person was listening, not the strongest
    CHECK_NEAR(r.rate, 2400000.0, 1.0);
    CHECK(c.line().empty());                   // nothing to announce: they asked, and the list shows it

    // tuned outside the band when it was asked for: the strongest station is where it ends
    Radio far = Radio{};
    far.open = true;
    far.rate = 2048000.0;
    far.centre = far.tuned = 145.5e6;
    far.air = {{104.9e6, -48.0, 80000.0}};
    fsn::Controller c2;
    c2.lookAgain();
    drive(c2, far);
    CHECK(c2.result() == fsn::Result::Playing);
    CHECK_NEAR(far.tuned, 104.9e6, 1.0);

    // the person's hand still wins: a tune during the look ends it, and nothing is tuned back
    Radio hand = Radio{};
    hand.open = true;
    hand.rate = 2048000.0;
    hand.centre = hand.tuned = 94.8e6;
    fsn::Controller c3;
    c3.lookAgain();
    drive(c3, hand, 40.0, [&](Radio& radio, double t) { if (t > 2.0) { radio.centre = 145.5e6; } });
    CHECK(c3.result() == fsn::Result::UserTookOver);
    CHECK(!logged(hand, "tune"));

    // a source chosen during the look ends it too
    Radio pick = Radio{};
    pick.open = true;
    pick.rate = 2048000.0;
    pick.picks = 1;
    fsn::Controller c4;
    c4.lookAgain();
    drive(c4, pick, 40.0, [&](Radio& radio, double t) { if (t > 2.0) { radio.picks = 2; } });
    CHECK(c4.result() == fsn::Result::UserTookOver);
}

void testAStoppedReceiverIsStartedAndSlowStepsStayInBudget() {
    Radio r;
    r.running = false;
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    drive(c, r);
    CHECK(r.running && logged(r, "run"));
    CHECK(c.result() == fsn::Result::Playing);
    // a radio that gives no frames at all: every step times out, and the whole run still ends well inside 30 s
    Radio dumb;
    fsn::Controller c2;
    double t = 1000.0;
    while (!c2.finished() && t < 1040.0) {
        fsn::View v = dumb.view(t);
        v.bins = nullptr;
        v.binCount = 0;
        for (const fsn::Action& a : c2.tick(v)) { dumb.apply(a); }
        t += 1.0 / 30.0;
    }
    std::printf("      no frames at all: ended after %.1f s\n", t - 1000.0);
    CHECK(c2.result() == fsn::Result::NoStation);
    CHECK(t - 1000.0 < 25.0);
}

// A SOURCE THE PERSON CHOOSES ENDS IT, whatever they chose (0.99.119): the signal generator picked again and a file leave no radio open, so the open flags never showed it
// and the radio was opened over the choice a moment later.
// "LOOK FOR STATIONS AGAIN" NEVER CHOOSES A SOURCE (0.99.122): with the test radio, a file or a sound card chosen no radio is open, and a radio that is listed is left alone.
// It was opened, and saved as the person's choice. The same words are said on the page when the open radio cannot receive the band.
void testLookAgainNeverChoosesASource() {
    Radio r;                                   // nothing open, an RTL-SDR and a USRP listed
    r.picks = 2;
    r.soapyId = "soapy:driver=uhd";
    r.soapyScanned = true;
    fsn::Controller c;
    c.lookAgain();
    drive(c, r);
    CHECK(c.result() == fsn::Result::NoRadio);
    CHECK(!logged(r, "open") && !logged(r, "scan") && !logged(r, "centre") && !logged(r, "tune") && !logged(r, "rate"));
    CHECK(!c.refusal().empty());
    CHECK(c.line().empty());

    Radio shortWave;                           // an open radio that stops below the band
    shortWave.open = true;
    shortWave.rangeKnown = true;
    shortWave.rangeLo = 500e3;
    shortWave.rangeHi = 30e6;
    fsn::Controller c2;
    c2.lookAgain();
    drive(c2, shortWave);
    CHECK(c2.result() == fsn::Result::NotFmRadio);
    CHECK(!logged(shortWave, "open") && !logged(shortWave, "centre") && !logged(shortWave, "tune"));
    CHECK(!c2.refusal().empty() && c2.refusal() != c.refusal());

    Radio bare;                                // the first run's own look says nothing this way
    bare.nativeListed = false;
    fsn::Controller first;
    drive(first, bare);
    CHECK(first.refusal().empty());
}

// "LOOK FOR STATIONS AGAIN" FROM AN EMPTY PLACE (0.99.122; on a real stick the radio went back to the noise between two stations with eleven found). Back only when
// the look heard something there, however weak.
void testLookAgainLeavesAnEmptyPlace() {
    const auto look = [](Radio& r, double fromHz) {
        r.open = true;
        r.rate = 2048000.0;
        r.centre = r.tuned = fromHz;
        fsn::Controller c;
        c.lookAgain();
        drive(c, r);
        return c.result();
    };
    const std::vector<Signal> two = {{99.8e6, -48.0, 80000.0}, {100.4e6, -55.0, 80000.0}};

    Radio empty;   // noise between two stations
    empty.air = two;
    CHECK(look(empty, 100.1e6) == fsn::Result::Playing);
    CHECK_NEAR(empty.tuned, 99.8e6, 1.0);

    Radio close;   // 100 kHz from a station's middle, still outside it
    close.air = two;
    CHECK(look(close, 100.3e6) == fsn::Result::Playing);
    CHECK_NEAR(close.tuned, 99.8e6, 1.0);

    Radio strong;
    strong.air = two;
    CHECK(look(strong, 100.4e6) == fsn::Result::Playing);
    CHECK_NEAR(strong.tuned, 100.4e6, 1.0);

    Radio weak;   // 8 dB over the floor and narrow: not a "station" to the search, somebody's listening all the same
    weak.air = two;
    weak.air.push_back({97.3e6, -92.0, 20000.0});
    CHECK(look(weak, 97.3e6) == fsn::Result::Playing);
    CHECK_NEAR(weak.tuned, 97.3e6, 1.0);

    Radio none;   // nothing found at all: back to where they were
    CHECK(look(none, 100.1e6) != fsn::Result::Playing);
    CHECK_NEAR(none.tuned, 100.1e6, 1.0);

    Radio deaf;   // no frame was ever judged at that place: nothing is known about it, so back
    deaf.air = two;
    deaf.frames = [&deaf](double centre, double span, std::uint64_t seq) {
        if (std::fabs(centre - 92.0e6) < 0.4 * span) { return std::vector<float>{}; }
        return frame(centre, span, deaf.air, 2048, static_cast<unsigned>(seq));
    };
    CHECK(look(deaf, 92.0e6) == fsn::Result::Playing);
    CHECK_NEAR(deaf.tuned, 92.0e6, 1.0);

    // what the log says: what happened, never a frequency
    const auto said = [](Radio& r, double fromHz, bool again) {
        r.open = again;
        r.rate = 2048000.0;
        r.centre = r.tuned = fromHz;
        fsn::Controller c;
        if (again) { c.lookAgain(); }
        drive(c, r);
        return std::string(c.logText());
    };
    Radio l1, l2, l3, l4, l5;
    l1.air = l2.air = l4.air = l5.air = two;
    CHECK(said(l1, 100.1e6, true) == "looked again, nothing to go back to, playing the strongest station");
    CHECK(said(l2, 100.4e6, true) == "looked again, back to where the person was");
    CHECK(said(l3, 100.1e6, true) == "looked again, no station found, back to where the person was");
    CHECK(said(l4, 145.5e6, true) == "looked again, nothing to go back to, playing the strongest station");   // from outside the band
    CHECK_NEAR(l4.tuned, 99.8e6, 1.0);
    CHECK(said(l5, 100.0e6, false) == fsn::resultName(fsn::Result::Playing));                                 // the first run's search says what it always said
    CHECK_NEAR(l5.tuned, 99.8e6, 1.0);
}

void testAChoiceOfSourceEndsIt() {
    // chosen before any radio is listed; the radio appears afterwards and is left alone
    Radio r;
    r.listedFromStart = false;
    r.listedAtS = 1000.0 + 3.0;   // (the fake radio's clock is the controller's, which starts at 1000; the meddling hook's starts at 0)
    fsn::Controller c;
    drive(c, r, 40.0, [&](Radio& radio, double t) {
        if (t > 1.0 && radio.picks == 0) { radio.picks = 1; }
    });
    CHECK(c.result() == fsn::Result::UserTookOver);
    CHECK(!logged(r, "open "));
    CHECK(c.line().empty());
    // chosen while our open is on its way: the second choice is theirs
    Radio r2;
    r2.openTicks = 90;
    fsn::Controller c2;
    drive(c2, r2, 40.0, [&](Radio& radio, double t) {
        if (t > 1.0 && radio.picks == 1) { radio.picks = 2; }
    });
    CHECK(c2.result() == fsn::Result::UserTookOver);
    CHECK(!logged(r2, "rate "));
    // chosen during the look
    Radio r3;
    r3.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c3;
    drive(c3, r3, 40.0, [&](Radio& radio, double t) {
        if (t > 2.0 && radio.picks == 1) { radio.picks = 2; }
    });
    CHECK(c3.result() == fsn::Result::UserTookOver);
    CHECK(!logged(r3, "tune"));
    // our own open, counted once, is nobody taking over
    Radio r4;
    r4.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c4;
    drive(c4, r4);
    CHECK(r4.picks == 1);
    CHECK(c4.result() == fsn::Result::Playing);
}

// THE ONE DECISION BOTH WINDOWS ASK (0.99.119).
void testWhereItRuns() {
    fsn::Startup person;   // a person's first run of an installed program
    person.newProfile = true;
    person.settingsLoaded = true;
    CHECK(fsn::runsHere(person));
    fsn::Startup s = person;
    s.newProfile = false;   // they have settings
    CHECK(!fsn::runsHere(s));
    s = person;
    s.savedRadioKept = true;
    CHECK(!fsn::runsHere(s));
    s = person;
    s.radioOpen = true;
    CHECK(!fsn::runsHere(s));
    s = person;
    s.optIn = "0";   // switched off
    CHECK(!fsn::runsHere(s));
    // a bounded run and a test or drive run only when they ask: nothing a test starts may open the desk's radios or make a sound
    s = person;
    s.bounded = true;
    CHECK(!fsn::runsHere(s));
    s.optIn = "1";
    CHECK(fsn::runsHere(s));
    s = person;
    s.testRun = true;
    CHECK(!fsn::runsHere(s));
    s.optIn = "1";
    CHECK(fsn::runsHere(s));
    // a bounded run with no settings file at all (hermetic) counts as new when it asks, as before
    fsn::Startup hermetic;
    hermetic.bounded = true;
    CHECK(!fsn::runsHere(hermetic));
    hermetic.optIn = "1";
    CHECK(fsn::runsHere(hermetic));
    // a window run (not bounded) whose settings did not load (damaged) is not new
    fsn::Startup damaged;
    CHECK(!fsn::runsHere(damaged));
    // asking never overrides a saved profile
    s = person;
    s.newProfile = false;
    s.bounded = true;
    s.optIn = "1";
    CHECK(!fsn::runsHere(s));
}

// A WINDOW THAT HAS ALREADY READ THE FRAME serves it from its own copy: only a newer frame, whole when it fits, and the maximum of each group when it does not.
void testAKeptFrameIsServed() {
    const std::vector<float> kept = {-90.0f, -91.0f, -92.0f, -20.0f, -93.0f, -94.0f, -95.0f, -30.0f};
    std::vector<float> out(8, 7.0f);
    FoxSpectrumInfo info{};
    info.structSize = sizeof(info);
    CHECK(fsn::keptFrameSpectrum(kept, 0, 98e6, 2e6, 0, info, out.data(), 8) == FOXAPI_NO_CHANGE);   // no frame kept yet
    CHECK(fsn::keptFrameSpectrum(kept, 5, 98e6, 2e6, 5, info, out.data(), 8) == FOXAPI_NO_CHANGE);   // already had it
    CHECK(fsn::keptFrameSpectrum({}, 5, 98e6, 2e6, 0, info, out.data(), 8) == FOXAPI_NO_CHANGE);
    CHECK(out[0] == 7.0f && info.seq == 0);                                                          // and nothing was written
    CHECK(fsn::keptFrameSpectrum(kept, 5, 98e6, 2e6, 4, info, out.data(), 8) == FOXAPI_OK);
    CHECK(out == kept);
    CHECK(info.seq == 5 && info.copied == 8 && info.binCount == 8 && info.centreHz == 98e6 && info.spanHz == 2e6);
    std::vector<float> four(4, 0.0f);
    CHECK(fsn::keptFrameSpectrum(kept, 6, 98e6, 2e6, 5, info, four.data(), 4) == FOXAPI_OK);
    CHECK((four == std::vector<float>{-90.0f, -20.0f, -93.0f, -30.0f}));   // each narrow carrier survives
    CHECK(info.copied == 4 && info.binCount == 8);
}

// BOTH WINDOWS START IT BY THAT ONE DECISION and through the one adapter. The windows are not run on a person's new profile here: they would open whatever radio is plugged in
// (tests/test_first_sound_app.cpp runs the old window on a fixture radio; src/slint/tests/test_slint_first_sound.cpp runs the adapter on one).
void testBothWindowsUseTheOne(const std::string& root) {
    const auto text = [&](const char* rel) {
        std::ifstream in(root + "/" + rel, std::ios::binary);
        const std::string t((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(!t.empty());
        return t;
    };
    const std::string slintMain = text("src/slint/main.cpp");
    const std::string classic = text("src/gui/app_window.cpp");
    for (const std::string* w : {&slintMain, &classic}) {
        CHECK(w->find("cascade::core::firstsound::startFirstSound(") != std::string::npos);
        CHECK(w->find("firstsound::shouldStart(") == std::string::npos);   // neither window decides for itself
    }
    CHECK(slintMain.find("start.newProfile = restored.newProfile;") != std::string::npos);
    CHECK(slintMain.find("firstSound->tick(state,") != std::string::npos);
    CHECK(slintMain.find("ui->set_converter_text(ss(firstSound->line()));") != std::string::npos);
    CHECK(classic.find("firstSound_->tick(uiState_,") != std::string::npos);
    CHECK(text("src/main.cpp").find("host.newProfile = restored.newProfile;") != std::string::npos);
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
// 0.99.121, lane NS1: "No FM station was found" on a working radio. Each test below is one way a real look came back empty, or one thing the answer must never say.
// ---------------------------------------------------------------------------------------------------------------------------------------------------------------

// A FIRST LOOK THAT CAME BACK EMPTY IS NOT THE ANSWER. The stations are there from 5.8 s into the run on (just after the first look ended) (the gain was still settling, the first retunes had not yet
// reached the radio): look one hears none, and the second look has to find the strongest.
void testASecondLookFindsWhatTheFirstMissed() {
    Radio r;
    r.airLate = {{95.8e6, -48.0, 80000.0}, {104.9e6, -57.0, 80000.0}};
    r.airLateAtS = 5.8;
    fsn::Controller c;
    const double took = drive(c, r);
    std::printf("      stations only after 5.8 s: %s after %.1f s\n", fsn::resultName(c.result()), took);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(r.tuned, 95.8e6, 1.0);
    CHECK(c.line() == "Playing the strongest FM station found. Tune anywhere.");
    CHECK(took < 30.0);   // the design target: sound in under 30 seconds, second look included
}

// A BUSY COMPUTER'S LATE FRAMES MUST NOT HIDE THE END OF THE BAND. A frame every 0.67 s: every step is left after its 1.5 s wait, the 18 s budget of the look runs out
// before the last centres, and the only station is at the top of the band. The old answer was "no station" with the top of the band never looked at.
void testSlowFramesDoNotLoseTheBand() {
    Radio r;
    r.frameEveryTicks = 20;
    r.air = {{107.7e6, -50.0, 80000.0}};
    fsn::Controller c;
    const double took = drive(c, r, 80.0);
    std::printf("      a frame every 0.67 s, a station at the top of the band: %s after %.1f s\n", fsn::resultName(c.result()), took);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(r.tuned, 107.7e6, 1.0);
}

// A LOOK CUT SHORT BY TIME SAYS NOTHING WAS DECIDED (14 Dec direction: 27 of 87 installs on 0.99.120 had a PC that had fallen behind while first sound ran). The frames stop
// coming from 3 s to 26 s into the run: look one judges the first few centres and runs out of its 18 s, look two spends its start on the stall. The only station is at a
// centre neither look judged. "No station" may only follow a look at EVERY centre, so a further look (bounded) takes the centres still unjudged and finds it.
void testALookCutShortByTimeIsNotNoStation() {
    Radio r;
    r.stallFromS = 3.0;
    r.stallToS = 26.0;
    r.air = {{105.9e6, -50.0, 80000.0}};
    fsn::Controller c;
    const double took = drive(c, r, 120.0);
    std::printf("      frames stalled from 3 s to 26 s, a station near the top: %s after %.1f s (%d look(s))\n", fsn::resultName(c.result()), took, c.looksTaken());
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(r.tuned, 105.9e6, 1.0);
    CHECK(took < fsn::Controller::kScanTotalBudgetS + 20.0);
}

// A BAND THAT COULD NOT BE LOOKED AT IS NOT "NO STATION". Frames that stop for good after the first centres: the bound ends it, and the answer is "undecided" (nothing
// said), never the line that tells the person to check the antenna.
void testABandNeverFullyLookedAtIsUndecidedNotNoStation() {
    Radio r;
    r.stallFromS = 3.0;
    r.stallToS = 1.0e9;
    fsn::Controller c;
    const double took = drive(c, r, 200.0);
    std::printf("      frames stop for good after 3 s: %s after %.1f s\n", fsn::resultName(c.result()), took);
    CHECK(c.result() == fsn::Result::Undecided);
    CHECK(c.line().empty());
    CHECK(took < fsn::Controller::kScanTotalBudgetS + 20.0);
}

// A SIGNAL THAT IS NOT A FULL STATION IS NOT "NO STATION". A signal 9 dB over the floor is under the station judge's 12 dB; the radio hears it, so the line must not
// say there is nothing and the dial must not be left in the middle of the band. (Before 0.99.121: "No FM station was found. Check that an antenna is connected" with
// the dial at the middle of the band, on a radio that was receiving.)
void testAWeakSignalIsTunedAndNotCalledNoStation() {
    Radio r;
    r.air = {{101.3e6, -91.0, 80000.0}};   // the floor is about -100 dB: 9 dB over it
    fsn::Controller c;
    drive(c, r);
    CHECK(c.line() != "No FM station was found. Check that an antenna is connected, then tune anywhere.");
    CHECK_NEAR(r.tuned, 101.3e6, 100000.0);
    CHECK(r.wfm);
}

// WHAT THE SECOND LOOK SAVES, STATED PLAINLY: a station that shows up in the first look is taken in it, with no second look.
void testAStationInTheFirstLookNeedsNoSecond() {
    Radio r;
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    const double took = drive(c, r);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK(took < 12.0);
}

// NS1-NEWAPI-BEGIN
// --- the judge (core/signal_judge.hpp) ---------------------------------------------------------------------------------------------------------------------------

struct Recorded {
    std::vector<std::vector<std::vector<float>>> runs;   // runs x steps x bins
    std::vector<double> centres;                          // per step
    double spanHz = 0.0;
};

// Three real looks of an RTL-SDR with NOTHING on its antenna input (2026-12-14): 13 centres each, the mean of three frames per centre, 1024 bins over 2.048 MHz. Each has
// the radio's own artefact, a 40 kHz wide hump 10 to 17 dB high 404 kHz above its centre, at every centre.
Recorded loadNoiseOnly(const std::string& root) {
    Recorded out;
    std::ifstream in(root + "/tests/fixtures/first_sound/noise_only_rtlsdr.bin", std::ios::binary);
    char magic[4] = {0, 0, 0, 0};
    std::uint32_t runs = 0, steps = 0, bins = 0;
    in.read(magic, 4);
    in.read(reinterpret_cast<char*>(&runs), 4);
    in.read(reinterpret_cast<char*>(&steps), 4);
    in.read(reinterpret_cast<char*>(&bins), 4);
    CHECK(in.good() && std::string(magic, 4) == "NS1N" && runs == 3 && steps == 13 && bins == 1024);
    if (!in.good() || runs != 3 || steps != 13 || bins != 1024) { return out; }
    out.runs.assign(runs, std::vector<std::vector<float>>(steps, std::vector<float>(bins)));
    for (std::uint32_t r = 0; r < runs; ++r) {
        for (std::uint32_t k = 0; k < steps; ++k) {
            double c = 0.0, sp = 0.0;
            in.read(reinterpret_cast<char*>(&c), 8);
            in.read(reinterpret_cast<char*>(&sp), 8);
            in.read(reinterpret_cast<char*>(out.runs[r][k].data()), static_cast<std::streamsize>(bins * 4));
            if (r == 0) { out.centres.push_back(c); }
            out.spanHz = sp;
        }
    }
    CHECK(in.good());
    return out;
}

cascade::core::signal::Finding judgeLook(const std::vector<std::vector<float>>& steps, const std::vector<double>& centres, double span) {
    cascade::core::signal::SignalLook look;
    for (std::size_t i = 0; i < steps.size(); ++i) { look.addStep(steps[i].data(), steps[i].size(), centres[i], span); }
    return look.finding();
}

void testTheJudgeHearsNothingOnARadioWithNoAntenna(const Recorded& rec) {
    for (const auto& run : rec.runs) {
        const auto f = judgeLook(run, rec.centres, rec.spanHz);
        CHECK(!f.heard);
        CHECK(f.backgroundKnown && f.steps == 13);
    }
}

void testTheJudgeHearsASignalInTheSameNoise(const Recorded& rec) {
    // a flat 150 kHz wide hump added in power at one frequency, in every centre that covers it, over the recorded noise: 8 dB over the floor and up
    for (const double db : {8.0, 10.0, 25.0}) {
        for (const auto& run : rec.runs) {
            auto steps = run;
            const double stationHz = rec.centres[4] - 300000.0;
            for (std::size_t k = 0; k < steps.size(); ++k) {
                const double binHz = rec.spanHz / 1024.0;
                for (std::size_t i = 0; i < 1024; ++i) {
                    const double f = rec.centres[k] - rec.spanHz / 2.0 + (static_cast<double>(i) + 0.5) * binHz;
                    if (std::fabs(f - stationHz) <= 75000.0) {
                        std::vector<float> lv(steps[k].begin() + 100, steps[k].begin() + 400);
                        std::nth_element(lv.begin(), lv.begin() + 60, lv.end());
                        const double floorDb = lv[60];
                        steps[k][i] = static_cast<float>(10.0 * std::log10(std::pow(10.0, steps[k][i] / 10.0) + std::pow(10.0, (floorDb + db) / 10.0)));
                    }
                }
            }
            const auto f = judgeLook(steps, rec.centres, rec.spanHz);
            CHECK(f.heard);
            CHECK_NEAR(f.hz, stationHz, 60000.0);
        }
    }
}

// Constructed frames: a fixed-offset artefact of any width is the radio's, a signal at one frequency is the air's.
void testTheJudgeKnowsTheRadiosOwnArtefactFromASignal() {
    const std::size_t n = 1024;
    const double span = 2.048e6, binHz = span / n;
    std::vector<double> centres;
    for (int k = 0; k < 13; ++k) { centres.push_back(88.3e6 + 1.6e6 * k); }
    const auto build = [&](double artefactDb, double artefactBins, double stationDb, double stationHz) {
        std::vector<std::vector<float>> steps;
        std::mt19937 rng(7);
        std::uniform_real_distribution<float> noise(-1.0f, 1.0f);
        for (const double c : centres) {
            std::vector<float> m(n);
            for (std::size_t i = 0; i < n; ++i) {
                const double f = c - span / 2.0 + (static_cast<double>(i) + 0.5) * binHz;
                float v = -80.0f + noise(rng);
                if (std::fabs(static_cast<double>(i) - (512.0 + 200.0)) <= artefactBins / 2.0) { v += static_cast<float>(artefactDb); }   // 400 kHz above every centre
                if (stationDb > 0.0 && std::fabs(f - stationHz) <= 75000.0) { v += static_cast<float>(stationDb); }
                m[i] = v;
            }
            steps.push_back(std::move(m));
        }
        return steps;
    };
    // a 17 dB artefact, 4 bins and 40 bins wide, at the same offset of all 13 centres: not a signal
    CHECK(!judgeLook(build(17.0, 4.0, 0.0, 0.0), centres, span).heard);
    CHECK(!judgeLook(build(17.0, 40.0, 0.0, 0.0), centres, span).heard);
    // a 12 dB station at one frequency (seen from two overlapping centres at two offsets) beside that artefact: heard, and where it is
    const auto both = judgeLook(build(17.0, 40.0, 12.0, 98.1e6), centres, span);
    CHECK(both.heard);
    CHECK_NEAR(both.hz, 98.1e6, 40000.0);
    CHECK(both.widthHz >= 100000.0 && both.widthHz <= 220000.0);
    // a narrow spur at one frequency (not at a fixed offset) is not wide enough to be a signal
    std::vector<std::vector<float>> spur = build(0.0, 1.0, 0.0, 0.0);
    for (std::size_t k = 0; k < centres.size(); ++k) {
        for (std::size_t i = 0; i < n; ++i) {
            const double f = centres[k] - span / 2.0 + (static_cast<double>(i) + 0.5) * binHz;
            if (std::fabs(f - 101.0e6) <= 3000.0) { spur[k][i] += 30.0f; }
        }
    }
    CHECK(!judgeLook(spur, centres, span).heard);
    // too few centres to know the background: only a strong signal is believed, and the answer says so
    const auto artefactOnly = build(17.0, 40.0, 0.0, 0.0);
    const std::vector<std::vector<float>> three(artefactOnly.begin(), artefactOnly.begin() + 3);
    const auto weakFew = judgeLook(three, std::vector<double>(centres.begin(), centres.begin() + 3), span);
    CHECK(!weakFew.heard && !weakFew.backgroundKnown && weakFew.steps == 3);
    const auto loudAll = build(0.0, 1.0, 40.0, centres[1] + 100000.0);
    const std::vector<std::vector<float>> loud(loudAll.begin(), loudAll.begin() + 3);
    const auto loudFew = judgeLook(loud, std::vector<double>(centres.begin(), centres.begin() + 3), span);
    CHECK(loudFew.heard && !loudFew.backgroundKnown);
    // bad input is no signal and no crash; a frame of another geometry is ignored
    cascade::core::signal::SignalLook bad;
    bad.addStep(nullptr, 0, 98e6, 2e6);
    const float few[4] = {0, 0, 0, 0};
    bad.addStep(few, 4, 98e6, 2e6);
    CHECK(bad.steps() == 0 && !bad.finding().heard);
    cascade::core::signal::SignalLook mixed;
    const std::vector<float> a(1024, -80.0f), b(512, -80.0f);
    mixed.addStep(a.data(), a.size(), 98e6, 2.048e6);
    mixed.addStep(b.data(), b.size(), 99e6, 2.048e6);
    CHECK(mixed.steps() == 1);
}

// A LOOK ON A RADIO WITH NO ANTENNA SAYS "NO STATION" - after two looks, and never "weak signals". The air is the recorded noise.
void testNoAntennaIsStillNoStationAfterTwoLooks(const Recorded& rec) {
    Radio r;
    r.rate = 2048000.0;
    r.frames = [&](double centre, double, std::uint64_t seq) {
        std::size_t best = 0;
        for (std::size_t i = 0; i < rec.centres.size(); ++i) {
            if (std::fabs(rec.centres[i] - centre) < std::fabs(rec.centres[best] - centre)) { best = i; }
        }
        std::vector<float> f = rec.runs[0][best];
        std::mt19937 rng(static_cast<unsigned>(seq));
        std::uniform_real_distribution<float> jitter(-0.3f, 0.3f);
        for (float& x : f) { x += jitter(rng); }
        return f;
    };
    fsn::Controller c;
    const double took = drive(c, r);
    std::printf("      recorded noise only: %s after %.1f s, %d looks\n", fsn::resultName(c.result()), took, c.looksTaken());
    CHECK(c.result() == fsn::Result::NoStation);
    CHECK(c.looksTaken() == 2);
    CHECK(!c.signal().heard);
    CHECK(c.line() == "No FM station was found. Check that an antenna is connected, then tune anywhere.");
    CHECK(r.tuned >= 87.5e6 && r.tuned <= 108.0e6);
    CHECK(took < 30.0);
}

// THE ANSWER THE SETUP'S RADIO CHECK ASKS: with a real station in the air the look ends Playing, the judge has heard it, and the second look is not taken.
void testTheControllerReportsWhatTheJudgeHeard() {
    Radio r;
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::Playing && c.looksTaken() == 1);
    CHECK(c.signal().heard);
    CHECK_NEAR(c.signal().hz, 95.8e6, 100000.0);
    CHECK_NEAR(c.tunedHz(), 95.8e6, 1.0);
    Radio weak;
    weak.air = {{101.3e6, -91.0, 80000.0}};
    fsn::Controller w;
    drive(w, weak);
    CHECK(w.result() == fsn::Result::WeakSignal && w.looksTaken() == 2);
    CHECK(w.line() == "Only weak signals were found. Playing the strongest one. Tune anywhere.");
    CHECK(w.signal().heard && w.signal().backgroundKnown);
}

// --- a radio opened through SoapySDR ---------------------------------------------------------------------------------------------------------------------------

void testSoapyFamiliesAndRates() {
    CHECK(fsn::soapyDriverKey("driver=uhd,serial=31AB") == "uhd");
    CHECK(fsn::soapyDriverKey("serial=1, Driver = UHD ,type=b200") == "uhd");
    CHECK(fsn::soapyDriverKey("serial=1").empty());
    for (const char* a : {"driver=uhd,serial=1", "driver=rtlsdr", "driver=hackrf", "driver=airspy", "driver=airspyhf", "driver=sdrplay", "driver=sddc", "driver=hydrasdr"}) { CHECK(fsn::soapyHearsFm(a)); }
    for (const char* a : {"driver=audio", "driver=remote,remote=tcp://x", "driver=null", "driver=plutosdr", "", "serial=1"}) { CHECK(!fsn::soapyHearsFm(a)); }
    // a USRP B200 on USB 2 is taken at 8 MS/s at most
    const std::vector<double> b200 = fsn::safeRateOrder({1.0e6, 2.0e6, 4.0e6, 8.0e6, 16.0e6, 32.0e6, 56.0e6}, fsn::kSoapyMaxRateHz);
    CHECK(!b200.empty() && b200[0] == 2.0e6);
    for (const double v : b200) { CHECK(v <= 8.0e6 + 1.0); }
    CHECK(fsn::safeRateOrder({16.0e6, 56.0e6}, fsn::kSoapyMaxRateHz).empty());
    CHECK(fsn::safeRateOrder({16.0e6, 56.0e6}).size() == 2);   // no cap given: as before
}

Radio usrpOnly() {
    Radio r;
    r.nativeListed = false;
    r.soapyId = "soapy:driver=uhd,serial=31AB";
    r.offered = {250000.0, 1.0e6, 2.0e6, 4.0e6, 8.0e6, 16.0e6, 56.0e6};
    r.rate = 16.0e6;   // it opened on a rate that is too wide for USB 2
    r.rangeKnown = true;
    r.rangeLo = 70.0e6;
    r.rangeHi = 6.0e9;
    return r;
}

void testAUsrpOnlyDeskGetsAFirstSound() {
    Radio r = usrpOnly();
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    const double took = drive(c, r);
    std::printf("      USRP only: %s after %.1f s\n", fsn::resultName(c.result()), took);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK_NEAR(r.tuned, 95.8e6, 1.0);
    CHECK(logged(r, "scan") && logged(r, "scanall"));
    CHECK(logged(r, "open soapy:driver=uhd,serial=31AB"));
    CHECK(r.rate <= 8.0e6 + 1.0);   // never above what USB 2 carries
    CHECK(r.wfm && r.running);
    CHECK(took < 30.0);
}

void testANativeRadioIsNeverPassedOverForASoapyOne() {
    Radio r;
    r.soapyId = "soapy:driver=uhd,serial=31AB";
    r.soapyScanned = true;   // both are listed
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK(logged(r, "open rtlsdr:serial=00000001"));
    CHECK(!logged(r, "open soapy") && !logged(r, "scanall"));
}

void testASoapySoundCardIsNotARadio() {
    Radio r;
    r.nativeListed = false;
    r.soapyId = "";   // the host never offers an "audio", "remote" or "null" row: nothing is listed
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::NoRadio);
    CHECK(!logged(r, "open"));
}

void testARadioThatCannotTuneTheBandIsToldNothing() {
    Radio r = usrpOnly();
    r.rangeLo = 325.0e6;   // a radio whose range starts above the FM band
    r.rangeHi = 3.8e9;
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::NotFmRadio);
    CHECK(c.line().empty());
    CHECK(!logged(r, "centre") && !logged(r, "wfm") && !logged(r, "tune"));
    // a radio that does not say its range is scanned, as before
    Radio quiet = usrpOnly();
    quiet.rangeKnown = false;
    quiet.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller q;
    drive(q, quiet);
    CHECK(q.result() == fsn::Result::Playing);
}

void testASoapyRadioWithNoSafeRateIsLeftAlone() {
    Radio r = usrpOnly();
    r.offered = {16.0e6, 56.0e6};
    r.air = {{95.8e6, -48.0, 80000.0}};
    fsn::Controller c;
    drive(c, r);
    CHECK(c.result() == fsn::Result::NoSafeRate);
    CHECK(c.line().empty());
    CHECK(r.rate == 16.0e6 && !logged(r, "centre"));
}

// --- the host: which radio it picks, and the test seam ------------------------------------------------------------------------------------------------------------

struct FakeDesk {
    // the Source list: rows 0-2 are the generator, the file and the sound card; then what is listed
    std::vector<std::pair<std::string, std::string>> rows;   // detail (driver:...), the whole id
    std::vector<FoxCommand> sent;
    std::uint64_t picks = 0;   // sources chosen (fact.source.picks)
    fsn::FirstSoundHost::Io io() {
        fsn::FirstSoundHost::Io out;
        out.readList = [this](std::uint32_t list, std::uint32_t index, FoxListItem* item) -> std::int32_t {
            if (list != FOXAPI_LIST_DEVICES) { return 0; }
            const std::size_t row = index;
            if (row < 3 || row - 3 >= rows.size()) { return static_cast<std::int32_t>(index); }   // not an entry: the count is what was asked for
            item->id = static_cast<std::uint32_t>(row + 1);
            std::snprintf(item->detail, sizeof(item->detail), "%s", rows[row - 3].first.c_str());
            return static_cast<std::int32_t>(index) + 1;
        };
        out.fact = [this](const std::string& key, std::string& value) {
            if (key == "fact.source.picks") { value = std::to_string(picks); return true; }
            const std::string prefix = "fact.source.id.";
            if (key.rfind(prefix, 0) != 0) { return false; }
            const std::size_t id = static_cast<std::size_t>(std::stoul(key.substr(prefix.size())));
            if (id < 4 || id - 4 >= rows.size()) { return false; }
            value = rows[id - 4].second;
            return true;
        };
        out.submit = [this](const FoxCommand& c) { sent.push_back(c); };
        out.spectrum = [](std::uint64_t, FoxSpectrumInfo&, float*, std::uint32_t) -> std::int32_t { return FOXAPI_NO_CHANGE; };
        return out;
    }
};

FoxReceiverState idleState() {
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    return st;
}

std::string opened(const FakeDesk& d) {
    for (const FoxCommand& c : d.sent) {
        if (c.op == FOXAPI_OP_SELECT_SOURCE) { return c.text; }
    }
    return {};
}

void testTheHostPicksRadios() {
    // the RTL-SDR first even when a USRP is listed before it
    {
        FakeDesk d;
        d.rows = {{"soapy:driver=uhd,serial=1", "soapy:driver=uhd,serial=1"}, {"rtlsdr:serial=1", "rtlsdr:serial=1"}};
        fsn::FirstSoundHost h(d.io(), fsn::Band{});
        for (int i = 0; i < 40; ++i) { h.tick(idleState(), 1000.0 + i * 0.1); }
        CHECK(opened(d) == "rtlsdr:serial=1");
    }
    // a sound card, a network source and a driver that is not a radio are not offered; a USRP is, after the whole search
    {
        FakeDesk d;
        d.rows = {{"soapy:driver=audio,device=0", "soapy:driver=audio,device=0"}, {"soapy:driver=remote,remote=tcp://h", "soapy:driver=remote,remote=tcp://h"}};
        fsn::FirstSoundHost h(d.io(), fsn::Band{});
        for (int i = 0; i < 120; ++i) { h.tick(idleState(), 1000.0 + i * 0.1); }
        CHECK(opened(d).empty());
        bool scanAll = false, scanNative = false;
        for (const FoxCommand& c : d.sent) {
            scanAll = scanAll || c.op == FOXAPI_OP_SCAN_DEVICES;
            scanNative = scanNative || c.op == FOXAPP_OP_SCAN_NATIVE_ONLY;
        }
        CHECK(scanNative && scanAll);
    }
    {
        FakeDesk d;
        d.rows = {{"soapy:driver=audio,device=0", "soapy:driver=audio,device=0"}, {"soapy:driver=uhd,serial=31AB", "soapy:driver=uhd,serial=31AB"}};
        fsn::FirstSoundHost h(d.io(), fsn::Band{});
        for (int i = 0; i < 80; ++i) { h.tick(idleState(), 1000.0 + i * 0.1); }
        CHECK(opened(d) == "soapy:driver=uhd,serial=31AB");
    }
    // asked again with no radio open (the test radio, a file, a sound card): nothing is selected or scanned
    {
        FakeDesk d;
        d.rows = {{"rtlsdr:serial=1", "rtlsdr:serial=1"}};
        fsn::FirstSoundHost h(d.io(), fsn::Band{});
        h.lookAgain();
        for (int i = 0; i < 80; ++i) { h.tick(idleState(), 1000.0 + i * 0.1); }
        CHECK(d.sent.empty());
        CHECK(!h.refusal().empty());
    }
    // the test seam: only the radios of the named drivers
    {
        FakeDesk d;
        d.rows = {{"rtlsdr:serial=1", "rtlsdr:serial=1"}, {"soapy:driver=uhd,serial=31AB", "soapy:driver=uhd,serial=31AB"}};
        fsn::FirstSoundHost h(d.io(), fsn::Band{}, {"uhd"});
        for (int i = 0; i < 80; ++i) { h.tick(idleState(), 1000.0 + i * 0.1); }
        CHECK(opened(d) == "soapy:driver=uhd,serial=31AB");
    }
}
// NS1-NEWAPI-END

// --- after a finished first-time setup (0.99.122): the setup opens the chosen radio before the window, and its last page promises the strongest station -------------
void testAfterTheSetupTheChosenRadioIsPlayed() {
    fsn::Startup person;
    person.newProfile = true;
    person.radioOpen = true;
    CHECK(!fsn::runsHere(person));       // a radio open for any other reason: left alone, as before
    person.setupPlays = true;
    CHECK(fsn::runsHere(person));
    person.savedRadioKept = true;
    CHECK(fsn::runsHere(person));
    person.newProfile = false;           // somebody who updates: never
    CHECK(!fsn::runsHere(person));

    // the radio is open already, and the setup has chosen sources itself before first sound started (its radio check, then the pick)
    Radio r;
    r.air = {{95.8e6, -48.0, 80000.0}};
    r.open = true;
    r.picks = 3;
    fsn::Controller c;
    c.playTheOpenRadio();
    drive(c, r);
    CHECK(c.result() == fsn::Result::Playing);
    CHECK(!logged(r, "open "));
    CHECK_NEAR(r.tuned, 95.8e6, 60000.0);

    // the person chooses a source while it looks: their hand still wins
    Radio hand;
    hand.air = r.air;
    hand.open = true;
    hand.picks = 3;
    fsn::Controller h;
    h.playTheOpenRadio();
    drive(h, hand, 40.0, [](Radio& m, double s) { if (s > 1.0 && m.picks == 3) { ++m.picks; } });
    CHECK(h.result() == fsn::Result::UserTookOver);

    // the person turns the dial while it looks: it stops, and leaves them where they went
    Radio dial;
    dial.air = r.air;
    dial.open = true;
    fsn::Controller d;
    d.playTheOpenRadio();
    bool turned = false;
    drive(d, dial, 40.0, [&turned](Radio& m, double s) { if (!turned && s > 1.5) { turned = true; m.centre = 145.0e6; m.tuned = 145.0e6; } });
    CHECK(d.result() == fsn::Result::UserTookOver);
    CHECK_NEAR(dial.tuned, 145.0e6, 1.0);

    // a chosen radio that cannot tune FM: nothing is looked for and nothing about it is changed
    Radio air1090;
    air1090.open = true;
    air1090.rangeKnown = true;
    air1090.rangeLo = 978.0e6;
    air1090.rangeHi = 1100.0e6;
    fsn::Controller n;
    n.playTheOpenRadio();
    drive(n, air1090);
    CHECK(n.result() == fsn::Result::NotFmRadio);
    CHECK(air1090.log.empty());

    // NO SETUP INVOLVED: a source the person chose before first sound began is their hand, as it always was
    Radio chose;
    chose.air = r.air;
    chose.picks = 1;
    fsn::Controller x;
    drive(x, chose);
    CHECK(x.result() == fsn::Result::UserTookOver);
    CHECK(!logged(chose, "open "));

    // the chosen radio did not open: no OTHER radio is opened in its place
    Radio gone;
    fsn::Controller g;
    g.playTheOpenRadio();
    drive(g, gone);
    CHECK(g.result() == fsn::Result::OpenFailed);
    CHECK(gone.log.empty());

    // still opening when first sound starts
    Radio slow;
    slow.air = r.air;
    slow.opening = true;
    slow.opensLeft = 60;
    fsn::Controller w;
    w.playTheOpenRadio();
    drive(w, slow);
    CHECK(w.result() == fsn::Result::Playing);
    CHECK(!logged(slow, "open "));

    // the engine takes up the setup's pick a moment AFTER first sound starts (a busy computer): that count is the setup's, not the person's
    Radio late;
    late.air = r.air;
    fsn::Controller l;
    l.playTheOpenRadio();
    bool taken = false;
    drive(l, late, 40.0, [&taken](Radio& m, double s) { if (!taken && s > 0.5) { taken = true; ++m.picks; m.opening = true; m.opensLeft = 10; } });
    CHECK(l.result() == fsn::Result::Playing);
    CHECK(!logged(late, "open "));

    // a source chosen before first sound started is not "the person took over" for a new profile with no radio either (they looked at the radio page and pressed Skip)
    Radio looked;
    looked.air = r.air;
    looked.picks = 2;
    fsn::Controller k;
    k.countPicksFromNow();   // the setup was up: what it picked is its own (without this, see "chose" above)
    drive(k, looked);
    CHECK(k.result() == fsn::Result::Playing);
    CHECK(logged(looked, "open "));
}

void testTheHostPlaysTheSecondRadioWhenItIsTheOpenOne() {
    FakeDesk d;
    d.rows = {{"rtlsdr:serial=1", "rtlsdr:serial=1"}, {"rtlsdr:serial=2", "rtlsdr:serial=2"}};   // two radios; the setup opened the second
    fsn::FirstSoundHost h(d.io(), fsn::Band{});
    h.playTheOpenRadio();
    FoxReceiverState st = idleState();
    st.flags = FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_RUNNING;
    st.sampleRateHz = 2.048e6;
    for (int i = 0; i < 60; ++i) { h.tick(st, 1000.0 + i * 0.1); }
    CHECK(opened(d).empty());              // nothing picked over it, least of all the first one listed
    bool worked = false;
    for (const FoxCommand& c : d.sent) { worked = worked || c.op == FOXAPI_OP_SET_CENTRE || c.op == FOXAPI_OP_SET_MODE; }
    CHECK(worked);                         // and the open one is being used

    // and the way the program starts it: the flag from the finished setup reaches the controller
#ifdef _WIN32
    _putenv_s("FOXSDR_FIRST_SOUND", "1");
#else
    setenv("FOXSDR_FIRST_SOUND", "1", 1);
#endif
    FakeDesk p;
    p.rows = d.rows;
    fsn::Startup start;
    start.newProfile = true;
    start.radioOpen = true;
    start.setupPlays = true;
    const auto started = fsn::startFirstSound(start, "nowhere/config.json", p.io());
    CHECK(started != nullptr);
    for (int i = 0; started && i < 60; ++i) { started->tick(st, 2000.0 + i * 0.1); }
    bool used = false;
    for (const FoxCommand& c : p.sent) { used = used || c.op == FOXAPI_OP_SET_CENTRE || c.op == FOXAPI_OP_SET_MODE; }
    CHECK(used);
    CHECK(opened(p).empty());

    FakeDesk left;   // Skip: the setup was there, nothing it chose is played, its picks do not end the search
    left.rows = d.rows;
    fsn::Startup skipped;
    skipped.newProfile = true;
    skipped.setupRan = true;
    const auto after = fsn::startFirstSound(skipped, "nowhere/config.json", left.io());
    CHECK(after != nullptr);
    CHECK(after && after->countsPicksFromNow());
#ifdef _WIN32
    _putenv_s("FOXSDR_FIRST_SOUND", "");
#else
    unsetenv("FOXSDR_FIRST_SOUND");
#endif
}

}  // namespace

// ANSWERED ONCE, WHENEVER THAT IS (0.99.122): a new person who did not get as far as an answer at the first start gets the search at a later one. The files are
// the ones a first start writes; the later start reads them.
void testTheSearchIsOwedUntilItIsAnswered() {
    namespace cs = cascade::core::setup;
    namespace fs = std::filesystem;
#ifdef _WIN32
    _putenv_s("FOXSDR_FIRST_SOUND", "1");
#else
    setenv("FOXSDR_FIRST_SOUND", "1", 1);
#endif
    const auto profile = [](const char* name) {
        const fs::path dir = fs::temp_directory_path() / "foxsdr-owed" / (std::string(name) + "-" + std::to_string(std::random_device{}()));
        fs::create_directories(dir);
        return dir;
    };
    const auto later = [](bool radioOpen) {   // a later start: there is a settings file now
        fsn::Startup s;
        s.settingsLoaded = true;
        s.radioOpen = radioOpen;
        return s;
    };
    FoxReceiverState open{};
    open.structSize = sizeof(open);
    open.flags = FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_RUNNING;
    open.sampleRateHz = 2.048e6;
    open.centreHz = open.tunedHz = 100.0e6;

    // closed before the end with no radio there, then finished at the next start
    const fs::path a = profile("finish-later");
    CHECK(cs::markNewProfile(a));
    FakeDesk none;
    {
        fsn::Startup first;
        first.newProfile = true;
        first.setupRan = true;
        const auto h = fsn::startFirstSound(first, (a / "config.json").string(), none.io());
        CHECK(h != nullptr);
        FoxReceiverState dark{};
        dark.structSize = sizeof(dark);
        for (int i = 0; h && i < 600; ++i) { h->tick(dark, 10.0 + i * 0.1); }
        CHECK(h && h->finished() && h->result() == fsn::Result::NoRadio);
    }
    CHECK(cs::firstSoundOwed(a));                                  // no radio there is no answer
    FakeDesk desk;
    {
        fsn::Startup s = later(true);
        s.setupRan = s.setupPlays = true;
        const auto h = fsn::startFirstSound(s, (a / "config.json").string(), desk.io());
        CHECK(h != nullptr);
        for (int i = 0; h && i < 1200 && !h->finished(); ++i) { h->tick(open, 100.0 + i * 0.1); }
        CHECK(h && h->finished() && h->result() == fsn::Result::NoStation);   // no frames from this desk: the search ran to its "no station"
    }
    CHECK(!cs::firstSoundOwed(a));                                 // that is an answer
    CHECK(fsn::startFirstSound(later(true), (a / "config.json").string(), desk.io()) == nullptr);

    // closed twice, the second time with a working radio left in use: it is that radio that is searched, and nothing else is opened
    const fs::path b = profile("closed-twice");
    CHECK(cs::markNewProfile(b));
    FakeDesk two;
    two.rows = {{"rtlsdr:serial=1", "rtlsdr:serial=1"}, {"rtlsdr:serial=2", "rtlsdr:serial=2"}};
    {
        fsn::Startup s = later(true);   // the radio the first start left is restored
        const auto h = fsn::startFirstSound(s, (b / "config.json").string(), two.io());
        CHECK(h != nullptr);
        for (int i = 0; h && i < 30; ++i) { h->tick(open, 10.0 + i * 0.1); }
        CHECK(opened(two).empty());
        CHECK(!two.sent.empty());
    }
    // ...and the program was closed during that search: still owed
    CHECK(cs::firstSoundOwed(b));
    CHECK(fsn::startFirstSound(later(false), (b / "config.json").string(), two.io()) != nullptr);

    // the person tunes by hand: theirs, for good
    const fs::path c = profile("their-hand");
    CHECK(cs::markNewProfile(c));
    {
        fsn::Startup first;
        first.newProfile = true;
        first.radioOpen = false;
        FakeDesk d;
        const auto h = fsn::startFirstSound(first, (c / "config.json").string(), d.io());
        FoxReceiverState dark{};
        dark.structSize = sizeof(dark);
        dark.tunedHz = 100.0e6;
        for (int i = 0; h && i < 600; ++i) { h->tick(dark, 10.0 + i * 0.1); }   // ended with no radio
        CHECK(cs::firstSoundOwed(c));
        d.picks = 1;                                               // then they pick a source themselves
        for (int i = 0; h && i < 10; ++i) { h->tick(dark, 80.0 + i * 0.1); }
    }
    CHECK(!cs::firstSoundOwed(c));
    {
        fsn::Startup s = later(true);
        s.setupRan = s.setupPlays = true;
        FakeDesk d;
        CHECK(fsn::startFirstSound(s, (c / "config.json").string(), d.io()) == nullptr);   // finished the setup at the second start: no search
    }

    // an existing person: settings and no note of a new profile. Never.
    const fs::path e = profile("existing");
    {
        std::ofstream(e / "config.json") << "{}";
        fsn::Startup s = later(true);
        s.setupRan = s.setupPlays = true;
        FakeDesk d;
        CHECK(fsn::startFirstSound(s, (e / "config.json").string(), d.io()) == nullptr);
        CHECK(!fs::exists(e / cs::kSetupFile));
    }
#ifdef _WIN32
    _putenv_s("FOXSDR_FIRST_SOUND", "");
#else
    unsetenv("FOXSDR_FIRST_SOUND");
#endif
}

int main(int argc, char** argv) {
    testWhenItRuns();
    testBandRadioAndRates();
    testTheScanPlanCoversTheBand();
    testTheScorePicksTheStrongestStationNotASpur();
    testTheWholeRunPlaysTheStrongestStation();
    testAfterTheSetupTheChosenRadioIsPlayed();
    testTheHostPlaysTheSecondRadioWhenItIsTheOpenOne();
    testTheSearchIsOwedUntilItIsAnswered();
    testNoStationSaysSo();
    testARefusedRateFallsBack();
    testNoRadioDoesNothing();
    testAFailedOpenIsLeftToTheProgramsOwnWords();
    testASlowOpenIsWaitedFor();
    testThePersonWins();
    testLookAgainSweepsTheBandWithTheOpenRadio();
    testLookAgainNeverChoosesASource();
    testLookAgainLeavesAnEmptyPlace();
    testAChoiceOfSourceEndsIt();
    testWhereItRuns();
    testAStoppedReceiverIsStartedAndSlowStepsStayInBudget();
    testAKeptFrameIsServed();
    testASecondLookFindsWhatTheFirstMissed();
    testSlowFramesDoNotLoseTheBand();
    testAWeakSignalIsTunedAndNotCalledNoStation();
    testALookCutShortByTimeIsNotNoStation();
    testABandNeverFullyLookedAtIsUndecidedNotNoStation();
    testAStationInTheFirstLookNeedsNoSecond();
    // NS1-NEWAPI-BEGIN
    testTheJudgeKnowsTheRadiosOwnArtefactFromASignal();
    testTheControllerReportsWhatTheJudgeHeard();
    testSoapyFamiliesAndRates();
    testAUsrpOnlyDeskGetsAFirstSound();
    testANativeRadioIsNeverPassedOverForASoapyOne();
    testASoapySoundCardIsNotARadio();
    testARadioThatCannotTuneTheBandIsToldNothing();
    testASoapyRadioWithNoSafeRateIsLeftAlone();
    testTheHostPicksRadios();
    if (argc > 1) {
        const Recorded rec = loadNoiseOnly(argv[1]);
        if (!rec.runs.empty()) {
            testTheJudgeHearsNothingOnARadioWithNoAntenna(rec);
            testTheJudgeHearsASignalInTheSameNoise(rec);
            testNoAntennaIsStillNoStationAfterTwoLooks(rec);
        }
    }
    // NS1-NEWAPI-END
    CHECK(argc > 1);
    if (argc > 1) { testBothWindowsUseTheOne(argv[1]); }
    return testSummary("test_first_sound");
}
