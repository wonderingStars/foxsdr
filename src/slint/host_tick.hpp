// THE HOST'S TICK, RUN OUTSIDE SLINT'S TIMER PASS.
//
// The defect (Slint 1.18.1, internal/core/timers.rs activate_expired): every timer that has expired is marked "being activated", then they are called
// one after another. A Timer destroyed by an EARLIER callback of that same pass is only marked removed, and is still called. A Timer element in a
// .slint file calls into its component, so a row destroyed by one timer's callback has its own expired timer run on freed memory (a crash, or code
// running on a dead row). The host's 33 ms tick does all the publishing, and publishing destroys rows at once (VectorModel erase / reset): run as a
// Timer callback, it was exactly that earlier callback. Many .slint components keep Timers of their own (auto-repeat, rest-to-tip, double click,
// key capture, scroll settling, the map's halo).
//
// So the Timer here does one thing: it queues the body with slint::invoke_from_event_loop. The documentation of that function
// (https://releases.slint.dev/1.18.1/docs/cpp/api/slint/invoke_from_event_loop/) says the functor goes into a queue and the event loop is woken to
// invoke it, on the loop's thread: an event of the loop, not part of the timers' pass. A Timer destroyed there is gone before any later pass
// collects it. Neither that page nor the Timer page says what happens to an expired timer that is destroyed during a pass; the behaviour above is
// proved by tests/test_slint_hosttick.cpp (both with Slint's real event loop and with a tuning digit's auto-repeat).
//
// What this does NOT cover: a Timer callback (in a .slint file) whose own handler destroys components at once, in the same pass. None does today:
// each of them sets properties, or calls a host callback that only records a command or a flag for a later tick.
//
// At most one body is outstanding: while one is queued or running, further expiries queue nothing (a tick slower than the interval does not pile up,
// and a nested loop opened by a body cannot run the body inside itself). stop(), or destroying the HostTick, also silences a body already queued.
// House rule 6 (tests/test_slint_house_rules.cpp): this is the only place in the host's C++ that holds a slint::Timer.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <slint.h>

#include <chrono>
#include <functional>
#include <memory>
#include <utility>

namespace foxsdr::slinthost {

class HostTick {
public:
    HostTick() = default;
    HostTick(const HostTick&) = delete;
    HostTick& operator=(const HostTick&) = delete;
    ~HostTick() { stop(); }

    // Calls `body` every `interval`, from the event loop. UI thread only.
    void start(std::chrono::milliseconds interval, std::function<void()> body) {
        state_ = std::make_shared<State>();
        state_->body = std::move(body);
        // the queued event may outlive this object (the loop quit with it still waiting): it holds no strong reference and finds nothing
        timer_.start(slint::TimerMode::Repeated, interval, [weak = std::weak_ptr<State>(state_)] {
            const std::shared_ptr<State> pass = weak.lock();
            if (!pass || pass->outstanding) { return; }
            pass->outstanding = true;
            slint::invoke_from_event_loop([weak] {
                const std::shared_ptr<State> turn = weak.lock();   // held for the length of the body: a body may call stop()
                if (!turn) { return; }
                turn->body();
                turn->outstanding = false;
            });
        });
    }

    // No further calls, the queued one included. May be called from inside the body. UI thread only.
    void stop() {
        timer_.stop();
        state_.reset();
    }

private:
    struct State {
        std::function<void()> body;
        bool outstanding = false;
    };
    std::shared_ptr<State> state_;
    slint::Timer timer_;
};

}  // namespace foxsdr::slinthost
