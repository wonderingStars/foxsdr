// breadcrumb.hpp - the small block the application keeps up to date so that a
// watcher OUTSIDE the process can say where it was when it ended (0.99.64; the
// design record is docs/DIAGNOSTICS.md, "The sentinel").
//
// WHY IT IS A BLOCK OF SHARED MEMORY AND NOT A FILE OR A LOG LINE. The ending
// this exists for is the one nothing inside the process can report: a fast-fail,
// a stack overflow, a window frozen so hard that the watchdog thread is stuck
// too, a death before the handlers are armed. Whatever the application knew at
// that moment has to already be somewhere the watcher can read it, and the only
// way to be there without writing a file sixty times a second is a page of
// memory both processes map. The watcher reads it AFTER the application has
// exited: the mapping outlives the process for as long as the watcher holds it.
//
// WHAT IT HOLDS, and the rule that keeps it small: ENUMERATED OR NUMERIC VALUES
// ONLY (with one exception since 0.99.119, on Windows and outside the Block: the
// FILE NAME of the module that asked the process to end - ExitCaller, below). A phase (a closed list, below), a few bits that say what else was going
// on, a frame count, four clock readings and (0.99.78, Linux) how the process ended -
// one small number, below. Never a string - so never a name,
// a path, a frequency, a radio or an address, and a reader cannot be made to
// print one by a corrupt page. Nothing here is personal and nothing can become
// so without changing the layout, which a test pins field by field.
//
// THE HOT PATH IS ALLOCATION-FREE AND LOCK-FREE. beat() is one steady-clock read
// and two relaxed stores into a page that already exists. The beat has ONE writer,
// the host's frame loop - the window application's GUI thread, or, in a headless
// service that has no window, the engine's control thread (HangWatchdog::
// setSentinelHeartbeat; docs/engine-stage4.md 6.31). A second thread that beat
// would not be a second frame loop: it would hide a wedged one. The few bits
// another thread could set, and the count itself, are changed with an atomic
// read-modify-write, so no update is ever lost.
//
// NO NAME, NO COLLISION. The block is an UNNAMED mapping handed to the watcher as
// an inherited handle (Windows) or file descriptor (Linux): there is no object name
// for another user or another session to collide with or open, and the watcher
// receives exactly this application's block and no other.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_BREADCRUMB_HPP
#define CASCADE_CORE_BREADCRUMB_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace cascade::core::breadcrumb {

// WHERE THE APPLICATION IS, as a closed, ordered list taken from the code's own
// stages (AppWindow::run and main()), not from a wish list. The order matters:
// "before Running" means "before the first frame was completed", and "from
// ShutdownBegun" means "the frame loop has ended". A value outside the list reads
// as Unset.
enum class Phase : std::uint32_t {
    Unset = 0,
    // The process is up and main() is reading its arguments and configuration.
    Starting = 1,
    // The AppWindow object is being built: the band plan, and the first scan and
    // load of every plugin (rescanPlugins, which also raises kReloadingPlugins).
    BuildingApp = 2,
    // run(): GLFW, the window, the OpenGL context, ImGui and its backends.
    CreatingWindow = 3,
    // The window is shown; the receiver is started, the watchdog armed; the first
    // frame has not yet been completed. A death here is "before the first frame".
    AwaitingFirstFrame = 4,
    // At least one frame has been drawn to the end.
    Running = 5,
    // The frame loop has ended: recordings are closed, the transmitter stopped,
    // the final state saved.
    ShutdownBegun = 6,
    // pipeline_.stop(): the DSP threads, the CAT server, the USB device stack.
    ShutdownStoppingReceiver = 7,
    // patchStopAll() and detachAndUnloadPlugins(): every plugin's destroy().
    ShutdownUnloadingPlugins = 8,
    // The clean-exit marker has been requested and its save is being waited for.
    ShutdownWritingMarker = 9,
    // The marker stage is over: the GL and GLFW teardown, then the watchdog stops.
    ShutdownClosingWindow = 10,
    // run() is about to return; what is left is main() returning and the exit.
    Finished = 11,
};
constexpr std::uint32_t kLastPhase = 11;

