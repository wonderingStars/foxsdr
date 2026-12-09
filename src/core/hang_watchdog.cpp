// See hang_watchdog.hpp for why this exists, why every thread is captured,
// how the 5 s threshold is derived and MEASURED, and the three separate
// causes of a false report that are suppressed.
//
// WHY THIS FILE MAY USE MACHINERY THE CRASH HANDLER MAY NOT. A hung process
// is not a corrupted one: the heap is intact, the loader is intact, nothing
// has faulted. So this allocates freely - with the exceptions spelled out at
// the suspend site below, because getting them wrong deadlocks the very
// process it is trying to describe. There are two, not one: allocation, and
// the loader lock the stack walk itself takes.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/hang_watchdog.hpp"

#include "core/breadcrumb.hpp"
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/event_trail.hpp"
#include "core/plugin_fault.hpp"
#include "core/stall_context.hpp"
#include "core/leak_on_purpose.hpp"
#include "core/frame_timing.hpp"
#include "core/phase_clock.hpp"
#include "core/plugin_fault.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <ostream>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

#include <tlhelp32.h>
#else
#define UNW_LOCAL_ONLY
#include <libunwind.h>

#include <csignal>
#include <cstdlib>
#include <dirent.h>
#include <semaphore.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace cascade::core {

namespace {

double nowMs() {
    const auto t = std::chrono::steady_clock::now().time_since_epoch();
    return std::chrono::duration<double, std::milli>(t).count();
}

constexpr int kMaxHangFrames = 48;

struct ThreadStack {
    unsigned long tid = 0;
    int count = 0;
    std::uintptr_t frames[kMaxHangFrames] = {};
};

#if defined(_WIN32) && defined(_M_X64)
// THE STALLED THREAD'S STACK IS COPIED WHILE IT IS HELD, AND THE COPY IS WHAT IS UNWOUND (report B560FFA20BB40B16, 0.99.117). The registers are read while the thread is
// suspended and the walk is made after it has been let go (see PHASE 1), so a thread that wakes in between has reused the very memory the walk reads: the field report's
// stalled stack was ntdll's NtWaitForMultipleObjects followed by 4e6, 8e6, 16e6 and 32e6 as "addresses" - the RX888's sample rates, from a PublishedState the control
// pass had since put on its stack. tests/test_hang_moving_stack.cpp stages exactly that.
//
// How much is copied, from the stack pointer upwards (the control pass's deepest frames hold a few PublishedStates of some kilobytes each; a deeper stack keeps its top
// kStallStackCopyBytes and the walk ends at the copy's edge), and the zeros after it that an unwind step reading past the edge finds instead of somebody else's memory.
constexpr std::size_t kStallStackCopyBytes = 256u * 1024u;
constexpr std::size_t kStallStackSlackBytes = 64u * 1024u;

// The copied region: [lo, hi) in the thread's own stack, now at `copy`.
struct StackWindow {
    DWORD64 lo = 0;
    DWORD64 hi = 0;
    DWORD64 copy = 0;
};

// A register that points into the stack as it was is made to point at the same byte of the copy.
void rebaseRegister(DWORD64& r, const StackWindow& w) {
    if (r >= w.lo && r < w.hi) { r = r - w.lo + w.copy; }
}

// Rsp and every register the unwinder may use as a frame pointer (the non-volatile ones). Called before every step: a step restores saved registers from the copy, and
// what it restores are the addresses the thread had saved - the original stack's.
void rebaseContext(CONTEXT* c, const StackWindow& w) {
    for (DWORD64* r : {&c->Rsp, &c->Rbp, &c->Rbx, &c->Rsi, &c->Rdi, &c->R12, &c->R13, &c->R14, &c->R15}) { rebaseRegister(*r, w); }
}

// How many bytes of committed stack lie at and above `rsp` (a stack grows downwards: everything above the stack pointer is committed, up to the stack's base).
// VirtualQuery is a system call and takes no user-mode lock, so it is safe while a thread is suspended.
std::size_t committedStackBytesAbove(DWORD64 rsp) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (::VirtualQuery(reinterpret_cast<const void*>(rsp), &mbi, sizeof(mbi)) != sizeof(mbi) || mbi.State != MEM_COMMIT) { return 0; }
    const DWORD64 end = reinterpret_cast<DWORD64>(mbi.BaseAddress) + mbi.RegionSize;
    return end > rsp ? static_cast<std::size_t>(end - rsp) : 0u;
}

