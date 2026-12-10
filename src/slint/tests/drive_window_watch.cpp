// drive_window_watch.cpp - the window thread's freeze watchdog (window_watch.hpp): what it reports and, one by one, what it does not.
//
// A real window on the test's own thread (the GUI gate's hidden desktop), the thresholds shortened to a second. Every "none" case holds the thread for three
// times the threshold, so each would report if its excuse were missing; the first case shows that a held thread does.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "../user_wait.hpp"
#include "../window_watch.hpp"
#include "core/stall_context.hpp"
#include "test_check.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using foxsdr::slintwatch::WindowWatch;

namespace {

#if defined(_WIN32)

constexpr int kThresholdMs = 1000;
constexpr int kHoldMs = 3200;

fs::path g_dir;
HWND g_window = nullptr;
int g_case = 0;

void pump() {
    MSG m;
    while (::PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&m);
        ::DispatchMessageW(&m);
    }
}

// The loop of the application: take the messages, beat.
void turn(WindowWatch& w, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    do {
        pump();
        w.tick(g_window);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (std::chrono::steady_clock::now() < end);
}

void hold(int ms = kHoldMs) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

WindowWatch::Start quick() {
    WindowWatch::Start s;
    s.reportDir = (g_dir / std::to_string(++g_case)).string();
    std::error_code ec;
    fs::create_directories(s.reportDir, ec);
    s.diagnosticsOn = true;
    s.thresholdMs = kThresholdMs;
    s.startupThresholdMs = kThresholdMs;
    s.startupFrames = 3;
    s.shutdownThresholdMs = kThresholdMs;
    s.displayGraceSeconds = 6.0;
    return s;
}

std::string reportText(WindowWatch& w) {
    std::ifstream in(w.watchdog().lastReportPath(), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// A modal size/move loop of our own window, as a user dragging it: entered from this thread, ended after `ms` by a timer that the loop itself dispatches.
void CALLBACK endModal(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    ::KillTimer(hwnd, id);
    ::PostMessageW(hwnd, WM_KEYDOWN, VK_ESCAPE, 0);
    ::PostMessageW(hwnd, WM_CANCELMODE, 0, 0);
}

int modalMoveMs(int ms) {
    ::SetTimer(g_window, 7, static_cast<UINT>(ms), &endModal);
    const auto t0 = std::chrono::steady_clock::now();
    ::SendMessageW(g_window, WM_SYSCOMMAND, SC_SIZE, 0);
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
}

#endif

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_window_watch\n");
    cascade::core::stall::registerThreadRole(cascade::core::stall::Role::Window);   // as slint/main.cpp does before its loop
#if !defined(_WIN32)
    std::printf("  Windows only: nothing run here\n");
    return testSummary("test_slint_window_watch");
#else
    // Every case here shows the test window and some enter the system's size loop or take activation (SC_SIZE, SetForegroundWindow, minimise/restore): on a desktop
    // somebody is using that is their window and pointer taken away, and a hidden desktop does not change what the calls do. So nothing runs unless
    // FOXSDR_TEST_TAKES_POINTER=1 is set on a machine nobody is using; otherwise the test says so and counts itself skipped, never passed.
    const char* takesPointer = std::getenv("FOXSDR_TEST_TAKES_POINTER");
    if (takesPointer == nullptr || std::string(takesPointer) != "1") {
        ++g_checksSkipped;
        std::printf("SKIP: test_slint_window_watch shows a real window and enters the window size loop; set FOXSDR_TEST_TAKES_POINTER=1 to run it\n");
        return testSummary("test_slint_window_watch");
    }
    g_dir = fs::temp_directory_path() / ("foxsdr-window-watch-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    WNDCLASSW wc{};
    wc.lpfnWndProc = &::DefWindowProcW;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FoxWindowWatchTest";
    ::RegisterClassW(&wc);
    g_window = ::CreateWindowExW(0, wc.lpszClassName, L"window watch test", WS_OVERLAPPEDWINDOW, 40, 40, 480, 320, nullptr, nullptr, wc.hInstance, nullptr);
    CHECK(g_window != nullptr);
    ::ShowWindow(g_window, SW_SHOW);
    pump();

    std::printf("a held window thread is reported, in the window's words\n");
    {
        WindowWatch w;
        w.start(quick());
        CHECK(!w.watchdog().sentinelHeartbeat());   // the watcher outside the process keeps the host's own beat
        turn(w, 500);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
        const std::string t = reportText(w);
        CHECK(t.find("\nwatchdog: window") != std::string::npos);
        CHECK(t.find("\nthread-role: window") != std::string::npos);
        CHECK(t.rfind("kind: hang", 0) == 0);
    }

    std::printf("a dialog that waits for a person: none, and the watch is back afterwards\n");
    {
        WindowWatch w;
        w.start(quick());
        turn(w, 500);
        const unsigned before = w.watchdog().pausesTaken();
        foxsdr::slintwait::dialog([] {
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(kHoldMs);
            while (std::chrono::steady_clock::now() < end) { pump(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            return true;
        });
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 0u);
        CHECK(w.watchdog().pausesTaken() > before);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
    }

    std::printf("a link handed to the system that takes its time (a question in front of it): none\n");
    {
        WindowWatch w;
        w.start(quick());
        turn(w, 500);
        DWORD ranOn = 0;
        const unsigned before = w.watchdog().pausesTaken();
        const bool answer = foxsdr::slintwait::shellOpen([&ranOn] { ranOn = ::GetCurrentThreadId(); hold(); return true; });
        // the pause is checked as well as the silence: the watchdog's own idle-thread excuse would also hide a wait this short, but only for as long as its cap
        CHECK(w.watchdog().pausesTaken() > before);
        turn(w, 300);
        CHECK(answer);
        CHECK(ranOn != 0 && ranOn != ::GetCurrentThreadId());   // not on the window thread
        CHECK(w.watchdog().reportsWritten() == 0u);
    }

    std::printf("the window being sized by its user (the system's own loop): none\n");
    {
        WindowWatch w;
        w.start(quick());
        turn(w, 500);
        // The system ends its own size loop early when something else takes activation (this desktop is shared by test runs), and a loop shorter than the
        // threshold proves nothing: ask again until one has lasted twice the threshold. None of the attempts, long or short, may leave a report.
        int ran = 0;
        for (int attempt = 1; attempt <= 8 && ran < kThresholdMs * 2; ++attempt) {
            ::SetForegroundWindow(g_window);
            ran = modalMoveMs(kHoldMs);
            turn(w, 300);
            std::printf("    the size loop ran %d ms (attempt %d)\n", ran, attempt);
        }
        CHECK(ran >= kThresholdMs * 2);
        CHECK(w.watchdog().reportsWritten() == 0u);
    }

    std::printf("start-up has its own budget: the first frames may be slow, the later ones may not\n");
    {
        WindowWatch w;
        WindowWatch::Start s = quick();
        s.startupThresholdMs = kHoldMs * 3;
        s.startupFrames = 30;
        w.start(s);
        w.tick(g_window);
        hold();
        w.tick(g_window);
        CHECK(w.watchdog().reportsWritten() == 0u);
        // Past the thirty frames: the budget ends after that many ticks, however long they take, so count ticks (a busy PC fits fewer than that in any fixed time).
        for (unsigned frame = 0; frame < s.startupFrames; ++frame) { turn(w, 0); }
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
    }

    std::printf("shutdown has its own budget, and a teardown that really hangs is still reported\n");
    {
        WindowWatch w;
        WindowWatch::Start s = quick();
        s.shutdownThresholdMs = kHoldMs * 3;
        w.start(s);
        turn(w, 500);
        w.beginShutdown();
        hold();
        CHECK(w.watchdog().reportsWritten() == 0u);
        w.stop();

        WindowWatch late;
        late.start(quick());
        turn(late, 500);
        late.beginShutdown();
        hold();
        CHECK(late.watchdog().reportsWritten() == 1u);
    }

    std::printf("a display change: ten seconds' grace (shortened here), then the watch is back\n");
    {
        WindowWatch w;
        w.start(quick());
        turn(w, 500);
        ::SendMessageW(g_window, WM_DISPLAYCHANGE, 32, MAKELPARAM(1920, 1080));   // no tick between the message and the stall: the first frame after it
        hold();
        w.tick(g_window);
        CHECK(w.watchdog().reportsWritten() == 0u);
        turn(w, 4000);   // the grace runs out
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
    }

    std::printf("a minimised window is not expected to draw: none while it is\n");
    {
        WindowWatch w;
        w.start(quick());
        turn(w, 500);
        ::ShowWindow(g_window, SW_MINIMIZE);
        turn(w, 300);
        hold();
        w.tick(g_window);
        CHECK(w.watchdog().reportsWritten() == 0u);
        ::ShowWindow(g_window, SW_RESTORE);
        turn(w, 500);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
    }

    std::printf("Diagnostics off means off, from the moment it is switched\n");
    {
        WindowWatch w;
        WindowWatch::Start s = quick();
        s.diagnosticsOn = false;
        w.start(s);
        turn(w, 500);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 0u);
        w.setDiagnosticsOn(true);
        turn(w, 300);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
        w.setDiagnosticsOn(false);
        turn(w, 300);
        hold();
        turn(w, 300);
        CHECK(w.watchdog().reportsWritten() == 1u);
    }

    std::printf("after stop() the dialog bracket touches no watchdog\n");
    {
        { WindowWatch w; w.start(quick()); w.stop(); }
        bool ran = false;
        CHECK(foxsdr::slintwait::dialog([&ran] { ran = true; return true; }));
        CHECK(ran);
    }

    ::DestroyWindow(g_window);
    if (g_checksFailed.load() == 0) { fs::remove_all(g_dir, ec); }
    return testSummary("test_slint_window_watch");
#endif
}
