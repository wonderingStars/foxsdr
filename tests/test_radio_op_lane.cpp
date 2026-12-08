// CF3: core/radio_op_lane.hpp - one radio's driver calls off the control
// thread. The fake driver is a gate the test opens; its delays of 0, 2, 7 and
// 30 seconds are the lane's own clock moved on while the gate is shut, so the
// limits are judged to the millisecond without sleeping for them. That the
// caller is never blocked is timed on the real clock.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "core/radio_events.hpp"
#include "core/radio_op_lane.hpp"
#include "test_check.hpp"

using cascade::core::RadioOpLane;
using Ms = std::chrono::milliseconds;

namespace {

// The fake driver: a call waits at the gate, then writes its value.
struct Driver {
    std::atomic<int> value{10};      // what the radio really has
    std::atomic<bool> open{true};    // the gate
    std::atomic<bool> refuse{false};
    std::atomic<int> calls{0};
    std::atomic<int> returned{0};
    bool set(int v) {
        ++calls;
        while (!open.load()) { std::this_thread::sleep_for(Ms(1)); }
        const bool ok = !refuse.load();
        if (ok) { value.store(v); }
        ++returned;
        return ok;
    }
};

// The owner's side: the screen's figure and what it has been told.
struct Screen {
    int shown = 10;
    int dones = 0;
    int refusals = 0;
    int undones = 0;
};

RadioOpLane::Op gainOp(std::shared_ptr<Driver> d, Screen& s, int v, Ms limit = Ms(3000), const std::string& key = "gain:IF") {
    RadioOpLane::Op op;
    op.key = key;
    op.what = "gain change";
    op.limit = limit;
    const int before = d->value.load();
    op.work = [d, v] { return d->set(v); };
    op.done = [d, &s](bool ok) {
        ++s.dones;
        if (!ok) { ++s.refusals; }
        s.shown = d->value.load();
    };
    op.undo = [d, before] { d->set(before); };
    op.undone = [d, &s] {
        ++s.undones;
        s.shown = d->value.load();
    };
    return op;
}

struct VirtualClock {
    RadioOpLane::Clock::time_point t = RadioOpLane::Clock::time_point(std::chrono::hours(1));
    void advance(Ms by) { t += by; }
    void attach(RadioOpLane& l) { l.setClockForTest([this] { return t; }); }
};

long long msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
}

// Polls (real time, bounded) until the lane has nothing in flight.
bool drain(RadioOpLane& lane) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < 5000) {
        lane.poll();
        if (!lane.busy() && lane.queued() == 0) { return true; }
        std::this_thread::sleep_for(Ms(1));
    }
    return false;
}

// Lets the worker that is at the gate come back, without the owner polling.
void openGate(Driver& d, int returnedWanted) {
    d.open = true;
    const auto t0 = std::chrono::steady_clock::now();
    while (d.returned.load() < returnedWanted && msSince(t0) < 5000) { std::this_thread::sleep_for(Ms(1)); }
    std::this_thread::sleep_for(Ms(20));
}