// A copy that cannot fault the watchdog. POD only, for the SEH.
bool copyStackBytes(void* dst, const void* from, std::size_t n) {
    __try {
        std::memcpy(dst, from, n);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// POD-only and wrapped in __except: MSVC forbids SEH in a function holding
// objects that need unwinding, and a suspended thread caught mid-prologue can
// present a frame pointer that is not yet valid.
//
// `window` non-null: the stack being unwound is the COPY of it (above). Every
// address into the original is rebased before it is used, and the walk ends
// when the stack pointer leaves the copy.
int walkThreadContext(CONTEXT* ctx, std::uintptr_t* out, int maxFrames, const StackWindow* window = nullptr) {
    int n = 0;
    __try {
        while (n < maxFrames && ctx->Rip != 0) {
            out[n++] = static_cast<std::uintptr_t>(ctx->Rip);
            if (window != nullptr) {
                rebaseContext(ctx, *window);
                if (ctx->Rsp < window->copy || ctx->Rsp + 8 > window->copy + (window->hi - window->lo)) { break; }
            }
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION rf = ::RtlLookupFunctionEntry(ctx->Rip, &imageBase, nullptr);
            if (rf == nullptr) {
                if (ctx->Rsp == 0) { break; }
                ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
                ctx->Rsp += 8;
            } else {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx->Rip, rf, ctx,
                                   &handlerData, &establisher, nullptr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
#endif

std::string frameLine(std::uintptr_t addr) {
    DiagModule m;
    std::uintptr_t off = 0;
    char buf[160];
    // describeModuleContaining, not resolveAddress: the table is a snapshot, and
    // a stalled thread can be sitting in code mapped after it was taken - a
    // driver the display stack reloaded, a vendor DLL, a shell extension. Such a
    // frame used to print as a bare address, so the report could not say where
    // the thread was and the display-stall rule could not see the driver.
    if (describeModuleContaining(addr, m, off)) {
        std::snprintf(buf, sizeof(buf), "  %s+0x%llX\n", m.name,
                      static_cast<unsigned long long>(off));
    } else {
        std::snprintf(buf, sizeof(buf), "  0x%016llX\n",
                      static_cast<unsigned long long>(addr));
    }
    return std::string(buf);
}

#if defined(__linux__)
// ---------------------------------------------------------------------------
// LINUX: capturing a stack that is not the caller's own.
//
// Windows suspends a thread with SuspendThread, reads its registers, resumes
// it, and only unwinds afterwards - because unwinding while a thread is
// suspended can deadlock on the loader lock a suspended LoadLibrary might
// hold (see the phase-1/phase-2 split above). There is no SuspendThread on
// Linux; the analogous primitive is to make the TARGET THREAD run a signal
// handler of our choosing, which is what a realtime signal plus tgkill does.
// The handler runs on the target thread's own stack, so the unwind happens
// WHILE that thread is "stopped" from its own point of view, in one pass, with
// no separate suspend/resume window to get wrong.
//
// THE SAME LOCK RISK APPLIES HERE, in a different shape. libunwind's local
// unwinder reads /proc/self/maps on first use and may cache DWARF unwind
// tables, and neither is on the POSIX async-signal-safe list. A thread
// signalled while it happens to hold glibc's malloc arena lock, or while it is
// the very thread that is loading a shared object under ld.so's lock, could in
// principle wedge inside the handler. This is the same trade the Windows
// implementation makes and documents at length: there is no fully
// async-signal-safe unwinder available without shipping a private DWARF/.eh_frame
// reader, which is out of scope here. Two mitigations, both cheap: (1) the
// FIRST unwind of the process happens on the healthy path, in
// ensureHangCaptureSignalInstalled() below, so libunwind's one-time setup
// (the /proc/self/maps read) is already paid for before any thread is
// ever signalled; (2) every signalled capture is bounded by a 200 ms
// sem_timedwait, so a thread that cannot answer - because it is wedged inside
// exactly the lock this paragraph worries about - costs one stack section
// that says so, not a watchdog that never reports at all.
// NOT constexpr: glibc's SIGRTMIN is a function (__libc_current_sigrtmin()),
// not a manifest constant, because the C library itself reserves the first
// few realtime signals for internal use and the count can vary. Read once.
int hangCaptureSignal() {
    static const int sig = SIGRTMIN + 5;
    return sig;
}

// ONE CAPTURE IN FLIGHT PER PROCESS, BY CONSTRUCTION - not by assumption.
// Since stage 3b a process has two watchdogs (the GUI's and the engine control
// thread's, docs/engine-stage3.md OPEN 8), and both can be capturing at once;
// with one buffer and one semaphore between them, one's wait was answered by
// the thread the other had signalled (tests/test_hang_capture_concurrent.cpp:
// 12,319 of 12,349 concurrent captures came back with the other target's
// stack). So:
//   - g_hangCaptureMutex SERIALISES every signalled capture, whichever
//     watchdog asks; it is held for one thread's capture at a time (at most
//     the 200 ms wait below), never across a whole report, so two reports
//     being written at once interleave thread by thread;
//   - every request carries a TAG (the signal's si_value), and a handler
//     hands its frames over only if it can CLAIM the tag the requester is
//     waiting for right now. A handler that runs late - for a request that
//     already timed out, or a signal from anywhere else - claims nothing,
//     writes nothing and posts nothing, so it cannot satisfy a later wait
//     with a stale stack. The claim is a compare-and-swap on a lock-free
//     atomic, which is async-signal-safe.
struct LinuxHangCapture {
    std::uintptr_t frames[kMaxHangFrames] = {};
    int count = 0;
};
LinuxHangCapture g_hangCapture;
sem_t g_hangCaptureSem;
std::atomic<bool> g_hangSignalReady{false};
std::mutex g_hangCaptureMutex;
std::once_flag g_hangSignalOnce;
// The tag the requester is waiting for (0 = nobody is waiting); a handler that
// claims it swaps in kHangTagClaimed, fills g_hangCapture and then publishes
// the tag it filled for in g_hangFilledTag before posting.
constexpr std::uint64_t kHangTagClaimed = ~std::uint64_t{0};
std::atomic<std::uint64_t> g_hangWantedTag{0};
std::atomic<std::uint64_t> g_hangFilledTag{0};
std::uint64_t g_hangNextTag = 0;  // g_hangCaptureMutex
static_assert(std::atomic<std::uint64_t>::is_always_lock_free,
              "the handler's claim must be a lock-free (async-signal-safe) atomic");

// Runs ON THE SIGNALLED THREAD. unw_getcontext captures exactly this thread's
// live registers (there is no ucontext to borrow the way a fault handler
// would use the one the kernel hands a SIGSEGV handler - a realtime signal
// delivered by rt_tgsigqueueinfo carries no such context), then a normal local
// unwind walks it. sem_post is on the POSIX async-signal-safe list; storing
// into g_hangCapture first is safe because only the handler that claimed the
// tag being waited for writes it, and only one capture is ever in flight
// (g_hangCaptureMutex, above).
//
// THE CAPTURE'S OWN FRAMES ARE DROPPED. The walk starts HERE, so its first two
// frames are this handler and the kernel's signal trampoline (__restore_rt),
// and only the third is where the thread actually was. Until 0.99.6 they were
// kept, so every Linux hang ever reported had this handler as its top frame -
// field report "hang cascade @ hangCaptureSignalHandler" (0.97.0) - which put
// every Linux hang under ONE signature whatever had stopped, and left the
// display-stall rule (which needs a wait at the top) nothing to match. The
// trampoline is found by libunwind's own signal-frame test rather than by
// counting, and if it is never found the whole walk is kept: a report with
// two extra frames beats one with none.
void hangCaptureSignalHandler(int, siginfo_t* info, void*) {
    // The request this signal belongs to (captureOneLinuxThread's tag). A
    // signal that carries none - not one of ours - is answered by nothing.
    const std::uint64_t tag =
        (info != nullptr && info->si_code == SI_QUEUE)
            ? static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(info->si_value.sival_ptr))
            : 0;
    unw_context_t ctx;
    unw_getcontext(&ctx);
    unw_cursor_t cursor;
    unw_init_local(&cursor, &ctx);
    std::uintptr_t walk[kMaxHangFrames];
    int n = 0;
    int firstReal = 0;
    do {
        unw_word_t ip = 0;
        if (unw_get_reg(&cursor, UNW_REG_IP, &ip) != 0) { break; }
        walk[n++] = static_cast<std::uintptr_t>(ip);
        if (firstReal == 0 && unw_is_signal_frame(&cursor) > 0) { firstReal = n; }
    } while (n < kMaxHangFrames && unw_step(&cursor) > 0);
    if (firstReal >= n) { firstReal = 0; }
    // Only the request being waited for NOW may be answered: claim its tag,
    // or hand nothing over (a late answer to a request that timed out).
    std::uint64_t expect = tag;
    if (tag == 0 || !g_hangWantedTag.compare_exchange_strong(expect, kHangTagClaimed)) { return; }
    int out = 0;
    for (int i = firstReal; i < n; ++i) { g_hangCapture.frames[out++] = walk[i]; }
    g_hangCapture.count = out;
    g_hangFilledTag.store(tag, std::memory_order_release);
    sem_post(&g_hangCaptureSem);
}

// Installed once, lazily, from the watchdog thread - a healthy-path call, not
// the fault path, so there is no restriction on what it may do.
// ONCE PER PROCESS, whichever watchdog gets here first: two watchdogs
// starting their first capture together used to both run sem_init.
void ensureHangCaptureSignalInstalled() {
    std::call_once(g_hangSignalOnce, [] {
    sem_init(&g_hangCaptureSem, 0, 0);
    struct sigaction sa {};
    sa.sa_sigaction = &hangCaptureSignalHandler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO;
    ::sigaction(hangCaptureSignal(), &sa, nullptr);
    // Pays for libunwind's one-time setup (see the header comment above)
    // before any thread is ever signalled for a real stall.
    unw_context_t ctx;
    unw_getcontext(&ctx);
    unw_cursor_t cursor;
    unw_init_local(&cursor, &ctx);
    unw_step(&cursor);
    g_hangSignalReady.store(true, std::memory_order_release);
    });
}

// SYS_gettid rather than glibc's gettid() wrapper (only glibc >= 2.30):
// nothing else in this file assumes a particular glibc version, and tgkill
// below is already reached the same way.
pid_t linuxGetTid() { return static_cast<pid_t>(::syscall(SYS_gettid)); }

// Every numeric entry under /proc/self/task is a live thread id of this
// process - the same enumeration ps and gdb use, and it needs no snapshot
// handle the way CreateToolhelp32Snapshot does.
std::vector<pid_t> listLinuxThreadIds() {
    std::vector<pid_t> out;
    DIR* d = ::opendir("/proc/self/task");
    if (d == nullptr) { return out; }
    while (struct dirent* e = ::readdir(d)) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9') { continue; }
        out.push_back(static_cast<pid_t>(std::atoi(e->d_name)));
    }
    ::closedir(d);
    return out;
}

// One thread's stack, captured either directly (the calling thread) or by
// signalling it and waiting up to 200 ms (and one more 200 ms only when the
// thread claimed the request just as the first ran out, so its answer is
// taken here rather than left behind). Never suspends anything: the target
// keeps running until the instant it takes the signal, and resumes the
// instant the handler returns.
ThreadStack captureOneLinuxThread(pid_t tid, pid_t self) {
    ThreadStack ts;
    ts.tid = static_cast<unsigned long>(tid);
    if (tid == self) {
        unw_context_t ctx;
        unw_getcontext(&ctx);
        unw_cursor_t cursor;
        unw_init_local(&cursor, &ctx);
        int n = 0;
        do {
            unw_word_t ip = 0;
            if (unw_get_reg(&cursor, UNW_REG_IP, &ip) != 0) { break; }
            ts.frames[n++] = static_cast<std::uintptr_t>(ip);
        } while (n < kMaxHangFrames && unw_step(&cursor) > 0);
        ts.count = n;
        return ts;
    }

    // ONE AT A TIME, process-wide (see g_hangCaptureMutex).
    std::lock_guard<std::mutex> one(g_hangCaptureMutex);
    // Drain a stale post first. A handler only ever posts for a tag it
    // claimed, so this is belt and braces; the tag check below is the rule.
    while (::sem_trywait(&g_hangCaptureSem) == 0) {}
    g_hangCapture.count = 0;
    std::uint64_t tag = ++g_hangNextTag;
    if (tag == kHangTagClaimed) { tag = g_hangNextTag = 1; }
    g_hangFilledTag.store(0, std::memory_order_relaxed);
    g_hangWantedTag.store(tag, std::memory_order_release);
    // tgkill carries no value; rt_tgsigqueueinfo carries the tag in si_value,
    // with si_code SI_QUEUE (allowed for a signal a process sends itself).
    siginfo_t si{};
    si.si_signo = hangCaptureSignal();
    si.si_code = SI_QUEUE;
    si.si_pid = ::getpid();
    si.si_uid = ::getuid();
    si.si_value.sival_ptr = reinterpret_cast<void*>(static_cast<std::uintptr_t>(tag));
    if (::syscall(SYS_rt_tgsigqueueinfo, ::getpid(), tid, hangCaptureSignal(), &si) != 0) {
        g_hangWantedTag.store(0, std::memory_order_release);
        return ts;
    }

    struct timespec deadline{};
    ::clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 200 * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    bool answered = false;
    while (::sem_timedwait(&g_hangCaptureSem, &deadline) == 0) {
        if (g_hangFilledTag.load(std::memory_order_acquire) == tag) {
            answered = true;
            break;
        }
    }
    if (!answered) {
        // Timed out: withdraw the request. If a handler claimed it in the
        // meantime it is past its unwind and about to post - wait one more
        // bound for that, so its frames are taken here and not left to be
        // mistaken for a later request's.
        std::uint64_t expect = tag;
        if (!g_hangWantedTag.compare_exchange_strong(expect, 0)) {
            ::clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_nsec += 200 * 1000000L;
            if (deadline.tv_nsec >= 1000000000L) {
                deadline.tv_sec += 1;
                deadline.tv_nsec -= 1000000000L;
            }
            while (::sem_timedwait(&g_hangCaptureSem, &deadline) == 0) {
                if (g_hangFilledTag.load(std::memory_order_acquire) == tag) {
                    answered = true;
                    break;
                }
            }
        }
    }
    g_hangWantedTag.store(0, std::memory_order_release);
    if (answered) {
        ts.count = g_hangCapture.count;
        for (int i = 0; i < ts.count && i < kMaxHangFrames; ++i) { ts.frames[i] = g_hangCapture.frames[i]; }
    }
    // A timeout leaves ts.count at 0: the thread did not, or could not, answer
    // within the window - a known limit the writer states in words, not a
    // frame list invented to fill the gap.
    return ts;
}
#endif  // __linux__ - the block above was unguarded once and MSVC compiled it

// THE BREADCRUMB TRAIL line of a freeze report's process block (field-early-warning,
// core/event_trail.hpp): the last thirty state transitions, oldest first, as fixed words from
// the trail's closed tables; `none` for an empty ring. The same line crash_handler.cpp writes
// in a crash report, parsed by crash_upload.cpp and sent as `context.trail`.
void writeTrailLine(std::ostream& out) {
    static char trailBuf[cascade::core::trail::kMaxFormatted];
    const std::size_t n = cascade::core::trail::format(trailBuf, sizeof(trailBuf));
    out << "trail: " << (n > 0 ? trailBuf : "none") << "\n";
}

}  // namespace

HangWatchdog::~HangWatchdog() { stop(); }

int HangWatchdog::captureThreadStackForTest(unsigned long tid, std::uintptr_t* out, int max) {
#if defined(__linux__)
    ensureHangCaptureSignalInstalled();
    const ThreadStack ts = captureOneLinuxThread(static_cast<pid_t>(tid), linuxGetTid());
    int n = 0;
    for (; n < ts.count && n < max && n < kMaxHangFrames; ++n) { out[n] = ts.frames[n]; }
    return n;
#else
    (void)tid;
    (void)out;
    (void)max;
    return 0;
#endif
}

int HangWatchdog::captureSignalForTest() {
#if defined(__linux__)
    return hangCaptureSignal();
#else
    return 0;
#endif
}

unsigned long HangWatchdog::currentThreadIdForTest() {
#if defined(_WIN32)
    return static_cast<unsigned long>(::GetCurrentThreadId());
#elif defined(__linux__)
    return static_cast<unsigned long>(linuxGetTid());
#else
    return 0;
#endif
}

void HangWatchdog::start(const std::string& reportDir, unsigned thresholdMs) {
    if (running_.load(std::memory_order_acquire)) { return; }
    {
        std::lock_guard<std::mutex> lk(dirMutex_);
        reportDir_ = reportDir;
    }
    thresholdMs_.store((thresholdMs > 0) ? thresholdMs : kDefaultThresholdMs,
                       std::memory_order_relaxed);
#if defined(_WIN32)
    guiThreadId_.store(::GetCurrentThreadId(), std::memory_order_relaxed);
#elif defined(__linux__)
    guiThreadId_.store(static_cast<unsigned long>(linuxGetTid()), std::memory_order_relaxed);
#endif
    // The module snapshot the capture resolves addresses against, taken HERE -
    // start() is the healthy path, and walking the loader's module list from a
    // process that is already wedged is how a diagnostic becomes the fault.
    if (moduleCount() == 0) { refreshModuleTable(); }
    // The one ntdll entry point describeModuleContaining names a late-mapped
    // module with. Resolved HERE for the reason the table is: GetProcAddress
    // from the capture would be a call into the loader on a process that may be
    // wedged inside it.
    prepareModuleAdoption();

    lastBeatMs_.store(nowMs(), std::memory_order_relaxed);
    worstGapMs_.store(0.0, std::memory_order_relaxed);
    paused_.store(0, std::memory_order_relaxed);
    reported_.store(false, std::memory_order_relaxed);
    reports_.store(0, std::memory_order_relaxed);
    displayStalls_.store(0, std::memory_order_relaxed);
    wakePending_.store(false, std::memory_order_relaxed);
    wakesRefiled_.store(0, std::memory_order_relaxed);
    startupFramesLeft_.store(0, std::memory_order_relaxed);
    startupPassesLeft_.store(0, std::memory_order_relaxed);
    startupDeadlineMs_.store(0.0, std::memory_order_relaxed);
    skipGap_.store(true, std::memory_order_relaxed);
    gfxFreezes_ = 0;
    gfxProvisional_ = false;
    stop_.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(pathMutex_);
        lastPath_.clear();
    }
    running_.store(true, std::memory_order_release);
    thread_ = std::thread(&HangWatchdog::threadMain, this);
}

const char* HangWatchdog::roleWord(Role r) {
    switch (r) {
        case Role::Control: return "control";
        case Role::Shutdown: return "shutdown";
        default: return "window";
    }
}

void HangWatchdog::beginShutdown(unsigned thresholdMs) {
    // ORDER MATTERS. The budget is raised BEFORE the clock is restarted, so a
    // poll that lands between these two lines judges the stall it measures
    // against the new threshold and not the old one. The reverse order leaves
    // a one-poll window in which the teardown is measured against the frame
    // threshold - which is the whole defect.
    startupFramesLeft_.store(0, std::memory_order_relaxed);
    thresholdMs_.store((thresholdMs > 0) ? thresholdMs : kShutdownThresholdMs,
                       std::memory_order_relaxed);
    lastBeatMs_.store(nowMs(), std::memory_order_relaxed);
    // The interval that ends here is a frame loop that has finished, not a
    // frame - so it must not become "the worst frame gap this build
    // measured", which is the number the 5 s threshold is justified against.
    skipGap_.store(true, std::memory_order_relaxed);
    diagLogf("watchdog: shutdown budget %u ms", thresholdMs_.load(std::memory_order_relaxed));
}

void HangWatchdog::beginStartup(unsigned thresholdMs, unsigned frames) {
    // Raised before any frame runs; heartbeat() counts the frames down and
    // drops back to what start() was given (see the header).
    steadyThresholdMs_ = thresholdMs_.load(std::memory_order_relaxed);
    startupThresholdMs_ = (thresholdMs > 0) ? thresholdMs : kStartupThresholdMs;
    if (frames == 0 || startupThresholdMs_ <= steadyThresholdMs_) { return; }
    thresholdMs_.store(startupThresholdMs_, std::memory_order_relaxed);
    startupFramesLeft_.store(frames, std::memory_order_relaxed);
    diagLogf("watchdog: start-up budget %u ms for %u frames", startupThresholdMs_.load(std::memory_order_relaxed), frames);
}

void HangWatchdog::dropStartupBudget() {
    startupPassesLeft_.store(0, std::memory_order_relaxed);
    startupDeadlineMs_.store(0.0, std::memory_order_relaxed);
    unsigned expect = startupThresholdMs_.load(std::memory_order_relaxed);
    if (expect != 0 && thresholdMs_.compare_exchange_strong(expect, steadyThresholdMs_.load(std::memory_order_relaxed), std::memory_order_relaxed)) {
        diagLogf("watchdog: start-up budget over, threshold %u ms", thresholdMs_.load(std::memory_order_relaxed));
    }
}

void HangWatchdog::beginStartupByTime(unsigned thresholdMs, unsigned passes, unsigned maxMs) {
    steadyThresholdMs_.store(thresholdMs_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    const unsigned startup = (thresholdMs > 0) ? thresholdMs : kStartupThresholdMs;
    startupThresholdMs_.store(startup, std::memory_order_relaxed);
    if (passes == 0 || maxMs == 0 || startup <= steadyThresholdMs_.load(std::memory_order_relaxed)) { return; }
    startupPassesLeft_.store(passes, std::memory_order_relaxed);
    startupDeadlineMs_.store(nowMs() + static_cast<double>(maxMs), std::memory_order_relaxed);
    thresholdMs_.store(startup, std::memory_order_relaxed);
    diagLogf("watchdog: start-up budget %u ms for %u passes or %u ms", startup, passes, maxMs);
}

void HangWatchdog::notePassCompleted() {
    const unsigned left = startupPassesLeft_.load(std::memory_order_relaxed);
    if (left == 0) { return; }
    startupPassesLeft_.store(left - 1, std::memory_order_relaxed);
    if (left == 1) { dropStartupBudget(); }
}

unsigned HangWatchdog::thresholdMs() const {
    return thresholdMs_.load(std::memory_order_relaxed);
}

void HangWatchdog::stop() {
    {
        // Set under the mutex so a watchdog thread sitting between "test the
        // flag" and "begin to wait" cannot miss the notification and sleep
        // out the rest of its poll.
        std::lock_guard<std::mutex> lk(stopMutex_);
        stop_.store(true, std::memory_order_release);
    }
    stopCv_.notify_all();
    if (thread_.joinable()) { thread_.join(); }
    running_.store(false, std::memory_order_release);
    // The frame loop that calls this is running: a stall the watchdog did not see end has ended.
    settleDriverFreeze();
}

void HangWatchdog::setReportDir(const std::string& reportDir) {
    // Takes effect on the very next poll, running or not. See the header: the
    // Settings checkbox used to govern the crash handler and the log and leave
    // this one component armed, so "off" wrote a hang report anyway.
    std::lock_guard<std::mutex> lk(dirMutex_);
    reportDir_ = reportDir;
}

std::string HangWatchdog::reportDir() const {
    std::lock_guard<std::mutex> lk(dirMutex_);
    return reportDir_;
}

void HangWatchdog::heartbeat(bool recordGap) {
    const double now = nowMs();
    const double prev = lastBeatMs_.exchange(now, std::memory_order_relaxed);
    // THE SENTINEL'S HEARTBEAT is this one (core/breadcrumb.hpp): what the watcher
    // outside the process calls "the window had not drawn for N s" is exactly what
    // this watchdog calls a stall, because both are read off the same call. A
    // pointer test when no watcher is attached; two relaxed stores when one is.
    //
    // BUT ONLY FOR THE WATCHDOG THAT IS THE PROCESS'S FRAME LOOP (setSentinelHeartbeat; deep review of engine/stage4, batch A, docs/engine-stage4.md 6.31). The engine's
    // control thread runs a HangWatchdog of its own and beats it every pass; made here, that call fed the watcher's clock from a thread that has nothing to do with
    // the window - so a wedged window looked alive to the watcher, a drag's "somebody is holding the window" bit was cleared within a pass, and the second
    // control beat ended the first-frame phase before a frame was drawn. One root, three symptoms: a watchdog that is not the frame loop does not feed it.
    if (sentinelBeat_.load(std::memory_order_relaxed)) { breadcrumb::beat(); }
#if defined(_WIN32)
    guiThreadId_.store(::GetCurrentThreadId(), std::memory_order_relaxed);
#elif defined(__linux__)
    guiThreadId_.store(static_cast<unsigned long>(linuxGetTid()), std::memory_order_relaxed);
#endif
    // A gap that spans a deliberate pause is not a frame gap: it is the device
    // open, or the modal dialog, that the pause was taken out for. Folding it
    // into the worst-gap measurement would destroy the very number the
    // threshold is justified against.
    // The start-up budget ends after its frames - unless beginShutdown() has
    // replaced it meanwhile, which the compare-and-swap leaves alone.
    const unsigned left = startupFramesLeft_.load(std::memory_order_relaxed);
    if (left > 0) {
        startupFramesLeft_.store(left - 1, std::memory_order_relaxed);
        if (left == 1) {
            unsigned expect = startupThresholdMs_;
            thresholdMs_.compare_exchange_strong(expect, steadyThresholdMs_,
                                                 std::memory_order_relaxed);
        }
    }
    const bool skip = skipGap_.exchange(false, std::memory_order_relaxed);
    if (!recordGap || skip || prev <= 0.0) { return; }
    const double gap = now - prev;
    double worst = worstGapMs_.load(std::memory_order_relaxed);
    while (gap > worst &&
           !worstGapMs_.compare_exchange_weak(worst, gap, std::memory_order_relaxed)) {
    }
}

bool HangWatchdog::running() const { return running_.load(std::memory_order_acquire); }

void HangWatchdog::pause() {
    pauses_.fetch_add(1, std::memory_order_relaxed);
    // The instant a CONTINUOUS pause begins is recorded BEFORE the count moves,
    // so the watchdog thread never sees a held pause with a stale start.
    if (paused_.load(std::memory_order_relaxed) == 0) {
        pausedSinceMs_.store(nowMs(), std::memory_order_relaxed);
    }
    paused_.fetch_add(1, std::memory_order_relaxed);
}

void HangWatchdog::pauseUser() {
    // A user-paced pause IS a pause: pausesTaken() counts it (that counter, which
    // `cascade --frames N` prints, is "how many times did the application take a
    // pause", not "how many were capped"), and it is held in paused_ like any
    // other, so the release of the last pause of either kind re-arms the clock
    // in resume(). userPaused_ is raised FIRST: between the two increments the
    // watchdog thread then sees an uncapped pause rather than a capped one with
    // a stale start.
    pauses_.fetch_add(1, std::memory_order_relaxed);
    userPaused_.fetch_add(1, std::memory_order_relaxed);
    paused_.fetch_add(1, std::memory_order_relaxed);
}

void HangWatchdog::resumeUser() {
    // The release of the LAST user-paced pause is where an application-paced
    // pause still held (a rescan nested inside a long shell call) starts to be
    // measured: it was excused without a cap until now, and its age so far is the
    // user's, not its own. So its start is re-stamped to this instant, BEFORE the
    // user count drops - while that count is above zero the watchdog thread
    // ignores the stamp, and the moment it reads zero the stamp is already fresh.
    if (userPaused_.load(std::memory_order_relaxed) <= 1) {
        pausedSinceMs_.store(nowMs(), std::memory_order_relaxed);
    }
    userPaused_.fetch_sub(1, std::memory_order_relaxed);
    resume();
}

void HangWatchdog::setExcuseCapMs(unsigned ms) {
    excuseCapMs_.store(ms > 0 ? ms : kExcuseCapMs, std::memory_order_relaxed);
}

unsigned HangWatchdog::pausesTaken() const { return pauses_.load(std::memory_order_relaxed); }

void HangWatchdog::resume() {
    const int before = paused_.fetch_sub(1, std::memory_order_relaxed);
    if (before <= 1) {
        // Last pause released: the clock restarts from here, and the first
        // frame after it does not count as a gap.
        lastBeatMs_.store(nowMs(), std::memory_order_relaxed);
        skipGap_.store(true, std::memory_order_relaxed);
    }
}

unsigned HangWatchdog::reportsWritten() const { return reports_.load(std::memory_order_acquire); }

unsigned HangWatchdog::displayStallsRecorded() const {
    return displayStalls_.load(std::memory_order_acquire);
}

void HangWatchdog::setForceDisplayStallForTest(bool on) {
    forceDisplayStall_.store(on, std::memory_order_relaxed);
}

void HangWatchdog::setDisplayStallSink(std::function<void()> sink) {
    std::lock_guard<std::mutex> lk(sinkMutex_);
    displayStallSink_ = std::move(sink);
}

void HangWatchdog::recordFreezeKind(bool displayStall) {
    // A HANG IS NOT COUNTED AWAY. It is a fault in this program, it is reported
    // in full, and the usage number is about the display's behaviour only.
    if (!displayStall) { return; }
    displayStalls_.fetch_add(1, std::memory_order_release);
    std::function<void()> sink;
    {
        std::lock_guard<std::mutex> lk(sinkMutex_);
        sink = displayStallSink_;
    }
    if (!sink) { return; }
    try {
        sink();
    } catch (...) {
        // The watchdog thread must survive its own bookkeeping: a count that
        // could not be kept is a number that reads low, never a reason to stop
        // watching.
    }
}

std::string HangWatchdog::lastReportPath() const {
    std::lock_guard<std::mutex> lk(pathMutex_);
    return lastPath_;
}

double HangWatchdog::worstGapMs() const { return worstGapMs_.load(std::memory_order_relaxed); }

void HangWatchdog::setSuppressionForTest(SuppressionForTest mode) {
    suppression_.store(static_cast<int>(mode), std::memory_order_relaxed);
}

void HangWatchdog::setCaptureAbortForTest(CaptureAbortForTest mode) {
    captureAbort_.store(static_cast<int>(mode), std::memory_order_relaxed);
}

void HangWatchdog::setStalledModuleForTest(const char* moduleName) {
    std::lock_guard<std::mutex> lk(stalledModuleMutex_);
    stalledModuleForTest_ = (moduleName != nullptr) ? moduleName : "";
}

namespace {

// Rule 2c's one fact: the module a stalled GUI thread is executing in when it
// is inside the window manager's own message wait. Case-insensitive because
// the loader reports the name as the file system has it, and "win32u.dll" has
// been seen capitalised both ways in module tables on the same machine.
bool isMessagePumpModule(const char* name) {
    if (name == nullptr) { return false; }
    static constexpr char kPump[] = "win32u.dll";
    std::size_t i = 0;
    for (; kPump[i] != '\0'; ++i) {
        const char a = name[i];
        if (a == '\0') { return false; }
        const char la = (a >= 'A' && a <= 'Z') ? static_cast<char>(a - 'A' + 'a') : a;
        if (la != kPump[i]) { return false; }
    }
    return name[i] == '\0';
}

// Case-insensitive helpers for the module-name rules below. The loader reports
// names as the file system has them and the same machine has produced
// "win32u.dll" and "WIN32U.DLL" in one module table, so nothing here may
// compare bytes directly.
char lowerAscii(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsNoCase(const char* name, const char* want) {
    if (name == nullptr) { return false; }
    std::size_t i = 0;
    for (; want[i] != '\0'; ++i) {
        if (name[i] == '\0' || lowerAscii(name[i]) != want[i]) { return false; }
    }
    return name[i] == '\0';
}

bool startsWithNoCase(const char* name, const char* prefix) {
    if (name == nullptr) { return false; }
    for (std::size_t i = 0; prefix[i] != '\0'; ++i) {
        if (name[i] == '\0' || lowerAscii(name[i]) != prefix[i]) { return false; }
    }
    return true;
}

bool containsNoCase(const char* name, const char* needle) {
    if (name == nullptr) { return false; }
    for (std::size_t s = 0; name[s] != '\0'; ++s) {
        if (startsWithNoCase(name + s, needle)) { return true; }
    }
    return false;
}

// WHERE A THREAD SITS WHEN IT IS WAITING FOR SOMETHING. Every blocking wait on
// Windows bottoms out in one of these, so this alone says nothing about the
// CAUSE - it is the precondition, not the decision.
// On Linux every system call - poll, futex, nanosleep - is made from the C
// library (libpthread is folded into it since glibc 2.34, but older systems
// still load it separately).
bool isKernelWaitModule(const char* name) {
    return equalsNoCase(name, "ntdll.dll") || equalsNoCase(name, "win32u.dll") ||
           equalsNoCase(name, "kernelbase.dll") || equalsNoCase(name, "kernel32.dll") ||
           startsWithNoCase(name, "libc.so") || startsWithNoCase(name, "libpthread.so");
}

// THE GRAPHICS STACK, and the list is deliberately in three parts because the
// three rot at different speeds.
//
//   - The Windows-owned names are fixed and can be matched exactly.
//   - The vendor driver names are stable per vendor and matched by PREFIX, so a
//     new revision (atio6axx -> atio7axx) is still recognised.
//   - The installable client drivers all carry "icd" in the middle of a name
//     that is otherwise unpredictable (ig9icd64, igvk64, nvoglv64), so that
//     substring is the third rule.
//
// A name that is not here is simply not evidence of a display stall, and the
// report stays a hang - which is the safe direction to be wrong in.
// The names Windows owns (and the system OpenGL front end, which Mesa's software renderer also answers to). Shared by isDisplayModule and by
// isGraphicsDriverModule (a crash in one of these is not evidence against the vendor's driver).
bool isWindowsGraphicsModule(const char* name) {
    static const char* const kExact[] = {
        "opengl32.dll", "glu32.dll",  "dxgi.dll",    "dxcore.dll", "gdi32.dll",
        "gdi32full.dll", "dwmapi.dll", "d3d9.dll",   "d3d11.dll",  "d3d12.dll",
        "d3d10warp.dll", "vulkan-1.dll",
    };
    for (const char* e : kExact) {
        if (equalsNoCase(name, e)) { return true; }
    }
    return false;
}

bool isDisplayModule(const char* name) {
    if (isWindowsGraphicsModule(name)) { return true; }
    static const char* const kPrefixes[] = {
        // AMD (atio6axx.dll is the module the 0.96.3 report named).
        "atio", "atig", "aticfx", "amdxc", "amdihk", "amdvlk", "amdxn",
        // NVIDIA.
        "nvoglv", "nvd3dum", "nvwgf2um", "nvldumd", "nvapi",
        // Intel.
        "igd", "igvk", "igc", "ig9", "ig11", "ig12",
        // LINUX (0.97.0 report: poll() in libwayland-client under Mesa's
        // eglSwapBuffers). The window-system clients - a Wayland swap waits on
        // the compositor's frame callback, an X11 one on the server - and the
        // GL/EGL/Vulkan dispatch and driver libraries, Mesa and NVIDIA alike.
        // "libgl" is spelt out per library, because as a bare prefix it would
        // also take libglib - a GLib main-loop wait (a portal dialog) is not a
        // display.
        "libwayland-", "libxcb", "libx11", "libdecor", "libegl", "libgl.", "libglx",
        "libgldispatch", "libgles", "libvulkan", "libgallium", "libdrm", "libgbm",
        "libnvidia-",
    };
    for (const char* p : kPrefixes) {
        if (startsWithNoCase(name, p)) { return true; }
    }
    // Mesa's classic per-driver modules: radeonsi_dri.so, iris_dri.so.
    if (containsNoCase(name, "_dri.so")) { return true; }
    return containsNoCase(name, "icd");
}

}  // namespace

// A graphics-card vendor's own driver module: isDisplayModule's list without the Windows-owned names, and without Mesa's software renderer
// (libgallium_wgl.dll), which is what a crash on the software path would name. Plain byte compares, allocation-free: the crash handler calls it.
bool isGraphicsDriverModule(const char* name) {
    return isDisplayModule(name) && !isWindowsGraphicsModule(name) && !startsWithNoCase(name, "libgallium");
}

bool HangWatchdog::isDisplayPresentationStall(const char* const* frameModules, int count) {
    if (frameModules == nullptr || count <= 0) { return false; }
    // THE TOP FRAME MUST BE A WAIT. A thread that is BUSY in a display driver -
    // spinning, or genuinely computing - is not stalled on presentation, and a
    // stall that is not a wait is this application burning a core.
    if (!isKernelWaitModule(frameModules[0])) { return false; }
    const int scan = (count < kDisplayStallScanFrames) ? count : kDisplayStallScanFrames;
    // ...AND THE GRAPHICS STACK MUST BE UNDER IT, within the handful of frames a
    // present call occupies. Frame 0 is skipped: it is the wait module by the
    // test above, and nothing else.
    for (int i = 1; i < scan; ++i) {
        if (isDisplayModule(frameModules[i])) { return true; }
    }
    return false;
}

namespace {
// Windows' own modules, for the display-wake rule only: a frame in anything else is the program's, a plugin's, a driver's or unknown, and keeps the stall a freeze.
bool isSystemWindowModule(const char* name) {
    return equalsNoCase(name, "win32u.dll") || equalsNoCase(name, "user32.dll") || equalsNoCase(name, "ntdll.dll") || equalsNoCase(name, "kernel32.dll") ||
           equalsNoCase(name, "kernelbase.dll") || equalsNoCase(name, "imm32.dll") || equalsNoCase(name, "msctf.dll");   // (not combase or rpcrt4: review F4)
}
}  // namespace

bool HangWatchdog::isDisplayWakeStall(const char* const* frameModules, int count, long long edgeAgeMs, long long stalledMs, unsigned framesPresentedSinceEdge) {
    if (frameModules == nullptr || count < kDisplayWakeMinFrames) { return false; }   // (a) a short walk proves nothing about what is above it
    if (edgeAgeMs < 0) { return false; }                                               // no display-on edge ever seen
    if (framesPresentedSinceEdge != 0) { return false; }                               // (c) a frame was presented since the edge: the window had come back
    // (c) JUDGED BY WHEN THE STALL BEGAN, not when it was captured. The beat that starts a stall is taken at the top of the frame that notes the edge, so a start a little
    // BEFORE the edge is the same frame; one earlier than the grace is a stall that was already under way and is not the wake's.
    const long long startAge = edgeAgeMs - (stalledMs > 0 ? stalledMs : 0);
    if (startAge < -static_cast<long long>(kDisplayGraceMs) || startAge >= static_cast<long long>(kDisplayGraceMs) + static_cast<long long>(kDisplayWakeCapMs)) { return false; }
    if (!equalsNoCase(frameModules[0], "win32u.dll") && !equalsNoCase(frameModules[0], "user32.dll")) { return false; }
    const int scan = (count < kDisplayStallScanFrames) ? count : kDisplayStallScanFrames;
    for (int i = 0; i < scan; ++i) {
        if (!isSystemWindowModule(frameModules[i])) { return false; }   // an own, plugin, driver or unnamed frame: filed as a freeze
    }
    return true;
}

void HangWatchdog::noteDisplayEdge() {
    presentedSinceEdge_.store(0, std::memory_order_relaxed);
    displayEdgeAtMs_.store(nowMs(), std::memory_order_relaxed);
}

void HangWatchdog::notePresented() { presentedSinceEdge_.fetch_add(1, std::memory_order_relaxed); }

long long HangWatchdog::displayEdgeAgeMs() const {
    const long long forced = displayEdgeAgeForTest_.load(std::memory_order_relaxed);
    if (forced != -2) { return forced; }
    const double at = displayEdgeAtMs_.load(std::memory_order_relaxed);
    if (at < 0.0) { return -1; }
    return static_cast<long long>(nowMs() - at);
}

unsigned HangWatchdog::displayWakesRecorded() const { return displayWakes_.load(std::memory_order_acquire); }

void HangWatchdog::setDisplayEdgeAgeForTest(long long ageMs) { displayEdgeAgeForTest_.store(ageMs < 0 ? -1 : ageMs, std::memory_order_relaxed); }

bool HangWatchdog::guiThreadIsPumping() const {
    {
        std::lock_guard<std::mutex> lk(stalledModuleMutex_);
        if (!stalledModuleForTest_.empty()) {
            return isMessagePumpModule(stalledModuleForTest_.c_str());
        }
    }
    std::uintptr_t rip = 0;
    if (!guiThreadInstruction(rip)) { return false; }
    // The module lookup walks the table start() snapshotted, which takes no lock.
    DiagModule m;
    std::uintptr_t off = 0;
    if (!resolveAddress(rip, m, off)) { return false; }
    return isMessagePumpModule(m.name);
}

bool HangWatchdog::guiThreadInstruction(std::uintptr_t& out) const {
#if defined(_WIN32) && defined(_M_X64)
    // ONE REGISTER, READ THE WAY THE CAPTURE READS IT: suspend, GetThreadContext,
    // resume, and nothing else while the thread is stopped - no allocation and
    // no loader call, for the reasons captureAllThreads spells out.
    const DWORD tid = guiThreadId_.load(std::memory_order_relaxed);
    if (tid == 0) { return false; }
    HANDLE h = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                            FALSE, tid);
    if (h == nullptr) { return false; }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    bool haveCtx = false;
    if (::SuspendThread(h) != static_cast<DWORD>(-1)) {
        haveCtx = ::GetThreadContext(h, &ctx) != 0;
        ::ResumeThread(h);
    }
    ::CloseHandle(h);
    if (!haveCtx) { return false; }
    out = static_cast<std::uintptr_t>(ctx.Rip);
    return true;
#else
    (void)out;
    return false;
#endif
}

// See setGraphicsFaultMarkerPath(). No thread is suspended while the file is read or written, nothing here takes a lock the frame loop uses, and nothing is
// logged (the next start's line says the fault is remembered: graphicsStartLine, with no file name in it).
void HangWatchdog::noteDriverFreeze(double beatJudged) {
#if defined(_WIN32) && defined(_M_X64)
    if (gfxMarkerPath_.empty() || role() != Role::Window) { return; }
    std::uintptr_t rip = 0;
    if (!guiThreadInstruction(rip)) { return; }
    if (lastBeatMs_.load(std::memory_order_relaxed) != beatJudged) { return; }   // it has come back: this is not where it stood
    DiagModule m;
    std::uintptr_t off = 0;
    // describeModuleContaining: a driver is mapped when the GL context is made, which may be after the module table was taken.
    if (!describeModuleContaining(rip, m, off) || !isGraphicsDriverModule(m.name)) { return; }
    // The driver's PE time stamp, from its mapped header, so that a driver update clears the marker as it clears the crash handler's.
    unsigned char head[4096] = {};
    DriverIdentity id;
    if (copyStackBytes(head, reinterpret_cast<const void*>(m.base), sizeof(head))) { id = parseDriverImage(head, sizeof(head)); }
    const GraphicsFaultMarker before = readGraphicsFaultMarker(gfxMarkerPath_);
    ++gfxFreezes_;
    GraphicsFaultMarker mark;
    mark.present = true;
    mark.module = m.name;
    // The second also counts the first, which was taken out of the file when it ended; every later one finds the ones before it there.
    mark.count = before.count + (gfxFreezes_ == 2 ? 2u : 1u);
    mark.stamp = id.stamp;
    mark.imageSize = static_cast<unsigned long>(m.size);
    if (!writeGraphicsFaultMarker(gfxMarkerPath_, mark)) { return; }
    gfxProvisional_ = gfxFreezes_ == 1;
    gfxBefore_ = before;
#else
    (void)beatJudged;
#endif
}

void HangWatchdog::settleDriverFreeze() {
    if (!gfxProvisional_) { return; }
    gfxProvisional_ = false;
    if (gfxBefore_.present) {
        writeGraphicsFaultMarker(gfxMarkerPath_, gfxBefore_);
    } else {
        clearGraphicsFaultMarker(gfxMarkerPath_);
    }
}

bool HangWatchdog::guiWindowHung() const {
#if defined(_WIN32)
    // WINDOWS' OWN VERDICT, asked of every top-level window the GUI thread owns
    // (the main window, and a dialog it is showing). IsHungAppWindow: "not
    // waiting for input, is not in startup processing, and has not called
    // PeekMessage within the internal timeout period of 5 seconds" - the same
    // judgement that greys the window and titles it "(Not Responding)". It sends
    // no message, so asking it of a stopped thread cannot block this one.
    // Measured 2026-10-23, Windows 11 22631: a window whose thread sleeps reads
    // hung after about 5 s, shown or hidden; one whose thread waits in
    // GetMessage never does.
    const DWORD tid = guiThreadId_.load(std::memory_order_relaxed);
    if (tid == 0) { return false; }
    bool hung = false;
    ::EnumThreadWindows(
        tid,
        [](HWND w, LPARAM p) -> BOOL {
            if (::IsHungAppWindow(w) != FALSE) {
                *reinterpret_cast<bool*>(p) = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&hung));
    return hung;
#else
    return false;
#endif
}

HangWatchdog::Excuse HangWatchdog::excuse() const {
    const int mode = suppression_.load(std::memory_order_relaxed);
    if (mode == static_cast<int>(SuppressionForTest::NeverSuppress)) {
        // The debugger and modal rules are off, as the mode promises; rule 2c
        // still answers when a test has injected a module, because that mode
        // is how the rule itself gets tested.
        std::lock_guard<std::mutex> lk(stalledModuleMutex_);
        if (!stalledModuleForTest_.empty() && isMessagePumpModule(stalledModuleForTest_.c_str())) {
            return Excuse::Pumping;
        }
        return Excuse::None;
    }
    if (mode == static_cast<int>(SuppressionForTest::AlwaysSuppress)) { return Excuse::Standing; }
#if defined(_WIN32)
    // 1. A break is not a hang.
    if (::IsDebuggerPresent()) { return Excuse::Standing; }
    // 2. A nested Windows modal loop - a window drag, a resize, an open system
    //    or popup menu - stops the application's own loop turning over for as
    //    long as the user holds it, legitimately, sometimes for minutes.
    //    That loop takes messages, so Windows never calls its thread hung; a
    //    thread that is in the loop's mode but has stopped inside it (a handler
    //    the loop called that never returned) is hung, and is not excused
    //    (0.99.87, the same verdict as the user-paced pause's - see threadMain).
    GUITHREADINFO gi{};
    gi.cbSize = sizeof(gi);
    const DWORD tid = guiThreadId_.load(std::memory_order_relaxed);
    if (tid != 0 && ::GetGUIThreadInfo(tid, &gi) != 0) {
        const DWORD modal = GUI_INMOVESIZE | GUI_INMENUMODE | GUI_POPUPMENUMODE |
                            GUI_SYSTEMMENUMODE;
        if ((gi.flags & modal) != 0 && !guiWindowHung()) { return Excuse::Standing; }
    }
#elif defined(__linux__)
    // 1. A break is not a hang, POSIX equivalent: /proc/self/status names the
    //    tracer attached to this process, 0 when there is none. There is no
    //    Linux equivalent of rule 2 (a Windows modal message loop) - GLFW's
    //    own loop never hands control to the window manager the way DefWindowProc
    //    does, so nothing here can stall the frame loop the way a caption-button
    //    drag does on Windows.
    {
        std::ifstream status("/proc/self/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.rfind("TracerPid:", 0) == 0) {
                const std::string v = line.substr(10);
                if (std::atoi(v.c_str()) != 0) { return Excuse::Standing; }
                break;
            }
        }
    }
#endif
    // 2c. A nested loop those flags do not cover: the thread is parked in the
    //     window manager's own wait, which the application's frame loop never
    //     does on its own (it only ever PeekMessages). See the header - and
    //     see setExcuseCapMs(): this excuse, unlike the two above, is a guess
    //     from one register, and win32u.dll holds far more than message waits,
    //     so it is the one that is capped.
    if (guiThreadIsPumping()) { return Excuse::Pumping; }
    return Excuse::None;
}

void HangWatchdog::threadMain() {
    // When rule 2c first excused the stall now in progress, or 0 for none. Only
    // this thread reads or writes it.
    double pumpExcusedSinceMs = 0.0;
    while (true) {
        // THE POLL WAIT, INTERRUPTIBLE. A plain sleep_for here meant that
        // asking the watchdog to stop cost the rest of a poll - up to half a
        // second added to every shutdown, spent doing nothing. The predicate
        // is evaluated before the wait begins and again on every wake, and
        // stop() sets the flag under this same mutex, so the notification
        // cannot be missed.
        const double waitFrom = nowMs();
        {
            std::unique_lock<std::mutex> lk(stopMutex_);
            if (stopCv_.wait_for(lk, std::chrono::milliseconds(kPollMs),
                                 [this] { return stop_.load(std::memory_order_acquire); })) {
                break;
            }
        }
        const double now = nowMs();
        // THE TIME THE WATCHDOG LOST IS THE WAIT'S ALONE (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). A sleeping machine stops this thread
        // inside its wait; that is the time "the machine stopped" (below, and Registry::rearm in pollThreadBeats) is a verdict about. The interval used to run from
        // the PREVIOUS wake, so it also held everything the previous iteration did - and a worker-wedge report's capture (it suspends the process's threads one at
        // a time and walks their stacks, on a profile that may be on the very share that is stalled, or under a scanner) can take seconds: a capture longer than
        // the margin looked like a sleep, re-armed every registration - the still-wedged worker included - and the next poll "recovered" a thread that had never
        // beaten, then reported it again a budget later (a duplicate report, a second count). (A machine that sleeps DURING a capture is no longer seen by
        // this test; that residue is the price, and a capture is rare.)
        const double pollInterval = now - waitFrom;
        // THE WORKERS (thread_beats.hpp), on the same wake and the same clock - before the frame loop's own rules, which have
        // `continue`s of their own that must not skip this.
        pollThreadBeats(pollInterval);
        // THE START-UP BUDGET'S TIME LIMIT (beginStartupByTime): ends on time even when no pass completes.
        if (const double dl = startupDeadlineMs_.load(std::memory_order_relaxed); dl > 0.0 && now >= dl) { dropStartupBudget(); }
        double threshold = static_cast<double>(thresholdMs_.load(std::memory_order_relaxed));
        // A CONTROL PASS INSIDE A RECEIVER STOP is judged against the stop's own budget (twice its bounded waits plus a reserve; core/stall_context.hpp kStopThresholdMs); every
        // other pass, and every other watchdog, keeps its threshold. Never lowers one.
        if (role() == Role::Control && stall::passPhase() == stall::PassPhase::Stop) { threshold = std::max(threshold, static_cast<double>(stall::kStopThresholdMs)); }

        // 3. THE WHOLE MACHINE STOPPED. Sleep, hibernate or a paused VM freezes
        //    this thread too. If the watchdog lost as much time as it is about
        //    to accuse the GUI thread of losing, it cannot tell the two apart -
        //    so it re-arms and says nothing.
        if (pollInterval > static_cast<double>(kPollMs) + threshold) {
            lastBeatMs_.store(now, std::memory_order_relaxed);
            continue;
        }

        const double cap = static_cast<double>(excuseCapMs_.load(std::memory_order_relaxed));

        // A USER-PACED PAUSE EXCUSES A STALL FOR AS LONG AS IT IS HELD - the shell
        // call's consent prompt is read at the person's pace, and no cap is the
        // right one for that (see setExcuseCapMs). It outranks the capped kind:
        // while one is held an application-paced pause held with it is excused
        // too, and its own cap starts when the last user-paced one is released
        // (resumeUser re-stamps pausedSinceMs_).
        //
        // UNLESS WINDOWS SAYS THE WINDOW IS NOT RESPONDING (0.99.87). A person
        // reading a prompt or choosing a file is waited for inside a loop that
        // takes messages, and Windows never calls such a thread hung; it calls a
        // thread hung when it has stopped taking them (guiWindowHung). Then the
        // wait is not the person's, the excuse ends, and the clock runs from the
        // first poll that saw the verdict - so the report, with every thread's
        // stack, is written a threshold later. Field signature 35ED0AF291113FC8:
        // two windows in this state closed by their users from Windows' own "not
        // responding" dialog, and no report but the sentinel's, which has no stack.
        bool windowsSaysHung = false;
        if (userPaused_.load(std::memory_order_relaxed) > 0) {
            windowsSaysHung = guiWindowHung();
            if (!windowsSaysHung) {
                lastBeatMs_.store(now, std::memory_order_relaxed);
                pumpExcusedSinceMs = 0.0;
                continue;
            }
        }

        // AN APPLICATION-PACED PAUSE EXCUSES A STALL FOR AT MOST THE CAP (see
        // setExcuseCapMs). While it does, the clock is re-armed every poll, so
        // the first poll past the cap finds a stall of about one poll and the
        // report follows a threshold later. If the GUI thread is beating (a
        // minimised window) the clock never runs out, whatever the age of the
        // pause. (Not while a user-paced pause is held over a window Windows calls
        // hung: that stall is measured from the verdict, above.)
        if (!windowsSaysHung && paused_.load(std::memory_order_relaxed) > 0) {
            const double since = pausedSinceMs_.load(std::memory_order_relaxed);
            if (now - since < cap) {
                lastBeatMs_.store(now, std::memory_order_relaxed);
                pumpExcusedSinceMs = 0.0;
                continue;
            }
        }

        const double beatJudged = lastBeatMs_.load(std::memory_order_relaxed);
        const double stalled = now - beatJudged;
        if (stalled < threshold) {
            // RECOVERY. The application came back - and the 120 s CAT shutdown
            // freeze did come back. Log it with the duration and re-arm; the
            // app is never killed.
            pumpExcusedSinceMs = 0.0;
            if (reported_.exchange(false, std::memory_order_relaxed)) {
                wakePending_.store(false, std::memory_order_release);
                settleDriverFreeze();   // (before the report's outcome is written)
                DiagLog::instance().writef("warn", "%s thread recovered after a stall", role() == Role::Control ? "control" : "gui");
                // THE OUTCOME (freeze diagnosis section 7): how long the stall lasted, appended to the file that was written for it. The report on disk said "pending" until now;
                // a report with no such section is one whose process ended while it was stalled, and the uploader sends it as `not recovered`.
                std::string outcome;
                {
                    std::lock_guard<std::mutex> lk(pathMutex_);
                    outcome.swap(outcomePath_);
                }
                const double began = reportedStallStartMs_.load(std::memory_order_relaxed);
                if (!outcome.empty() && began > 0.0) {
                    std::error_code existsEc;
                    std::ofstream o;
                    if (std::filesystem::exists(outcome, existsEc)) { o.open(outcome, std::ios::binary | std::ios::app); }   // (a report the sweep has deleted is not made again by its outcome)
                    if (o) { o << "--- outcome ---\nrecovered-after-ms: " << static_cast<long long>(now - began) << "\n"; }
                }
            }
            continue;
        }
        // (d) A STALL EXCUSED AS A DISPLAY WAKE MUST END. One that has not ended when the cap has passed is filed as a freeze after all (the capture's note says it
        // began at a display wake), by the same path as any other: so a window that never comes back is always reported.
        bool afterWake = false;
        if (reported_.load(std::memory_order_relaxed)) {
            if (!wakePending_.load(std::memory_order_acquire) || stalled < static_cast<double>(wakeCapMs_.load(std::memory_order_relaxed))) { continue; }
            wakePending_.store(false, std::memory_order_release);
            wakesRefiled_.fetch_add(1, std::memory_order_release);
            afterWake = true;
            diagLogf("watchdog: the stall excused as a display wake has lasted %.0f ms and has not ended; filed as a freeze", stalled);
        }
        const Excuse why = afterWake ? Excuse::None : excuse();
        if (why == Excuse::Standing) {
            pumpExcusedSinceMs = 0.0;
            continue;
        }
        if (why == Excuse::Pumping) {
            // RULE 2c IS EXCUSED FOR AT MOST THE CAP, counted from the first
            // poll that granted it in this stall. Past that the thread is not
            // "pumping", it is stuck somewhere in win32u.dll - a GPU driver's
            // wait, a SendMessage nobody answers - and the report below says
            // which, with the frames to show it.
            if (pumpExcusedSinceMs == 0.0) { pumpExcusedSinceMs = now; }
            if (now - pumpExcusedSinceMs < cap) { continue; }
        } else {
            pumpExcusedSinceMs = 0.0;
        }

        // ASKED TO STOP IS NOT STALLED - false-positive rule 4 in the header.
        // stop() is called at the very end of AppWindow::run(), so once the
        // flag is set the GUI thread is inside stop() joining this thread. A
        // capture begun from here would name HangWatchdog::stop() as the
        // fault, which is exactly the false report the shutdown budget above
        // exists to stop writing. Nothing reportable is lost: a shutdown that
        // really wedges never reaches stop() at all, and has already been
        // captured against the shutdown budget while it was still stuck.
        if (stop_.load(std::memory_order_acquire)) { break; }

        // Latched BEFORE the capture: a wedged application must produce one
        // report, not one per poll until the disk is full.
        reported_.store(true, std::memory_order_relaxed);
        reportedStallStartMs_.store(now - stalled, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(pathMutex_);
            outcomePath_.clear();
        }
        // A FREEZE IN THE GRAPHICS DRIVER is remembered first: before the report, and whether or not one may be written.
        noteDriverFreeze(beatJudged);
        // Read HERE, every poll, rather than captured at start(): the user can
        // untick Settings > Diagnostics at any point in the session and "off"
        // has to mean off from that moment, not from the next launch.
        const std::string dir = reportDir();
        if (dir.empty()) { continue; }

        char name[128];
#if defined(_WIN32)
        const unsigned long pid = ::GetCurrentProcessId();
#else
        const unsigned long pid = 0;
#endif
        // The number is the PROCESS's, never reset: a process can run more than one watchdog (the window's and the engine's control thread) into one folder, and
        // each counting its own reports named its first one `hang-<pid>-1.txt`, so the second overwrote the first.
        static std::atomic<unsigned> s_frameReportSeq{0};
        std::snprintf(name, sizeof(name), "/hang-%lu-%u.txt", pid, s_frameReportSeq.fetch_add(1, std::memory_order_relaxed) + 1u);
        const std::string path = dir + name;
        captureAfterWake_ = afterWake;
        // What the report says about this check: the heartbeat it judged (a later one means the thread came back before its registers were read) and its own wait.
        captureBeatMs_ = beatJudged;
        captureCheckWaitMs_ = pollInterval;
        captureAllThreads(path, stalled);
        captureAfterWake_ = false;
        {
            std::error_code ec;
            if (std::filesystem::exists(path, ec)) {
                std::lock_guard<std::mutex> lk(pathMutex_);
                outcomePath_ = path;
            }
        }
    }
}

namespace {

// A debugger at a breakpoint stops every thread it likes; a break is not a wedge. (excuse() asks the same of the frame loop;
// the workers have no modal loops or pauses to excuse, so this is the whole of their Standing rule.)
bool debuggerAttachedNow() {
#if defined(_WIN32)
    return ::IsDebuggerPresent() != 0;
#elif defined(__linux__)
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("TracerPid:", 0) == 0) { return std::atoi(line.c_str() + 10) != 0; }
    }
    return false;
#else
    return false;
#endif
}

// The files this process has been allowed to write (the cap counts them; a test resets it), and the sequence number in their
// names (never reset: two watchdogs in one process write into one directory, and a number used twice is a report overwritten).
std::atomic<unsigned> g_wedgeFilesWritten{0};
std::atomic<unsigned> g_wedgeSeq{0};

// THE OUTCOME OF A THREAD'S OR A CALL'S REPORT (review of fix/freezes, finding 1). Every freeze report is written `outcome: pending`; the frame loop's watchdog closes its own file
// when the stall ends (HangWatchdog::threadMain). The reports of the thread monitor (`hang-<pid>-w<N>`: a worker that stopped beating, a call into a plugin past its budget) were never
// closed, so the sweep held them for the whole session and the next start sent them as `not-recovered`, which is false for a call that returned. This book remembers which file belongs
// to which thread or call; the monitor's poll returns the recovery (`recovered`, `callsReturned`) and the file gets its `--- outcome ---` section. Process-wide because two watchdogs in
// one process share the monitor and the directory. Leaked on purpose (core/leak_on_purpose.hpp): a poll can run while the process ends.
struct OutcomeBook {
    std::mutex mu;
    std::vector<std::pair<std::string, std::string>> open;  // key, file path
};
OutcomeBook& outcomeBook() {
    static OutcomeBook* const b = cascade::core::leakOnPurpose(new OutcomeBook());
    return *b;
}
std::string wedgeKey(const beats::Finding& f) {
    return f.stage != 0 ? "call:" + std::to_string(f.callToken) : f.name + ":" + std::to_string(f.tid);
}
void rememberOutcome(const beats::Finding& f, const std::string& path) {
    OutcomeBook& b = outcomeBook();
    std::lock_guard<std::mutex> lk(b.mu);
    b.open.emplace_back(wedgeKey(f), path);
}
void closeOutcome(const beats::Finding& f) {
    std::string path;
    {
        OutcomeBook& b = outcomeBook();
        std::lock_guard<std::mutex> lk(b.mu);
        const std::string key = wedgeKey(f);
        for (auto it = b.open.begin(); it != b.open.end(); ++it) {
            if (it->first == key) { path = it->second; b.open.erase(it); break; }
        }
    }
    if (path.empty()) { return; }
    // A REPORT THAT IS NOT THERE any more (the sweep sent and deleted it, or the folder was cleared) is not made again by its outcome: appending would create a file holding only this section.
    std::error_code existsEc;
    if (!std::filesystem::exists(path, existsEc)) { return; }
    std::ofstream o(path, std::ios::binary | std::ios::app);
    if (o) { o << "--- outcome ---\nrecovered-after-ms: " << static_cast<long long>(f.stalledMs) << "\n"; }
}

// The header lines every freeze report carries about WHICH thread stopped (the GUI's, or a worker named by the registry),
// and whether the radio was keyed at the time. Always written, so the field inventory (hangReportFieldNames) holds for
// both kinds of report.
void writeWorkerHeaderLines(std::ofstream& out, const beats::Finding* wedge, unsigned long stalledTid, const char* watchdogWord, stall::PassPhase phaseAtRead) {
    out << "thread: " << (wedge != nullptr ? wedge->name : std::string("gui")) << "\n";
    out << "thread-phase: " << ((wedge != nullptr && !wedge->phase.empty()) ? wedge->phase : std::string("none")) << "\n";
    out << "thread-wait: " << ((wedge != nullptr && !wedge->wait.empty()) ? wedge->wait : std::string("none")) << "\n";
    const int keyed = beats::Registry::keyedNow();
    out << "transmitting: " << (keyed == 1 ? "yes" : (keyed == 0 ? "no" : "unknown")) << "\n";

    // WHICH WATCHDOG FILED THIS, and what the stalled thread is (freeze diagnosis section 7): closed words only. `watchdog` is the role the watchdog was given
    // (window, control, shutdown) or `worker` / `plugin-call` for the thread registry's own reports; `thread-role` is the stalled thread's, from the table every
    // thread registers itself in (core/stall_context.hpp), `other` for one that never did.
    out << "watchdog: " << (wedge != nullptr ? (wedge->stage != 0 ? "plugin-call" : "worker") : watchdogWord) << "\n";
    const stall::Role stalledRole = stall::roleOfThread(stalledTid);
    out << "thread-role: " << stall::roleWord(stalledRole) << "\n";
    // THE CONTROL PASS'S PHASE, only for a report about the control thread (the window's reports carry the frame scope instead).
    const bool control = wedge == nullptr && std::strcmp(watchdogWord, "control") == 0;
    out << "pass-phase: " << (control ? stall::passPhaseWord(phaseAtRead) : "none") << "\n";
    // THE OUTCOME starts as `pending`; the watchdog appends an `--- outcome ---` section to this file if the stall ends (HangWatchdog::threadMain).
    out << "outcome: pending\n";

    // WHICH PLUGIN, AND THROUGH WHICH ENTRY POINT. For a call report (plugin containment P1, docs 6.28) the call itself: the PUBLIC id (an official plugin's
    // catalogue id, a hash for any other) and the entry's word. For every other report (freeze diagnosis section 7) the same fields, when the stalled thread is INSIDE a
    // declared plugin call at the moment (`in-call`: dvb-receiver 0.4.0's create() waiting for cmd.exe) or is waiting for a tagged lock whose holder is (`lock-holder`).
    std::string blamed = "none", entry = "none", version = "none", how = "none";
    {
        const fault::Slot* slot = nullptr;
        const char* what = nullptr;
        if (wedge != nullptr && wedge->stage != 0) {
            if (!wedge->subject.empty()) { blamed = wedge->subject; }
            if (!wedge->phase.empty()) { entry = wedge->phase; }
            slot = static_cast<const fault::Slot*>(wedge->owner);
            how = "in-call";
        } else {
            const void* owner = nullptr;
            if (stalledTid != 0 && beats::callOfThread(stalledTid, &owner, &what) && owner != nullptr) {
                slot = static_cast<const fault::Slot*>(owner);
                how = "in-call";
            }
        }
        // WAITING FOR A TAGGED LOCK, and who holds it.
        stall::LockReading lock;
        const bool waiting = stall::lockWaitedBy(stalledTid, lock);
        if (waiting && slot == nullptr && lock.holderTid != 0) {
            const void* owner = nullptr;
            if (beats::callOfThread(lock.holderTid, &owner, &what) && owner != nullptr) {
                slot = static_cast<const fault::Slot*>(owner);
                how = "lock-holder";
            }
        }
        if (slot != nullptr) {
            if (wedge == nullptr || wedge->stage == 0) {
                const char* id = fault::publicIdOf(slot);
                if (id != nullptr && *id != '\0') { blamed = id; }
                if (what != nullptr && *what != '\0') { entry = what; }
            }
            const char* v = fault::versionOf(slot);
            if (v != nullptr && *v != '\0') { version = v; }
        }
        out << "waiting-lock: " << (waiting && lock.name != nullptr ? lock.name : "none") << "\n";
        out << "lock-holder-role: " << (waiting ? stall::roleWord(stall::roleOfThread(lock.holderTid)) : "none") << "\n";
        out << "lock-site: " << (waiting && lock.site != nullptr ? lock.site : "none") << "\n";
        out << "lock-held-ms: " << (waiting ? lock.heldMs : 0) << "\n";
    }
    out << "blamed-plugin: " << blamed << "\n";
    out << "blamed-plugin-entry: " << entry << "\n";
    out << "blamed-plugin-version: " << version << "\n";
    out << "blamed-plugin-how: " << how << "\n";
}

// What every registered worker was doing when the report was taken: one line each. The stalled one is not the only
// interesting thread - a worker that is also late, or one parked in a wait, changes what the pair means.
void writeBeatsSection(std::ofstream& out) {
    out << "--- beats ---\n";
    out << beats::Registry::instance().snapshotText();
}

std::string stalledLabel(const beats::Finding* wedge) {
    return wedge != nullptr ? " (" + wedge->name + ", stalled)" : std::string(" (gui, stalled)");
}

// The signature's tag for a worker wedge: 'WEDG' mixed with the thread's name, so two workers that stop in the same kernel
// stub do not group together just because their top frames match. (freezeSignature keys on the first frame of OUR code on
// the stalled thread; this is for the case where there is none.)
unsigned long wedgeTag(const beats::Finding& f) {
    std::uint32_t h = 2166136261u;
    for (const char c : f.name) { h = (h ^ static_cast<unsigned char>(c)) * 16777619u; }
    // A call into a plugin is told apart by WHICH plugin and WHICH entry point: two plugins whose calls stop in the same kernel stub are
    // two faults, not one.
    if (f.stage != 0) {
        for (const char c : f.subject) { h = (h ^ static_cast<unsigned char>(c)) * 16777619u; }
        for (const char c : f.phase) { h = (h ^ static_cast<unsigned char>(c)) * 16777619u; }
    }
    return static_cast<unsigned long>(0x57454447u ^ h);
}

}  // namespace

void HangWatchdog::pollThreadBeats(double pollIntervalMs) {
    beats::Registry& reg = beats::Registry::instance();
    // THE MACHINE STOPPED (or the process did): every registration looks late and none is. Re-arm, say nothing.
    if (pollIntervalMs > static_cast<double>(kPollMs) + static_cast<double>(beatsOvershootMs_.load(std::memory_order_relaxed))) {
        reg.rearm();
        return;
    }
    const int mode = suppression_.load(std::memory_order_relaxed);
    if (mode == static_cast<int>(SuppressionForTest::AlwaysSuppress) ||
        (mode == static_cast<int>(SuppressionForTest::Normal) && debuggerAttachedNow())) {
        reg.rearm();
        return;
    }
    // Asked to stop: this thread is being joined and the process is ending; a report now would be about the teardown.
    if (stop_.load(std::memory_order_acquire)) { return; }
    const beats::PollResult r = reg.poll();
    for (const beats::Finding& f : r.recovered) {
        DiagLog::instance().writef("warn", "thread %s recovered after %lld ms (budget %u ms)", f.name.c_str(),
                                   static_cast<long long>(f.stalledMs), f.budgetMs);
        closeOutcome(f);
    }
    for (const beats::Finding& f : r.callsReturned) { closeOutcome(f); }
    // A THREAD THAT ENDED with its report open (a one-shot worker finishing): the stall is over, so the report is closed as recovered-after-ms, the format's own word (no new word).
    for (const beats::Finding& f : r.ended) {
        DiagLog::instance().writef("warn", "thread %s ended after a stall of %lld ms (budget %u ms)", f.name.c_str(), static_cast<long long>(f.stalledMs), f.budgetMs);
        closeOutcome(f);
    }
    for (const beats::Finding& f : r.wedged) { reportThreadWedge(f); }
    // A CALL INTO A PLUGIN that overran its budget (stage 1) or never returned (stage 2): counted per plugin and entry by the
    // containment (core/plugin_fault.hpp: a wedge quarantines the plugin), then reported like any worker wedge - the calling thread's
    // stack first, `plugin:` and `plugin-entry:` in the header. Each stage of each call arrives here once (the monitor's claim).
    for (const beats::Finding& f : r.calls) {
        fault::noteMonitorFinding(f.owner, f.stage, f.phase.c_str());
        if (f.stage == 2) {
            // The call that never came back: the report for this call was filed when it overran its budget (the same stack, the same
            // plugin and entry), so this stage is a log line and a quarantine, not a second file.
            DiagLog::instance().writef("warn", "plugin %s did not return from %s within %lld ms (limit %u ms)", f.subject.c_str(),
                                       f.phase.c_str(), static_cast<long long>(f.stalledMs), f.budgetMs);
            continue;
        }
        reportThreadWedge(f);
    }
}

void HangWatchdog::setBeatsOvershootMsForTest(unsigned ms) { beatsOvershootMs_.store(ms, std::memory_order_relaxed); }

void HangWatchdog::resetWedgeFileCountForTest() { g_wedgeFilesWritten.store(0, std::memory_order_relaxed); }

void HangWatchdog::reportThreadWedge(const beats::Finding& f) {
    // NOT COUNTED HERE. The wedge is a fault the program met and carried on from (Recovered::ThreadWedge), and it is counted
    // whether or not a file may be written - but by the engine's pass, which reads Registry::wedgesFound() with the other
    // recovery counters (health::RecoveryReadings), so this thread takes no ledger lock a wedged thread might hold.
    if (f.stage != 0) {
        DiagLog::instance().writef("warn", "plugin %s has been inside %s for %lld ms (budget %u ms)", f.subject.c_str(),
                                   f.phase.c_str(), static_cast<long long>(f.stalledMs), f.budgetMs);
    } else {
        DiagLog::instance().writef("warn", "thread %s did not beat for %lld ms (budget %u ms) - phase %s%s%s", f.name.c_str(),
                                   static_cast<long long>(f.stalledMs), f.budgetMs,
                                   f.phase.empty() ? "none" : f.phase.c_str(), f.wait.empty() ? "" : ", waiting in ",
                                   f.wait.c_str());
    }
    const std::string dir = reportDir();
    if (dir.empty()) { return; }
    // A stuck machine wedges everything at once; the files are capped, the log lines and the count are not.
    if (g_wedgeFilesWritten.fetch_add(1, std::memory_order_relaxed) >= kMaxWedgeReports) { return; }
    const unsigned seq = g_wedgeSeq.fetch_add(1, std::memory_order_relaxed) + 1u;

    char name[128];
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    // `hang-<pid>-w<N>`: in the freeze-report family (the uploader and the history scan by the `hang-` prefix) and OUT of
    // the sentinel's `hang-<pid>-<digits>` match, which means "the frame loop's watchdog filed this" (sentinel.cpp
    // hangNamePid). N is the PROCESS's count, because two watchdogs in one process write into one directory.
    std::snprintf(name, sizeof(name), "/hang-%lu-w%u.txt", pid, seq);
    // (tests only: a capture that is slow because the disk is - setWedgeCaptureDelayForTest)
    if (const unsigned delay = wedgeCaptureDelayMs_.load(std::memory_order_relaxed); delay != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    }
    const std::string path = dir + name;
    captureAllThreads(path, static_cast<double>(f.stalledMs), &f);
    // Remembered so the recovery can close it. (Stage 2 of a call has no file of its own: it is a log line and a quarantine.)
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) { rememberOutcome(f, path); }
}

