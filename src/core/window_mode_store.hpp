// window_mode_store.hpp - THE ONE FUNCTION THAT SETS THE MODE IN ALL THREE PLACES THAT REMEMBER IT (0.99.121, lane MS1).
//
// The mode a person chose (Simple / Standard / Legacy) is remembered in THREE stores, and they must never disagree:
//   1. AppConfig::uiLook   the settings key "" / "simple" / "standard" / "classic" (lane SM1; written at the end of the first-run setup; "classic" is the Legacy window's word);
//   2. "simpleview"        lane SV1's raw entry in the interface half's view3d text, which the new window's Simple/Standard switch (SimpleViewPublisher::setSimple) reads and writes;
//   3. window-choice       the hand-over's one-word file beside the settings file ("new" / "legacy", core/window_handover.hpp readChoice / writeChoice).
//
// setMode() is the ONE place the mode control (the new window's, src/slint/mode_switch_host.hpp; the Legacy window's, src/gui/app_mode_switch.cpp) writes them. It owns no store: each
// store is a port the program hands in (the new window's goes through its engine duties and SV1's writer, the Legacy window's through its own settings copy), so the rule lives once and a
// test holds it with no window.
//
// WHEN IT RUNS. A change in the same window (Simple <-> Standard) runs it at once. A hand-over to the other program does NOT run it before leaving: the window may stay (the other program is
// missing, a recording is running and the person says Stay) or the start may fail and the window may be started again, so writing first could leave the stores saying a face that is not in
// front. The program that is OPENING runs it, at its start, once it has been started by a hand-over that went well (arrivalFace): the new window for Simple / Standard, the Legacy window for
// Legacy. The hand-over's own writer has by then written window-choice; setMode writes it again to the same word.
//
// LEGACY AND THE SIMPLE MEMORY. Legacy has no Simple view, so it does not touch "simpleview": coming back to the new window opens the face it had. agree() says exactly that.
//
// MERGE NOTE. Lane SW1's core::setup::setLook (src/core/setup_look.hpp, branch fix121/setup-window) is a second function with the same job for the first-run setup. The merge must fold this
// one and that one into one: replace the body of setMode (keep its name and signature, so both windows' single call site stays) with a call to setLook, and delete the duplicate rules.
// One difference to settle at the fold: setLook tells SV1's writer on EVERY look (also Standard and Legacy); setMode leaves the Simple memory alone for Legacy, so a failed or later return to
// the new window shows the face the person had.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_WINDOW_MODE_STORE_HPP
#define CASCADE_CORE_WINDOW_MODE_STORE_HPP

#include <functional>
#include <optional>
#include <string>

#include "core/window_handover.hpp"
#include "core/window_mode.hpp"

namespace cascade::core::windowmode {

// "simple" / "standard" / "classic": the words AppConfig::uiLook holds.
const char* lookWord(Face f);

// The ports. Any may be empty (a program that does not hold that store: the Legacy window has no Simple view).
struct StorePorts {
    std::function<void(bool simple)> setSimple;                              // lane SV1's writer: SimpleViewPublisher::setSimple (new window)
    std::function<void(const std::string& word)> setUiLook;                  // AppConfig::uiLook, through the program's own settings path
    std::function<void(cascade::core::handover::Window)> setWindowChoice;    // handover::writeChoice(configPath, w)
};

// THE ONE FUNCTION: after it, the three stores say `face`. Simple and Standard: uiLook = the word, the Simple view told (true for Simple, false for Standard), window-choice = new.
// Legacy: uiLook = "classic", window-choice = legacy, the Simple memory left as it was.
void setMode(Face face, const StorePorts& ports);

// WHAT A PROGRAM SAYS WHEN IT OPENS. The face a program that was just started by a hand-over that went well must record, or nothing when it was not started by one (no mark, a mark that carries
// a failure sentence - the program was started again after a failed hand-over, and the stores were never changed - or a mark from the same window). `now` is the program that is opening;
// `simpleSaved` is the Simple memory it read (used when the mark carries no face, as for the Layouts menu's plain "switch to the new window").
std::optional<Face> arrivalFace(const cascade::core::handover::Marker& m, cascade::core::handover::Window now, bool simpleSaved);

// THE RULE the three stores must obey together, as a test sees them: the settings word, the Simple memory and the remembered window.
struct Stores {
    std::string uiLook;                                                       // as stored: "", "simple", "standard" or "classic"
    bool simple = false;                                                      // the Simple memory
    cascade::core::handover::Window window = cascade::core::handover::Window::New;
};
// Legacy: uiLook is "classic" and the remembered window is Legacy (the Simple memory is free). Otherwise: the window is New and uiLook is "simple" when the memory says Simple, else "standard".
// A uiLook of "" (never chosen) agrees with anything that is not Legacy, as an old profile has no word yet.
bool agree(const Stores& s);

}  // namespace cascade::core::windowmode

#endif  // CASCADE_CORE_WINDOW_MODE_STORE_HPP
