// setup_win_publish.hpp - the first-run setup window's picture, from the host's SetupView to the Slint window's properties (0.99.121, lane SW1). No rule lives here: the host decided what
// every screen says and which buttons it has; this copies it across and sends the presses back.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <string>

#include "core/setup_host.hpp"
// The generated header: the program compiles the window inside ui/main.slint (main.h); the picture test compiles ui/setup_window.slint alone (setup_window.h).
#if __has_include("setup_window.h")
#include "setup_window.h"
#else
#include "main.h"
#endif

namespace foxsdr::setupwin {

// Copies one view into the window's properties. Cheap; the window is only touched when `generation` moved since the last call (pass lastGeneration, updated here), or when `force`.
void publishView(SetupWindow& win, const cascade::core::setup::SetupView& view, unsigned& lastGeneration, bool force = false);

// Wires the window's act(id, number, text) to `onAct`.
void wireActions(SetupWindow& win, std::function<void(const std::string& id, int number, const std::string& text)> onAct);

}  // namespace foxsdr::setupwin
