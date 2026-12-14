// window_mode.hpp - THE ONE CONTROL THAT CHANGES BETWEEN SIMPLE, STANDARD AND LEGACY (0.99.121, lane MS1).
//
// The owner, 14 Dec 2026: "can you also add a button the top left of each ui to make it easy for people to change modes from easy mode to normal to legacy some people are having trouble
// finding the settings". There are three FACES on one engine and one settings file: the SIMPLE view and the STANDARD view, both inside the new window (src/slint; lane SV1's view switch, which
// restarts nothing), and the LEGACY window, the other program (src/gui, cascade.exe). This file is what has no window in it, so the new window's control (src/slint/ui/mode_switch.slint) and the
// Legacy window's key (src/gui/app_mode_switch.cpp) say the same words and make the same decisions:
//   - which choices the control offers and what it says under each (choices);
//   - what a choice DOES (planFor): Simple <-> Standard is a change in the same window, at once, with nothing restarted; to Legacy, and from Legacy to Simple or Standard, is the EXISTING
//     hand-over (core/window_handover.hpp, its rules unchanged), and a hand-over from Legacy to Simple or Standard carries the face that was chosen so the new window opens in it.
//
// NOTHING HERE IS SENT ANYWHERE and nothing counts which face a person uses: that would be new sent data and the owner reads such wording first. If it is ever built, ONE counter call
// belongs in ModeSwitchHost::choose (src/slint/mode_switch_host.hpp) and in AppWindow::modeChoose (src/gui/app_mode_switch.cpp), where a face is chosen, and nowhere else.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_WINDOW_MODE_HPP
#define CASCADE_CORE_WINDOW_MODE_HPP

#include <optional>
#include <string>
#include <vector>

#include "core/window_handover.hpp"

namespace cascade::core::windowmode {

enum class Face { Simple, Standard, Legacy };

const char* faceWord(Face f);                    // "simple" / "standard" / "legacy": the seam's word and the drive scripts'
bool faceFromWord(const std::string& word, Face& out);   // the same words (case and blanks do not matter); false for anything else
// The face in front, from the two facts a window knows: which program it is and, for the new window, whether the Simple view is up.
Face faceOf(bool legacyWindow, bool simpleViewUp);

// The seam (window_handover.hpp's FOXSDR_HANDOVER_AT) may name the face it chooses: FOXSDR_HANDOVER_FACE=simple|standard|legacy, read by the two windows and cleared for the program they start.
inline constexpr const char* kFaceEnv = "FOXSDR_HANDOVER_FACE";

// ---- the words --------------------------------------------------------------------------------------------------------------------------------------------------------------
// All through the translation call. The names are the three words the tree and the setup already use; the line under each says what it is.
std::string faceName(Face f);   // "Simple" / "Standard" / "Legacy"
std::string faceLine(Face f);   // "Big buttons, the things most people do" / "Every control" / "The old window"
// What the control says about itself (its tooltip and the title of its list).
std::string controlTitle();                       // "Change the view"
std::string controlLabel(Face inFront);           // for a screen reader: "View: Standard. Press to change it."

struct Choice {
    Face face = Face::Simple;
    std::string name;          // "Simple"
    std::string line;          // the one short line under it; for a choice that opens the other window it ends "This window closes and reopens."
    std::string accessible;    // what a screen reader says: name, line, and "Showing now." on the face in front
    bool current = false;      // the face in front
    bool otherWindow = false;  // choosing it closes this window and opens the other program's
};

// THE THREE CHOICES, always in the order Simple, Standard, Legacy, the face in front marked: the control shows which face is in front and offers the other two.
std::vector<Choice> choices(Face inFront);
// The two faces a press can go to: every face but the one in front, in the same order.
std::vector<Face> offered(Face inFront);

// ---- what a choice does -----------------------------------------------------------------------------------------------------------------------------------------------------
enum class Kind {
    Stay,       // the face chosen is the face in front: nothing happens
    InPlace,    // Simple <-> Standard: the new window's own view switch, at once; nothing restarted, no hand-over, nothing sent to the engine
    HandOver,   // the existing hand-over to the other program
};
struct Plan {
    Kind kind = Kind::Stay;
    bool simple = false;                                                  // InPlace: the Simple view is to be up
    cascade::core::handover::Window from = cascade::core::handover::Window::New;
    cascade::core::handover::Window target = cascade::core::handover::Window::Legacy;   // HandOver
    cascade::core::handover::View view = cascade::core::handover::View::Keep;            // HandOver to the new window: the face it opens in
};
Plan planFor(Face inFront, Face chosen);

// THE NEW WINDOW'S START, after a hand-over from Legacy that carried a face: whether the Simple view is to be up, or nothing (no mark, or a mark that carries no face: the saved choice stays).
// main() hands the answer to the new window's own view switch (SimpleViewPublisher::setSimple), which is also what saves it.
std::optional<bool> simpleOnArrival(const cascade::core::handover::Marker& m);

}  // namespace cascade::core::windowmode

#endif  // CASCADE_CORE_WINDOW_MODE_HPP