void HangWatchdog::captureAllThreads(const std::string& path, double stalledMs, const beats::Finding* wedge) {
#if defined(_WIN32)
    const DWORD self = ::GetCurrentThreadId();
    const DWORD gui = (wedge != nullptr) ? static_cast<DWORD>(wedge->tid) : guiThreadId_.load(std::memory_order_relaxed);

    // Enumerate FIRST, with nothing suspended.
    std::vector<DWORD> tids;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        const DWORD pid = ::GetCurrentProcessId();
        if (::Thread32First(snap, &te) != 0) {
            do {
                if (te.th32OwnerProcessID == pid) { tids.push_back(te.th32ThreadID); }
            } while (::Thread32Next(snap, &te) != 0);
        }
        ::CloseHandle(snap);
    }
    // The stalled thread first: nobody should have to guess which of five
    // stacks is the one that stopped.
    for (std::size_t i = 0; i < tids.size(); ++i) {
        if (tids[i] == gui) {
            std::swap(tids[0], tids[i]);
            break;
        }
    }

    // PHASE 1 - REGISTERS ONLY, AND NOTHING ELSE WHILE A THREAD IS SUSPENDED.
    //
    // The obvious implementation unwinds each thread while it is suspended, and
    // it can wedge the whole process. RtlLookupFunctionEntry - which every
    // frame of an x64 unwind needs - reads the loader's inverted function table
    // under an SRW lock that LoadLibrary holds EXCLUSIVELY while it inserts a
    // module. This application calls LoadLibrary from the GUI thread (a plugin
    // rescan) and from a worker (the Soapy enumerate), so a capture that lands
    // while one of them is inside the loader would block here forever with that
    // thread still suspended: the diagnostic becomes the fault, and a permanent
    // one. The earlier comment here warned only about allocation and missed the
    // lock the walk itself takes.
    //
    // So the suspend window contains OpenThread, SuspendThread,
    // GetThreadContext, ResumeThread, CloseHandle and nothing else but, for the
    // STALLED thread, a few atomic loads, one VirtualQuery and a copy of its
    // stack's bytes into memory allocated beforehand - no user-mode lock, no
    // allocation - and the unwinding happens in phase 2 with every thread
    // running again. The price, for every OTHER thread, is that one which is
    // genuinely running can move under the walk and produce a garbled tail;
    // the frames are guarded by __except for exactly that. The stalled thread
    // is unwound from its copy, so what it does after it is let go cannot reach
    // its stack in the report (it once did: B560FFA20BB40B16, see StackWindow
    // above). Frame 0 (Rip), which is what the signature falls back to when no
    // frame of ours is on the stalled stack (the signature proper comes from
    // phase 1b's walk), is captured exactly.
    std::vector<ThreadStack> stacks;
    std::vector<CONTEXT> contexts;
    stacks.reserve(tids.size());
    contexts.reserve(tids.size());  // ALLOCATED BEFORE the first suspend
    // WHAT IS READ ABOUT THE STALLED THREAD WHILE IT IS HELD, beside its registers, so that the report's words and its stack are of one instant: the control pass's step,
    // the window's frame scope, and whether it had beaten again since the check that saw it stalled. All plain atomic loads. Each is read once here first, before anything
    // is suspended, so that no first use (a function's static) can happen while a thread is held.
    stall::PassPhase phaseAtRead = stall::passPhase();
    FrameScope scopeAtRead = currentFrameScope();
    bool beatAgainBeforeRead = false;
