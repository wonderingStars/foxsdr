// The host's tick and Slint 1.18.1's expired timers (the timers lane 95's tip fix did not cover). Slint marks every expired timer of a pass as being
// activated and calls them in turn; a timer destroyed by an EARLIER callback of the same pass is still called, on a component that no longer exists.
// The destroyer in the product is the host's 33 ms tick (it erases rows in place), so the tick's body must not run inside the timers' pass
// (../host_tick.hpp). Both parts drive that header, the one main.cpp uses.
//
//   (no argument)  the headless platform: a REAL row timer of the product (a tuning digit's 400 ms and 80 ms auto-repeat, ui/digits.slint) is due in
//                  the same pass as the tick that erases its row. A destroyed digit must never nudge.
//   --real-loop    Slint's own default platform and event loop, no window: a plain slint::Timer destroyed by the tick's body while both are due must
//                  not be called. This is the part that answers for Slint's real invoke_from_event_loop, not the headless harness's queue.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "../host_tick.hpp"
#include "hosttick_specimen.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using namespace foxsdr::slinttest;
using namespace std::chrono_literals;

namespace {

int realLoop() {
#ifndef _WIN32
    if (std::getenv("DISPLAY") == nullptr && std::getenv("WAYLAND_DISPLAY") == nullptr) {
        std::printf("test_slint_hosttick --real-loop: no display - skipped\n");
        return 77;
    }
#endif
    // Victims started before the tick and after it: whichever way the pass orders timers that fall due together, some are called after the tick's body.
    std::vector<std::unique_ptr<slint::Timer>> victims;
    foxsdr::slinthost::HostTick tick;
    bool destroyed = false;
    int ticks = 0, calledAfterDestroy = 0;
    const auto addVictim = [&] {
        victims.push_back(std::make_unique<slint::Timer>());
        victims.back()->start(slint::TimerMode::Repeated, 20ms, [&] {
            if (destroyed) { ++calledAfterDestroy; }
        });
    };
    // the scene is set from inside the running loop (its clock is up): everything is started in one turn and left to fall overdue together
    slint::Timer::single_shot(10ms, [&] {
        for (int i = 0; i < 3; ++i) { addVictim(); }
        tick.start(20ms, [&] {
            ++ticks;
            if (!victims.empty()) {
                victims.clear();
                destroyed = true;
            }
        });
        for (int i = 0; i < 3; ++i) { addVictim(); }
        std::this_thread::sleep_for(60ms);   // all are overdue before the next pass: one expired batch
    });
    slint::Timer::single_shot(500ms, [] { slint::quit_event_loop(); });
    slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    std::printf("  real loop: tick body ran %d time(s); destroyed timers called %d time(s) AFTER they were destroyed\n", ticks, calledAfterDestroy);
    CHECK(destroyed);                      // (the scenario happened)
    CHECK(calledAfterDestroy == 0);
    CHECK(ticks >= 3);                     // and the tick goes on beating
    tick.stop();
    const int atStop = ticks;
    slint::Timer::single_shot(120ms, [] { slint::quit_event_loop(); });
    slint::run_event_loop(slint::EventLoopMode::RunUntilQuit);
    CHECK(ticks == atStop);                // a stopped tick says nothing more, a queued body included
    return testSummary("test_slint_hosttick --real-loop");
}

// The tick's own guards, on the headless platform: update_timers_and_animations() alone runs the timers and leaves what they queued waiting; settle() runs both.
void guards() {
    const auto passWithoutEvents = [] {
        std::this_thread::sleep_for(15ms);
        slint::platform::update_timers_and_animations();
    };
    {   // at most one body outstanding: three expiries while the loop has not got to the event give ONE call
        foxsdr::slinthost::HostTick t;
        int ran = 0;
        t.start(10ms, [&] { ++ran; });
        for (int i = 0; i < 3; ++i) { passWithoutEvents(); }
        CHECK(ran == 0);                   // nothing runs inside the timers' pass
        settle(0ms);
        std::printf("  guard: three expiries before the event loop's turn gave %d call(s)\n", ran);
        CHECK(ran == 1);
        std::this_thread::sleep_for(15ms);
        settle(0ms);
        CHECK(ran == 2);                   // and the next expiry queues again
    }
    {   // stop() silences a body already queued
        foxsdr::slinthost::HostTick t;
        int ran = 0;
        t.start(10ms, [&] { ++ran; });
        passWithoutEvents();
        t.stop();
        settle(30ms);
        std::printf("  guard: a body queued before stop() ran %d time(s)\n", ran);
        CHECK(ran == 0);
    }
    {   // so does destroying the tick: the queued event outlives it and finds nothing
        int ran = 0;
        {
            foxsdr::slinthost::HostTick t;
            t.start(10ms, [&] { ++ran; });
            passWithoutEvents();
        }
        settle(30ms);
        std::printf("  guard: a body queued by a destroyed tick ran %d time(s)\n", ran);
        CHECK(ran == 0);
    }
    {   // stop() from inside the body (the bounded run's last tick): the body finishes, and it was the last one
        foxsdr::slinthost::HostTick t;
        int ran = 0, finished = 0;
        const std::vector<int> held(64, 7);   // captured by value: it must live to the end of the body that stops the tick
        t.start(10ms, [&, held] {
            ++ran;
            t.stop();
            finished += held[63] == 7 ? 1 : 0;
        });
        settle(80ms);
        CHECK(ran == 1);
        CHECK(finished == 1);
    }
}

constexpr float kDigitY = 15.0f;           // inside the up switch (the top rows of the digit)
float digitX(int i) { return 27.0f + 50.0f * static_cast<float>(i); }

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a crash must not swallow the lines that say where it happened
    if (argc > 1 && std::strcmp(argv[1], "--real-loop") == 0) { return realLoop(); }