// WHAT ELSE IS GOING ON, a set of bits beside the phase because these overlap it
// instead of following it: a radio is opened on a worker while the window is
// drawing, and plugins are rescanned at any time as well as at start-up.
enum Activity : std::uint32_t {
    kOpeningRadio = 1u << 0,      // an asynchronous device open is in flight
    kReloadingPlugins = 1u << 1,  // rescanPlugins() is running on the GUI thread
    // A PERSON IS HOLDING THE FRAME LOOP: a modal window loop (the window is being
    // dragged or resized, or a system or popup menu is open) runs inside the
    // message pump and does not return until they let go. The heartbeat is silent
    // for as long as that lasts and nothing is wrong, which is the freeze
    // watchdog's rule 2 (hang_watchdog.hpp); this bit is how the watcher outside
    // the process learns the same thing. Raised and cleared by the window
    // procedure (gui/win_frame.cpp), and cleared by the next heartbeat whatever
    // happened to the message that should have cleared it: a frame that was
    // drawn to the end is proof that nobody is holding the loop.
    kUserPaced = 1u << 2,
};
constexpr std::uint32_t kAllActivity = kOpeningRadio | kReloadingPlugins | kUserPaced;

enum Flag : std::uint32_t {
    // Windows has told this process that the session is ending (WM_ENDSESSION,
    // wParam TRUE), which is what a log off or a shutdown looks like from inside.
    kFlagSessionEnding = 1u << 0,
    // The user has switched Diagnostics off. The watcher is also told to go away,
    // but "off means off" does not rest on that one message arriving.
    kFlagReportsOff = 1u << 1,
    // The application could not create its window (glfwInit or glfwCreateWindow failed) and is
    // ending ITSELF, with exit code 1. Set by AppWindow::run on that path, on every platform: the
    // watcher reads the exit code from the operating system on Windows, and an application that
    // returns 1 looks exactly like one that was ended by `taskkill /F`, which also leaves 1
    // (field signature 85FF854AA2C772F9). A flag and not the exit record (noteExit), which is
    // written by an exit() hook on Linux and would replace it with a bare "exit status 1".
    kFlagWindowFailed = 1u << 2,
};

// HOW THE PROCESS ENDED, as far as the process could write it down itself (0.99.78,
// Linux; the Windows watcher reads the exit code from the operating system). A watcher
// that is not a process's parent cannot ask the kernel how it ended, so the process says:
// an exit() records `Exited` with the status, a fatal signal's handler records `Signalled`
// with the number. A process killed by SIGKILL records nothing, and that absence is the
// only thing it can be told by.
enum class ExitHow : std::uint32_t {
    None = 0,
    Exited = 1,     // value: the exit status, 0..255
    Signalled = 2,  // value: the signal number, 1..64
};

constexpr std::uint32_t kMagic = 0x43425846u;  // "FXBC", little-endian
constexpr std::uint32_t kLayout = 1;

// THE LAYOUT, FIXED AND PINNED BY A TEST (tests/test_sentinel.cpp reads every
// offset below). 64 bytes, one cache line, every field naturally aligned. Plain
// integers read and written through std::atomic_ref, so the struct is exactly
// this and nothing else.
//
//   offset  size  field
//     0      4    magic       kMagic
//     4      4    layout      kLayout
//     8      8    startedMs   steady-clock milliseconds when the block was made
//    16      8    beatMs      steady-clock ms of the last frame's heartbeat (0: none yet)
//    24      8    frames      heartbeats so far
//    32      8    phaseMs     steady-clock ms when `phase` last changed
//    40      4    phase       a Phase
//    44      4    activity    Activity bits
//    48      4    flags       Flag bits
//    52      4    frameScope  which part of the frame the GUI thread is in, as
//                             core::FrameScope + 1 (0: no frame has begun)
//    56      4    exitRecord  how the process ended, as the process wrote it down
//                             itself (0.99.78, Linux): ExitHow << 16 | a number, or
//                             0 for nothing written
//    60      4    reserved    zero
struct Block {
    std::uint32_t magic;
    std::uint32_t layout;
    std::uint64_t startedMs;
    std::uint64_t beatMs;
    std::uint64_t frames;
    std::uint64_t phaseMs;
    std::uint32_t phase;
    std::uint32_t activity;
    std::uint32_t flags;
    std::uint32_t frameScope;
    std::uint32_t exitRecord;
    std::uint32_t reserved;
};
static_assert(sizeof(Block) == 64, "the breadcrumb is one cache line");
static_assert(offsetof(Block, magic) == 0 && offsetof(Block, layout) == 4 &&
                  offsetof(Block, startedMs) == 8 && offsetof(Block, beatMs) == 16 &&
                  offsetof(Block, frames) == 24 && offsetof(Block, phaseMs) == 32 &&
                  offsetof(Block, phase) == 40 && offsetof(Block, activity) == 44 &&
                  offsetof(Block, flags) == 48 && offsetof(Block, frameScope) == 52 &&
                  offsetof(Block, exitRecord) == 56 && offsetof(Block, reserved) == 60,
              "the breadcrumb's layout is a contract with the watcher");
