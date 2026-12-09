// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/radio_op_lane.hpp"

#include <thread>

#include "core/radio_events.hpp"
#include <utility>

namespace cascade::core {

void RadioOpLane::start(Op op, bool undoing) {
    auto run = std::make_unique<Running>();
    run->op = std::move(op);
    run->began = now();
    run->deadline = run->began + run->op.limit;
    run->serial = ++serial_;
    run->undoing = undoing;
    // The worker owns copies of everything it touches: it may outlive the lane.
    std::function<bool()> work;
    if (undoing) {
        work = [u = run->op.undo]() {
            u();
            return true;
        };
    } else if (run->op.remember) {
        // (a driver that throws at the read has refused the change: the worker's own catch says so, below)
        work = [r = run->op.remember, w = run->op.work]() {
            r();
            return w ? w() : true;
        };
    } else {
        work = run->op.work;
    }
    running_ = std::move(run);
    launch(std::move(work));
}

// One driver call of the change in flight, on a worker of its own.
void RadioOpLane::launch(std::function<bool()> work) {
    std::shared_ptr<Flight> flight = std::make_shared<Flight>();
    running_->flight = flight;
    running_->sawPending = false;
    auto body = [flight, work = std::move(work), pending = running_->op.pending, tag = running_->op.tag, what = running_->op.what,
                 context = running_->undoing ? running_->op.undoContext : running_->op.context]() mutable {
        // (said again for the whole of this thread: the driver call, the report of a throw and the last word)
        const radioreport::CallerContextScope asHandedOver(context);
        // THE LAST FRAME OF THIS THREAD: anything a driver throws that gets this far would end the process. (radioCall catches around the setting itself; an
        // undo is a driver call too.)
        bool ok = false;
        try {
            ok = work ? work() : true;
        } catch (...) {
            radioreport::noteControlRefused(nullptr, tag.c_str(), radioreport::Control::Other, "the driver threw during a " + what);
        }
        // WHETHER THE DRIVER WAS STILL WAITING FOR ITS OWN ANSWER when the call returned, said here and now: an answer that lands before the owner's first look must not be
        // taken for a refusal (review of 0.99.118, core-2 finding 4). The radio is still alive (the flight holds it, or the lane's owner does).
        bool unanswered = false;
        if (!ok && pending) {
            try {
                unanswered = pending();
            } catch (...) {
            }
        }
        work = nullptr;  // before the radio it may point into is released
        std::shared_ptr<void> drop;
        std::function<void(bool)> lastWord;
        {
            std::lock_guard<std::mutex> lk(flight->m);
            flight->ok = ok;
            flight->unanswered = unanswered;
            flight->returned = true;
            drop = std::move(flight->keepAlive);
            lastWord = std::move(flight->orphaned);  // set only by an abandon() that found the call still out
        }
        flight->cv.notify_all();
        if (lastWord) { lastWord(ok); }  // (while `drop` still holds the radio)
    };
    // A WORKER THAT CANNOT BE STARTED (the process is short of threads or memory; review of 0.99.118, engine finding 10): the call was never made, so the change is a
    // refusal and the flight is over. Without this the exception left submit() and the flight never returned: the lane stayed busy for good, and every later setting of
    // the radio was queued and never sent.
    try {
        if (spawn_) {
            spawn_(std::move(body));
        } else {
            std::thread(std::move(body)).detach();
        }
    } catch (...) {
        std::lock_guard<std::mutex> lk(flight->m);
        flight->ok = false;
        flight->returned = true;
    }
}

bool RadioOpLane::finishIfAnswered(std::chrono::milliseconds wait) {
    if (running_ == nullptr) { return false; }
    Running& r = *running_;
    bool ok = false;
    // (`wait` is for the whole change, however many calls it takes; real time: the test clock does not run while a thread is waited for)
    const auto until = std::chrono::steady_clock::now() + wait;
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(r.flight->m);
            if (!r.flight->returned && wait.count() > 0) {
                const auto from = std::chrono::steady_clock::now();
                r.flight->cv.wait_until(lk, until, [&r] { return r.flight->returned; });
                waited_ += std::chrono::steady_clock::now() - from;
            }
            if (!r.flight->returned) { return false; }
            ok = r.flight->ok;
            if (r.flight->unanswered) { r.sawPending = true; }  // (the worker saw it pending, whether or not the owner did)
        }
        // (An undo's late answer is waited for too: the call after it would be refused while it is out.)
        if (r.op.pending) {
            if (r.op.pending()) {
                r.sawPending = true;
                return false;
            }
            // The driver had returned without an answer and now has one. (A plain
            // refusal never was pending, and stays a refusal.)
            if (!ok && r.sawPending && r.op.lateResult) { ok = r.op.lateResult(); }
        }
        if (r.undoing) { break; }
        // THE REST OF THE CHANGE (Op::then): its answer is the first call's.
        if (r.step == 0) {
            r.firstOk = ok;
        } else {
            ok = r.firstOk;
        }
        if (!r.firstOk || r.cancelled || r.step >= r.op.then.size()) { break; }
        r.deadline = now() + r.op.limit;  // (the limit is each call's)
        launch(r.op.then[r.step++]);
    }
    std::unique_ptr<Running> over = std::move(running_);
    if (over->wentSlow) { fileReport(*over); }
    if (over->undoing) {
        sayUndone(over->op);
    } else if (over->cancelled) {
        // NEVER HALF-APPLIED: a change the user cancelled that the radio took
        // all the same is put back before anything queued behind it runs.
        if (!ok && over->op.orphaned) {
            const radioreport::CallerContextScope asHandedOver(over->op.context);
            over->op.orphaned(false);
        }
        if (ok && over->op.undo) {
            start(std::move(over->op), /*undoing=*/true);
        } else {
            sayUndone(over->op);
        }
    } else if (over->op.done) {
        const radioreport::CallerContextScope asHandedOver(over->op.context);
        over->op.done(ok);
    }
    return true;
}

