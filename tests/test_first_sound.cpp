// FI4: SOUND IN UNDER 30 SECONDS. core/first_sound.hpp is pure, so every path is driven here with plain values: a made-up radio that obeys the controller's
// commands and answers with made-up spectrum frames holding FM stations (wide humps), a narrow spur and a noise floor.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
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

#include "core/first_sound.hpp"
#include "core/first_sound_host.hpp"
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

    void apply(const fsn::Action& a) {
        switch (a.op) {
            case fsn::Op::ScanDevices: log.push_back("scan"); break;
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
        v.radioId = (listedFromStart || (listedAtS > 0 && nowS >= listedAtS)) ? "rtlsdr:serial=00000001" : "";
        v.deviceOpen = open;
        v.opening = opening;
        v.running = running;
        v.wfm = wfm;
        v.sampleRateHz = rate;
        v.centreHz = centre;
        v.sourcePicks = picks;
        if (open) { v.rates = offered; }
        bins = frame(centre, rate, air, 2048, static_cast<unsigned>(++seq));
        v.frameSeq = seq;
        v.frameCentreHz = centre;
        v.frameSpanHz = rate;
        v.bins = bins.data();
        v.binCount = bins.size();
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
    CHECK(r.log == std::vector<std::string>{"scan"});  // one request for a scan, and nothing else was touched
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

}  // namespace

int main(int argc, char** argv) {
    testWhenItRuns();
    testBandRadioAndRates();
    testTheScanPlanCoversTheBand();
    testTheScorePicksTheStrongestStationNotASpur();
    testTheWholeRunPlaysTheStrongestStation();
    testNoStationSaysSo();
    testARefusedRateFallsBack();
    testNoRadioDoesNothing();
    testAFailedOpenIsLeftToTheProgramsOwnWords();
    testASlowOpenIsWaitedFor();
    testThePersonWins();
    testAChoiceOfSourceEndsIt();
    testWhereItRuns();
    testAStoppedReceiverIsStartedAndSlowStepsStayInBudget();
    testAKeptFrameIsServed();
    CHECK(argc > 1);
    if (argc > 1) { testBothWindowsUseTheOne(argv[1]); }
    return testSummary("test_first_sound");
}
