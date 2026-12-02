// test_sdrplay_slow_init.cpp - AN SDRPLAY INIT THAT TAKES LONGER THAN THE CALLER'S WAIT DOES NOT LOSE THE RADIO (review of 0.99.118, drivers finding 4).
//
// start() runs sdrplay_api_Init on a worker and waits kStartWait (4 s) so that the engine's control thread is never held for ever. On expiry it used to strand
// the link, set controlAbandoned_ and mark the process's SDRplay session lost, even when Init returned successfully a moment later: "SDRplay Init was not
// answered", and SDRplay use stayed refused until the service or the program was restarted. At 0.99.117 a slow Init only held the pass and the radio then worked.
// A healthy Init's time on a real radio has NOT been measured, and NO SDRplay RADIO WAS AVAILABLE for this change: what this holds is the wait policy, against
// the fake API (tests/sdrplay_fake_api.hpp, FakeSdrPlayApi::initDelayMs).
//
//   A  an Init that answers after the caller's wait but inside the late-answer grace (kControlGrace, 10 s from the call): start() returns false at its wait
//      without faulting the radio, the radio's own read() picks the late answer up, the radio then runs, and nothing was lost (a stop() is an ordinary stop);
//   B  an Init that does not answer inside the grace is still given up: faulted, the sentence that says what to do, and the teardown does not wait for it;
//   C  a stop() while the Init is still unanswered is the person's cancel: given up at once, the radio released.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"

using cascade::source::SdrPlaySource;
using Ms = std::chrono::milliseconds;

namespace {

const char* const kSerial = "1717000001";
const char* const kArgs = "serial=1717000001";

long long msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
}

// What the pipeline's source thread does while a start has not landed: it keeps calling read(), which is where a late answer is collected.
bool pumpUntil(SdrPlaySource& s, bool (*pred)(SdrPlaySource&), int ms) {
    std::vector<std::complex<float>> buf(4096);
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < ms) {
        s.read(buf.data(), buf.size());
        if (pred(s)) { return true; }
    }
    return pred(s);
}

}  // namespace

int main() {
    std::printf("test_sdrplay_slow_init\n");

    // A: slow but healthy
    {
        fakesdrplay::FakeSdrPlayApi fake;
        fake.addRspDuo(kSerial);
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(s->open(kArgs));
        s->setStartWaitForTest(Ms(300));
        fake.initDelayMs.store(1500);
        const auto t0 = std::chrono::steady_clock::now();
        const bool started = s->start();
        const long long took = msSince(t0);
        std::printf("  slow Init: start() answered %d after %lld ms: %s\n", started ? 1 : 0, took, s->lastError());
        CHECK(!started);                       // not running yet
        CHECK(took >= 290 && took < 900);      // the caller was not held past its wait
        CHECK(!s->faulted());                  // ...and the radio is not condemned
        CHECK(!s->deviceDead());
        const bool up = pumpUntil(*s, [](SdrPlaySource& x) { return x.running(); }, 5000);
        std::printf("  after the late answer: running %d, faulted %d: %s\n", up ? 1 : 0, s->faulted() ? 1 : 0, s->lastError());
        CHECK(up);
        CHECK(!s->faulted());
        CHECK(s->start());                     // already running: an ordinary start
        const bool stoppedOk = (s->stop(), !s->faulted());
        CHECK(stoppedOk);
        s.reset();
        fake.stopService();
    }

    // B: an Init that never answers inside the grace is given up, as before
    {
        fakesdrplay::FakeSdrPlayApi fake;
        fake.addRspDuo(kSerial);
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(s->open(kArgs));
        s->setStartWaitForTest(Ms(200));
        s->setControlGraceForTest(Ms(600));
        fake.initDelayMs.store(1800);
        CHECK(!s->start());
        const bool lost = pumpUntil(*s, [](SdrPlaySource& x) { return x.faulted(); }, 3000);
        std::printf("  Init past the grace: faulted %d: %s\n", lost ? 1 : 0, s->lastError());
        CHECK(lost);
        CHECK(std::string(s->lastError()).find("did not answer") != std::string::npos);
        const auto t1 = std::chrono::steady_clock::now();
        s.reset();   // no vendor call from the teardown, and no wait for the parked one
        CHECK(msSince(t1) < 500);
        std::this_thread::sleep_for(Ms(2200));   // the late Init comes back into a stranded Link
        fake.stopService();
    }

    // C: a stop() while Init is unanswered is the person's cancel
    {
        fakesdrplay::FakeSdrPlayApi fake;
        fake.addRspDuo(kSerial);
        auto s = std::make_unique<SdrPlaySource>();
        s->setApiForTest(&fake.table);
        CHECK(s->open(kArgs));
        s->setStartWaitForTest(Ms(200));
        fake.initDelayMs.store(1800);
        CHECK(!s->start());
        CHECK(!s->faulted());
        const auto t0 = std::chrono::steady_clock::now();
        s->stop();
        std::printf("  stop() with Init unanswered took %lld ms, faulted %d\n", msSince(t0), s->faulted() ? 1 : 0);
        CHECK(msSince(t0) < 500);              // the cancel does not wait behind the worker
        CHECK(!s->running());
        s.reset();
        std::this_thread::sleep_for(Ms(2200));
        fake.stopService();
    }

    return testSummary("test_sdrplay_slow_init");
}
