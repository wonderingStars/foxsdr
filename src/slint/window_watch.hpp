// window_watch.hpp - the freeze watchdog of the new window's thread.
//
// THE CLASSIC WINDOW HAS HAD ONE SINCE 0.99.29 (gui/app_window.cpp); this window had none, so a stall of its thread - 28 seconds of "Not Responding" on
// the screen - left no report. This is that watchdog, with that window's rules and no others: the same core::HangWatchdog, the same role and therefore the
// same report words and fields (watchdog `window`, thread `gui`, kind hang or stall), the same start-up and shutdown budgets, the same graphics-fault
// marker and display-stall count, the same ten-second grace after a display change and while the window is minimised or hidden, and the same excuse for a
// wait on a person (user_wait.hpp). What the watchdog itself excuses - a debugger, a window being moved or sized, a menu, a machine asleep - is its own.
//
// The window thread calls: start() once before the event loop; tick() from the host's tick (that is the heartbeat);
// drawn() after each frame rendered; beginShutdown() when the loop has returned; stop() when the teardown is over. No Slint type here: a test drives it on a window of its own.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_WINDOW_WATCH_HPP
#define FOXSDR_SLINT_WINDOW_WATCH_HPP

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "core/hang_watchdog.hpp"
#include "gui/display_power.hpp"
#include "gui/present_grace.hpp"

namespace foxsdr::slintwatch {

class WindowWatch {
public:
    struct Start {
        std::string reportDir;                    // where a freeze report goes while Diagnostics is on; "" = this run writes nothing
        bool diagnosticsOn = false;               // the Diagnostics switch now (setDiagnosticsOn follows it)
        std::string graphicsMarkerPath;           // core/relaunch_marker.hpp; "" = none
        std::function<void()> displayStallSink;   // the usage record's stall count; runs on the watchdog's thread
        // (the shipped values; a test shortens them)
        unsigned thresholdMs = cascade::core::HangWatchdog::kDefaultThresholdMs;
        unsigned startupThresholdMs = cascade::core::HangWatchdog::kStartupThresholdMs;
        unsigned startupFrames = cascade::core::HangWatchdog::kStartupFrames;
        unsigned shutdownThresholdMs = cascade::core::HangWatchdog::kShutdownThresholdMs;
        double displayGraceSeconds = cascade::core::HangWatchdog::kDisplayGraceMs / 1000.0;
    };

    WindowWatch();
    ~WindowWatch();   // stop()
    WindowWatch(const WindowWatch&) = delete;
    WindowWatch& operator=(const WindowWatch&) = delete;

    void start(const Start& s);                     // on the window thread
    void setDiagnosticsOn(bool on);                 // "off means off" from this moment
    // One turn of the window thread's loop. `mainWindow` is the application's HWND (nullptr while it is not known yet): the window thread's top-level
    // windows are watched for a display change, and the main one for being minimised or hidden.
    void tick(void* mainWindow);
    // A frame was rendered. It counts as presented at the NEXT tick: the swap that follows rendering has returned by then (the classic window counts after its swap).
    void drawn() { drawn_ = true; }
    void beginShutdown();                           // the loop has returned: the teardown's budget from here
    void stop();

    cascade::core::HangWatchdog& watchdog() { return dog_; }
    // What a display change does, called by the window procedure (and by a test).
    void displayChanged();
    void displayPowerReported(unsigned long value);

private:
    double nowSeconds() const;
    void watchWindows(void* mainWindow);
    void unwatchWindows();

    cascade::core::HangWatchdog dog_;
    std::optional<cascade::gui::PresentGrace> grace_;   // the classic window's own rule, made at start()
    cascade::gui::DisplayPause power_;
    std::string reportDir_;
    double graceSeconds_ = 0.0;
    unsigned shutdownThresholdMs_ = 0;
    bool started_ = false;
    bool hidden_ = false;
    bool drawn_ = false;
    unsigned long ticks_ = 0;
    std::chrono::steady_clock::time_point begun_ = std::chrono::steady_clock::now();
    std::vector<void*> watched_;                    // the HWNDs carrying our procedure
    void* powerNotification_ = nullptr;
};

}  // namespace foxsdr::slintwatch

#endif  // FOXSDR_SLINT_WINDOW_WATCH_HPP