#if defined(_M_X64)
    // The stalled thread's stack, copied while it is held (see StackWindow above). ALLOCATED BEFORE the first suspend, like everything else the window touches.
    std::vector<unsigned char> stackStore(kStallStackCopyBytes + kStallStackSlackBytes + 16u, 0u);
    StackWindow stackCopy;
    bool haveStackCopy = false;
#endif
    if (captureHookForTest_) { captureHookForTest_(CaptureStageForTest::BeforeRegisters); }
    for (const DWORD tid : tids) {
        ThreadStack ts;
        ts.tid = tid;
        if (tid == self) {
            // Never suspend the thread doing the suspending. Nothing is
            // suspended at this point, so the full walk is safe here.
            ts.count = static_cast<int>(::RtlCaptureStackBackTrace(
                0, static_cast<ULONG>(kMaxHangFrames),
                reinterpret_cast<PVOID*>(ts.frames), nullptr));
            stacks.push_back(ts);
            contexts.push_back(CONTEXT{});  // already walked; nothing to unwind
            continue;
        }
        HANDLE h = ::OpenThread(
            THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (h == nullptr) { continue; }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_FULL;
        bool haveCtx = false;
        if (::SuspendThread(h) != static_cast<DWORD>(-1)) {
            haveCtx = ::GetThreadContext(h, &ctx) != 0;
            if (tid == gui) {
                // THE STALLED THREAD, WHILE IT IS HELD: atomic loads, one system call and a copy of bytes - no lock, no allocation.
                phaseAtRead = stall::passPhase();
                scopeAtRead = currentFrameScope();
                beatAgainBeforeRead = lastBeatMs_.load(std::memory_order_relaxed) != captureBeatMs_;
#if defined(_M_X64)
                if (haveCtx) {
                    const std::size_t bytes = (std::min)(committedStackBytesAbove(ctx.Rsp), kStallStackCopyBytes);
                    // The copy starts at the same offset into 16 bytes as the stack did: the unwinder reloads saved XMM registers from it.
                    unsigned char* at = stackStore.data();
                    at += (static_cast<std::size_t>(ctx.Rsp) - reinterpret_cast<std::uintptr_t>(at)) & 15u;
                    if (bytes > 0 && copyStackBytes(at, reinterpret_cast<const void*>(ctx.Rsp), bytes)) {
                        stackCopy.lo = ctx.Rsp;
                        stackCopy.hi = ctx.Rsp + bytes;
                        stackCopy.copy = reinterpret_cast<DWORD64>(at);
                        haveStackCopy = true;
                    }
                }
#endif
            }
            ::ResumeThread(h);
        }
        ::CloseHandle(h);
        if (haveCtx) {
#if defined(_M_X64)
            // Frame 0 now, from the register: the identifying half must not
            // depend on the walk succeeding.
            ts.frames[0] = static_cast<std::uintptr_t>(ctx.Rip);
            ts.count = (ctx.Rip != 0) ? 1 : 0;
#else
            ts.frames[0] = static_cast<std::uintptr_t>(ctx.Eip);
            ts.count = 1;
#endif
        }
        stacks.push_back(ts);
        contexts.push_back(ctx);
    }
    if (captureHookForTest_) { captureHookForTest_(CaptureStageForTest::AfterRegisters); }
#if defined(_M_X64)
    // The stalled thread is stacks[0] when it was found at all; its walk, in phase 1b or in phase 2, is over the copy.
    const StackWindow* const stalledWindow = (haveStackCopy && !stacks.empty() && stacks[0].tid == gui) ? &stackCopy : nullptr;
#endif

    // PHASE 1b - THE STALLED THREAD'S WALK, AND WHY IT COMES BEFORE THE HEADER.
    //
    // The `kind` line is the first line of the file and decides how the report
    // groups, so it has to be right before anything is written - and telling a
    // display stall from a real hang needs the frames UNDER the top one, not
    // just frame 0 (which is ntdll.dll for every wait there is). The signature
    // needs them for the same reason: it is built from the first frame of OUR
    // code on the stalled thread, and that is never frame 0 of a thread that is
    // waiting. So exactly one walk is moved ahead of the header: the stalled
    // thread's.
    //
    // WHAT THAT COSTS, plainly. The header is written first because phase 2's
    // unwinder can in principle block on the loader lock, and a report that
    // stops half way still names the fault. Walking one thread first means a
    // wedge THERE costs the whole report. It is bounded and it is the least bad
    // of the three options: the thread walked here is by definition not moving,
    // it is the one walk whose result the report cannot be written without, and
    // the alternative - filing every AMD display stall as a hang in this
    // application, or every freeze under one signature - is the defect being
    // fixed. Every other thread is still walked after the header, exactly as
    // before.
    //
    // ONLY WHEN IT MIGHT MATTER: a stalled thread whose frame 0 is already in
    // this program's own image is keyed by that frame as it always was, and
    // cannot be waiting on presentation (the rule needs a wait at the top), so
    // the ordinary path is untouched for it and the header goes out first as it
    // always did. Any other frame 0 - a kernel wait, a vendor driver, an address
    // no module claims - is walked here.
    bool displayStall = false;
    bool displayWake = false;       // the display-wake rule (isDisplayWakeStall) made it a display stall
    char wakeModule[64] = {};
    bool guiWalked = false;
#if defined(_WIN32) && defined(_M_X64)
    if (!stacks.empty() && stacks[0].tid == gui && stacks[0].tid != self &&
        stacks[0].count > 0 && !inMainImage(stacks[0].frames[0])) {
        CONTEXT ctx = contexts[0];
        const int n = walkThreadContext(&ctx, stacks[0].frames, kMaxHangFrames, stalledWindow);
        if (n > 0) {
            stacks[0].count = n;
            guiWalked = true;
            DiagModule mods[HangWatchdog::kDisplayStallScanFrames];
            const char* names[HangWatchdog::kDisplayStallScanFrames] = {};
            const int scan =
                (n < HangWatchdog::kDisplayStallScanFrames) ? n
                                                            : HangWatchdog::kDisplayStallScanFrames;
            for (int i = 0; i < scan; ++i) {
                std::uintptr_t off = 0;
                // The same naming the report's frame lines use, so the kind the
                // header states and the frames under it can never disagree.
                names[i] = describeModuleContaining(stacks[0].frames[i], mods[i], off)
                               ? mods[i].name
                               : nullptr;
            }
            displayStall = (wedge == nullptr) && HangWatchdog::isDisplayPresentationStall(names, scan);
            if (!displayStall && wedge == nullptr && !captureAfterWake_ &&
                HangWatchdog::isDisplayWakeStall(names, n, displayEdgeAgeMs(), static_cast<long long>(stalledMs), presentedSinceEdge_.load(std::memory_order_relaxed))) {
                displayStall = true;
                displayWake = true;
                std::snprintf(wakeModule, sizeof(wakeModule), "%s", names[0] != nullptr ? names[0] : "?");
            }
        } else {
            // The walk yielded nothing: frame 0 is still the register the
            // signature falls back to, so put it back rather than leaving an
            // empty stack behind.
            stacks[0].frames[0] = static_cast<std::uintptr_t>(contexts[0].Rip);
            stacks[0].count = 1;
        }
    }
#endif
    if (wedge == nullptr && forceDisplayStall_.load(std::memory_order_relaxed)) { displayStall = true; }  // test hook
    if (wedge == nullptr && !captureAfterWake_ && !displayStall && forceDisplayWake_.load(std::memory_order_relaxed)) {   // test hook: the wake's own wiring
        displayStall = true;
        displayWake = true;
        std::snprintf(wakeModule, sizeof(wakeModule), "%s", "win32u.dll");
    }

    // 0x48414E47 is 'HANG' - a hang and a crash at the same address are
    // different bugs and must not group together. 0x5354414C is 'STAL', and it
    // is a THIRD group for the same reason: a stall in the display driver and a
    // deadlock in this application can present the same frame, and letting them
    // share a signature would bury a real bug under a pile of monitors being
    // switched off.
    //
    // THE FRAME THE SIGNATURE IS BUILT FROM IS THE FIRST FRAME OF OURS (0.99.62),
    // not frame 0. It used to be frame 0, and a stalled GUI thread is parked in
    // the same few kernel stubs whatever it is waiting for, so every freeze of
    // one machine hashed to one value and the uploader's 24-hour de-duplication
    // dropped the second of two different freezes. See freezeSignature().
    const unsigned long sigTag =
        (wedge != nullptr) ? wedgeTag(*wedge) : (displayStall ? 0x5354414Cul : 0x48414E47ul);
    const std::string sig = stacks.empty() ? freezeSignature(sigTag, nullptr, 0)
                                           : freezeSignature(sigTag, stacks[0].frames, stacks[0].count);

    // THE KIND IS KNOWN, so a display stall is COUNTED NOW, on this thread,
    // before anything below can fail or wedge: the report is only ever kept on
    // the machine, and the number is the one thing about it that is reported
    // (HangWatchdog::recordFreezeKind). Nothing is suspended at this point.
    if (wedge == nullptr) { recordFreezeKind(displayStall); }
    if (displayWake) {
        // ONE LINE, AND COUNTED (displayWakesRecorded): written here, after every thread has been let go, for the reason the count above is.
        displayWakes_.fetch_add(1, std::memory_order_release);
        wakePending_.store(true, std::memory_order_release);   // (d): filed as a freeze after all if it is still stalled when the cap has passed
        diagLogf("watchdog: display wake - the window thread sat in the system's window code (%s) with none of FoxSDR's frames above it, "
                 "%lld ms after the display came back; recorded as a display stall, and filed as a freeze if it is still stalled after %u ms",
                 wakeModule, displayEdgeAgeMs(), wakeCapMs_.load(std::memory_order_relaxed));
    }

    // THE IDENTIFYING HALF GOES TO DISK FIRST, and is flushed, exactly as
    // crash_handler.cpp does on the fault path. Phase 1 above can no longer
    // wedge, but phase 2 still calls into the unwinder, and if that ever does
    // block, the file already on disk names the fault: kind, how long, the
    // threshold it broke, the grouping signature and the whole application
    // context. A report that exists and is short beats one that was never
    // opened. tests/test_diag_hang.cpp stops a capture here and reads it back.
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { return; }

    // THE HEADER. Inventoried in hangReportFieldNames() and documented in
    // PRIVACY.md; tests/test_diag_hang.cpp compares the two as SETS, both
    // ways, against a report written by a real stall. A line added here
    // without being added there fails that test.
    // TWO KINDS, and a sentence saying which. "stall" is a presentation stall
    // in the graphics stack - the application was waiting for a driver that was
    // waiting for a display - and it must not be counted, grouped or triaged
    // alongside a fault in this program. core/crash_upload.cpp keeps a stall on
    // the machine rather than sending it: the receiving end accepts crash and
    // hang, and the whole point of the classification is that this is not one
    // of ours to report.
    out << "kind: " << (displayStall ? "stall" : "hang") << "\n";
    out << "note: "
        << (displayStall
                ? (displayWake
                       ? "the window thread sat in the system's own window code after the display came back - nothing of this application's is above the wait. "
                         "It is kept on the machine unless it outlasts the display-wake cap, when it is filed as a freeze."
                       : "presentation stalled in the display driver - the frames under the wait "
                         "are the graphics stack, not this application. A monitor switched off, a "
                         "resolution change, a GPU reset or a remote session will do this.")
                : (wedge != nullptr
                       ? (wedge->stage != 0
                              ? "a call into a plugin did not return within its budget - the plugin and the entry point are named "
                                "below, and the first stack is the thread that is inside the call"
                              : "a worker thread did not beat within its budget - the thread named below is the first stack, "
                                "and the frames under it are where it stopped")
                       : (captureAfterWake_
                              ? "the gui thread did not complete a frame within the threshold - it began at a display wake (the display had just come back) "
                                "and had still not come back when the display-wake cap passed, so it is filed as a freeze"
                              : (role() == Role::Control ? "the engine's control thread did not complete a pass within the threshold"
                                                         : "the gui thread did not complete a frame within the threshold"))))
        << "\n";
    out << "stalled-ms: " << static_cast<long long>(stalledMs) << "\n";
    // The threshold IN FORCE, which is what tells a reader whether this stall
    // was measured against the frame loop's 5 s or the teardown's own budget.
    out << "threshold-ms: " << ((wedge != nullptr) ? wedge->budgetMs : thresholdMs_.load(std::memory_order_relaxed)) << "\n";
    out << "signature: " << sig << "\n";
    out << "threads: " << stacks.size() << "\n";
    // WHICH PART OF THE FRAME HELD THE WINDOW, in one fixed word from the frame
    // timer's closed list (core/frame_timing.hpp): the GUI thread publishes the
    // scope it is in, and it is stalled, so what this thread reads now is where
    // it stopped. A freeze then says "rail" or "plugins-reload" before anyone has
    // found a symbol map. `other` in a process with no frame loop.
    // ONLY WHEN THE STALLED THREAD IS THE WINDOW'S (freeze diagnosis section 7): currentFrameScope() is one process-wide atomic the WINDOW's frame loop writes, so for the
    // control thread's report it said where the window was, not where the pass was. `other` for a worker's report and for the control watchdog.
    // AS IT WAS WHEN THE THREAD'S REGISTERS WERE READ (scopeAtRead): a thread that went on while the report was being written must not be described by where it got to.
    out << "frame-scope: " << frameScopeName((wedge != nullptr || role() == Role::Control) ? FrameScope::Other : scopeAtRead) << "\n";
    // AND WHICH STEP OF A PLUGIN RELOAD, when one is under way (0.99.84), from
    // the publishing PhaseClock the reload keeps (core/phase_clock.hpp,
    // core/plugin_reload_phases.hpp). Field report 7591C65EFB69DD94: a reload
    // stalled past the cap, its per-step log line is only written when the
    // reload ENDS, and the stalled stack ended in system modules under a
    // Detours hook - so the scope said `plugins-reload` and nothing could say
    // which of its six waits it was. Always written, `none` outside a reload,
    // for the reason `note` and `frame-scope` are: the field inventory is
    // compared as a set, both ways.
    {
        const char* phase = publishedPhaseName();
        out << "reload-phase: " << (phase != nullptr ? phase : "none") << "\n";
    }
    // WHICH THREAD STOPPED, and whether the radio was keyed (6.27).
    writeWorkerHeaderLines(out, wedge, static_cast<unsigned long>(gui), roleWord(role()), phaseAtRead);
    out << "--- context ---\n";
    out << diagContextBlock();
    // THE WINDOW'S LAST-KNOWN STATE, beside the rest of the context: visible or
    // hidden, minimised, focused, and how long ago the frame loop last said so.
    // "In present for minutes" is the window system not scheduling a window nobody
    // can see, or a driver that stalled, and this line is what tells them apart.
    // Read from atomics the GUI thread published - nothing here calls GLFW - and
    // RECORDED ONLY: no decision in this file reads it (see publishWindowState).
    {
        char stateLine[192];
        const std::size_t n = renderWindowStateLine(stateLine, sizeof(stateLine));
        out.write(stateLine, static_cast<std::streamsize>(n));
    }

    // THE MODULE TABLE, and it was missing - which made every freeze report
    // this product writes permanently unreadable.
    //
    // A stack is module+offset, and an offset is unreadable hex forever unless
    // the PDB from THAT EXACT LINK can be found again. The build id is the only
    // key that finds it. crash_handler.cpp has written this block since phase
    // one and PRIVACY.md has described freeze reports as carrying it, but the
    // writer here never did: every stack below named a module and nothing said
    // which build of it. Since every fault this product has actually shipped
    // was a hang rather than a crash, that was the whole feature missing from
    // the half that matters most.
    //
    // Written BEFORE the unwind for the same reason the header is: a report
    // that stops here is still a report, and one that names the build is worth
    // more than one that does not. The line format is byte-identical to
    // crash_handler.cpp's so ONE parser reads both - two spellings of one table
    // is how a reader silently stops resolving one of the two kinds.
    out << "--- modules ---\n";
    {
        const int mods = moduleCount();
        for (int i = 0; i < mods; ++i) {
            DiagModule m;
            if (!moduleAt(i, m)) { continue; }
            char line[256];
            std::snprintf(line, sizeof(line), "  %s base=0x%016llX size=0x%llX pdb=%s build=%s\n",
                          m.name, static_cast<unsigned long long>(m.base),
                          static_cast<unsigned long long>(m.size),
                          m.pdb[0] != '\0' ? m.pdb : "(none)",
                          m.buildId[0] != '\0' ? m.buildId : "(none)");
            out << line;
        }
    }
    // The same process block crash_handler.cpp writes after its stack, minus
    // the fault-thread line a freeze has no meaning for: how long the session
    // had run when it stopped. Before the walk, like everything else that is
    // known before the walk.
    out << "--- process ---\n";
    out << "uptime-sec: " << processUptimeSec() << "\n";
    // EVERY REGISTERED WORKER, one line each: the stalled one is rarely the whole story.
    // THE TRAIL BEFORE THE BEATS: the uploader reads `trail:` only inside the process block, and `--- beats ---` is a heading it ignores, so the line
    // written after it was never uploaded (always empty in the field). tests/test_diag_hang.cpp parses a written report and checks it.
    writeTrailLine(out);
    writeBeatsSection(out);
    out.flush();

    {
        // Recorded before the walk for the same reason the header is written
        // before it: a report that stops here is still a report, and the
        // application must be able to find it.
        std::lock_guard<std::mutex> lk(pathMutex_);
        lastPath_ = path;
    }
    reports_.fetch_add(1, std::memory_order_release);

    if (captureAbort_.load(std::memory_order_relaxed) ==
        static_cast<int>(CaptureAbortForTest::AfterHeader)) {
        out.flush();
        out.close();
        return;
    }

    // PHASE 2 - the unwind, with every thread running again.
    for (std::size_t i = 0; i < stacks.size(); ++i) {
        ThreadStack& ts = stacks[i];
#if defined(_WIN32) && defined(_M_X64)
        // ...except the stalled thread, if phase 1b already walked it for the
        // classification. Walking it twice would unwind an already-unwound
        // context and produce one frame.
        if (ts.tid != self && ts.count > 0 && !(i == 0 && guiWalked)) {
            CONTEXT ctx = contexts[i];
            ts.count = walkThreadContext(&ctx, ts.frames, kMaxHangFrames, i == 0 ? stalledWindow : nullptr);
            // A walk that yielded nothing still has the register frame, which
            // is the one the report's `module`/`offset` name.
            if (ts.count == 0) {
                ts.frames[0] = static_cast<std::uintptr_t>(contexts[i].Rip);
                ts.count = 1;
            }
        }
#endif
        out << "--- thread " << ts.tid;
        if (ts.tid == gui) {
            out << stalledLabel(wedge);
        } else if (ts.tid == self) {
            out << " (watchdog)";
        }
        out << " ---\n";
        for (int i2 = 0; i2 < ts.count; ++i2) { out << frameLine(ts.frames[i2]); }
        // Flushed per thread: a wedge in the NEXT thread's walk still leaves
        // every stack captured before it.
        out.flush();
    }

    // WHETHER THE STALL WAS ALREADY OVER, said in the log this report carries: a thread that had beaten again before its registers were read was not stuck any more, and
    // the stack above is of the work after the stall (the step that took the time is then named by the pass's own `took` line, engine/engine.cpp). And how long this
    // check itself had waited: a watchdog that lost as much time as the thread it accuses was held up by the same thing. Written without waiting for the log file's
    // lock (a thread stalled inside a log write holds it).
    if (wedge == nullptr) {
        char note[DiagLog::kLineBytes];
        std::snprintf(note, sizeof(note),
                      "watchdog: freeze seen after %lld ms without a beat (this check itself waited %lld ms); the thread beat again before its registers were read: %s",
                      static_cast<long long>(stalledMs), static_cast<long long>(captureCheckWaitMs_), beatAgainBeforeRead ? "yes" : "no");
        DiagLog::instance().writeWithoutWaitingForFile("warn", note);
    }

    const std::vector<std::string> ring = DiagLog::instance().ringSnapshotFor(DiagLog::ReportFamily::Diagnostics);
    out << "--- log (last " << ring.size() << " of " << DiagLog::instance().linesWritten()
        << " lines) ---\n";
    for (const std::string& line : ring) { out << line << "\n"; }
    out.flush();
    out.close();
#elif defined(__linux__)
    // LINUX. No suspend/resume window to get wrong (see the header comment
    // above captureOneLinuxThread): each thread is asked, via a realtime
    // signal, to unwind itself and hand the result back, and it keeps running
    // the whole time it is not actually inside that handler. So there is no
    // Windows-shaped phase 1 (registers only, nothing suspended) / phase 2
    // (unwind, everything running again) split - every thread's stack is
    // final the moment captureOneLinuxThread returns.
    //
    // What IS kept from the Windows shape: the header, the signature and the
    // context reach disk before any thread is asked to unwind, because the
    // same worry applies here as there - libunwind is not on the
    // async-signal-safe list either (see the comment above
    // hangCaptureSignalHandler) - so a wedge in a later thread's capture must
    // still leave a report that names the fault.
    ensureHangCaptureSignalInstalled();
    const pid_t self = linuxGetTid();
    const pid_t gui = (wedge != nullptr) ? static_cast<pid_t>(wedge->tid)
                                         : static_cast<pid_t>(guiThreadId_.load(std::memory_order_relaxed));

    std::vector<pid_t> tids = listLinuxThreadIds();
    for (std::size_t i = 0; i < tids.size(); ++i) {
        if (tids[i] == gui) {
            std::swap(tids[0], tids[i]);
            break;
        }
    }

    // THE STALLED THREAD FIRST, same reason as Windows' phase 1b: the `kind`
    // line has to be decided before anything is written, and it needs frame 0
    // of the thread that actually stalled - and, as on Windows, the frames
    // under it, which is what tells a presentation stall (a Wayland swap
    // waiting on a compositor that is not showing the window, 0.97.0's report)
    // from a hang in this application. The same rule decides both platforms;
    // isDisplayModule knows the Linux graphics libraries.
    ThreadStack first = tids.empty() ? ThreadStack{} : captureOneLinuxThread(tids[0], self);
    bool displayStall = false;
    if (!tids.empty() && tids[0] == gui && gui != self && first.count > 0) {
        DiagModule mods[HangWatchdog::kDisplayStallScanFrames];
        const char* names[HangWatchdog::kDisplayStallScanFrames] = {};
        const int scan = (first.count < HangWatchdog::kDisplayStallScanFrames)
                             ? first.count
                             : HangWatchdog::kDisplayStallScanFrames;
        for (int i = 0; i < scan; ++i) {
            std::uintptr_t off = 0;
            names[i] = resolveAddress(first.frames[i], mods[i], off) ? mods[i].name : nullptr;
        }
        displayStall = (wedge == nullptr) && HangWatchdog::isDisplayPresentationStall(names, scan);
    }
    if (wedge == nullptr && forceDisplayStall_.load(std::memory_order_relaxed)) { displayStall = true; }  // test hook
    // 'STAL' / 'HANG', and the first frame of OURS rather than frame 0, for the
    // reasons given at the Windows signature above. The stack was walked in full
    // before this point on this platform (captureOneLinuxThread), so there is
    // no separate pre-header walk to add. NOT COMPILED OR RUN on the machine this
    // was written on (no Linux toolchain): freezeSignature() is the same shared
    // function the Windows path calls, and what Linux adds is that the main image
    // is module 0 of the dl_iterate_phdr snapshot - a non-PIE executable, whose
    // load bias is 0, reads as "no frame is ours" and keeps the old key.
    const unsigned long sigTag =
        (wedge != nullptr) ? wedgeTag(*wedge) : (displayStall ? 0x5354414Cul : 0x48414E47ul);
    const std::string sig = freezeSignature(sigTag, first.frames, first.count);

    // Counted here for the reason given at the Windows call: the kind is known,
    // the report stays on the machine, the number does not.
    if (wedge == nullptr) { recordFreezeKind(displayStall); }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { return; }

    out << "kind: " << (displayStall ? "stall" : "hang") << "\n";
    out << "note: "
        << (displayStall
                ? "presentation stalled in the display stack - the frames under the wait "
                  "are the window system and graphics libraries, not this application. A "
                  "window the compositor is not showing, a monitor switched off or a GPU "
                  "reset will do this."
                : (wedge != nullptr
                       ? (wedge->stage != 0
                              ? "a call into a plugin did not return within its budget - the plugin and the entry point are named "
                                "below, and the first stack is the thread that is inside the call"
                              : "a worker thread did not beat within its budget - the thread named below is the first stack, "
                                "and the frames under it are where it stopped")
                       : (role() == Role::Control ? "the engine's control thread did not complete a pass within the threshold"
                                                  : "the gui thread did not complete a frame within the threshold")))
        << "\n";
    out << "stalled-ms: " << static_cast<long long>(stalledMs) << "\n";
    out << "threshold-ms: " << ((wedge != nullptr) ? wedge->budgetMs : thresholdMs_.load(std::memory_order_relaxed)) << "\n";
    out << "signature: " << sig << "\n";
    out << "threads: " << tids.size() << "\n";
    // As in the Windows writer above: where the stalled frame was, and which
    // step of a plugin reload, when one is under way (0.99.84).
    // ONLY WHEN THE STALLED THREAD IS THE WINDOW'S (freeze diagnosis section 7): currentFrameScope() is one process-wide atomic the WINDOW's frame loop writes, so for the
    // control thread's report it said where the window was, not where the pass was. `other` for a worker's report and for the control watchdog.
    out << "frame-scope: " << frameScopeName((wedge != nullptr || role() == Role::Control) ? FrameScope::Other : currentFrameScope()) << "\n";
    {
        const char* phase = publishedPhaseName();
        out << "reload-phase: " << (phase != nullptr ? phase : "none") << "\n";
    }
    // WHICH THREAD STOPPED, and whether the radio was keyed (6.27). (Linux unwinds each thread on itself, so the phase read here is as it always was.)
    writeWorkerHeaderLines(out, wedge, static_cast<unsigned long>(gui), roleWord(role()), stall::passPhase());
    out << "--- context ---\n";
    out << diagContextBlock();
    // THE WINDOW'S LAST-KNOWN STATE, beside the rest of the context: visible or
    // hidden, minimised, focused, and how long ago the frame loop last said so.
    // "In present for minutes" is the window system not scheduling a window nobody
    // can see, or a driver that stalled, and this line is what tells them apart.
    // Read from atomics the GUI thread published - nothing here calls GLFW - and
    // RECORDED ONLY: no decision in this file reads it (see publishWindowState).
    {
        char stateLine[192];
        const std::size_t n = renderWindowStateLine(stateLine, sizeof(stateLine));
        out.write(stateLine, static_cast<std::streamsize>(n));
    }

    // Same layout as crash_handler_posix.cpp and the Windows writer above, so
    // one parser (crash_upload.cpp's parseReportText) reads all three.
    out << "--- modules ---\n";
    {
        const int mods = moduleCount();
        for (int i = 0; i < mods; ++i) {
            DiagModule m;
            if (!moduleAt(i, m)) { continue; }
            char line[256];
            std::snprintf(line, sizeof(line), "  %s base=0x%016llX size=0x%llX pdb=%s build=%s\n",
                          m.name, static_cast<unsigned long long>(m.base),
                          static_cast<unsigned long long>(m.size),
                          m.pdb[0] != '\0' ? m.pdb : "(none)",
                          m.buildId[0] != '\0' ? m.buildId : "(none)");
            out << line;
        }
    }
    out << "--- process ---\n";
    out << "uptime-sec: " << processUptimeSec() << "\n";
    // EVERY REGISTERED WORKER, one line each: the stalled one is rarely the whole story.
    // THE TRAIL BEFORE THE BEATS: the uploader reads `trail:` only inside the process block, and `--- beats ---` is a heading it ignores, so the line
    // written after it was never uploaded (always empty in the field). tests/test_diag_hang.cpp parses a written report and checks it.
    writeTrailLine(out);
    writeBeatsSection(out);
    out.flush();

    {
        std::lock_guard<std::mutex> lk(pathMutex_);
        lastPath_ = path;
    }
    reports_.fetch_add(1, std::memory_order_release);

    if (captureAbort_.load(std::memory_order_relaxed) ==
        static_cast<int>(CaptureAbortForTest::AfterHeader)) {
        out.flush();
        out.close();
        return;
    }

    for (std::size_t i = 0; i < tids.size(); ++i) {
        const ThreadStack ts = (i == 0) ? first : captureOneLinuxThread(tids[i], self);
        out << "--- thread " << ts.tid;
        if (static_cast<pid_t>(ts.tid) == gui) {
            out << stalledLabel(wedge);
        } else if (static_cast<pid_t>(ts.tid) == self) {
            out << " (watchdog)";
        }
        out << " ---\n";
        if (ts.count == 0) {
            out << "  (no frames: the thread did not answer the capture signal within "
                   "200 ms)\n";
        }
        for (int k = 0; k < ts.count; ++k) { out << frameLine(ts.frames[k]); }
        out.flush();
    }

    const std::vector<std::string> ring = DiagLog::instance().ringSnapshotFor(DiagLog::ReportFamily::Diagnostics);
    out << "--- log (last " << ring.size() << " of " << DiagLog::instance().linesWritten()
        << " lines) ---\n";
    for (const std::string& line : ring) { out << line << "\n"; }
    out.flush();
    out.close();
#else
    (void)path;
    (void)stalledMs;
#endif
}

}  // namespace cascade::core