void testAHealthyCallAnswersInTheSamePass() {
    std::printf("  delay 0: done before submit returns, no banner, no report\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    RadioOpLane lane;
    CHECK(lane.submit(gainOp(d, s, 20)));
    CHECK(s.dones == 1);
    CHECK(s.shown == 20);
    CHECK(!lane.busy());
    RadioOpLane::Slow slow;
    CHECK(!lane.slow(slow));
    RadioOpLane::Report rep;
    CHECK(!lane.takeReport(rep));
    // A plain refusal is a refusal at once.
    d->refuse = true;
    CHECK(lane.submit(gainOp(d, s, 30)));
    CHECK(s.refusals == 1);
}

void testTheOwnerIsNeverBlocked() {
    std::printf("  the owner is never blocked past the inline budget\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    RadioOpLane lane;
    auto t0 = std::chrono::steady_clock::now();
    CHECK(!lane.submit(gainOp(d, s, 20)));
    const long long first = msSince(t0);
    std::printf("    first call into a held driver: %lld ms\n", first);
    CHECK(first >= 200);
    CHECK(first < 800);
    t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i) { CHECK(!lane.submit(gainOp(d, s, 21 + i))); }
    for (int i = 0; i < 100; ++i) { lane.poll(); }
    const long long rest = msSince(t0);
    std::printf("    twelve more calls and a hundred polls: %lld ms\n", rest);
    CHECK(rest < 150);
    // THE DRAG IS COALESCED: the call in flight and the last step, nothing between.
    CHECK(lane.queued() == 1);
    d->open = true;
    CHECK(drain(lane));
    CHECK(d->calls.load() == 2);
    CHECK(d->value.load() == 32);
    CHECK(s.shown == 32);
}

void testDelays() {
    for (const int delayMs : {2000, 7000, 30000}) {
        std::printf("  delay %d ms against a 3000 ms limit\n", delayMs);
        auto d = std::make_shared<Driver>();
        d->open = false;
        Screen s;
        VirtualClock clock;
        RadioOpLane lane;
        clock.attach(lane);
        CHECK(!lane.submit(gainOp(d, s, 20), Ms(1)));
        RadioOpLane::Slow slow;
        // Nothing before the limit, the banner from it.
        clock.advance(Ms(std::min(delayMs, 2999)));
        lane.poll();
        CHECK(!lane.slow(slow));
        if (delayMs > 3000) {
            clock.advance(Ms(1));
            lane.poll();
            CHECK(lane.slow(slow));
            CHECK(slow.what == "gain change");
            CHECK(slow.limitMs == 3000);
            CHECK(slow.waitedMs == 3000);
            clock.advance(Ms(delayMs - 3000));
        }
        // THE LATE REPLY closes the banner and the change applies.
        openGate(*d, 1);
        CHECK(drain(lane));
        CHECK(!lane.slow(slow));
        CHECK(s.shown == 20);
        CHECK(s.dones == 1);
        RadioOpLane::Report rep;
        if (delayMs > 3000) {
            CHECK(lane.takeReport(rep));
            CHECK(rep.what == "gain change");
            CHECK(rep.waitedMs == delayMs);
            CHECK(rep.choice == RadioOpLane::Choice::None);
        } else {
            CHECK(!lane.takeReport(rep));
        }
    }
}

void testKeepWaitingThenSuccess() {
    std::printf("  keep waiting: one more limit each time, then success\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    VirtualClock clock;
    RadioOpLane lane;
    clock.attach(lane);
    int extended = 0;
    RadioOpLane::Op op = gainOp(d, s, 25);
    op.extend = [&extended](Ms by) {
        if (by == Ms(3000)) { ++extended; }
    };
    CHECK(!lane.submit(std::move(op), Ms(1)));
    RadioOpLane::Slow slow;
    for (int press = 1; press <= 2; ++press) {
        clock.advance(Ms(3000));
        lane.poll();
        CHECK(lane.slow(slow));
        lane.keepWaiting();
        CHECK(!lane.slow(slow));
        clock.advance(Ms(2999));
        CHECK(!lane.slow(slow));
        clock.advance(Ms(1));
        CHECK(lane.slow(slow));
        lane.keepWaiting();
        clock.advance(Ms(0));
    }
    CHECK(extended == 4);
    openGate(*d, 1);
    CHECK(drain(lane));
    CHECK(!lane.slow(slow));
    CHECK(s.shown == 25);
    CHECK(s.refusals == 0);
    RadioOpLane::Report rep;
    CHECK(lane.takeReport(rep));
    CHECK(rep.choice == RadioOpLane::Choice::KeptWaiting);
}

void testCancelRestoresTheLastGoodSetting() {
    std::printf("  cancel: the queued changes are dropped and a late success is undone\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    VirtualClock clock;
    RadioOpLane lane;
    clock.attach(lane);
    CHECK(!lane.submit(gainOp(d, s, 40), Ms(1)));
    CHECK(!lane.submit(gainOp(d, s, 41), Ms(1)));
    clock.advance(Ms(3000));
    lane.poll();
    RadioOpLane::Slow slow;
    CHECK(lane.slow(slow));
    lane.cancel();
    CHECK(!lane.slow(slow));  // the banner is answered
    CHECK(lane.queued() == 0);
    CHECK(s.shown == 10);
    openGate(*d, 1);
    CHECK(drain(lane));
    // The driver applied 40 after the cancel: it is put back, never left.
    CHECK(d->value.load() == 10);
    CHECK(s.shown == 10);
    CHECK(s.dones == 0);
    CHECK(d->calls.load() == 2);  // the change and its undo; 41 never sent
    RadioOpLane::Report rep;
    CHECK(lane.takeReport(rep));
    CHECK(rep.choice == RadioOpLane::Choice::Cancelled);
}

void testCancelOfAChangeTheRadioThenRefuses() {
    std::printf("  cancel, and the radio refuses after all: nothing to undo\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    d->refuse = true;
    Screen s;
    RadioOpLane lane;
    CHECK(!lane.submit(gainOp(d, s, 40), Ms(1)));
    lane.cancel();
    openGate(*d, 1);
    CHECK(drain(lane));
    CHECK(d->calls.load() == 1);
    CHECK(s.shown == 10);
}

void testABannerReturnsIfNewWorkWaitsBehindACancelledCall() {
    std::printf("  a cancelled call that never returns is slow again once something waits behind it\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    VirtualClock clock;
    RadioOpLane lane;
    clock.attach(lane);
    CHECK(!lane.submit(gainOp(d, s, 40), Ms(1)));
    lane.cancel();
    clock.advance(Ms(60000));
    RadioOpLane::Slow slow;
    CHECK(!lane.slow(slow));
    CHECK(!lane.submit(gainOp(d, s, 41), Ms(1)));
    CHECK(lane.slow(slow));
    d->open = true;
    CHECK(drain(lane));
}

void testTheDriversOwnLateAnswer() {
    std::printf("  a driver that returns and answers later (the SDRplay shape)\n");
    for (const bool lateOk : {true, false}) {
        auto d = std::make_shared<Driver>();
        Screen s;
        VirtualClock clock;
        RadioOpLane lane;
        clock.attach(lane);
        auto pending = std::make_shared<bool>(true);
        RadioOpLane::Op op = gainOp(d, s, 20);
        op.work = [] { return false; };  // "not answered yet"
        op.pending = [pending] { return *pending; };
        op.lateResult = [lateOk] { return lateOk; };
        CHECK(!lane.submit(std::move(op)));
        CHECK(lane.busy());
        // A change made meanwhile waits and is sent afterwards: retried, not refused.
        CHECK(!lane.submit(gainOp(d, s, 33)));
        CHECK(d->calls.load() == 0);
        clock.advance(Ms(7000));
        lane.poll();
        RadioOpLane::Slow slow;
        CHECK(lane.slow(slow));
        *pending = false;
        CHECK(drain(lane));
        CHECK(!lane.slow(slow));
        CHECK(s.refusals == (lateOk ? 0 : 1));
        CHECK(d->value.load() == 33);
    }
    // A plain refusal with the pending hooks present stays a refusal.
    auto d = std::make_shared<Driver>();
    Screen s;
    RadioOpLane lane;
    RadioOpLane::Op op = gainOp(d, s, 20);
    op.work = [] { return false; };
    op.pending = [] { return false; };
    op.lateResult = [] { return true; };
    CHECK(lane.submit(std::move(op)));
    CHECK(s.refusals == 1);
}

// R1 (review of 0.99.118, core-2 finding 4): A LATE ANSWER THAT ARRIVES BETWEEN TWO PASSES. The SDRplay driver returns from a call before the service has answered it
// (the call is "pending") and the answer comes a moment later. The lane noted that only if the OWNER saw pending() true; an answer that landed between the worker's return
// and the owner's first look was never seen pending, and a change the radio applied was reported as refused ("the radio refused the gain"). The WORKER now says whether the
// call returned unanswered, in the flight record, and the owner uses that.
void testALateAnswerBetweenTwoPasses() {
    std::printf("  a late answer that lands before the owner looks: the driver's own word, not a refusal\n");
    for (const bool lateOk : {true, false}) {
        auto d = std::make_shared<Driver>();
        Screen s;
        auto go = std::make_shared<std::atomic<bool>>(false);
        auto pending = std::make_shared<std::atomic<bool>>(true);
        RadioOpLane lane;
        RadioOpLane::Op op = gainOp(d, s, 20);
        op.work = [go] {
            while (!go->load()) { std::this_thread::sleep_for(Ms(1)); }
            return false;  // "not answered yet"
        };
        op.pending = [pending] { return pending->load(); };
        op.lateResult = [lateOk] { return lateOk; };
        CHECK(!lane.submit(std::move(op), Ms(0)));
        go->store(true);
        const auto t0 = std::chrono::steady_clock::now();
        while (lane.describe().find("returned 1") == std::string::npos && msSince(t0) < 3000) { std::this_thread::sleep_for(Ms(1)); }
        CHECK(lane.describe().find("returned 1") != std::string::npos);
        pending->store(false);  // the service answered after the worker returned, before the owner looked
        CHECK(drain(lane));
        CHECK(s.dones == 1);
        CHECK(s.refusals == (lateOk ? 0 : 1));
    }
}

// R1 (review of 0.99.118, drivers finding 5): COALESCING KEEPS THE ORDER THE USER MADE THE CHANGES IN. A change queued behind a call in flight replaced an older queued
// change with its key, but took the OLDER one's place in the queue: "gain 10, automatic gain on, gain 20" sent while a call was in flight ran gain 20, then automatic gain
// on, and ended on automatic gain although the last thing the user did was set a gain. The newest value now goes to the back.
void testCoalescingKeepsTheOrderOfTheChanges() {
    std::printf("  coalescing: the newest value takes the newest place in the queue\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    std::mutex m;
    std::vector<std::string> order;
    const auto named = [&](const std::string& key, const std::string& what) {
        RadioOpLane::Op op;
        op.key = key;
        op.what = what;
        op.work = [&m, &order, what] {
            std::lock_guard<std::mutex> lk(m);
            order.push_back(what);
            return true;
        };
        return op;
    };
    d->open = false;
    RadioOpLane lane;
    RadioOpLane::Op first = gainOp(d, s, 5, Ms(3000), "tune");  // in flight, held at the gate
    CHECK(!lane.submit(std::move(first), Ms(1)));
    CHECK(!lane.submit(named("gain", "gain 10")));
    CHECK(!lane.submit(named("agc", "agc on")));
    CHECK(!lane.submit(named("gain", "gain 20")));
    CHECK(lane.queued() == 2);  // (the two gains are one)
    openGate(*d, 1);
    CHECK(drain(lane));
    std::string seq;
    for (const std::string& o : order) { seq += "[" + o + "]"; }
    std::printf("    the radio was sent: %s\n", seq.c_str());
    CHECK(seq == "[agc on][gain 20]");
}

void testTwoSlowRadiosEachHaveTheirOwnBanner() {
    std::printf("  two radios slow at once\n");
    auto a = std::make_shared<Driver>();
    auto b = std::make_shared<Driver>();
    a->open = false;
    b->open = false;
    Screen sa, sb;
    VirtualClock clock;
    RadioOpLane one, two;
    clock.attach(one);
    clock.attach(two);
    CHECK(!one.submit(gainOp(a, sa, 20, Ms(3000)), Ms(1)));
    CHECK(!two.submit(gainOp(b, sb, 50, Ms(5000)), Ms(1)));
    clock.advance(Ms(3000));
    RadioOpLane::Slow s1, s2;
    CHECK(one.slow(s1));
    CHECK(!two.slow(s2));
    clock.advance(Ms(2000));
    CHECK(one.slow(s1));
    CHECK(two.slow(s2));
    one.cancel();
    CHECK(!one.slow(s1));
    CHECK(two.slow(s2));
    openGate(*b, 1);
    CHECK(drain(two));
    CHECK(sb.shown == 50);
    CHECK(one.busy());
    openGate(*a, 1);
    CHECK(drain(one));
    CHECK(a->value.load() == 10);
}

void testAbandonKeepsTheRadioAliveUntilTheCallReturns() {
    std::printf("  a radio closed while a call is inside it is destroyed when the call returns\n");
    struct Radio {
        std::atomic<bool>* gone;
        explicit Radio(std::atomic<bool>* g) : gone(g) {}
        ~Radio() { gone->store(true); }
    };
    std::atomic<bool> gone{false};
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    {
        RadioOpLane lane;
        CHECK(!lane.submit(gainOp(d, s, 20), Ms(1)));
        const auto t0 = std::chrono::steady_clock::now();
        lane.abandon(std::make_shared<Radio>(&gone));
        CHECK(msSince(t0) < 100);
        CHECK(!lane.busy());
        CHECK(!gone.load());
    }
    CHECK(!gone.load());
    openGate(*d, 1);
    CHECK(gone.load());
    CHECK(s.dones == 0);
    // With nothing in flight it is released at once.
    gone = false;
    RadioOpLane idle;
    idle.abandon(std::make_shared<Radio>(&gone));
    CHECK(gone.load());
}

void testRestartAndAReportForAnAbandonedCall() {
    std::printf("  restart: the banner stays away for the restart's allowance; a slow call given up with its radio is still reported\n");
    auto d = std::make_shared<Driver>();
    d->open = false;
    Screen s;
    VirtualClock clock;
    RadioOpLane lane;
    clock.attach(lane);
    long long extended = 0;
    RadioOpLane::Op op = gainOp(d, s, 20);
    op.tag = "sdrplay";
    op.extend = [&extended](Ms by) { extended += by.count(); };
    CHECK(!lane.submit(std::move(op), Ms(1)));
    clock.advance(Ms(3000));
    lane.poll();
    RadioOpLane::Slow slow;
    CHECK(lane.slow(slow));
    lane.noteRestart();
    CHECK(!lane.slow(slow));
    CHECK(extended == RadioOpLane::kRestartAllowance.count());
    clock.advance(RadioOpLane::kRestartAllowance - Ms(1));
    CHECK(!lane.slow(slow));
    clock.advance(Ms(1));
    CHECK(lane.slow(slow));
    lane.abandon(nullptr);
    RadioOpLane::Report rep;
    CHECK(lane.takeReport(rep));
    CHECK(rep.tag == "sdrplay" && rep.what == "gain change");
    CHECK(rep.choice == RadioOpLane::Choice::Restarted);
    CHECK(rep.waitedMs == 3000 + RadioOpLane::kRestartAllowance.count());
    CHECK(!lane.takeReport(rep));
    openGate(*d, 1);
}

void testADriverThatThrowsOnTheWorker() {
    std::printf("  a driver that throws on the worker, in the call or in the undo: a refusal, never the end of the process\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    {
        RadioOpLane lane;
        RadioOpLane::Op op = gainOp(d, s, 20);
        op.work = []() -> bool { throw std::runtime_error("the driver threw"); };
        CHECK(lane.submit(std::move(op)));
        CHECK(s.refusals == 1);
    }
    d->open = false;
    RadioOpLane lane;
    RadioOpLane::Op op = gainOp(d, s, 40);
    op.undo = [] { throw std::runtime_error("the driver threw in the undo"); };
    CHECK(!lane.submit(std::move(op), Ms(1)));
    lane.cancel();
    const int undones = s.undones;
    openGate(*d, 1);
    CHECK(drain(lane));
    CHECK(s.undones == undones + 1);  // the screen is still told what the radio has
}

// R1 (review of 0.99.118, engine finding 10): A WORKER THREAD THAT CANNOT BE CREATED. launch() constructed a std::thread per driver call with no catch: when the
// constructor threw (the process short of threads or memory) the exception left submit() and the flight never "returned", so the lane stayed busy for good and every
// later setting for that radio was queued and never sent. The change is a refusal (done(false), nothing was sent), and the lane is free for the next one.
void testAThreadThatCannotBeCreated() {
    std::printf("  a worker thread that cannot be created: a refusal, and the lane is not left busy\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    RadioOpLane lane;
    lane.setSpawnForTest([](std::function<void()>) { throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again)); });
    bool threw = false;
    bool answered = false;
    try {
        answered = lane.submit(gainOp(d, s, 20));
    } catch (...) {
        threw = true;
    }
    CHECK(!threw);
    CHECK(answered);
    CHECK(!lane.busy());
    CHECK(s.dones == 1);
    CHECK(s.refusals == 1);
    CHECK(d->calls.load() == 0);  // nothing was sent to the radio
    // (the rest of a change is not started either)
    lane.setSpawnForTest(nullptr);
    CHECK(lane.submit(gainOp(d, s, 30)));
    CHECK(s.dones == 2);
    CHECK(s.refusals == 1);
    CHECK(d->value.load() == 30);
}

void testTheLastWordWhenDoneWillNeverRun() {
    std::printf("  the last word: said once when done() will never run, never when it does\n");
    for (const int how : {0, 1, 2, 3}) {  // 0 done runs; 1 abandoned in flight; 2 abandoned answered-but-unpolled; 3 cancelled and refused
        auto d = std::make_shared<Driver>();
        d->open = how == 0;
        d->refuse = true;
        Screen s;
        auto said = std::make_shared<std::atomic<int>>(0);
        auto okSeen = std::make_shared<std::atomic<int>>(-1);
        RadioOpLane lane;
        RadioOpLane::Op op = gainOp(d, s, 20);
        op.orphaned = [said, okSeen](bool ok) {
            *okSeen = ok ? 1 : 0;
            ++*said;
        };
        (void)lane.submit(std::move(op), how == 0 ? Ms(2000) : Ms(1));
        if (how == 1) {
            lane.abandon(nullptr);
            CHECK(said->load() == 0);  // the call is still out
            openGate(*d, 1);
        } else if (how == 2) {
            openGate(*d, 1);
            lane.abandon(nullptr);
        } else if (how == 3) {
            lane.cancel();
            openGate(*d, 1);
            CHECK(drain(lane));
        }
        CHECK(said->load() == (how == 0 ? 0 : 1));
        if (how != 0) { CHECK(okSeen->load() == 0); }
        CHECK(s.dones == (how == 0 ? 1 : 0));
    }
}

// WHAT THE CALLER'S SCOPES SAID WHEN THE SETTING WAS HANDED OVER is said again wherever the call's parts run: on the worker, and in a completion a later pass runs
// after the caller's scope has ended. (radio_events keeps them in thread-locals; ControlWhyScope's "why" is the one it has.)
struct Heard {
    std::mutex m;
    std::string said;
    void note(const std::string& part) {
        const cascade::core::radioreport::CallerContext c = cascade::core::radioreport::captureCallerContext();
        const std::string why = c.why;
        // (the SOURCE of the setting, lane E1's SettingFromScope, is named only when there is one, so the cases that set none read as before)
        const std::string from = c.from == cascade::core::radioreport::SettingFrom::Unsaid ? std::string()
                                                                                           : std::string("@") + cascade::core::radioreport::settingFromWord(c.from);
        std::lock_guard<std::mutex> lk(m);
        said += part + "=" + why + from + " ";
    }
    std::string take() {
        std::lock_guard<std::mutex> lk(m);
        std::string all;
        all.swap(said);
        return all;
    }
};

RadioOpLane::Op listeningOp(std::shared_ptr<Driver> d, Screen& s, std::shared_ptr<Heard> h, const std::string& tag, const std::string& key = "gain:IF") {
    RadioOpLane::Op op = gainOp(d, s, 20, Ms(3000), key);
    op.work = [d, h, tag] {
        const bool ok = d->set(20);
        h->note(tag + "work");
        return ok;
    };
    op.done = [h, tag](bool) { h->note(tag + "done"); };
    op.undo = [h, tag] { h->note(tag + "undo"); };
    op.undone = [h, tag] { h->note(tag + "undone"); };
    op.orphaned = [h, tag](bool) { h->note(tag + "orphaned"); };
    return op;
}

void testTheCallersScopesGoWithTheCall() {
    namespace rre = cascade::core::radioreport;
    std::printf("  the caller's scopes go with the call: worker, completion on a later poll, cancel, coalescing, abandon\n");
    // done, on a later poll
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        {
            const rre::ControlWhyScope why("restore");
            CHECK(!lane.submit(listeningOp(d, s, h, ""), Ms(1)));
        }
        openGate(*d, 1);
        CHECK(drain(lane));
        const std::string got = h->take();
        std::printf("    later poll: %s\n", got.c_str());
        CHECK(got == "work=restore done=restore ");
        CHECK(std::string(rre::captureCallerContext().why) == "user");  // and the owner's own thread is left as it was
    }
    // cancel: undone at once, the undo on the worker, undone again
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        {
            const rre::ControlWhyScope why("restore");
            CHECK(!lane.submit(listeningOp(d, s, h, ""), Ms(1)));
        }
        lane.cancel();
        openGate(*d, 1);
        CHECK(drain(lane));
        const std::string got = h->take();
        std::printf("    cancelled:  %s\n", got.c_str());
        CHECK(got == "undone=restore work=restore undo=restore undone=restore ");
    }
    // coalesced behind a call that is out: the newest caller's word goes with its call, the first caller's with the undo it keeps
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        CHECK(!lane.submit(listeningOp(d, s, h, "held-", "rate"), Ms(1)));
        {
            const rre::ControlWhyScope why("open");
            CHECK(!lane.submit(listeningOp(d, s, h, "first-"), Ms(1)));
        }
        {
            const rre::ControlWhyScope why("auto");
            CHECK(!lane.submit(listeningOp(d, s, h, "newest-"), Ms(1)));
        }
        openGate(*d, 1);
        d->open = false;  // the queued one is held at the gate too, so that it can be cancelled
        const auto t0 = std::chrono::steady_clock::now();
        while (d->calls.load() < 2 && msSince(t0) < 5000) {
            lane.poll();
            std::this_thread::sleep_for(Ms(1));
        }
        (void)h->take();
        lane.cancel();
        openGate(*d, 2);
        CHECK(drain(lane));
        const std::string got = h->take();
        std::printf("    coalesced:  %s\n", got.c_str());
        // (the newest call's work; the undo and undone are the first caller's, kept through the coalescing with its word)
        CHECK(got == "first-undone=open newest-work=auto first-undo=open first-undone=open ");
    }
    // abandoned with the call out: the last word, on the worker
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        {
            const rre::ControlWhyScope why("restore");
            CHECK(!lane.submit(listeningOp(d, s, h, ""), Ms(1)));
        }
        lane.abandon(nullptr);
        openGate(*d, 1);
        const auto t0 = std::chrono::steady_clock::now();
        std::string got;
        while (got.find("orphaned") == std::string::npos && msSince(t0) < 5000) {
            got += h->take();
            std::this_thread::sleep_for(Ms(1));
        }
        std::printf("    abandoned:  %s\n", got.c_str());
        CHECK(got == "work=restore orphaned=restore ");
    }
    // WHERE THE SETTING CAME FROM (lane E1's SettingFromScope: the radio report names it when the radio refuses a typed figure as out of range) goes with the call
    // as the "why" does: on the worker, in a completion a later pass runs, in the undo of a cancel; and the owner's own thread is left as it was. (Added by the
    // merge of CF3 with E1: a fake radio is no SDRplay, so E1's own tests never reach this path and would not notice the capture being forgotten.)
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        {
            const rre::ControlWhyScope why("restore");
            const rre::SettingFromScope from(rre::SettingFrom::Typed);
            CHECK(!lane.submit(listeningOp(d, s, h, ""), Ms(1)));
        }
        CHECK(rre::captureCallerContext().from == rre::SettingFrom::Unsaid);  // the owner's thread
        openGate(*d, 1);
        CHECK(drain(lane));
        const std::string got = h->take();
        std::printf("    from, later poll: %s\n", got.c_str());
        CHECK(got == "work=restore@typed done=restore@typed ");
        CHECK(rre::captureCallerContext().from == rre::SettingFrom::Unsaid);
    }
    {
        auto d = std::make_shared<Driver>();
        auto h = std::make_shared<Heard>();
        Screen s;
        RadioOpLane lane;
        d->open = false;
        {
            const rre::SettingFromScope from(rre::SettingFrom::BandList);
            CHECK(!lane.submit(listeningOp(d, s, h, ""), Ms(1)));
        }
        lane.cancel();
        openGate(*d, 1);
        CHECK(drain(lane));
        const std::string got = h->take();
        std::printf("    from, cancelled:  %s\n", got.c_str());
        CHECK(got == "undone=user@band-list work=user@band-list undo=user@band-list undone=user@band-list ");
    }
}

