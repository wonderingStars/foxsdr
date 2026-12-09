// thread_priority.hpp - the DSP and source threads ask the operating system to
// schedule them ahead of ordinary work (0.99.73).
//
// WHY. The 12CF report: a Store user on 0.99.64, an RSP1A at 2.048 MS/s, thirty
// plugins loaded, 110 to 126 starved audio callbacks every minute and frames of
// 260 to 320 ms. PortAudio raises its OWN callback thread (the consumer of the
// audio ring); the producer - Pipeline::dspThreadMain, which every plugin's
// process() also runs on - and the thread that fills the I/Q ring ran at normal
// priority, in the same queue as the window, the plugins' own threads and
// whatever else the machine was doing. A producer that is scheduled late is
// exactly what starves the consumer.
//
// WHAT IT DOES.
//   Windows  the Multimedia Class Scheduler, class "Pro Audio"
//            (AvSetMmThreadCharacteristicsW). avrt.dll is loaded AT RUN TIME and
//            never linked: the same sources build for Linux and Android, and a
//            Windows without the MMCSS service must still start. When that fails
//            (no avrt, the service stopped, a policy), the thread is raised to
//            THREAD_PRIORITY_ABOVE_NORMAL instead. Both are put back when the
//            scope ends, on the same thread.
//   Linux    pthread_setschedparam(SCHED_RR, priority 1). An ordinary user is
//            refused (EPERM) unless RLIMIT_RTPRIO allows it; that is tolerated
//            and the thread stays as it was. Nice is NOT raised: it needs
//            privileges and would be a different promise.
//   Other    nothing, and it says so.
//
// THE OUTCOME is one of "mmcss", "above-normal", "sched-rr" or "none: <reason>",
// and is what the application logs (`dsp: thread priority <outcome>`,
// docs/DIAGNOSTICS.md). It never carries a device name, a path or an operating
// system sentence: the reason is a fixed word or an error NUMBER.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>
#include <thread>

namespace cascade::core {

// HYBRID PCs (0.99.120, lane DT2): processors of two kinds, fast cores and slow ones (Intel Core 12th generation and later: the performance and the
// efficiency cores; the i9-14900K has 8 fast cores of two threads each and 16 slow ones). Windows places a thread it takes for background work on the
// slow ones; on that PC a decoder that costs two thirds of real time on a fast core took 400 to 2500 microseconds of every 500 on a slow one, and
// the DSP thread was begun there too (tests/test_plugin_workers_dab_case.cpp, the numbers are in REPORT-DT2.md).
//
// THE DOCUMENTED WAY (Microsoft, "Quality of Service", win32/procthread/quality-of-service, and SetThreadInformation, win32/api/processthreadsapi/
// nf-processthreadsapi-setthreadinformation): a thread opts out of execution-speed throttling with THREAD_POWER_THROTTLING_STATE,
// ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED and StateMask = 0 ("HighQoS"), which the page gives as the way to turn that throttling off; the QoS page says QoS "can influence core selection" and "may ... indicate a preference for a particular class of
// processor". Nothing is pinned: no processor number is named, Windows still chooses, and it says nothing of fast cores outright (it is a preference).
// Undone at the end by handing the thread back to the system (ControlMask 0).
//
// Only where the PC is hybrid (GetLogicalProcessorInformationEx: the processors' EfficiencyClass differs). A PC whose processors are alike, Linux and
// every other platform are left exactly as they were.
bool hybridCpu() noexcept;

class FastCoresScope {
public:
    FastCoresScope() noexcept;
    ~FastCoresScope();
    FastCoresScope(const FastCoresScope&) = delete;
    FastCoresScope& operator=(const FastCoresScope&) = delete;
    // True when the request was made (a hybrid Windows PC and the call took).
    bool applied() const noexcept { return applied_; }
    // TEST SEAM. True makes the next scopes ask for nothing (to compare a hybrid PC's placement with and without the request). Never set by the
    // application.
    static void setDisabledForTest(bool disabled) noexcept;

private:
    bool applied_ = false;
};

// Raises the CALLING thread for as long as the object lives. Construct it at the
// top of the thread's function; the destructor must run on the same thread.
// (It also asks for the fast cores of a hybrid PC: FastCoresScope above.)
class ThreadPriorityScope {
public:
    ThreadPriorityScope();
    ~ThreadPriorityScope();
    ThreadPriorityScope(const ThreadPriorityScope&) = delete;
    ThreadPriorityScope& operator=(const ThreadPriorityScope&) = delete;

    // "mmcss", "above-normal", "sched-rr" or "none: <reason>".
    const std::string& outcome() const { return outcome_; }
    // True when the thread was actually raised (anything but "none: ...").
    bool raised() const { return kind_ != Kind::None; }
    // WHY THE MULTIMEDIA CLASS SCHEDULER REGISTRATION DID NOT HAPPEN, as a fixed phrase with the Windows error NUMBER ("MMCSS refused (error
    // 1552)", "no MMCSS (avrt.dll unavailable)"), or empty when it succeeded or does not apply (not Windows). The outcome() of a thread that fell
    // back to above-normal does not say it, so a failed registration was silent; the callers log it as one warning line (2026-11-23).
    const std::string& mmcssFailure() const { return mmcssFailure_; }

    // TEST SEAM. True makes the next scopes skip the Multimedia Class Scheduler,
    // so the fallback ("above-normal") can be exercised on a machine where MMCSS
    // works. Process-wide; never set by the application.
    static void setMmcssDisabledForTest(bool disabled);

    // TEST SEAM. True makes the next scopes ask for NOTHING, on every platform:
    // the thread is left exactly as it was and the outcome is "none: switched off
    // for a test". For a test that runs many engines in one process (the engine
    // API's merge sweep runs 24): each engine's DSP and source threads would
    // otherwise be real-time threads wherever the operating system grants it
    // (Linux as root, which is how the ThreadSanitizer leg runs under WSL), and
    // 48 real-time threads doing their work flat out starve every ordinary thread
    // on the machine - the engines' own control threads included, so a keep-alive
    // lapses (docs/engine-merge-0.99.84.md section 10). Process-wide; set by
    // engine_api_test::hermetic() and never by the application.
    static void setDisabledForTest(bool disabled);

private:
    FastCoresScope fastCores_;
    enum class Kind { None, Mmcss, AboveNormal, RoundRobin };
    Kind kind_ = Kind::None;
    std::string outcome_;
    std::string mmcssFailure_;
    // What to put back. Windows: the MMCSS task handle, or the thread priority
    // the thread had. Linux: the scheduling policy and priority it had. Kept as
    // plain integers so no system header is needed here.
    void* handle_ = nullptr;
    int previousA_ = 0;
    int previousB_ = 0;
};

// THE CALLING THREAD'S OWN PROCESSOR TIME (kernel plus user), in nanoseconds since the thread began; false in `*ok` where the platform
// cannot say (then 0 is returned). Windows: GetThreadTimes. Linux and Android: CLOCK_THREAD_CPUTIME_ID. Used by the DSP thread's minute
// accounting (Pipeline::dspCpuNs, 2026-11-23): busy wall time against CPU time is what separates "the chain is too heavy for this machine"
// from "the thread was not scheduled". No allocation, no lock.
std::uint64_t currentThreadCpuNs(bool* ok);

// ANOTHER thread's, by the same two clocks: `thread` must be running and joinable. False in `*ok` where the platform cannot say. For a thread that has
// not come back (the engine's control thread at a stop, lane E28): what it ran of the pass it is still in.
std::uint64_t threadCpuNsOf(std::thread& thread, bool* ok);

}  // namespace cascade::core
