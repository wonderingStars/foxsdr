// mode_key_layout.hpp - WHERE THE MODE KEY SITS ON THE LEGACY WINDOW'S RAIL (0.99.121, lane MS1; core/window_mode.hpp has the choices).
//
// The key is the FIRST thing on the rail: the engraved name moves right to make room, nothing is removed, and the caption's drag handle is the rail minus this key and minus the three keys at
// the right (gui/win_frame.hpp CaptionLayout::control). It is plain arithmetic so a test can pin it without a window. `m` is the rail's height; a rail too short or too narrow to carry
// it (fits false) draws no key and leaves the title where it was, as the rail's own right-hand keys do.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cmath>

namespace cascade::gui {

struct ModeKeyBox {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;   // the key, in the rail's own coordinates
    float titleX = 0.0f;                                // where the engraved name begins
    bool fits = false;
};

// `railX0`/`railY0`: the rail's top-left; `railX1`: its right edge; `m`: its height. The title's old place is railX0 + m*1.15 (clear of the top-left screw).
inline ModeKeyBox modeKeyBox(float railX0, float railY0, float railX1, float m) {
    ModeKeyBox b;
    b.titleX = railX0 + m * 1.15f;
    if (m < 12.0f) { return b; }
    const float keyH = std::max(10.0f, m - 6.0f);
    const float keyW = std::floor(keyH * 4.6f);
    b.x0 = railX0 + m * 1.15f;
    b.y0 = railY0 + (m - keyH) * 0.5f;
    b.x1 = b.x0 + keyW;
    b.y1 = b.y0 + keyH;
    // Room left for the name and the three keys at the right (their own layout asks for 40 px for the name besides): the rail is wide enough when the key leaves 14 rails' height.
    b.fits = (railX1 - b.x1) > m * 14.0f;
    if (b.fits) { b.titleX = b.x1 + m * 0.6f; }
    return b;
}

}  // namespace cascade::gui
