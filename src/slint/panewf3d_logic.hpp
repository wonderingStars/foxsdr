// panewf3d_logic.hpp - THE 3D WATERFALL SURFACE OF EACH RADIO PANE (the multi-radio layouts, fix release 0.99.118): in Side by side and 2 x 2 every pane that shows a waterfall can show it as the
// same 3D SURFACE the single view has, each pane from ITS OWN radio. Pure: no Slint, no engine, no window (the publisher, view3d_publish.cpp, holds the pictures and the callbacks).
//
// ONE HISTORY PER PANE. The single view keeps one WaterfallHistory for the selected radio (view3d_publish.cpp). A pane cannot share it: a radio has its own frequency window, its own
// frames and its own colour range. So the bank here keeps, for each radio slot that is on screen, one WaterfallHistory, one renderer scene and one grid - made when the pane appears and
// FREED when it goes (a radio removed, a layout back to One, a page turned): `onScreen()` is the only thing that creates or frees them.
//
// BOUNDED. A history holds at most kWf3dMaxRows rows (4096, and 125 s of them) of kWf3dStoreCols floats plus a time: about 3.2 MB at worst, whatever the frame rate; a page holds four panes, so
// 13 MB for the histories. The renderer's depth buffer and the grid are sized by the pane's well, which is clamped to kPaneMaxW x kPaneMaxH.
//
// WHAT IS REMEMBERED. The choice of each pane (2D or 3D, and the HISTORY DEPTH) per radio SLOT - the way the single view's choice is remembered (view3d_prefs.hpp), but one per slot, because
// there are up to eight panes; the camera of a pane is kept while the program runs (a layout switch keeps it) and not saved.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "scene3d.hpp"
#include "waterfall3d_compositor.hpp"
#include "waterfall3d_logic.hpp"

namespace foxsdr::slintview3d {

constexpr int kPaneSlots = 8;                       // the radio slots (the workspace's kMaxRadios)
constexpr int kPaneDefaultW = 480, kPaneDefaultH = 160;   // before the well has reported its size
constexpr int kPaneMaxW = 1280, kPaneMaxH = 800;    // a bigger well is painted at this and scaled up

struct PaneChoice {
    bool on = false;                                // the 3D SURFACE is showing (the 2D waterfall is the default)
    int depth = 1;                                  // HISTORY DEPTH: 0 30 s, 1 60 s, 2 120 s
    bool operator==(const PaneChoice& o) const { return on == o.on && depth == o.depth; }
};

// The panes' choices as the one short text the interface half keeps (view3d_prefs.hpp kRawPanes): one character a slot, '0' + (on ? 3 : 0) + depth. A slot that is 2D at the default depth is '1'.
// "" (nothing to keep) when every slot is the default. Reading is lenient: a short text leaves the rest at the default, a bad character is the default, a longer text is cut at eight.
std::string encodePaneChoices(const std::array<PaneChoice, kPaneSlots>& c);
std::array<PaneChoice, kPaneSlots> decodePaneChoices(const std::string& text);

// What a pane's surface needs of its radio each tick (the host's numbers for THAT radio).
struct PaneFrame {
    bool running = false;                           // the radio is running
    double dbMin = -110.0, dbMax = 0.0;             // the radio's display range
    double centreHz = 0.0, spanHz = 0.0;            // the zoomed window the pane's 2D waterfall shows
    double tunedHz = 0.0;
    std::vector<Wf3dMarker> markers;
    std::int64_t nowMs = 0;                         // a steady clock
    std::string captionAge = "age (s)";             // the translated caption
};

class PaneWf3dBank {
public:
    PaneWf3dBank();
    ~PaneWf3dBank();
    PaneWf3dBank(const PaneWf3dBank&) = delete;
    PaneWf3dBank& operator=(const PaneWf3dBank&) = delete;

    // THE CHOICES (a slot out of range is ignored / the default).
    PaneChoice choice(int slot) const;
    void setChoice(int slot, PaneChoice c);
    std::array<PaneChoice, kPaneSlots> choices() const { return choice_; }
    void setChoices(const std::array<PaneChoice, kPaneSlots>& c);
    // THE CAMERA of a pane, from its well (clamped as the single view's is).
    scene3d::Camera camera(int slot) const;
    void setCamera(int slot, const scene3d::Camera& c);
    void resetCamera(int slot);
    // THE WELL'S SIZE in logical pixels, as the pane reports it; under 64 in either direction is "not reported yet".
    void setWellSize(int slot, int w, int h);
    void renderSize(int slot, int& w, int& h) const;

    // WHICH SLOTS ARE ON SCREEN: a slot that is made live when it appears, a slot that is not on screen is freed (its history, its scene, its grid) at once.
    void onScreen(const std::array<bool, kPaneSlots>& slots);
    bool live(int slot) const;
    std::size_t liveCount() const;

    // One published frame of radio `slot`: levels (dB) of the frequency window `windowKey`. Nothing happens, and nothing is allocated, for a slot that is not live.
    void push(int slot, std::int64_t tMs, const float* bins, std::size_t n, std::uint64_t windowKey);

    // THE PICTURE: when the pane is live and on 3D, and what it is made of changed since the last picture (its camera, its choices, the size, the radio's range and window, a new row of the
    // history), paints it into the memory `begin(w, h)` hands out (w x h Rgba) and returns what it drew; otherwise nullopt and `begin` is not called.
    std::optional<Wf3dResult> paintIfChanged(int slot, const PaneFrame& f, const std::function<scene3d::Rgba*(int, int)>& begin);
    // Forget the last picture's signature: the next paintIfChanged paints (a pane that came back on screen).
    void invalidate(int slot);

    // Read-backs (drive scripts and tests).
    std::size_t historyRows(int slot) const;
    std::size_t paints(int slot) const;
    std::size_t lastRealRows(int slot) const;
    std::size_t lastTriangles(int slot) const;
    std::size_t lastPixels(int slot) const;
    double worstPaintMs(int slot) const;
    // An upper bound of the bytes the live slot's history, grid and depth buffer hold at its present size.
    std::size_t bytesHeld(int slot) const;

private:
    struct Run;
    std::array<PaneChoice, kPaneSlots> choice_{};
    std::array<scene3d::Camera, kPaneSlots> camera_{};
    std::array<int, kPaneSlots> wellW_{}, wellH_{};
    std::array<std::unique_ptr<Run>, kPaneSlots> run_;
};

}  // namespace foxsdr::slintview3d