static_assert(std::atomic_ref<std::uint64_t>::is_always_lock_free &&
                  std::atomic_ref<std::uint32_t>::is_always_lock_free,
              "the hot path must be lock-free");

// WHO ASKED THE PROCESS TO END (0.99.119, Windows; core/exit_record.hpp). The Windows watcher is told the exit CODE by the system, and a code of 0 from a
// program that was still drawing says nothing about who ended it. So the application writes down, as it ends, that an exit call of its own ran and from which
// module: this second record, which Windows maps straight AFTER the Block (Page, below) so that the Block and everything Linux does with it stay as they are.
// It is the one string in the page, and it is a MODULE'S FILE NAME - never a folder - which the watcher prints only after checking it is a plain file name
// (osCrashModuleNameOk). Empty means the module could not be named.
enum class ExitCall : std::uint32_t {
    None = 0,
    CExit = 1,        // the C runtime ran the application's exit hook: exit(), or a return from main
    ExitProcess = 2,  // Windows told the executable the process is detaching, and no exit hook had run: ExitProcess
};
enum class ExitThread : std::uint32_t {
    Unknown = 0,
    Main = 1,   // the thread that armed the recording: main(), which in both windows is the window's thread
    Other = 2,
};
constexpr std::size_t kExitModuleChars = 64;  // DiagModule::name

//   offset  size  field
//     0      4    call      an ExitCall; written LAST, with release, and only once
//     4      4    thread    an ExitThread
//     8      4    armed     1 when this process records its exit calls, so that an empty record means something
//    12      4    reserved  zero
//    16      8    offset    the caller's distance into the module, 0 when it could not be named
//    24     64    module    the caller's module FILE NAME, empty when it could not be named
struct ExitCaller {
    std::uint32_t call;
    std::uint32_t thread;
    std::uint32_t armed;
    std::uint32_t reserved;
    std::uint64_t offset;
    char module[kExitModuleChars];
};
static_assert(sizeof(ExitCaller) == 88 && offsetof(ExitCaller, offset) == 16 && offsetof(ExitCaller, module) == 24,
              "the exit caller's layout is a contract with the watcher");

// What the Windows application maps and its watcher reads.
struct Page {
    Block crumb;
    ExitCaller caller;
};
static_assert(offsetof(Page, crumb) == 0 && offsetof(Page, caller) == 64, "the block stays first");

// A steady clock the two processes share: the same clock gives the same reading
// in every process on a machine (QueryPerformanceCounter on Windows,
// CLOCK_MONOTONIC on Linux), which is what lets the watcher say how long ago a
// heartbeat was.
inline std::uint64_t nowMs() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

// ---------------------------------------------------------------------------
// The writer, in the application. Every call is a no-op until a block has been
// attached, so code that runs in a process with no watcher (a tool mode, a test)
// pays one pointer test.
// ---------------------------------------------------------------------------
inline std::atomic<Block*> g_block{nullptr};

namespace detail {
template <class T>
inline std::atomic_ref<T> at(T& v) noexcept {
    return std::atomic_ref<T>(v);
}
}  // namespace detail

