// window_watch.cpp - see window_watch.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "window_watch.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "user_wait.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#endif

namespace foxsdr::slintwatch {

using cascade::core::HangWatchdog;
using cascade::gui::DisplayPause;

namespace {

#if defined(_WIN32)
// GUID_SESSION_DISPLAY_STATUS, spelt out as gui/win_frame.cpp spells it: the SDK's own symbol needs an extra library.
constexpr GUID kSessionDisplayStatus = {0x2B84C20E, 0xAD23, 0x4DDF, {0x93, 0xDB, 0x05, 0xFF, 0xBD, 0x7E, 0xFC, 0xA5}};
constexpr UINT_PTR kSubclassId = 0x53573157;   // "SW1W"

LRESULT CALLBACK watchProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR id, DWORD_PTR ref) {
    WindowWatch* const self = reinterpret_cast<WindowWatch*>(ref);
    if (msg == WM_DISPLAYCHANGE) {
        // AT ONCE, not at the next tick: the frame drawn after this message is the one that can sit in the driver for seconds.
        self->displayChanged();
    } else if (msg == WM_POWERBROADCAST && wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
        const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
        if (IsEqualGUID(s->PowerSetting, kSessionDisplayStatus) && s->DataLength >= sizeof(DWORD)) {
            DWORD v = 0;
            std::memcpy(&v, s->Data, sizeof v);
            self->displayPowerReported(v);
        }
    } else if (msg == WM_NCDESTROY) {
        ::RemoveWindowSubclass(hwnd, &watchProc, id);
    }
    return ::DefSubclassProc(hwnd, msg, wParam, lParam);   // always passed on: nothing is handled here
}

struct Found {
    DWORD process;
    std::vector<HWND> windows;
};

BOOL CALLBACK collect(HWND hwnd, LPARAM lParam) {
    auto* f = reinterpret_cast<Found*>(lParam);
    DWORD pid = 0;
    const DWORD tid = ::GetWindowThreadProcessId(hwnd, &pid);
    if (pid == f->process && tid == ::GetCurrentThreadId()) { f->windows.push_back(hwnd); }
    return TRUE;
}
#endif

}  // namespace

WindowWatch::WindowWatch() = default;

WindowWatch::~WindowWatch() { stop(); }

double WindowWatch::nowSeconds() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - begun_).count(); }

void WindowWatch::start(const Start& s) {
    if (started_) { return; }
    started_ = true;
    reportDir_ = s.reportDir;
    graceSeconds_ = s.displayGraceSeconds;
    shutdownThresholdMs_ = s.shutdownThresholdMs;
    grace_.emplace([this] { dog_.pause(); }, [this] { dog_.resume(); }, graceSeconds_);
    // The window application's heartbeat for the watcher outside the process is the host's own (host_duties.cpp, poll), as it was before this watchdog.
    dog_.setSentinelHeartbeat(false);
    if (s.displayStallSink) { dog_.setDisplayStallSink(s.displayStallSink); }
    dog_.setGraphicsFaultMarkerPath(s.graphicsMarkerPath);
#if defined(_WIN32)
    cascade::core::setWindowSystem("win32");   // the report's `window-system:` line, as the classic window writes it (the local file only; elsewhere the system is not known here)
#endif
    dog_.start(s.diagnosticsOn ? reportDir_ : std::string(), s.thresholdMs);
    dog_.beginStartup(s.startupThresholdMs, s.startupFrames);
    // A WAIT FOR A PERSON on this thread (a file dialog, a link handed to the system: user_wait.hpp) is excused for as long as the person takes.
    foxsdr::slintwait::hooks().pause = [this] { dog_.pauseUser(); };
    foxsdr::slintwait::hooks().resume = [this] { dog_.resumeUser(); };
}

void WindowWatch::setDiagnosticsOn(bool on) {
    if (started_) { dog_.setReportDir(on ? reportDir_ : std::string()); }
}

void WindowWatch::tick(void* mainWindow) {
    if (!started_) { return; }
    dog_.heartbeat();
    if (drawn_) {
        drawn_ = false;
        dog_.notePresented();
    }
    if (ticks_ == 0 || ticks_ % 15 == 0) { watchWindows(mainWindow); }   // new windows of this thread join
    ++ticks_;
#if defined(_WIN32)
    if (const HWND hwnd = static_cast<HWND>(mainWindow); hwnd != nullptr && ::IsWindow(hwnd)) {
        const bool visible = ::IsWindowVisible(hwnd) != 0;
        const bool iconified = ::IsIconic(hwnd) != 0;
        // What a freeze report says of the window (the report's own file only), exactly as old as this tick.
        cascade::core::publishWindowState(visible, iconified, ::GetForegroundWindow() == hwnd);
        hidden_ = iconified || !visible;
    }
#else
    (void)mainWindow;
#endif
    grace_->update(nowSeconds(), false, hidden_);
}

void WindowWatch::displayChanged() {
    if (!started_) { return; }
    cascade::core::diagLogf("display changed - presentation stalls for the next %u ms are not reported", static_cast<unsigned>(graceSeconds_ * 1000.0));
    grace_->update(nowSeconds(), true, hidden_);
}

void WindowWatch::displayPowerReported(unsigned long value) {
    if (!started_) { return; }
    if (power_.update(cascade::gui::displayPowerFromData(static_cast<std::uint32_t>(value)), nowSeconds()) == DisplayPause::Edge::Resumed) {
        drawn_ = false;   // a frame rendered before the edge is not one presented since it
        dog_.noteDisplayEdge();
        displayChanged();
    }
}

void WindowWatch::beginShutdown() {
    if (!started_) { return; }
    grace_->release();
    dog_.beginShutdown(shutdownThresholdMs_);
}

void WindowWatch::stop() {
    if (!started_) { return; }
    started_ = false;
    foxsdr::slintwait::hooks() = {};
    unwatchWindows();
    grace_.reset();   // (releases the pause it may hold)
    dog_.stop();
}

void WindowWatch::watchWindows(void* mainWindow) {
#if defined(_WIN32)
    Found f{::GetCurrentProcessId(), {}};
    ::EnumWindows(&collect, reinterpret_cast<LPARAM>(&f));
    const HWND main = static_cast<HWND>(mainWindow);
    if (main != nullptr && std::find(f.windows.begin(), f.windows.end(), main) == f.windows.end() && ::IsWindow(main)) { f.windows.push_back(main); }
    for (const HWND hwnd : f.windows) {
        if (::SetWindowSubclass(hwnd, &watchProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this)) &&
            std::find(watched_.begin(), watched_.end(), static_cast<void*>(hwnd)) == watched_.end()) {
            watched_.push_back(hwnd);
        }
    }
    // Told when this session's display goes off and on, so that the first frame after the wake is not a freeze.
    if (powerNotification_ == nullptr && main != nullptr && ::IsWindow(main)) {
        powerNotification_ = ::RegisterPowerSettingNotification(main, &kSessionDisplayStatus, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
#else
    (void)mainWindow;
#endif
}

void WindowWatch::unwatchWindows() {
#if defined(_WIN32)
    if (powerNotification_ != nullptr) {
        ::UnregisterPowerSettingNotification(static_cast<HPOWERNOTIFY>(powerNotification_));
        powerNotification_ = nullptr;
    }
    for (void* h : watched_) {
        if (::IsWindow(static_cast<HWND>(h))) { ::RemoveWindowSubclass(static_cast<HWND>(h), &watchProc, kSubclassId); }
    }
    watched_.clear();
#endif
}

}  // namespace foxsdr::slintwatch
