// classic_handover.hpp - WHAT cascade.exe's main() DOES WHEN ONE WINDOW, OR ONE PROCESS, GIVES WAY TO ANOTHER. Moved out of src/main.cpp (0.99.122), which is held
// under 200 lines (tests/test_process_boot_order.cpp): a pure move. main() keeps every decision and the order of them - the setup hand-over, the HandoverAtExit object,
// the Store copy's hand-over before the engine exists, the person's own switch after the service has stopped, the software-renderer relaunch - and several tests read
// them from its text. The work each step does is here.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_CLASSIC_HANDOVER_HPP
#define CASCADE_GUI_CLASSIC_HANDOVER_HPP

#include <string>

#include "core/diag_log.hpp"
#include "core/window_handover.hpp"
#include "gui/app_window.hpp"
#include "gui/classic_first_start.hpp"
#include "gui/software_gl.hpp"

namespace cascade::gui::classic {

// THE REQUEST THAT OPENS THE NEW WINDOW IN THIS ONE'S PLACE (core/window_handover.hpp): the Store copy's at start-up, and the one the person asks for while the window
// runs. The object that carries it out, HandoverAtExit, is declared in main() before the engine's scope, so it starts the other program only when this scope's service
// has let the settings lock go and the window is gone. `view` is the mode key's face (0.99.121), so the new window opens in it; Keep for the plain switch key.
inline cascade::core::handover::Request toNewWindow(const std::string& configPath, bool safePlugins,
                                                    cascade::core::handover::View view = cascade::core::handover::View::Keep) {
    cascade::core::handover::Request r;
    r.from = cascade::core::handover::Window::Legacy;
    r.target = cascade::core::handover::Window::New;
    r.configPath = configPath;
    r.safePlugins = safePlugins;
    r.view = view;
    return r;
}

// A WINDOW THAT A GOOD HAND-OVER OPENED records its mode (core/window_mode_store.hpp), and a switch that could not open the new window left a sentence to say here.
inline void arrivedFromHandover(AppWindow& app, const cascade::core::handover::Marker& mark) {
    app.setModeArrival(mark);
    app.setHandoverNote(cascade::core::handover::noteSentence(mark, cascade::core::handover::Window::Legacy));
}

// WHAT THE LOG KEEPS WHEN THE SETUP WAS ASKED FOR AND THIS WINDOW STILL OPENS.
inline void logSetupOutcome(firststart::HandOver handOver) {
    if (handOver == firststart::HandOver::SetupRan) {
        cascade::core::diagLogf("setup: the first-time setup ran and ended; opening the window");
    } else if (handOver == firststart::HandOver::SetupMissing) {
        cascade::core::diagLogf("setup: the first-time setup could not be started; opening the window");
    }
}

// THE END OF A RELAUNCH WITH THE SOFTWARE RENDERER (0.99.90, gui/software_gl.hpp): a second process, started only once this one's application object - its plugins, its
// sound device, its listening ports - is gone, so the two never hold anything at once. This one waits and ends with its exit code, which is what a script or a test that
// started FoxSDR sees. HOST ONLY BY CONSTRUCTION: this is the window application's main(); the headless engine (engine_main.cpp) has no window to fail. The marker the
// second process reads is taken in bootProcess's instance claim, at the position master took it (after the crash handlers are armed, before the flags are parsed).
// The settings lock went with the service, which was destroyed with main()'s window scope: the second process takes it for its own run.
inline int softwareRendererExitCode(const softgl::RelaunchResult& r, int frames) {
    if (!r.started) {
        softgl::tellUserRelaunchFailed(r.error, frames);
        return 1;
    }
    cascade::core::diagLogf("window: the second FoxSDR process ended with exit code %lu", r.exitCode);
    return static_cast<int>(r.exitCode);
}

}  // namespace cascade::gui::classic

#endif  // CASCADE_GUI_CLASSIC_HANDOVER_HPP
