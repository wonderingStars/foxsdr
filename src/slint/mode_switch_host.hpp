// mode_switch_host.hpp - THE NEW WINDOW'S SIDE OF THE MODE CONTROL (0.99.121, lane MS1; the rules are core/window_mode.hpp's, the hand-over's are core/window_handover.hpp's).
//
// The control at the top left of the new window offers Simple, Standard and Legacy. A press arrives here as a face and leaves as ONE of three things, by core::windowmode::planFor:
//   - Simple <-> Standard: setMode(face), ONE function (core/window_mode_store.hpp windowmode::setMode, the three stores of the mode: AppConfig::uiLook, lane SV1's "simpleview" and the
//     hand-over's window-choice) whose Simple-view port is lane SV1's own view switch (simple_view_publish.cpp SimpleViewPublisher::setSimple): at once, nothing restarted, nothing sent to the
//     engine, the radio keeps playing, the choice saved by the code that saves it today. There is no second switch and no second writer of the saved choice here;
//   - Legacy: toLegacy(), which is HandoverHost::choose() (handover_host.hpp): the check that the other program is there, the question while a recording or a patch runs, the order of
//     closing and starting. The face in front is NEVER stored here: it is read from the view switch every time, so a hand-over that fails (the sentence is shown, the window stays) leaves
//     the control showing the face that is really in front;
//   - nothing, when the face chosen is the one in front.
//
// Plain C++ over three std::functions, so tests hold it with no window.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <utility>
#include <vector>

#include "core/window_mode.hpp"

namespace foxsdr::slinthost {

class ModeSwitchHost {
public:
    struct Hooks {
        std::function<bool()> simpleUp;          // the Simple view is up (SimpleViewPublisher::simple)
        std::function<void(cascade::core::windowmode::Face)> setMode;   // windowmode::setMode over this window's ports (main.cpp): the three stores say the face
        std::function<void()> toLegacy;          // HandoverHost::choose
        std::function<void(cascade::core::windowmode::Face)> chosenAgain;   // the face already in front was chosen (0.99.122: during a visit from Simple that keeps Standard)
    };
    explicit ModeSwitchHost(Hooks hooks) : hooks_(std::move(hooks)) {}

    // The face in front, read afresh: this is the new window, so Legacy is never in front here.
    cascade::core::windowmode::Face inFront() const {
        return cascade::core::windowmode::faceOf(false, hooks_.simpleUp ? hooks_.simpleUp() : false);
    }
    std::vector<cascade::core::windowmode::Choice> rows() const { return cascade::core::windowmode::choices(inFront()); }

    // A face chosen in the control (or by the test seam FOXSDR_HANDOVER_FACE).
    void choose(cascade::core::windowmode::Face face) {
        namespace wm = cascade::core::windowmode;
        const wm::Plan plan = wm::planFor(inFront(), face);
        switch (plan.kind) {
            case wm::Kind::Stay:
                if (hooks_.chosenAgain) { hooks_.chosenAgain(face); }
                return;
            case wm::Kind::InPlace:
                if (hooks_.setMode) { hooks_.setMode(face); }
                return;
            case wm::Kind::HandOver:
                if (hooks_.toLegacy) { hooks_.toLegacy(); }
                return;
        }
    }

private:
    Hooks hooks_;
};

}  // namespace foxsdr::slinthost