// THE PHASE KEPT FOR THE NEXT START (0.99.119). The block above is memory the watcher reads and it is gone with the two processes, so the next start cannot
// ask it where the last session had got to. This is a second, smaller page, mapped over a file beside the settings (core/telemetry.hpp, keepExitPhase): the
// same two writers fill it - a phase change, and how the process ended - and the operating system keeps the page's contents when the process dies, however it
// dies, with no file call on the way. Numbers only. Attached only while Usage reporting and Diagnostics are both on; nullptr otherwise.
constexpr std::uint32_t kKeptMagic = 0x50455846u;  // "FXEP", little-endian
struct KeptPhase {
    std::uint32_t magic;           // kKeptMagic, or 0: nothing is kept here
    std::uint32_t phase;           // a Phase
    std::uint32_t signalled;       // 1 when a signal ended the process (Linux), else 0
    std::uint32_t reserved;        // zero
    std::uint64_t sessionStarted;  // the settings file's session start (seconds since 1970): which session wrote this
};
static_assert(sizeof(KeptPhase) == 24 && offsetof(KeptPhase, sessionStarted) == 16, "the kept page is a file's layout");
inline std::atomic<KeptPhase*> g_kept{nullptr};

inline std::atomic<ExitCaller*> g_caller{nullptr};
inline std::atomic<bool> g_exitArmed{false};

// Takes a ZEROED block (the operating system hands out zeroed pages) and makes it
// this process's breadcrumb, in phase Starting. Replaces any block attached
// before; passing nullptr detaches.
inline void attach(Block* b) noexcept {
    if (b != nullptr) {
        const std::uint64_t now = nowMs();
        detail::at(b->startedMs).store(now, std::memory_order_relaxed);
        detail::at(b->phaseMs).store(now, std::memory_order_relaxed);
        detail::at(b->phase).store(static_cast<std::uint32_t>(Phase::Starting),
                                   std::memory_order_relaxed);
        detail::at(b->layout).store(kLayout, std::memory_order_relaxed);
        // The magic LAST and with release, so a reader that sees it sees the rest.
        detail::at(b->magic).store(kMagic, std::memory_order_release);
    }
    g_block.store(b, std::memory_order_release);
}

inline void setPhase(Phase p) noexcept {
    Block* b = g_block.load(std::memory_order_relaxed);
    // ONCE THE WINDOW HAS FAILED THE PROCESS'S STAGE IS FIXED (shell retirement R8): the host still stops the engine's service on that path (the receiver this
    // process started, the clean-exit marker), and the service sets the shutdown steps as it goes; the report of a window that could not be created says "phase
    // creating the window", not a shutdown step it never reached (test_window_failed_app).
    if (b != nullptr && (detail::at(b->flags).load(std::memory_order_relaxed) & kFlagWindowFailed) != 0u) { return; }
    if (KeptPhase* k = g_kept.load(std::memory_order_acquire)) {
        detail::at(k->phase).store(static_cast<std::uint32_t>(p), std::memory_order_relaxed);
    }
    if (b == nullptr) { return; }
    if (detail::at(b->phase).load(std::memory_order_relaxed) == static_cast<std::uint32_t>(p)) {
        return;
    }
    detail::at(b->phaseMs).store(nowMs(), std::memory_order_relaxed);
    detail::at(b->phase).store(static_cast<std::uint32_t>(p), std::memory_order_relaxed);
}

// Raises or clears one Activity bit. Cheap enough to call every frame: it reads
// first and writes only when the bit has to change.
inline void setActivity(Activity a, bool on) noexcept {
    Block* b = g_block.load(std::memory_order_relaxed);
    if (b == nullptr) { return; }
    auto word = detail::at(b->activity);
    const bool now = (word.load(std::memory_order_relaxed) & a) != 0;
    if (now == on) { return; }
    if (on) {
        word.fetch_or(a, std::memory_order_relaxed);
    } else {
        word.fetch_and(~static_cast<std::uint32_t>(a), std::memory_order_relaxed);
    }
}

inline void setFlag(Flag f, bool on) noexcept {
    Block* b = g_block.load(std::memory_order_relaxed);
    if (b == nullptr) { return; }
    auto word = detail::at(b->flags);
    if (on) {
        word.fetch_or(f, std::memory_order_relaxed);
    } else {
        word.fetch_and(~static_cast<std::uint32_t>(f), std::memory_order_relaxed);
    }
}

inline void noteSessionEnding() noexcept { setFlag(kFlagSessionEnding, true); }