// A CHANGE OF SEVERAL DRIVER CALLS (SDRplay: automatic gain off, then each manual gain back). The calls after the first are made one at a time, each only once the
// one before it has been answered - also when the answer is the service's late one.
struct Service {
    std::mutex m;
    std::string log;
    std::atomic<bool> waiting{false};   // the driver has returned and still waits for the service
    std::atomic<bool> lateOk{true};
    void say(const std::string& what) {
        std::lock_guard<std::mutex> lk(m);
        log += what + " ";
    }
    std::string take() {
        std::lock_guard<std::mutex> lk(m);
        std::string all;
        all.swap(log);
        return all;
    }
    // One driver call: `late` returns unanswered (false, and waiting); a call made while another waits is refused, as the SDRplay driver does.
    bool call(const std::string& what, bool late, bool ok = true) {
        if (waiting.load()) {
            say(what + "-refused");
            return false;
        }
        say(what);
        if (late) {
            waiting = true;
            return false;
        }
        return ok;
    }
};

RadioOpLane::Op sequenceOp(std::shared_ptr<Service> v, std::vector<bool>& dones, bool firstLate, bool secondLate, bool firstOk = true) {
    RadioOpLane::Op op;
    op.key = "agc";
    op.what = "automatic gain change";
    op.work = [v, firstLate, firstOk] { return v->call("agc-off", firstLate, firstOk); };
    op.then.push_back([v, secondLate] { return v->call("IF", secondLate); });
    op.then.push_back([v] { return v->call("LNA", false); });
    op.done = [&dones](bool ok) { dones.push_back(ok); };
    op.pending = [v] { return v->waiting.load(); };
    op.lateResult = [v] { return v->lateOk.load(); };
    return op;
}

