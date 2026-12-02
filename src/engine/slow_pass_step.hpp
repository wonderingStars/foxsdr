// slow_pass_step.hpp - A STEP OF THE CONTROL PASS THAT TOOK TOO LONG SAYS SO IN THE LOG (lane E6, CF2).
//
// WHY. A freeze report is taken when the watchdog next looks, up to half a second after its 5 s limit. A stall that has ENDED by the time the report is taken leaves
// nothing in it that names the step: the stack and the pass phase are of whatever the pass is doing by then. Report B560FFA20BB40B16 (0.99.117, an RX888 open) was
// exactly that, and could not be diagnosed. A line written by the pass itself, as the step ends, is in the log the report carries (and in every later bundle), whenever
// the report was taken; it also catches the stalls under the watchdog's limit, which no report is ever filed for.
//
// WHAT IS WRITTEN: fixed words from this source and numbers of milliseconds - nothing a person typed, no path, no radio, no frequency.
//
// HOW MUCH OF IT THE THREAD RAN (lane E28). Two field reports of 0.99.117 stopped for 48 s and for good in "publish", and nothing in them could say whether the
// control thread was busy for that long or was not being run: a wait on a disk, on paging or on a lock, or a PC with no processor to give it. The thread's own
// processor time over the step, beside its length, tells those apart: near the length is work of ours; near nothing is a wait or no processor.
//
// COST: a read of the steady clock and of the thread's processor time at each end of a step; no allocation (tests/test_engine_publish_alloc.cpp); a log line
// only for a step past the limit, and at most kSlowPassStepLines of them in a process.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

#include "core/diag_log.hpp"
#include "core/thread_priority.hpp"

namespace cascade::engine {

// A step shorter than this says nothing. A healthy step is a fraction of a millisecond to a few tens; a second is a fifth of the control watchdog's 5 s. (A number and
// not a std::chrono constant: nothing waits on it.)
inline constexpr unsigned kSlowPassStepMs = 1000;
// A radio that is slow on every call must not fill the log: this many lines, then none.
inline constexpr unsigned kSlowPassStepLines = 60;

// One line about `ms` spent in `what` (prefix + name + suffix, all literals of this program), if it is past the limit. `ranMs` is the part of it the thread
// was on a processor, or -1 where that is not known (and is then not said).
inline void noteSlowPassStep(const char* prefix, const char* name, const char* suffix, long long ms, long long ranMs = -1) noexcept {
    if (ms < static_cast<long long>(kSlowPassStepMs)) { return; }
    static std::atomic<unsigned> written{0};
    if (written.fetch_add(1, std::memory_order_relaxed) >= kSlowPassStepLines) { return; }
    if (ranMs < 0) {
        cascade::core::diagLogf("engine pass: %s%s%s took %lld ms on the control thread", prefix, name, suffix, ms);
    } else {
        cascade::core::diagLogf("engine pass: %s%s%s took %lld ms on the control thread, of which it ran %lld ms", prefix, name, suffix, ms, ranMs);
    }
}

// Times the steps of one run of code, one after another: next() ends the step before it and begins the named one, and the destructor ends the last.
class PassStepTimer {
public:
    PassStepTimer(const char* prefix, const char* suffix) noexcept : prefix_(prefix), suffix_(suffix) {}
    ~PassStepTimer() { end(); }
    PassStepTimer(const PassStepTimer&) = delete;
    PassStepTimer& operator=(const PassStepTimer&) = delete;

    void next(const char* name) noexcept {
        end();
        name_ = name;
        began_ = std::chrono::steady_clock::now();
        cpuKnown_ = false;
        cpuBeganNs_ = cascade::core::currentThreadCpuNs(&cpuKnown_);
    }
    void end() noexcept {
        if (name_ == nullptr) { return; }
        const long long ms = static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began_).count());
        long long ranMs = -1;
        if (cpuKnown_ && ms >= static_cast<long long>(kSlowPassStepMs)) {
            bool ok = false;
            const std::uint64_t now = cascade::core::currentThreadCpuNs(&ok);
            if (ok && now >= cpuBeganNs_) { ranMs = static_cast<long long>((now - cpuBeganNs_) / 1000000u); }
        }
        noteSlowPassStep(prefix_, name_, suffix_, ms, ranMs);
        name_ = nullptr;
    }

private:
    const char* prefix_;
    const char* suffix_;
    const char* name_ = nullptr;
    std::chrono::steady_clock::time_point began_{};
    std::uint64_t cpuBeganNs_ = 0;
    bool cpuKnown_ = false;
};

}  // namespace cascade::engine