// The window could not be created and the application is about to return 1 (see kFlagWindowFailed).
inline void noteWindowFailed() noexcept { setFlag(kFlagWindowFailed, true); }

// WRITES DOWN HOW THIS PROCESS IS ENDING (0.99.78, Linux), the last thing it does: from an
// exit() hook with the status, from the handler of a fatal signal with the number. One
// relaxed store of one word into a page that already exists - no allocation, no lock, no
// call into the C library - because a signal handler calls it. The LAST write is the
// truth (an exit() after which a destructor faults is a signal, and the handler's write
// replaces the exit hook's). Nothing is written in a process with no watcher, except the one bit the kept page has for it.
inline void noteExit(ExitHow how, std::uint32_t value) noexcept {
    if (KeptPhase* k = g_kept.load(std::memory_order_acquire)) {
        detail::at(k->signalled).store(how == ExitHow::Signalled ? 1u : 0u, std::memory_order_relaxed);
    }
    Block* b = g_block.load(std::memory_order_relaxed);
    if (b == nullptr) { return; }
    detail::at(b->exitRecord)
        .store((static_cast<std::uint32_t>(how) << 16) | (value & 0xFFFFu), std::memory_order_relaxed);
}

// Where the exit caller goes (the second half of Page); nullptr detaches. And "this process records its exit calls", said by installExitRecording. Either
// may come first.
inline void attachExitCaller(ExitCaller* c) noexcept {
    if (c != nullptr && g_exitArmed.load(std::memory_order_acquire)) { detail::at(c->armed).store(1u, std::memory_order_relaxed); }
    g_caller.store(c, std::memory_order_release);
}
inline void noteExitRecordingArmed() noexcept {
    g_exitArmed.store(true, std::memory_order_release);
    if (ExitCaller* c = g_caller.load(std::memory_order_acquire)) { detail::at(c->armed).store(1u, std::memory_order_relaxed); }
}

// IS THERE ANYTHING TO WRITE? Not with no page, not with Diagnostics off (off means off), not once a record is there (the first hook to see the exit is the
// one that saw the caller), and not once the shutdown has reached its last stage: that is the ordinary quit, which ends in an exit like any other, for which the
// watcher writes nothing and on which the hooks must cost nothing.
inline bool exitCallerWanted() noexcept {
    ExitCaller* c = g_caller.load(std::memory_order_acquire);
    Block* b = g_block.load(std::memory_order_relaxed);
    if (c == nullptr || b == nullptr) { return false; }
    if ((detail::at(b->flags).load(std::memory_order_relaxed) & kFlagReportsOff) != 0u) { return false; }
    if (detail::at(b->phase).load(std::memory_order_relaxed) >= static_cast<std::uint32_t>(Phase::ShutdownClosingWindow)) { return false; }
    return detail::at(c->call).load(std::memory_order_relaxed) == static_cast<std::uint32_t>(ExitCall::None);
}

// WRITES DOWN WHO ASKED. Plain stores into a page that already exists - no allocation, no lock, no call into the C library - because one of the two callers
// runs while the loader is taking the process apart. `module` may be nullptr or empty for "could not be named".
inline void noteExitCaller(ExitCall call, ExitThread thread, const char* module, std::uint64_t offset) noexcept {
    if (!exitCallerWanted()) { return; }
    ExitCaller* c = g_caller.load(std::memory_order_acquire);
    std::size_t i = 0;
    for (; module != nullptr && module[i] != '\0' && i + 1 < kExitModuleChars; ++i) { c->module[i] = module[i]; }
    c->module[i] = '\0';
    detail::at(c->offset).store(i != 0 ? offset : 0u, std::memory_order_relaxed);
    detail::at(c->thread).store(static_cast<std::uint32_t>(thread), std::memory_order_relaxed);
    detail::at(c->call).store(static_cast<std::uint32_t>(call), std::memory_order_release);
}

// WHICH PART OF THE FRAME the GUI thread has just entered (core/frame_timing.hpp
// calls this at every change of scope, with FrameScope + 1). A number from a
// closed list, like the phase: a death or a freeze with no stack can then still
// say "in the rail" or "in a plugin's panel". One pointer test when no watcher is
// attached, one relaxed store when one is.
inline void setFrameScope(std::uint32_t scopePlusOne) noexcept {
    Block* b = g_block.load(std::memory_order_relaxed);
    if (b == nullptr) { return; }
    detail::at(b->frameScope).store(scopePlusOne, std::memory_order_relaxed);
}

