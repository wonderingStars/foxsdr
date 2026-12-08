// ONE RADIO'S SETTINGS, OFF THE ENGINE CONTROL THREAD (CF3, 0.99.118).
//
// WHY. A 0.99.117 report (RSPduo) froze the engine pass for 6.7 s: an IF-gain
// drag queued many gain commands into one pass, and each one waited on the
// control thread for the SDRplay service (up to 500 ms for the missing
// acknowledgement, up to kControlWait for the call itself). Every one was
// bounded; their SUM was not. So the wait leaves the control thread:
//
//   - a driver call runs on a worker thread, one at a time per radio;
//   - the control thread waits at most `inlineBudget` for it, so a healthy
//     radio still answers in the same pass, exactly as it did;
//   - and that budget is the WHOLE PASS'S, not each call's (beginPass): a radio
//     that refuses each of forty settings in 150 ms answers every one inside
//     the budget, and waiting for each in turn held the thread six seconds
//     (field freeze on 0.99.118, an RTL-SDR). Once a pass has waited that long
//     on this lane, its further calls are started or queued and not waited for
//     (between passes, endPass, each call has the whole budget);
//   - past that the call is "pending": the control thread carries on, and
//     poll() runs the completion on the control thread when the answer comes;
//   - calls submitted meanwhile are queued and COALESCED by key (a drag of
//     thirteen gain steps becomes the call in flight and the last step);
//   - past the call's own `limit` the lane says it is slow (the banner), and
//     the user may keep waiting (another limit) or cancel (the change is
//     dropped and, if the driver applies it after all, undone).
//
// THREADING. submit / poll / keepWaiting / cancel / abandon belong to ONE
// owner thread (the engine control thread). Only Op::work and Op::undo run on
// a worker; Op::done, Op::undone and Op::pending run on the owner thread.
// A worker inside a driver cannot be stopped: abandon() detaches it, and the
// object it is inside is handed over to be destroyed when it comes back.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/radio_events.hpp"

namespace cascade::core {

class RadioOpLane {
public:
    using Clock = std::chrono::steady_clock;

    // How long the control thread waits, in all of one pass, for calls on one
    // radio before it goes on without the answer. A healthy driver answers well
    // inside it.
    static constexpr std::chrono::milliseconds kInlineBudget{250};
    // The limits past which the radio is called slow.
    static constexpr std::chrono::milliseconds kSdrPlaySettingLimit{3000};
    static constexpr std::chrono::milliseconds kOpenLimit{10000};
    // How long the banner stays away while Windows restarts a service (the
    // restart itself gives up at 45 s).
    static constexpr std::chrono::milliseconds kRestartAllowance{60000};
    // Every other driver: the engine pass's own freeze threshold, which is the
    // longest any of them was ever allowed on the control thread.
    static constexpr std::chrono::milliseconds kDefaultSettingLimit{5000};

    struct Op {
        std::string key;   // calls with one key replace each other while queued
        std::string what;  // for the log and the report: "gain change"
        std::chrono::milliseconds limit{kDefaultSettingLimit};
        std::string tag;  // the owner's, carried into the report (the driver)
        std::function<bool()> work;           // WORKER: the driver call
        std::function<void(bool ok)> done;    // OWNER: what the answer means
        // WORKER: further driver calls of the same change, in order, made only once work() has succeeded. Each starts when the one before it has been answered,
        // LATE OR NOT (a service that refuses a call while another waits for its answer would otherwise lose them). What they answer does not change the
        // result done() is given. A refusal, a cancel and an abandon end the sequence.
        std::vector<std::function<bool()>> then;
        // THE CALL'S LAST WORD WHEN done() WILL NEVER RUN: the lane was abandoned
        // with it in flight (or answered and not yet polled), or the user
        // cancelled it and the radio refused. For what must be said whatever
        // happens to the radio (a refusal's report). Runs on the worker, or on
        // the owner when the call had already returned; the radio is still alive.
        std::function<void(bool ok)> orphaned;
        // WORKER: reads what undo is to put back, just ahead of work(). It goes with undo when queued changes are merged, so the call that is really made reads it.
        std::function<void()> remember;
        std::function<void()> undo;           // WORKER: put the last good setting back
        std::function<void()> undone;         // OWNER: show what the radio now has
        // OWNER: the driver is still waiting for its own late answer (SDRplay).
        // The call is not finished while this answers true; when it turns
        // false, lateResult says how it ended.
        std::function<bool()> pending;
        std::function<bool()> lateResult;
        // OWNER: the user chose to wait longer (SDRplay extends its grace).
        std::function<void(std::chrono::milliseconds)> extend;
        // SET BY submit(), never by the owner: what the submitting thread's scopes said (radioreport::CallerContext). It is said again around work, done and
        // orphaned, wherever and whenever they run; undoContext around undo and undone, and it stays the first caller's through coalescing, with that undo.
        radioreport::CallerContext context;
        radioreport::CallerContext undoContext;
    };