void RadioOpLane::startNext() {
    while (running_ == nullptr && !queue_.empty()) {
        Op next = std::move(queue_.front());
        queue_.pop_front();
        start(std::move(next), /*undoing=*/false);
        // Not waited for: poll() is a pass, and a pass never waits.
        finishIfAnswered(std::chrono::milliseconds(0));
    }
}

bool RadioOpLane::submit(Op op, std::chrono::milliseconds inlineBudget) {
    // THE ONE CAPTURE POINT: what this thread's scopes say now goes with the call (before poll(), whose completions run under their own).
    op.context = radioreport::captureCallerContext();
    op.undoContext = op.context;
    poll();
    if (running_ != nullptr) {
        for (auto it = queue_.begin(); it != queue_.end(); ++it) {
            if (it->key == op.key) {
                // The newest value wins; what to go back to is still what the
                // radio had before the first of them.
                std::function<void()> undo = std::move(it->undo);
                std::function<void()> undone = std::move(it->undone);
                std::function<void()> remember = std::move(it->remember);
                const radioreport::CallerContext undoContext = it->undoContext;
                // AND IT TAKES THE NEWEST PLACE, not the older change's (review of 0.99.118, drivers finding 5): "gain 10, automatic gain on, gain 20" sent while a call
                // is in flight must end on the gain, the last thing the user did, not on the automatic gain that was queued between the two.
                queue_.erase(it);
                if (undo || undone) { op.undoContext = undoContext; }
                if (undo) {
                    op.undo = std::move(undo);
                    op.remember = std::move(remember);  // (that undo's value is read by that remember)
                }
                if (undone) { op.undone = std::move(undone); }
                queue_.push_back(std::move(op));
                return false;
            }
        }
        queue_.push_back(std::move(op));
        return false;
    }
    start(std::move(op), /*undoing=*/false);
    const unsigned long long mine = running_->serial;
    // ONE BUDGET A PASS, NOT ONE A CALL: what the pass has already waited comes off this call's wait; with none left it is not waited for at all.
    const auto left = inPass_ ? inlineBudget - std::chrono::duration_cast<std::chrono::milliseconds>(waited_) : inlineBudget;
    if (!finishIfAnswered(left.count() > 0 ? left : std::chrono::milliseconds(0))) { return false; }
    return running_ == nullptr || running_->serial != mine;
}

void RadioOpLane::poll() {
    if (running_ != nullptr && !finishIfAnswered(std::chrono::milliseconds(0))) {
        if (now() >= running_->deadline) { running_->wentSlow = true; }
        return;
    }
    startNext();
}

