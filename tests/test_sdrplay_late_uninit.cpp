// test_sdrplay_late_uninit.cpp - ONE SLOW sdrplay_api_Uninit DOES NOT SHUT SDRplay OFF (0.99.119 lane FX1). stop() waited one second for Uninit, then marked the
// whole API session lost: every later SDRplay open was refused until the service and FoxSDR were restarted, although the answer was only late. Now the stop still
// returns at one second, the answer is listened for up to kControlGrace (10 s) with nothing else entering the service, and the session is lost only if it never
// comes. The real SDRplay driver over the fake vendor API (tests/sdrplay_fake_api.hpp). NO SDRplay API, service or radio is touched.
//
// The bounds leave room for a loaded machine: a stop must return in under 3 s (it waits 1 s), the stand-in's slow Uninit takes 2.5 s.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "core/diag_log.hpp"
#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"

namespace src = cascade::source;
namespace abi = cascade::source::sdrplay_abi;
using fakesdrplay::FakeSdrPlayApi;
using src::SdrPlaySource;
using Ms = std::chrono::milliseconds;
using Clock = std::chrono::steady_clock;

namespace {

const char* const kSerial = "FAKELATE01";
constexpr int kSlowMs = 2500;

long long msSince(Clock::time_point t0) { return std::chrono::duration_cast<Ms>(Clock::now() - t0).count(); }

template <class F>
bool waitFor(F done, int ms) {
    const auto t0 = Clock::now();
    while (!done()) {
        if (msSince(t0) >= ms) { return false; }
        std::this_thread::sleep_for(Ms(5));
    }
    return true;
}

bool ringHas(const char* needle) {
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(needle) != std::string::npos) { return true; }
    }
    return false;
}

bool has(const char* text, const char* needle) { return std::string(text).find(needle) != std::string::npos; }
const char* const kPendingWords = "has not yet answered the last change";

bool held(FakeSdrPlayApi& fake) { return fake.table.uninitsInFlight.load() > 0; }
bool lost(FakeSdrPlayApi& fake) { return fake.table.sessionLostFlag.load(); }

std::unique_ptr<SdrPlaySource> openStarted(FakeSdrPlayApi& fake) {
    auto s = std::make_unique<SdrPlaySource>();
    s->setApiForTest(&fake.table);
    CHECK(s->open(""));
    CHECK(s->start());
    return s;
}

// Declared AFTER the stand-in in each case, so it runs first on the way out: the stand-in is not freed while a call is still inside its Uninit (an unfixed driver
// abandons that call, and the case must fail rather than crash).
struct LetUninitLeave {
    FakeSdrPlayApi& fake;
    ~LetUninitLeave() {
        fake.releaseUninitHang.store(true);
        waitFor([this] { return fake.uninitDepth.load() == 0; }, 8000);
        std::this_thread::sleep_for(Ms(100));   // the driver's own thread collecting that answer
    }
};

void sayDuring(FakeSdrPlayApi& fake) {
    for (const std::string& c : fake.callsDuringUninit) { std::printf("    sent beside the Uninit: %s\n", c.c_str()); }
}

// The field's case: the receiver is stopped and closed to hand its RSP to the patch, which then opens it.
void aLateAnswerKeepsTheSession() {
    std::printf("  Uninit answers after %d ms: stop and close return, nothing is lost, the next open works\n", kSlowMs);
    cascade::core::DiagLog::instance().resetForTest();
    FakeSdrPlayApi fake;
    const LetUninitLeave leave{fake};
    fake.addDevice(kSerial, abi::kRsp1A);
    auto a = openStarted(fake);
    fake.uninitDelayMs.store(kSlowMs);

    const auto t0 = Clock::now();
    a->stop();
    const long long stopMs = msSince(t0);
    CHECK(stopMs >= 900);
    CHECK(stopMs < 2400);   // it did not wait for the answer
    CHECK(!a->running());
    CHECK(!a->faulted());
    const auto t1 = Clock::now();
    a->closeDevice();
    a.reset();
    CHECK(msSince(t1) < 900);
    CHECK(!lost(fake));
    CHECK(held(fake));

    // Meanwhile: an open and a scan are held, politely, and send nothing.
    SdrPlaySource b;
    b.setApiForTest(&fake.table);
    CHECK(!b.open(""));
    CHECK(has(b.lastError(), kPendingWords));
    CHECK(src::enumerateSdrPlayWith(fake.table).empty());
    CHECK(fake.releaseCount == 0);

    CHECK(waitFor([&] { return !held(fake); }, 8000));
    CHECK(!lost(fake));
    CHECK(fake.releaseCount == 1);   // the closed radio was released once the service had answered
    CHECK(fake.table.controlsInFlight == 0);
    CHECK(fake.callsDuringUninit.empty());
    sayDuring(fake);
    CHECK(!ringHas("session lost"));
    CHECK(!ringHas("SDRplay stop abandoned"));

    fake.uninitDelayMs.store(0);
    CHECK(b.open(""));
    CHECK(b.start());
    b.stop();
    b.closeDevice();
    CHECK(fake.releaseCount == 2);
}