    struct Slow {
        std::string what;
        long long waitedMs = 0;
        long long limitMs = 0;
        unsigned long long serial = 0;  // names the call the banner is about
    };

    enum class Choice { None, KeptWaiting, Cancelled, Restarted };

    // One finished call that had been slow: what the report carries.
    struct Report {
        std::string tag;
        std::string what;
        long long waitedMs = 0;
        Choice choice = Choice::None;
    };

    RadioOpLane() = default;
    ~RadioOpLane() { abandon(nullptr); }
    RadioOpLane(const RadioOpLane&) = delete;
    RadioOpLane& operator=(const RadioOpLane&) = delete;

    void setClockForTest(std::function<Clock::time_point()> now) { now_ = std::move(now); }
    // TESTS: what starts a worker (default: a detached std::thread). A test makes it throw, as a process short of threads or memory does.
    void setSpawnForTest(std::function<void(std::function<void()>)> spawn) { spawn_ = std::move(spawn); }

    // True when the call finished (and done() has run) before this returned.
    // Inside a pass, `inlineBudget` is what the PASS may wait: what its earlier
    // submits waited comes off it.
    bool submit(Op op, std::chrono::milliseconds inlineBudget = kInlineBudget);
    // The owner's marks around one pass: the submits between them share one
    // budget, and a new pass has it whole again. (poll() is not that mark:
    // submit() calls it itself.)
    void beginPass() {
        inPass_ = true;
        waited_ = std::chrono::steady_clock::duration::zero();
    }
    void endPass() { inPass_ = false; }
    // Once a pass: completes what has answered and starts what is queued.
    void poll();

    bool busy() const { return running_ != nullptr; }
    // Is a call with this key still going to change the radio: waiting in the queue, or in flight and neither cancelled nor being undone?
    bool holds(const std::string& key) const {
        if (running_ != nullptr && !running_->cancelled && !running_->undoing && running_->op.key == key) { return true; }
        for (const Op& q : queue_) {
            if (q.key == key) { return true; }
        }
        return false;
    }
    std::size_t queued() const { return queue_.size(); }
    // The banner's state: set while the call in flight is past its limit.
    bool slow(Slow& out) const;
    // TESTS AND DIAGNOSIS: the lane's state in one line.
    std::string describe() const;
    // The same question without the words (no allocation).
    bool slowSerial(unsigned long long& serial) const;

    void keepWaiting();
    // Drops the queued changes and the one in flight; if the driver applies
    // the latter after all, undo() takes it back before anything else runs.
    void cancel();
    // The user restarted the service: the banner stays away for the restart's
    // own allowance and the driver is given as long.
    void noteRestart();

    // The radio is going away. Nothing queued runs and no completion is
    // called. `keepAlive` (the radio itself) is released when the call in
    // flight returns - on its worker - or at once when none is.
    void abandon(std::shared_ptr<void> keepAlive);

    // The reports of calls that went past their limit, oldest first.
    bool takeReport(Report& out);

private:
    // What the worker owns; it outlives the lane when abandoned.
    struct Flight {
        std::mutex m;
        std::condition_variable cv;
        bool returned = false;
        bool ok = false;
        bool unanswered = false;  // the WORKER saw the call return with the driver still waiting for its own answer (Op::pending): set before `returned`
        std::shared_ptr<void> keepAlive;
        std::function<void(bool)> orphaned;
    };
    struct Running {
        Op op;
        std::shared_ptr<Flight> flight;
        Clock::time_point began;
        Clock::time_point deadline;
        unsigned long long serial = 0;
        bool wentSlow = false;
        bool cancelled = false;
        bool undoing = false;
        bool sawPending = false;  // work() returned; the driver was still waiting
        std::size_t step = 0;     // how many of op.then have been started
        bool firstOk = false;     // what work() came to, the change's own answer
        Choice choice = Choice::None;
    };

    void fileReport(const Running& r);
    static void sayUndone(const Op& op);  // op.undone, if it has one, under its caller's scopes
    Clock::time_point now() const { return now_ ? now_() : Clock::now(); }
    void start(Op op, bool undoing);
    void launch(std::function<bool()> call);  // one driver call of the change in flight, on a worker
    // True when the call in flight is over; runs its completion.
    bool finishIfAnswered(std::chrono::milliseconds wait);
    void startNext();

    std::function<Clock::time_point()> now_;
    std::function<void(std::function<void()>)> spawn_;
    std::unique_ptr<Running> running_;
    std::deque<Op> queue_;
    std::deque<Report> reports_;
    unsigned long long serial_ = 0;
    std::chrono::steady_clock::duration waited_{};  // what this pass has waited for the radio, in all (real time, as the wait is)
    bool inPass_ = false;
};

}  // namespace cascade::core