// Polls until the lane waits on the service, or has finished.
void pollToAWaitOrTheEnd(RadioOpLane& lane, Service& v) {
    const auto t0 = std::chrono::steady_clock::now();
    while (msSince(t0) < 5000) {
        lane.poll();
        if (!lane.busy()) { return; }
        if (v.waiting.load()) {
            std::this_thread::sleep_for(Ms(30));
            lane.poll();
            return;
        }
        std::this_thread::sleep_for(Ms(1));
    }
}

void testTheRestOfAChangeFollowsEachAnswer() {
    std::printf("  a change of several calls: each after the one before is answered, late or not\n");
    {  // all answered at once: finished before submit returns, in order, one done
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        RadioOpLane lane;
        const bool inTime = lane.submit(sequenceOp(v, dones, false, false), Ms(2000));
        CHECK(drain(lane));
        const std::string got = v->take();
        std::printf("    healthy:       %s(done before submit returned: %d)\n", got.c_str(), inTime ? 1 : 0);
        CHECK(got == "agc-off IF LNA ");
        CHECK(dones.size() == 1 && dones[0]);
    }
    {  // the first and then the second answered late
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        RadioOpLane lane;
        CHECK(!lane.submit(sequenceOp(v, dones, true, true), Ms(50)));
        pollToAWaitOrTheEnd(lane, *v);
        CHECK(v->take() == "agc-off ");
        CHECK(dones.empty());
        v->waiting = false;  // the service answers the first
        pollToAWaitOrTheEnd(lane, *v);
        CHECK(v->take() == "IF ");
        CHECK(dones.empty());
        v->waiting = false;  // and the second
        CHECK(drain(lane));
        CHECK(v->take() == "LNA ");
        CHECK(dones.size() == 1 && dones[0]);
    }
    {  // the first refused: nothing follows
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        RadioOpLane lane;
        (void)lane.submit(sequenceOp(v, dones, false, false, false), Ms(2000));
        CHECK(drain(lane));
        CHECK(v->take() == "agc-off ");
        CHECK(dones.size() == 1 && !dones[0]);
    }
    {  // cancelled while the first waits: nothing follows, and the change taken late is undone
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        std::atomic<int> undos{0};
        RadioOpLane lane;
        RadioOpLane::Op op = sequenceOp(v, dones, true, false);
        op.undo = [&undos] { ++undos; };
        CHECK(!lane.submit(std::move(op), Ms(50)));
        pollToAWaitOrTheEnd(lane, *v);
        lane.cancel();
        v->waiting = false;
        CHECK(drain(lane));
        CHECK(v->take() == "agc-off ");
        CHECK(dones.empty() && undos.load() == 1);
    }
    {  // an UNDO the service answers late is waited for too, before the next change is sent into it
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        RadioOpLane lane;
        RadioOpLane::Op op = sequenceOp(v, dones, true, false);
        op.undo = [v] { (void)v->call("undo", true); };
        CHECK(!lane.submit(std::move(op), Ms(50)));
        pollToAWaitOrTheEnd(lane, *v);
        lane.cancel();
        v->waiting = false;  // the cancelled change was taken after all: its undo goes out, and is itself late
        pollToAWaitOrTheEnd(lane, *v);
        RadioOpLane::Op next;
        next.key = "gain:IF";
        next.what = "gain change";
        next.work = [v] { return v->call("next", false); };
        CHECK(!lane.submit(std::move(next), Ms(50)));
        std::this_thread::sleep_for(Ms(100));
        lane.poll();
        const std::string before = v->take();
        v->waiting = false;
        CHECK(drain(lane));
        const std::string after = v->take();
        std::printf("    late undo:     before its answer \"%s\", after it \"%s\"\n", before.c_str(), after.c_str());
        CHECK(before == "agc-off undo ");
        CHECK(after == "next ");
    }
    {  // abandoned while the first waits: nothing follows
        auto v = std::make_shared<Service>();
        std::vector<bool> dones;
        RadioOpLane lane;
        CHECK(!lane.submit(sequenceOp(v, dones, true, false), Ms(50)));
        pollToAWaitOrTheEnd(lane, *v);
        lane.abandon(nullptr);
        v->waiting = false;
        std::this_thread::sleep_for(Ms(100));
        CHECK(v->take() == "agc-off ");
    }
}

