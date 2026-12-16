// FoxSDR Slint front end - WHAT LIES AROUND THE SIMPLE VIEW (0.99.122). The Simple view covers the page area and the status bar, so anything the window does there
// while it is up is not seen. These are the three rules for that: which shortcuts have something to show, which App menu entries need the Standard view, and which
// search-box rows can be answered where the person is. Pure: the host (main.cpp) acts on the answers.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>

namespace foxsdr::simplearound {

// A shortcut pressed while the Simple view is up is obeyed only when the person can see what it did; otherwise it does nothing. `radioFace` is the Radio face, the
// one that draws Play / Stop, the frequency and the volume.
inline bool shortcutShows(const std::string& id, bool radioFace) {
    // shown whatever face is up: what opens over the view, what changes the whole window, and the picture (which says where it was saved)
    if (id == "escape" || id == "palette" || id == "screenshot" || id == "fullscreen" || id == "uiSizeAuto" || id == "helpTopics" || id == "shortcuts") { return true; }
    if (!radioFace) { return false; }
    return id == "startStop" || id == "volumeUp" || id == "volumeDown" || id == "tuneStepUp" || id == "tuneStepDown" || id == "tuneSpanUp" || id == "tuneSpanDown";
}

// An App menu entry (or a Layouts menu entry) whose result is drawn in the Standard view: Key bindings, the tour, Sky positions, the antenna calculator, and a layout.
inline bool menuNeedsStandard(int id) { return id == 602 || id == 611 || id == 650 || id == 651 || (id >= 1000 && id < 1000 + 64); }

// A row of the search box that the Simple view can answer itself: a tune (the Radio face draws the frequency) and what opens as a sheet over the view.
inline bool findRowStays(const std::string& kind, bool radioFace) {
    if (kind == "ABOUT" || kind == "HOW TO") { return true; }
    return radioFace && (kind == "FREQUENCY" || kind == "CHANNEL" || kind == "BOOKMARK");
}

}  // namespace foxsdr::simplearound