// STOP alone: the radio stays open, and START before the answer is held, after it works.
void aStoppedRadioStartsAgainAfterTheAnswer() {
    std::printf("  STOP with a late answer: START is held until it comes, then runs\n");
    cascade::core::DiagLog::instance().resetForTest();
    FakeSdrPlayApi fake;
    const LetUninitLeave leave{fake};
    fake.addDevice(kSerial, abi::kRsp1A);
    auto a = openStarted(fake);
    fake.uninitDelayMs.store(kSlowMs);
    a->stop();
    const int inits = fake.countStarting("Init");
    CHECK(!a->start());
    CHECK(has(a->lastError(), kPendingWords));
    CHECK(!a->setGainDb("LNA", 3.0));
    CHECK(!a->setCenterFrequencyHz(98.0e6));
    CHECK(fake.countStarting("Init") == inits);

    CHECK(waitFor([&] { return !held(fake); }, 8000));
    CHECK(!lost(fake));
    CHECK(fake.releaseCount == 0);   // still open: nothing was released under it
    CHECK(fake.callsDuringUninit.empty());
    sayDuring(fake);
    fake.uninitDelayMs.store(0);
    CHECK(a->start());
    CHECK(a->setCenterFrequencyHz(98.0e6));
    a->stop();
    a->closeDevice();
    CHECK(fake.releaseCount == 1);
}

// It never answers: the end is the one there always was, only later.
void anAnswerThatNeverComesStillLosesTheSession(bool closeAtOnce) {
    std::printf("  Uninit never answers (%s): the session is lost at the grace, in the same words\n", closeAtOnce ? "closed at once" : "left open");
    cascade::core::DiagLog::instance().resetForTest();
    FakeSdrPlayApi fake;
    const LetUninitLeave leave{fake};
    fake.addDevice(kSerial, abi::kRsp1A);
    auto a = openStarted(fake);
    a->setControlGraceForTest(Ms(2500));
    fake.hangInUninit.store(true);

    const auto t0 = Clock::now();
    a->stop();
    CHECK(msSince(t0) < 2400);
    CHECK(!lost(fake));
    if (closeAtOnce) { a->closeDevice(); }
    CHECK(waitFor([&] { return lost(fake) && !held(fake); }, 8000));
    CHECK(msSince(t0) >= 2400);   // not before the grace
    CHECK(ringHas("a worker was abandoned inside sdrplay_api_Uninit"));
    CHECK(ringHas("SDRplay stop abandoned"));
    if (closeAtOnce) {
        CHECK(waitFor([&] { return ringHas("closed without ReleaseDevice"); }, 2000));
    } else {
        CHECK(!a->start());
        CHECK(has(a->lastError(), "restart the SDRplay API service"));
        a->closeDevice();
    }
    CHECK(fake.releaseCount == 0);
    CHECK(fake.closeCount == 0);
    SdrPlaySource b;
    b.setApiForTest(&fake.table);
    CHECK(!b.open(""));
    CHECK(has(b.lastError(), "restart the SDRplay API service"));
    CHECK(fake.callsDuringUninit.empty());
    sayDuring(fake);
    fake.releaseUninitHang.store(true);
    CHECK(waitFor([&] { return fake.uninitDepth.load() == 0; }, 3000));
}

// A late answer that says the service is gone is that, as it is when it comes at once.
void aLateServiceNotRespondingLosesTheSession() {
    std::printf("  Uninit answers late with ServiceNotResponding: the session is lost\n");
    cascade::core::DiagLog::instance().resetForTest();
    FakeSdrPlayApi fake;
    const LetUninitLeave leave{fake};
    fake.addDevice(kSerial, abi::kRsp1A);
    auto a = openStarted(fake);
    fake.uninitDelayMs.store(1800);
    fake.uninitResult = abi::ServiceNotResponding;
    a->stop();
    a->closeDevice();
    CHECK(waitFor([&] { return !held(fake); }, 8000));
    CHECK(lost(fake));
    CHECK(fake.releaseCount == 0);
    CHECK(fake.callsDuringUninit.empty());
}

// A second radio of this process sends nothing beside the late Uninit either.
void anotherRadioIsHeldToo() {
    std::printf("  a second RSP's controls are held while the first one's Uninit is late\n");
    FakeSdrPlayApi fake;
    const LetUninitLeave leave{fake};
    fake.addDevice(kSerial, abi::kRsp1A);
    fake.addDevice("FAKELATE02", abi::kRsp1B);
    auto a = std::make_unique<SdrPlaySource>();
    a->setApiForTest(&fake.table);
    CHECK(a->open(std::string("serial=") + kSerial));
    auto b = std::make_unique<SdrPlaySource>();
    b->setApiForTest(&fake.table);
    CHECK(b->open("serial=FAKELATE02"));
    CHECK(a->start());
    fake.uninitDelayMs.store(kSlowMs);
    a->stop();
    CHECK(!b->setGainDb("LNA", 3.0));
    CHECK(has(b->lastError(), kPendingWords));
    CHECK(!b->start());
    CHECK(waitFor([&] { return !held(fake); }, 8000));
    CHECK(fake.callsDuringUninit.empty());
    sayDuring(fake);
    fake.uninitDelayMs.store(0);
    CHECK(b->start());
    b->stop();
    b->closeDevice();
    a->closeDevice();
    CHECK(!lost(fake));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_sdrplay_late_uninit\n");
    aLateAnswerKeepsTheSession();
    aStoppedRadioStartsAgainAfterTheAnswer();
    anAnswerThatNeverComesStillLosesTheSession(true);
    anAnswerThatNeverComesStillLosesTheSession(false);
    aLateServiceNotRespondingLosesTheSession();
    anotherRadioIsHeldToo();
    return testSummary("test_sdrplay_late_uninit");
}