// RB1: A PASS OF MANY SETTINGS HOLDS THE OWNER NO LONGER THAN ONE SETTING. A field report from 0.99.118: an RTL-SDR refusing every control write while the
// frequency and the gain were dragged held the control thread for seconds in submit(). Each refusal answered inside kInlineBudget, so each was waited for in
// full, and the next command of the same pass started and waited again: the SUM had no bound. Here every call takes a fixed time under the budget and is
// refused; the whole pass of submits (one beginPass, then all of them) must stay near one budget.
// (a busy PC: more than one of drain's five seconds)
bool drainLong(RadioOpLane& lane) { return drain(lane) || drain(lane) || drain(lane); }

void testAPassOfRefusedChangesIsBoundedInTotal() {
    std::printf("  a pass of many refused changes: the owner waits one budget in total, not one for each\n");
    struct Case {
        int callMs;
        int changes;
    };
    for (const Case c : {Case{20, 60}, Case{100, 20}, Case{200, 12}}) {
        for (const bool oneKey : {false, true}) {
            auto d = std::make_shared<Driver>();
            d->refuse = true;
            Screen s;
            RadioOpLane lane;
            lane.beginPass();
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < c.changes; ++i) {
                RadioOpLane::Op op = gainOp(d, s, 20 + i, Ms(3000), oneKey ? std::string("gain:IF") : "gain:" + std::to_string(i));
                op.work = [d, v = 20 + i, ms = c.callMs] {
                    std::this_thread::sleep_for(Ms(ms));
                    return d->set(v);
                };
                (void)lane.submit(std::move(op));
            }
            const long long held = msSince(t0);
            std::printf("    %2d changes of %3d ms, %s: the owner was held %lld ms\n", c.changes, c.callMs, oneKey ? "one key      " : "distinct keys", held);
            // One budget (250 ms) with room for a loaded PC; waited for one at a time they take changes x callMs (1200 ms or more).
            CHECK(held < 900);
            CHECK(drainLong(lane));
            // Nothing is lost: every change is sent (one key: the newest value wins and goes last), and each one sent is answered once.
            CHECK(d->calls.load() == (oneKey ? s.dones : c.changes));
            CHECK(s.dones == d->calls.load());
            CHECK(s.refusals == s.dones);
            // (one key: those the budget covered, each sent in turn, then the one it gave up on and the newest)
            if (oneKey) { CHECK(d->calls.load() <= static_cast<int>(RadioOpLane::kInlineBudget.count()) / c.callMs + 3); }
        }
    }
}

