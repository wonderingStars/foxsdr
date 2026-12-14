// Tests for the first-run setup's REAL listen (src/slint/setup_win_hooks.cpp listenWith, 0.99.121, lane SW1) joined to lane NS1's any-signal judge, over a STAND-IN ENGINE: a made-up radio that
// retunes when told, serves spectrum frames on a clock the test moves, and has the artefacts a real RTL-SDR has (a fixed-offset hump). No real radio, no window, no sound, no network.
//
//   L1  noise and the radio's own hump, nothing else: NOT heard, and not "undecided" either (a whole look was taken): the check may say "nothing heard"
//   L2  a station on the air: heard (Weak or Strong), on the first look and on the second
//   L3  the look is cut short (frames stop): UNDECIDED - never heard, never "no signal"; samples did arrive
//   L4  a radio that sends no frames at all: no samples, not undecided (the check's own "no samples" rule handles it)
//   L5  a radio that will not retune (clamped): too few centres judged: undecided, not "no signal"
//   L6  the commands: only SET_CENTRE (receive only), six centres, the second look half a step along
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <set>
#include <vector>

#include "setup_win_hooks.hpp"
#include "test_check.hpp"

using foxsdr::setupwin::EngineIo;
using foxsdr::setupwin::listenWith;
namespace sc = cascade::core::setupcheck;

namespace {

struct FakeRadio {
    std::int64_t now = 0;
    double base = 100.0e6;
    double span = 2.4e6;
    double centre = 100.0e6;
    double target = 100.0e6;
    std::int64_t retuneDoneAt = 0;
    bool retunes = true;                // false: clamped, never leaves its centre
    std::int64_t framesUntil = INT64_MAX;   // frames stop arriving after this time
    bool silent = false;                // no frames at all
    double stationHz = 0.0;             // 0: none
    double stationDb = 22.0;
    double stationWidthHz = 150e3;
    std::vector<double> commanded;
    std::vector<std::uint32_t> ops;

    std::uint32_t lcg = 12345u;
    float noise() {
        lcg = lcg * 1664525u + 1013904223u;
        return static_cast<float>((lcg >> 16) & 0xFF) / 255.0f - 0.5f;   // +-0.5 dB
    }

    EngineIo io() {
        EngineIo e;
        e.nowMs = [this] { return now; };
        e.sleepMs = [this](int ms) { now += ms; };
        e.submit = [this](const FoxCommand& c) {
            ops.push_back(c.op);
            if (c.op == FOXAPI_OP_SET_CENTRE) {
                commanded.push_back(c.num[0]);
                if (retunes) {
                    target = c.num[0];
                    retuneDoneAt = now + 120;
                }
            }
        };
        e.spectrum = [this](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) -> std::int32_t {
            if (silent || now > framesUntil) { return FOXAPI_NO_CHANGE; }
            now += 5;   // reading takes a moment, so a loop that spins still moves the clock
            const std::uint64_t seq = static_cast<std::uint64_t>(now / 33) + 1;
            if (seq <= since) { return FOXAPI_NO_CHANGE; }
            centre = now >= retuneDoneAt ? target : centre;
            const std::uint32_t n = cap < 4096u ? cap : 4096u;
            for (std::uint32_t i = 0; i < n; ++i) {
                const double off = (static_cast<double>(i) / n - 0.5) * span;
                double db = -80.0 + noise();
                if (std::fabs(off - 404e3) < 20e3) { db += 12.0; }                     // the radio's own hump, fixed OFFSET from its centre
                if (stationHz > 0.0 && std::fabs(centre + off - stationHz) < stationWidthHz / 2) { db += stationDb; }   // a station, fixed FREQUENCY
                bins[i] = static_cast<float>(db);
            }
            info = FoxSpectrumInfo{};
            info.structSize = sizeof(info);
            info.binCount = n;
            info.seq = seq;
            info.centreHz = centre;
            info.spanHz = span;
            info.copied = n;
            return FOXAPI_OK;
        };
        return e;
    }
};

void testNothingOnTheAir() {
    FakeRadio r;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples);
    CHECK(l.level == sc::Level::None);
    CHECK(!l.undecided);                                  // six centres were judged: this is a real "heard nothing"
    CHECK(l.detail.find("6 of 6") != std::string::npos);
    const sc::ListenResult l2 = listenWith(e, 1);
    CHECK(l2.level == sc::Level::None && !l2.undecided);
}

void testAStationIsHeard() {
    for (int look = 0; look < 2; ++look) {
        FakeRadio r;
        r.stationHz = r.base + 0.3 * r.span;              // inside the usable middle of some centres
        EngineIo e = r.io();
        const sc::ListenResult l = listenWith(e, look);
        CHECK(l.gotSamples && l.level != sc::Level::None && !l.undecided);
    }
    FakeRadio loud;
    loud.stationHz = loud.base + 0.25 * loud.span;
    loud.stationDb = 35.0;
    EngineIo e = loud.io();
    CHECK(listenWith(e, 0).level == sc::Level::Strong);
}

void testALookCutShortIsUndecided() {
    FakeRadio r;
    r.framesUntil = 1200;                                 // the frames stop about two steps in
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples);
    CHECK(l.level == sc::Level::None);
    CHECK(l.undecided);                                   // NOT "no signal": too little of the band was looked at to say
    CHECK(l.detail.find("of 6 steps judged") != std::string::npos && l.detail.find("6 of 6") == std::string::npos);
}

void testNoFramesAtAll() {
    FakeRadio r;
    r.silent = true;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(!l.gotSamples && l.level == sc::Level::None && !l.undecided);
    CHECK(r.ops.empty());                                 // nothing to retune: no command was sent
}

void testARadioThatWillNotRetuneIsUndecided() {
    FakeRadio r;
    r.retunes = false;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples && l.level == sc::Level::None && l.undecided);
}

void testTheCommandsAreReceiveOnlyAndSpreadTheCentres() {
    FakeRadio r;
    EngineIo e = r.io();
    (void)listenWith(e, 0);
    for (const std::uint32_t op : r.ops) { CHECK(op == FOXAPI_OP_SET_CENTRE); }    // retune and nothing else: no transmit, no mode, no gain
    CHECK(r.commanded.size() == 6);
    std::set<long long> distinct;
    for (const double c : r.commanded) { distinct.insert(static_cast<long long>(c)); }
    CHECK(distinct.size() == 6);
    CHECK(!r.commanded.empty() && std::fabs(r.commanded.front() - (r.base - 2.0 * 0.8 * r.span)) < 1.0);
    FakeRadio r2;
    EngineIo e2 = r2.io();
    (void)listenWith(e2, 1);
    CHECK(!r2.commanded.empty() && std::fabs(r2.commanded.front() - (r2.base + (0.0 - 2.0 + 0.5) * 0.8 * r2.span)) < 1.0);   // the second look starts half a step along
}

}  // namespace

int main() {
    testNothingOnTheAir();
    testAStationIsHeard();
    testALookCutShortIsUndecided();
    testNoFramesAtAll();
    testARadioThatWillNotRetuneIsUndecided();
    testTheCommandsAreReceiveOnlyAndSpreadTheCentres();
    return testSummary("test_slint_setup_hooks");
}