// THE HEARTBEAT: called once per frame by the host's frame loop, from
// HangWatchdog::heartbeat - the same call the freeze watchdog is built on, so
// "silent" means to the watcher exactly what it means to the watchdog. The second
// heartbeat is what ends AwaitingFirstFrame: by then the first frame has been
// drawn to the end, so a death during it is still "before the first frame".
//
// WHO MAY CALL IT (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31): the process's FRAME LOOP and nobody else. HangWatchdog::heartbeat makes
// the call only for a watchdog that has been told it is that loop (HangWatchdog::setSentinelHeartbeat): the window's is, and so is the control thread's in a
// host with no window; the control thread of a host WITH a window is not. A second thread that beat would not be a second frame loop - it would hide a
// wedged one: the watcher's silence clock would read zero while the window was frozen (the ending filed Outside instead of Frozen), the "somebody is holding
// the window" bit would be cleared within a pass of a drag starting, and the first frame would be ended early by the second beat of the wrong thread.
inline void beat() noexcept {
    Block* b = g_block.load(std::memory_order_relaxed);
    if (b == nullptr) { return; }
    // A BEAT BEFORE THE WINDOW IS SHOWN IS NOT A FRAME (shell retirement R8, 2026-10-28). The engine's control thread's watchdog is a HangWatchdog like the
    // window's, and since R8 the thread starts before the GL window exists - main.cpp starts the service, then runs the window - so a beat from it arrived
    // while the phase was still Starting, BuildingApp or CreatingWindow. Counted, it used up the "second heartbeat" before AwaitingFirstFrame was entered and
    // the phase never reached Running (a death an hour in was "before the first frame"; test_sentinel_app and test_exit_cause_app found it), and kept the
    // silence clock at zero through a window that never appeared (the start-up hang the sentinel exists to name). Ignored until the host says it is up, the
    // count and the clock are what they were when the engine started after it. (That gate alone was not enough: it left the control thread beating once the
    // window WAS up - which is why the control thread no longer beats in a host that has one.)
    if (detail::at(b->phase).load(std::memory_order_relaxed) < static_cast<std::uint32_t>(Phase::AwaitingFirstFrame)) { return; }
    detail::at(b->beatMs).store(nowMs(), std::memory_order_relaxed);
    // THE COUNT IS ONE ATOMIC ADD (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31): the block's comment has always promised that "no update
    // is ever lost", and a load, an increment and a store are three steps. With the beat's one writer that was true; the engine's control thread used to beat
    // too, from a second thread (the sentinel-heartbeat finding), and two beaters lost counts - which only made the first-frame test (`n == 2`) unreliable.
    const std::uint64_t n = detail::at(b->frames).fetch_add(1, std::memory_order_relaxed) + 1;
    if (n == 2 && detail::at(b->phase).load(std::memory_order_relaxed) ==
                      static_cast<std::uint32_t>(Phase::AwaitingFirstFrame)) {
        setPhase(Phase::Running);
    }
    // A frame was drawn to the end, so nobody is holding the loop (see kUserPaced).
    setActivity(kUserPaced, false);
}

// ---------------------------------------------------------------------------
// The reader, in the watcher: one coherent-enough copy taken after the
// application has ended, so nothing is racing it.
// ---------------------------------------------------------------------------
struct Snapshot {
    bool valid = false;  // the page was there, had the magic and the layout we know
    std::uint64_t startedMs = 0;
    std::uint64_t beatMs = 0;
    std::uint64_t frames = 0;
    std::uint64_t phaseMs = 0;
    Phase phase = Phase::Unset;
    std::uint32_t activity = 0;
    std::uint32_t flags = 0;
    std::uint32_t frameScope = 0;  // core::FrameScope + 1 as written; 0 for none
    ExitHow exitHow = ExitHow::None;  // what the process wrote down about its ending
    std::uint32_t exitValue = 0;      // the status or the signal number, with exitHow
    // The exit caller (0.99.119, Windows): filled by readExitCaller; nothing when the page has none.
    bool exitArmed = false;           // the process was recording its exit calls
    ExitCall exitCall = ExitCall::None;
    ExitThread exitThread = ExitThread::Unknown;
    std::uint64_t exitOffset = 0;
    char exitModule[kExitModuleChars] = {};  // always terminated; NOT yet checked to be a plain file name
};

