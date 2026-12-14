// setup_handover.hpp - THE TWO REAL ANSWERS THE CLASSIC WINDOW ASKS FOR ITS FIRST START (0.99.121, lane SW1, for lane LG1).
//
// LG1's cascade.exe asks two things before it restores the profile (gui/classic_first_start.hpp: handOverToSetupIfNeeded with SetupHooks{setupDone, runSetup}); until now the answers were two stand-ins
// (standInSetupDone, standInRunSetup). These are the real ones, with LG1's shapes; the merge puts a call to each into LG1's two bodies:
//
//     bool standInSetupDone()   ->   return cascade::core::setup::classicSetupDone();
//     SetupRun standInRunSetup() ->  switch (cascade::core::setup::classicRunSetup()) {...}   (the enumerators are the same words; see below)
//
//   classicSetupDone()   "is setup done": SM1's setupNeed(<this profile's folder>) == NotNeeded. A profile that already has what a finished setup writes (an existing profile) is done.
//   classicRunSetup()    "run setup": starts the NEW window program (foxsdr-slint.exe, beside cascade.exe) through the existing window hand-over's launch(). The new program asks setupNeed itself at its start and
//                        shows the setup BEFORE its main window; nothing is passed to it. THE HAND-OVER DOES NOT WAIT (launch() starts the program and the window that asked is going), so unlike LG1's stand-in
//                        contract ("starts and WAITS") the answer on success is HandedOver: the Classic window must NOT open as well (two programs would fight for the settings lock) - it ends, as it does for the
//                        "Window layout" choice. Finished is kept for LG1's two-state shape and is never returned here.
//
// WHEN THE NEW PROGRAM IS NOT BESIDE THE CLASSIC ONE (the Microsoft Store package ships only cascade.exe): classicRunSetup() returns Unavailable and starts nothing; `sentence` (when given) holds the hand-over's own
// words ("The new window could not be opened: its program (foxsdr-slint.exe) was not found beside this one. You are still in the Legacy window."). The Classic window then opens as it does today: the
// person sees NO setup, and sees that sentence only if the caller shows it (LG1's hand-over logs one line and says nothing); the setup is asked for again at every start while the program is missing, and runs the
// day the new program is there. Nothing is written, nothing is sent.
//
// The remembered window choice is NOT touched (the request carries no settings path): a person who closes the setup half way finds the same window they had; the setup's own end writes the look.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_HANDOVER_HPP
#define CASCADE_CORE_SETUP_HANDOVER_HPP

#include <filesystem>
#include <string>

namespace cascade::core::setup {

// LG1's two states, in LG1's order, then the one a real launch needs.
enum class SetupRun {
    Unavailable,   // no new-window program beside this one (or it could not be started): carry on and open the Classic window
    Finished,      // (LG1's "it ran and has ended": not returned by the real answer, which cannot wait)
    HandedOver,    // the new window program was started and shows the setup: this window must end, not open
};

// "is setup done" for the profile in `settingsDir` (the folder holding config.json).
bool classicSetupDoneIn(const std::filesystem::path& settingsDir);
// ... for THIS user's profile (ConfigStore::defaultPath()'s folder). LG1's `bool()` shape.
bool classicSetupDone();

// "run setup": see the file comment. `sentence` receives the hand-over's words when the answer is Unavailable.
SetupRun classicRunSetup(std::string* sentence = nullptr);

}  // namespace cascade::core::setup

#endif  // CASCADE_CORE_SETUP_HANDOVER_HPP
