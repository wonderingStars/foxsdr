// classic_first_start.hpp - what the Classic window (cascade.exe) does for a person's FIRST start (0.99.121, lane LG1). Header-only: three small, separately testable decisions.
//
//   1. WHICH PAGE A NEW PROFILE OPENS ON. Since 0.99.40 the Patch page is the Classic window's main face and a profile with no saved choice opens on it. For a person who has just
//      installed FoxSDR that is the wrong first sight: the starter Radio node is made on the first frame, before first sound has chosen the radio, so it reads "Signal generator
//      0.000000 MHz", and the page says in red that the patch cannot run (lane FR1, 10 Dec). A NEW profile therefore opens on the receiver, the spectrum and waterfall of the radio
//      first sound chose. An existing profile opens where it was left. newProfilePage() is that rule.
//   2. WHAT AN EMPTY PATCH SAYS. A patch with nothing built (no node but radios) cannot run, and that is not a fault: it is the page's starting state. The information
//      pane says what a patch is and how to start one in grey, not "This patch cannot run." in red. patchHasNothingBuilt() is that test.
//   3. THE HAND-OVER TO THE FIRST-TIME SETUP. The owner's new first-run setup is ONE separate program for both windows (lanes SM1, RK1, SW1). On start, cascade.exe asks the setup
//      model whether setup is done; if not, it starts the setup program and waits for it, then opens the window as usual (setup may be closed without finishing: FoxSDR then
//      opens anyway and asks again at the next start - setup never traps). The two answers are the REAL ones since the 0.99.121 join (core/setup_handover.hpp, lane SW1): classicSetupDone()
//      and classicRunSetup(). The real run-setup does not WAIT: it starts the new window program, which shows the setup before its own window, so on success the answer is HandedOver and
//      this window must END, not open (two programs would fight for the settings lock): handOverToSetupIfNeeded() says SetupHandedOver and main() returns. A bounded or test run
//      (`--frames N`) never hands over.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_CLASSIC_FIRST_START_HPP
#define CASCADE_GUI_CLASSIC_FIRST_START_HPP

#include <algorithm>
#include <functional>
#include <string>

#include "core/patch_graph.hpp"
#include "core/setup_handover.hpp"

namespace cascade::gui::firststart {

// --- 1. the page a profile opens on ------------------------------------------------------------------------------------------------------------------------------------------
// True when the window opens on the PATCH page. `savedPatchView` is what the profile's settings say (AppConfig::mainView == "patch"; the default of a file that never said).
inline bool opensOnPatchPage(bool newProfile, bool savedPatchView) { return newProfile ? false : savedPatchView; }

// --- 2. an empty patch -------------------------------------------------------------------------------------------------------------------------------------------------------
// Nothing built: no node that is not a radio (so no wire either: a radio has no input to be wired to). The starter patch (one Radio node) is this; so is a patch the person
// cleared. A patch with a channel, a demodulator or any other part in it is somebody's work and keeps its red "cannot run" and its problems.
inline bool patchHasNothingBuilt(const cascade::core::patch::Graph& g) {
    return std::all_of(g.nodes().begin(), g.nodes().end(),
                       [](const cascade::core::patch::Node& n) { return n.kind == cascade::core::patch::NodeKind::Radio; });
}

// "This patch is empty." is said only when the canvas holds no node at all: over the starter Radio node the words contradict what is seen. The rest of the help stays.
inline bool saysPatchIsEmpty(const cascade::core::patch::Graph& g) { return g.nodes().empty(); }

// --- 3. the hand-over to the first-time setup --------------------------------------------------------------------------------------------------------------------------------
enum class SetupRun {
    Unavailable,   // there is no setup program to start (the stand-in; or it could not be started): carry on and open
    Finished,      // it ran and has ended (finished or closed by the person): carry on and open
    HandedOver,    // the new window program was started and shows the setup: this window must END, not open (the real run-setup does not wait)
};

struct SetupHooks {
    std::function<bool()> setupDone;        // the setup model's answer: has first-time setup been completed for this profile
    std::function<SetupRun()> runSetup;     // starts the setup program and WAITS for it to end
};

// THE REAL ANSWERS (core/setup_handover.hpp, lane SW1): the core's three words map to this header's by name, nothing is invented.
inline SetupRun fromCore(cascade::core::setup::SetupRun r) {
    switch (r) {
        case cascade::core::setup::SetupRun::Finished: return SetupRun::Finished;
        case cascade::core::setup::SetupRun::HandedOver: return SetupRun::HandedOver;
        case cascade::core::setup::SetupRun::Unavailable: break;
    }
    return SetupRun::Unavailable;
}
inline bool classicSetupDone() { return cascade::core::setup::classicSetupDone(); }
// `sentence` (when given) receives the hand-over's own words when the new program could not be started.
inline SetupRun classicRunSetup(std::string* sentence = nullptr) { return fromCore(cascade::core::setup::classicRunSetup(sentence)); }
// What cascade.exe's main() asks. `onSentence` is told the hand-over's words when the new program is not beside this one (main() logs them; nothing is shown).
inline SetupHooks classicSetupHooks(std::function<void(const std::string&)> onSentence = {}) {
    SetupHooks hooks;
    hooks.setupDone = [] { return classicSetupDone(); };
    hooks.runSetup = [onSentence] {
        std::string sentence;
        const SetupRun r = classicRunSetup(&sentence);
        if (onSentence && !sentence.empty()) { onSentence(sentence); }
        return r;
    };
    return hooks;
}

enum class HandOver {
    NotNeeded,      // setup is done (or this is a bounded run): open the window
    SetupRan,       // setup was not done: the setup program was started, waited for and has ended: open the window
    SetupHandedOver,   // setup was not done: the new window program was started and shows it: this window ENDS (main() returns), it does not open
    SetupMissing,   // setup was not done but the setup program could not be started: open the window
};

// THE ONE FUNCTION main() calls, before the engine restores the profile (a restore writes the settings the model reads). `boundedRun` is a `--frames N` run: tests and tools never
// start another program. The window opens in every outcome; the return value says which way it went (for the log and the tests).
// `startedByHandOver`: this window was started by the new one, which has just dealt with the setup. It is not asked for again in the same run, so a marker that could not
// be written can never send the two windows back and forth.
inline HandOver handOverToSetupIfNeeded(bool boundedRun, const SetupHooks& hooks, bool startedByHandOver = false) {
    if (boundedRun || startedByHandOver) { return HandOver::NotNeeded; }
    if (!hooks.setupDone || hooks.setupDone()) { return HandOver::NotNeeded; }
    if (!hooks.runSetup) { return HandOver::SetupMissing; }
    switch (hooks.runSetup()) {
        case SetupRun::HandedOver: return HandOver::SetupHandedOver;
        case SetupRun::Finished: return HandOver::SetupRan;
        case SetupRun::Unavailable: break;
    }
    return HandOver::SetupMissing;
}

}  // namespace cascade::gui::firststart

#endif  // CASCADE_GUI_CLASSIC_FIRST_START_HPP