std::string RadioOpLane::describe() const {
    if (running_ == nullptr) { return "idle, queued " + std::to_string(queue_.size()); }
    bool returned = false;
    {
        std::lock_guard<std::mutex> lk(running_->flight->m);
        returned = running_->flight->returned;
    }
    return "running \"" + running_->op.what + "\" key " + running_->op.key + " serial " + std::to_string(running_->serial) + " age " +
           std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now() - running_->began).count()) + " ms, returned " + (returned ? "1" : "0") +
           ", cancelled " + (running_->cancelled ? "1" : "0") + ", undoing " + (running_->undoing ? "1" : "0") + ", sawPending " + (running_->sawPending ? "1" : "0") +
           ", queued " + std::to_string(queue_.size());
}

bool RadioOpLane::slowSerial(unsigned long long& serial) const {
    if (running_ == nullptr) { return false; }
    const Running& r = *running_;
    // A cancelled change has had its answer from the user; the banner returns
    // only when something new is waiting behind the call that never came back.
    if ((r.cancelled || r.undoing) && queue_.empty()) { return false; }
    if (now() < r.deadline) { return false; }
    serial = r.serial;
    return true;
}

bool RadioOpLane::slow(Slow& out) const {
    unsigned long long serial = 0;
    if (!slowSerial(serial)) { return false; }
    const Running& r = *running_;
    const Clock::time_point t = now();
    out.what = r.op.what;
    out.waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(t - r.began).count();
    out.limitMs = r.op.limit.count();
    out.serial = r.serial;
    return true;
}

void RadioOpLane::keepWaiting() {
    if (running_ == nullptr) { return; }
    running_->wentSlow = true;
    running_->choice = Choice::KeptWaiting;
    running_->deadline = now() + running_->op.limit;
    if (running_->op.extend) { running_->op.extend(running_->op.limit); }
}

void RadioOpLane::cancel() {
    // The queued changes were never sent: dropping them is the whole undo, but
    // what the screen shows for them has to go back too.
    std::deque<Op> dropped;
    dropped.swap(queue_);
    for (Op& q : dropped) { sayUndone(q); }
    if (running_ == nullptr) { return; }
    running_->wentSlow = true;
    running_->choice = Choice::Cancelled;
    running_->cancelled = true;
    running_->deadline = now() + running_->op.limit;
    sayUndone(running_->op);
}

void RadioOpLane::sayUndone(const Op& op) {
    if (!op.undone) { return; }
    const radioreport::CallerContextScope asHandedOver(op.undoContext);
    op.undone();
}

void RadioOpLane::fileReport(const Running& r) {
    Report rep;
    rep.tag = r.op.tag;
    rep.what = r.op.what;
    rep.waitedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now() - r.began).count();
    rep.choice = r.choice;
    reports_.push_back(std::move(rep));
    while (reports_.size() > 8) { reports_.pop_front(); }
}

void RadioOpLane::noteRestart() {
    if (running_ == nullptr) { return; }
    running_->wentSlow = true;
    running_->choice = Choice::Restarted;
    running_->deadline = now() + kRestartAllowance;
    if (running_->op.extend) { running_->op.extend(kRestartAllowance); }
}

void RadioOpLane::abandon(std::shared_ptr<void> keepAlive) {
    queue_.clear();
    if (running_ == nullptr) { return; }
    // A slow call given up with its radio is still reported.
    if (running_->wentSlow) { fileReport(*running_); }
    std::function<void(bool)> lastWordNow;
    bool returnedOk = false;
    {
        std::lock_guard<std::mutex> lk(running_->flight->m);
        // (the last word is the first call's: once that has been taken, there is nothing left to say about the change)
        if (!running_->flight->returned) {
            running_->flight->keepAlive = std::move(keepAlive);
            if (!running_->undoing && running_->step == 0) { running_->flight->orphaned = running_->op.orphaned; }
        } else if (!running_->undoing && running_->step == 0) {
            lastWordNow = running_->op.orphaned;  // answered, and nobody had polled it
            returnedOk = running_->flight->ok;
        }
    }
    if (lastWordNow) {
        const radioreport::CallerContextScope asHandedOver(running_->op.context);
        lastWordNow(returnedOk);  // (`keepAlive` still holds the radio when it was not handed over)
    }
    running_.reset();
}

bool RadioOpLane::takeReport(Report& out) {
    if (reports_.empty()) { return false; }
    out = std::move(reports_.front());
    reports_.pop_front();
    return true;
}

}  // namespace cascade::core
