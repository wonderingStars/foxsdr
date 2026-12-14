// mode_switch_publish.hpp - THE MODE CONTROL'S PUBLISHER (0.99.121, lane MS1). Fills the ModeSwitch global of ui/mode_switch.slint (the key at the top left of the title bar and its list) from the
// rules of core/window_mode.hpp and answers its one callback, `chosen(face)`, through ModeSwitchHost (mode_switch_host.hpp): Simple <-> Standard is lane SV1's own view switch, Legacy is the
// existing hand-over. It decides nothing itself, keeps no face of its own (the face in front is read from the view switch every tick) and sends nothing anywhere: a count of which face people use
// is NOT built; if it ever is, the one call belongs in ModeSwitchHost::choose.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

#include "main.h"
#include "mode_switch_host.hpp"

namespace foxsdr::modeswitch {

class ModeSwitchPublisher {
public:
    ModeSwitchPublisher(MainWindow& ui, foxsdr::slinthost::ModeSwitchHost::Hooks hooks) : ui_(ui), host_(std::move(hooks)) {}
    // Connects the list's callback (once, after the window is created).
    void wire();
    // Once a tick: the words and the face in front, republished only when they changed (a change of language or of view).
    void tick();
    // The test seam FOXSDR_HANDOVER_FACE, and the list's own press.
    void choose(cascade::core::windowmode::Face face) { host_.choose(face); }
    // "face=standard;open=0;rows=3": the read-back of a bounded run.
    std::string stateLine() const;

private:
    MainWindow& ui_;
    foxsdr::slinthost::ModeSwitchHost host_;
    std::string sig_;
    bool wired_ = false;
};

}  // namespace foxsdr::modeswitch
