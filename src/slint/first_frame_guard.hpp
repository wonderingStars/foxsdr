// first_frame_guard.hpp - A START THAT DIES BEFORE THE WINDOW IS UP IS MADE ONCE MORE, WITHOUT THE GRAPHICS CARD (0.99.118, lane CF1).
//
// THE FAULT. Field reports of 28 November 2026 (one PC, 0.99.117): the program ended twice while its window was coming up - once with Slint's own
// panic "Cannot create OpenGL context" and a fast-fail (0xC0000409), once with an access violation, a jump to address 0 from a graphics DLL
// under slint_cpp.dll. Neither can be caught inside the process: the panic ends it with a fast-fail that no handler sees, and Slint has no other
// renderer to fall back to once a window's graphics start (Slint 1.18.1, internal/backends/winit/winitwindowadapter.rs, ensure_window). Why that
// PC's graphics failed is not known, and nothing here claims to know it.
//
// WHAT THIS DOES. Before the window is created, the program starts a copy of itself as the GUARD (`--first-frame-guard`): it opens no window,
// reads no setting and touches no radio; it waits on the program and on one event.
//   - The window has STARTED (the event loop has kept running for kStartedAfterMs and kStartedAfterTicks, or it ended in order): the program
//     sets the event, and the guard ends. Every healthy start ends here, a few seconds in.
//   - The program ENDED FIRST, with a crash code (core::isCrashLikeExitCode, never the code of "Close the program" on a hung window, never while
//     the session is closing): the guard starts it ONCE more with the same command line and the FALLBACK MARK in its environment. A program that
//     carries the mark draws with Skia's software renderer (kFallbackBackend: the same renderer and the same picture, drawn by the processor into
//     a plain bitmap - no OpenGL, no Direct3D device), says so in one sentence, and starts NO guard of its own.
//   - THAT ONE ENDS FIRST TOO: the guard shows one message (a bounded run prints it) and ends. There is no third start. Only a program without
//     the mark starts a guard, and a guard starts the program at most once, so no chain of restarts can form.
//
// WHAT IT DOES NOT DO. A start that HANGS is not touched (nothing ended). The restart itself is not remembered: the next start tries the graphics
// card again. It sends nothing and writes no file; the crash and watcher reports of the failed start are made as they always were, under the
// Diagnostics switch. Windows only: elsewhere arm() does nothing.
//
// REMEMBERED (0.99.118, fix lane E, cause 4): a crash INSIDE a graphics driver after the window was up - which this guard cannot see, and which no
// restart can undo - leaves the graphics-fault marker (core/relaunch_marker.hpp; the crash handler writes it). takeMark() reads it: the next start is
// treated like the restarted one (Skia's software renderer, no guard, the notice) with `remembered` set, and the notice is said once. FOXSDR_GL=hardware
// clears the marker; a graphics driver that is no longer the build that faulted clears it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>

namespace foxsdr::slintguard {

inline constexpr const char* kGuardArg = "--first-frame-guard";
inline constexpr const char* kQuietArg = "--no-dialog";
// On the one restarted program: "<first program's pid>:<its exit code, hex>:<the handle of the event to set when the window has started>".
inline constexpr const char* kMarkEnv = "FOXSDR_GFX_FALLBACK";
// A bounded run (--frames N: a test) has a guard only when this is "1": every other bounded run is as it was.
inline constexpr const char* kBoundedEnv = "FOXSDR_FIRST_FRAME_GUARD";
// Slint's name for Skia's software surface (Slint 1.18.1, internal/backends/winit/lib.rs, the "skia-software" arm).
inline constexpr const char* kFallbackBackend = "winit-skia-software";
inline constexpr long long kStartedAfterMs = 3000;
inline constexpr long kStartedAfterTicks = 30;

// ---- the rules -------------------------------------------------------------------------------------------------------------------------
struct Ending {
    bool windowHadStarted = false;
    unsigned long exitCode = 0;
    bool sessionEnding = false;
    bool wasRestart = false;   // the program that ended carried the fallback mark
};
enum class Verdict { LetItBe, StartAgain, GiveUp };
Verdict decide(const Ending& e);

// Does this run start a guard? Never the restarted one; a bounded run only when `boundedEnv` is "1".
bool shouldGuard(bool bounded, const char* boundedEnv, bool isRestart);

// The window has started: `msInLoop` milliseconds and `ticks` ticks of the event loop have passed.
bool windowHasStarted(long long msInLoop, long ticks);

struct Mark {
    bool present = false;
    unsigned long firstPid = 0;
    unsigned long firstExit = 0;
    std::uintptr_t startedEvent = 0;   // 0: none
    // The graphics-fault marker is what put this start on the software renderer (present is then true, with no first pid and no event).
    bool remembered = false;
    bool noticeDue = false;            // remembered, and the person has not been told yet (takeMark has already written that down)
    std::string module;                // the driver module's file name, for the notice
};
Mark parseMark(const std::string& value);
// Once, at the start of main(): reads the mark and clears it, so that nothing this program starts carries it.
Mark takeMark();

// ---- the words the person reads (tr() keys) -------------------------------------------------------------------------------------------
std::string noticeTitle();
std::string noticeSentence();   // in the restarted window
std::string noticeTitle(const Mark& m);      // the restarted window's, or the remembered driver fault's (core::graphicsNoticeTitle)
std::string noticeSentence(const Mark& m);
std::string gaveUpSentence();   // the guard's message when the restart ended too

// ---- the window's side -----------------------------------------------------------------------------------------------------------------
class WindowStart {
public:
    explicit WindowStart(const Mark& mark);
    ~WindowStart();
    WindowStart(const WindowStart&) = delete;
    WindowStart& operator=(const WindowStart&) = delete;
    // Starts the guard. `bounded`: the guard shows no dialog and is given this run's standard output and error. False when none was started.
    bool arm(bool bounded, const std::string& gaveUp);
    // The window has started (or the event loop ended in order): said to whichever guard is waiting. Safe to call any number of times.
    void started();

private:
    void* event_ = nullptr;
};

// THE RENDERER OF THE RESTARTED PROGRAM, held around the window's creation (Slint reads SLINT_BACKEND there, once): when `restart`, SLINT_BACKEND
// is kFallbackBackend for this scope and what it was before afterwards, so that nothing this program starts later inherits the choice.
class RendererChoice {
public:
    explicit RendererChoice(bool restart);
    ~RendererChoice();
    RendererChoice(const RendererChoice&) = delete;
    RendererChoice& operator=(const RendererChoice&) = delete;

private:
    bool set_ = false;
    bool had_ = false;
    std::string before_;
};

// ---- the guard itself: main()'s first act when argv[1] is kGuardArg ------------------------------------------------------------------------
int runGuardMain(int argc, char** argv);

}  // namespace foxsdr::slintguard