// ...and the budget is a PASS's: once the owner says a new pass has begun, a healthy radio is answered inside submit again.
void testANewPassHasABudgetOfItsOwn() {
    std::printf("  a new pass has a whole budget again, and outside a pass each call has one\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    RadioOpLane lane;
    const auto slow = [&](int v, int ms) {
        RadioOpLane::Op op = gainOp(d, s, v);
        op.work = [d, v, ms] {
            std::this_thread::sleep_for(Ms(ms));
            return d->set(v);
        };
        return op;
    };
    // A quick call is answered inside submit. (A PC too busy to run it inside the budget says nothing either way, so tries spread over a few seconds. With no
    // budget left submit does not wait at all, and a 20 ms call is then never answered inside it, however many tries.)
    const auto answeredInSubmit = [&](bool aNewPass, int v) {
        for (int i = 0; i < 20; ++i) {
            if (aNewPass) { lane.beginPass(); }
            if (lane.submit(slow(v, 20))) { return s.shown == v; }
            CHECK(drainLong(lane));
            std::this_thread::sleep_for(Ms(200));
        }
        return false;
    };
    lane.beginPass();
    CHECK(!lane.submit(slow(20, 400)));  // the whole of this pass's budget goes on it
    CHECK(drainLong(lane));
    CHECK(s.dones == 1);
    CHECK(!lane.submit(slow(21, 20)));  // the same pass: nothing left to wait with, though the call is quick
    CHECK(drainLong(lane));
    CHECK(d->value.load() == 21);  // sent all the same
    CHECK(answeredInSubmit(true, 22));  // a new pass: answered before submit returns, as ever
    lane.beginPass();
    CHECK(!lane.submit(slow(23, 400)));
    CHECK(drainLong(lane));
    lane.endPass();
    CHECK(answeredInSubmit(false, 24));  // between passes nothing is shared: this call has a budget of its own
    CHECK(answeredInSubmit(false, 25));
}

// WHAT CANCEL PUTS BACK, WHEN IT IS THE WORKER THAT READS IT (Op::remember): the read goes with the undo it feeds when changes are merged while queued, and is made
// by the call that is really made. (Read on the owner thread instead, it waits behind a write still in the radio.)
void testWhatUndoPutsBackIsReadByTheCallThatIsMade() {
    std::printf("  what undo puts back is read by the worker, through merged changes too\n");
    auto d = std::make_shared<Driver>();
    Screen s;
    RadioOpLane lane;
    const auto change = [&](int v, const std::string& key) {
        auto before = std::make_shared<int>(-1);
        RadioOpLane::Op op = gainOp(d, s, v, Ms(3000), key);
        op.remember = [d, before] { *before = d->value.load(); };
        op.undo = [d, before] { d->set(*before); };
        return op;
    };
    d->open = false;
    CHECK(!lane.submit(change(15, "other"), Ms(1)));
    CHECK(!lane.submit(change(20, "gain"), Ms(1)));  // queued
    CHECK(!lane.submit(change(30, "gain"), Ms(1)));  // takes its place
    CHECK(lane.queued() == 1);
    openGate(*d, 1);   // the first has answered; the lane has not been polled
    d->open = false;
    lane.poll();       // ...now it has: the merged change is in the radio
    CHECK(lane.busy());
    lane.cancel();
    d->open = true;
    CHECK(drainLong(lane));
    CHECK(d->value.load() == 15);  // what the radio had before the change that was cancelled
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_radio_op_lane\n");
    testAHealthyCallAnswersInTheSamePass();
    testTheOwnerIsNeverBlocked();
    testDelays();
    testKeepWaitingThenSuccess();
    testCancelRestoresTheLastGoodSetting();
    testCancelOfAChangeTheRadioThenRefuses();
    testABannerReturnsIfNewWorkWaitsBehindACancelledCall();
    testTheDriversOwnLateAnswer();
    testALateAnswerBetweenTwoPasses();
    testCoalescingKeepsTheOrderOfTheChanges();
    testTwoSlowRadiosEachHaveTheirOwnBanner();
    testAbandonKeepsTheRadioAliveUntilTheCallReturns();
    testRestartAndAReportForAnAbandonedCall();
    testADriverThatThrowsOnTheWorker();
    testAThreadThatCannotBeCreated();
    testTheLastWordWhenDoneWillNeverRun();
    testTheCallersScopesGoWithTheCall();
    testTheRestOfAChangeFollowsEachAnswer();
    testAPassOfRefusedChangesIsBoundedInTotal();
    testANewPassHasABudgetOfItsOwn();
    testWhatUndoPutsBackIsReadByTheCallThatIsMade();
    return testSummary("test_radio_op_lane");
}
