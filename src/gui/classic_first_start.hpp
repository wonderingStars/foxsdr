// classic_first_start.hpp - what the Classic window (cascade.exe) does for a person's FIRST start (0.99.121, lane LG1). Header-only: three small, separately testable decisions.
//
//   1. WHICH PAGE A NEW PROFILE OPENS ON. Since 0.99.40 the Patch page is the Classic window's main face and a profile with no saved choice opens on it. For a person who has just
//      installed FoxSDR that is the wrong first sight: the starter Radio node is made on the first frame, before first sound has chosen the radio, so it reads "Signal generator
//      0.000000 MHz", and the page says in red that the patch cannot run (lane FR1, 10 Dec). A NEW profile therefore opens on the receiver, the spectrum and waterfall of the radio
//      first sound chose. An existing profile opens where it was left. newProfilePage() is that rule.
//   2. WHAT AN EMPTY PATCH SAYS. A patch with nothing built (no node but radios, no wire) cannot run, and that is not a fault: it is the page's starting state. The information
//      pane says what a patch is and how to start one in grey, not "This patch cannot run." in red. patchHasNothingBuilt() is that test.
//   3. THE HAND-OVER TO THE FIRST-TIME SETUP. The owner's new first-run setup is ONE separate program for both windows (lanes SM1, RK1, SW1). On start, cascade.exe asks the setup
//      model whether setup is done; if not, it starts the setup program and waits for it, then opens the window as usual (setup may be closed without finishing: FoxSDR then
//      opens anyway and asks again at the next start - setup never traps). Until the setup program and its model exist the two answers are STAND-INS (standInSetupDone,
//      standInRunSetup): setup always counts as done, so nothing changes. When lane SM1's model lands, ONLY these two functions' bodies - the defaults of SetupHooks - are replaced;
//      handOverToSetupIfNeeded() and its tests stay as they are. A bounded or test run (`--frames N`) never hands over.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_CLASSIC_FIRST_START_HPP
#define CASCADE_GUI_CLASSIC_FIRST_START_HPP

#include <algorithm>
#include <functional>

#include "core/patch_graph.hpp"

namespace cascade::gui::firststart {

// --- 1. the page a profile opens on ------------------------------------------------------------------------------------------------------------------------------------------
// True when the window opens on the PATCH page. `savedPatchView` is what the profile's settings say (AppConfig::mainView == "patch"; the default of a file that never said).
inline bool opensOnPatchPage(bool newProfile, bool savedPatchView) { return newProfile ? false : savedPatchView; }

// --- 2. an empty patch -------------------------------------------------------------------------------------------------------------------------------------------------------
// Nothing built: no node that is not a radio, and no wire. The starter patch (one Radio node) is this; so is a patch the person cleared. A patch with a channel, a demodulator or a
// wire in it is somebody's work and keeps its red "cannot run" and its problems.
inline bool patchHasNothingBuilt(const cascade::core::patch::Graph& g) {
    if (!g.wires().empty()) { return false; }
    return std::all_of(g.nodes().begin(), g.nodes().end(),
                       [](const cascade::core::patch::Node& n) { return n.kind == cascade::core::patch::NodeKind::Radio; });
}

// --- 3. the hand-over to the first-time setup --------------------------------------------------------------------------------------------------------------------------------
enum class SetupRun {
    Unavailable,   // there is no setup program to start (the stand-in; or it could not be started): carry on and open
    Finished,      // it ran and has ended (finished or closed by the person): carry on and open
};

struct SetupHooks {
    std::function<bool()> setupDone;        // the setup model's answer: has first-time setup been completed for this profile
    std::function<SetupRun()> runSetup;     // starts the setup program and WAITS for it to end
};

// THE STAND-INS, until lane SM1's model and the setup program exist. Setup counts as done, so cascade.exe behaves exactly as before.
inline bool standInSetupDone() { return true; }
inline SetupRun standInRunSetup() { return SetupRun::Unavailable; }
inline SetupHooks standInSetupHooks() { return SetupHooks{standInSetupDone, standInRunSetup}; }

enum class HandOver {
    NotNeeded,      // setup is done (or this is a bounded run): open the window
    SetupRan,       // setup was not done: the setup program was started, waited for and has ended: open the window
    SetupMissing,   // setup was not done but the setup program could not be started: open the window
};

// THE ONE FUNCTION main() calls, before the engine restores the profile (a restore writes the settings the model reads). `boundedRun` is a `--frames N` run: tests and tools never
// start another program. The window opens in every outcome; the return value says which way it went (for the log and the tests).
inline HandOver handOverToSetupIfNeeded(bool boundedRun, const SetupHooks& hooks) {
    if (boundedRun) { return HandOver::NotNeeded; }
    if (!hooks.setupDone || hooks.setupDone()) { return HandOver::NotNeeded; }
    if (!hooks.runSetup) { return HandOver::SetupMissing; }
    return hooks.runSetup() == SetupRun::Finished ? HandOver::SetupRan : HandOver::SetupMissing;
}

}  // namespace cascade::gui::firststart

#endif  // CASCADE_GUI_CLASSIC_FIRST_START_HPP