    installHeadlessPlatform();
    guards();
    auto ui = HosttickSpecimen::create();
    auto rows = std::make_shared<slint::VectorModel<int>>(std::vector<int>{1, 2, 3});
    ui->set_rows(rows);
    std::vector<int> nudged;               // every nudge, by the digit's value
    bool lastRowGone = false;
    int fromErasedRow = 0;
    ui->on_row_nudged([&](int v) {
        nudged.push_back(v);
        if (lastRowGone && v == 3) { ++fromErasedRow; }
    });
    render(ui, 400, 200);
    settle(50ms);
    slint::Window& win = ui->window();

    bool armed = false;
    int erased = 0, beats = 0;
    foxsdr::slinthost::HostTick tick;      // started before any digit timer is due: in a pass in which both are due it runs first
    tick.start(33ms, [&] {
        ++beats;
        if (armed && rows->row_count() == 3) {
            rows->erase(2);                // in place, as the host does: the row's component is destroyed here
            lastRowGone = true;
            ++erased;
        }
    });

    // control: a live digit's switch nudges on the press, again after 400 ms and then every 80 ms, with the tick beating
    moveTo(win, digitX(0), kDigitY);
    press(win, digitX(0), kDigitY);
    settle(800ms);
    release(win, digitX(0), kDigitY);
    std::printf("  control: %d nudges from a held switch, %d ticks\n", int(nudged.size()), beats);
    CHECK(nudged.size() >= 4);
    CHECK(beats >= 10);
    moveTo(win, 390.0f, 190.0f);
    settle(100ms);

    // 1: the 400 ms wait - the held digit is erased by the tick in the same pass in which its repeat falls due
    // 2: the 80 ms repeat - the same, once the digit is repeating
    for (int part = 1; part <= 2; ++part) {
        if (part == 2) {
            armed = false;
            lastRowGone = false;
            rows->push_back(3);
            settle(60ms);
        }
        nudged.clear();
        moveTo(win, digitX(2), kDigitY);
        press(win, digitX(2), kDigitY);
        settle(part == 1 ? 40ms : 520ms);  // part 1: the wait has begun; part 2: repeating
        CHECK(!nudged.empty());
        CHECK(rows->row_count() == 3);
        armed = true;
        std::printf("  part %d: the pass with both the tick and the erased digit's timer due is next\n", part);
        std::this_thread::sleep_for(part == 1 ? 600ms : 160ms);   // no pumping: both fall due
        settle(0ms);                       // ONE pass (and, after it, whatever the pass queued)
        settle(200ms);
        std::printf("  part %d: erased=%d, nudges from the erased digit=%d\n", part, erased, fromErasedRow);
        CHECK(erased == part);
        CHECK(rows->row_count() == 2);
        CHECK(fromErasedRow == 0);
        release(win, 390.0f, 190.0f);
        moveTo(win, 390.0f, 190.0f);
        settle(100ms);
    }

    // the rows that are alive still repeat
    nudged.clear();
    moveTo(win, digitX(1), kDigitY);
    press(win, digitX(1), kDigitY);
    settle(700ms);
    release(win, digitX(1), kDigitY);
    CHECK(nudged.size() >= 3);
    tick.stop();
    return testSummary("test_slint_hosttick");
}