inline Snapshot read(const Block* b) noexcept {
    Snapshot s;
    if (b == nullptr) { return s; }
    auto& m = *const_cast<Block*>(b);  // atomic_ref wants a non-const object; nothing is written
    if (detail::at(m.magic).load(std::memory_order_acquire) != kMagic ||
        detail::at(m.layout).load(std::memory_order_relaxed) != kLayout) {
        return s;
    }
    s.valid = true;
    s.startedMs = detail::at(m.startedMs).load(std::memory_order_relaxed);
    s.beatMs = detail::at(m.beatMs).load(std::memory_order_relaxed);
    s.frames = detail::at(m.frames).load(std::memory_order_relaxed);
    s.phaseMs = detail::at(m.phaseMs).load(std::memory_order_relaxed);
    const std::uint32_t p = detail::at(m.phase).load(std::memory_order_relaxed);
    s.phase = (p <= kLastPhase) ? static_cast<Phase>(p) : Phase::Unset;
    s.activity = detail::at(m.activity).load(std::memory_order_relaxed) & kAllActivity;
    s.flags = detail::at(m.flags).load(std::memory_order_relaxed) &
              (kFlagSessionEnding | kFlagReportsOff | kFlagWindowFailed);
    s.frameScope = detail::at(m.frameScope).load(std::memory_order_relaxed);
    // The exit record is believed only when it is one: a status is 0..255, a signal 1..64,
    // and anything else - a corrupt page, a layout this build does not know - is "nothing".
    const std::uint32_t rec = detail::at(m.exitRecord).load(std::memory_order_relaxed);
    const std::uint32_t how = rec >> 16;
    const std::uint32_t value = rec & 0xFFFFu;
    if (how == static_cast<std::uint32_t>(ExitHow::Exited) && value <= 255u) {
        s.exitHow = ExitHow::Exited;
        s.exitValue = value;
    } else if (how == static_cast<std::uint32_t>(ExitHow::Signalled) && value >= 1u && value <= 64u) {
        s.exitHow = ExitHow::Signalled;
        s.exitValue = value;
    }
    return s;
}

// The second half of the Windows page, into a snapshot taken by read(). A value that is not one of the closed ones is "nothing".
inline void readExitCaller(const ExitCaller* c, Snapshot& s) noexcept {
    if (c == nullptr || !s.valid) { return; }
    auto& m = *const_cast<ExitCaller*>(c);
    s.exitArmed = detail::at(m.armed).load(std::memory_order_relaxed) == 1u;
    const std::uint32_t call = detail::at(m.call).load(std::memory_order_acquire);
    if (call != static_cast<std::uint32_t>(ExitCall::CExit) && call != static_cast<std::uint32_t>(ExitCall::ExitProcess)) { return; }
    s.exitCall = static_cast<ExitCall>(call);
    const std::uint32_t thread = detail::at(m.thread).load(std::memory_order_relaxed);
    s.exitThread = thread <= static_cast<std::uint32_t>(ExitThread::Other) ? static_cast<ExitThread>(thread) : ExitThread::Unknown;
    s.exitOffset = detail::at(m.offset).load(std::memory_order_relaxed);
    for (std::size_t i = 0; i + 1 < kExitModuleChars && m.module[i] != '\0'; ++i) { s.exitModule[i] = m.module[i]; }
}

// A scope guard for an Activity that is raised for the length of a call.
class ActivityScope {
public:
    explicit ActivityScope(Activity a) noexcept : a_(a) { setActivity(a_, true); }
    ~ActivityScope() { setActivity(a_, false); }
    ActivityScope(const ActivityScope&) = delete;
    ActivityScope& operator=(const ActivityScope&) = delete;

private:
    Activity a_;
};

}  // namespace cascade::core::breadcrumb

#endif  // CASCADE_CORE_BREADCRUMB_HPP
