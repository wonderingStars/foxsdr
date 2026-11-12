// page_geometry.hpp - the two size decisions AppWindow::beginPage makes about
// a torn-off page, pulled out so they can be checked without an ImGui frame.
//
// WHY THIS FILE EXISTS. A page's body is only drawn when the window is big
// enough to hold one: beginPage falls back to a bare brass strip below 80 px
// in either direction, and the well child is skipped when the inset leaves it
// under 8 px. Nothing used to stop a page being dragged to exactly that, and
// the resize grip on these windows is deliberately invisible - so a beta
// tester dragged the ACARS printer down to its title strip and could not get
// it back ("somehow I messed up the window size of the ACARS printer and
// cannot get it back", 2026-09-09). The floor below and the reset generation
// below are the two halves of the answer: one stops it happening, the other
// gets an already-wrong window back.
//
// Same split as core/tune_control.hpp: WHAT the geometry should be is decided
// here, in functions with no ImGui in them; HOW it is applied stays in
// beginPage.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_PAGE_GEOMETRY_HPP
#define CASCADE_GUI_PAGE_GEOMETRY_HPP

#include <cstdint>

namespace cascade::gui {

// THE FLOOR A PAGE CANNOT BE DRAGGED UNDER. 80 x 80 is where beginPage stops
// drawing a body at all; these are that cut-off plus enough window left over
// to take hold of an edge and drag it back out again. They are one pair of
// numbers because the live window constraint and the remembered restore
// rectangle must agree - a window held at 240 x 140 that restores to 300 x 30
// would put the user straight back in the trap.
inline constexpr float kPageMinW = 240.0f;
inline constexpr float kPageMinH = 140.0f;

// Clamp a remembered page size up to the floor. Used on PageChrome::restoreW /
// restoreH, which are copied off the live window when a page is rolled up or
// maximised: a page that was already too small when its maximise key was
// pressed would otherwise restore just as small.
inline void clampPageSize(float& w, float& h) {
    if (!(w >= kPageMinW)) { w = kPageMinW; }  // NaN-safe: !(NaN >= x) is true
    if (!(h >= kPageMinH)) { h = kPageMinH; }
}

// THE BREATHING SPACE A PAGE OPENED INSIDE THE MAIN WINDOW LEAVES AROUND
// ITSELF, so the main window's own frame and rail are still visible behind it
// and the page reads as a page rather than as a takeover.
inline constexpr float kPageInsideMargin = 24.0f;

// WHERE A PAGE OPENS WHEN IT OPENS INSIDE THE MAIN WINDOW.
//
// The alternative - the stagger slots placeFeatureWindow uses - puts a page a
// couple of hundred pixels PAST the main window's right edge, which on a
// single monitor with the application maximised is off the screen entirely.
// The demod scope refused that arrangement for a page that is WATCHED while
// you work; the plugin store refuses it for a simpler reason, which is that a
// user who presses a key on the rail and sees nothing appear has been told
// nothing at all.
//
// Centred, and never larger than the viewport less a margin on each side - and
// never under the drag floor either, because a viewport smaller than the floor
// is a real state (a page opened while the main window is a sliver) and a
// window sized to nothing is the trap kPageMinW exists to prevent.
//
// Pure arithmetic on four numbers in, four out: no ImGui, so the decision can
// be checked without a frame.
inline void pageOpenInside(float vpX, float vpY, float vpW, float vpH, float wantW,
                           float wantH, float& x, float& y, float& w, float& h) {
    const float maxW = vpW - kPageInsideMargin * 2.0f;
    const float maxH = vpH - kPageInsideMargin * 2.0f;
    w = wantW;
    h = wantH;
    if (!(w <= maxW)) { w = maxW; }  // NaN-safe, and shrinks an oversized page
    if (!(h <= maxH)) { h = maxH; }
    clampPageSize(w, h);
    // A page wider than what is left is pinned to the viewport's own corner
    // rather than centred off the left edge of it.
    x = vpX + (vpW - w) * 0.5f;
    y = vpY + (vpH - h) * 0.5f;
    if (!(x >= vpX)) { x = vpX; }
    if (!(y >= vpY)) { y = vpY; }
}

// THE STEP BETWEEN PAGES OPENED INSIDE THE MAIN WINDOW ONE AFTER ANOTHER, so
// two that open together do not land exactly on top of each other and hide
// the first one's rail. The same 34 px step the map pages and
// AppWindow::separateWindowAnchor use.
inline constexpr float kPageInsideStagger = 34.0f;

// pageOpenInside, STEPPED DOWN AND RIGHT by `slot` times kPageInsideStagger
// (slot 0 is exactly pageOpenInside's centred rectangle) and then held so the
// WHOLE page is still inside the viewport. Held rather than wrapped: a slot
// large enough to push the page off the edge ends flush against the corner,
// which is a stack of pages the user can see and drag apart, where a position
// past the edge is a window with nothing but its 19 px margin showing (the
// Decoder output window's field report, df5aff7da93dc88c).
//
// The viewport's own corner wins over the far edge, as it does in
// pageOpenInside: a page wider than the viewport has its rail at the corner.
inline void pageOpenInsideStaggered(float vpX, float vpY, float vpW, float vpH, float wantW,
                                    float wantH, int slot, float& x, float& y, float& w,
                                    float& h) {
    pageOpenInside(vpX, vpY, vpW, vpH, wantW, wantH, x, y, w, h);
    if (slot <= 0) { return; }
    const float step = kPageInsideStagger * static_cast<float>(slot);
    x += step;
    y += step;
    const float maxX = vpX + vpW - w;
    const float maxY = vpY + vpH - h;
    if (!(x <= maxX)) { x = maxX; }  // NaN-safe, as above
    if (!(y <= maxY)) { y = maxY; }
    if (!(x >= vpX)) { x = vpX; }
    if (!(y >= vpY)) { y = vpY; }
}

// A PAGE THAT WAS ITS OWN WINDOW, FOLDED INTO THE MAIN ONE.
//
// When the graphics driver refuses a second window part-way through a session
// (GLFW 65543, "WGL: Failed to create OpenGL context"), separate windows go off
// for the rest of it and every torn-off page is drawn inside the main window -
// at the position it had beside it, now read relative to the main window. A map
// that had opened past the main window's right edge landed at (1142,-15) in a
// 1282 x 745 main window: 140 px of it showing, its rail above the top edge, so
// it could neither be seen nor dragged back. A tester saw exactly that as "the
// ADS-B map closes when I try to interact with it" (2026-10-27). A page OPENED
// while separate windows are off meets the same edge, because every page opens
// overhanging the main window's right edge on purpose (separateWindowAnchor).
//
// A page already wholly inside the viewport is left where it is and the answer
// is false: this is a rescue, not a layout. Otherwise it is held to the
// viewport less kPageInsideMargin on each side (never under the drag floor) and
// moved the LEAST distance that puts all of it inside that margin, so it stays
// against the edge it was nearest instead of jumping to the centre. When even
// the floor is wider or taller than that, the viewport's own corner wins, as it
// does in pageOpenInside.
inline bool pageFitInside(float vpX, float vpY, float vpW, float vpH, float& x, float& y,
                          float& w, float& h) {
    if (x >= vpX && y >= vpY && x + w <= vpX + vpW && y + h <= vpY + vpH) { return false; }
    const float maxW = vpW - kPageInsideMargin * 2.0f;
    const float maxH = vpH - kPageInsideMargin * 2.0f;
    if (!(w <= maxW)) { w = maxW; }  // NaN-safe, as above
    if (!(h <= maxH)) { h = maxH; }
    clampPageSize(w, h);
    const float hiX = vpX + vpW - kPageInsideMargin - w;
    const float hiY = vpY + vpH - kPageInsideMargin - h;
    if (!(x <= hiX)) { x = hiX; }
    if (!(y <= hiY)) { y = hiY; }
    if (!(x >= vpX + kPageInsideMargin)) { x = vpX + kPageInsideMargin; }
    if (!(y >= vpY + kPageInsideMargin)) { y = vpY + kPageInsideMargin; }
    if (!(w <= maxW)) { x = vpX; }
    if (!(h <= maxH)) { y = vpY; }
    return true;
}

// WHETHER THIS PAGE STILL OWES THE USER A RE-PLACEMENT, and the counter that
// makes it happen exactly once.
//
// "Reset window sizes" on the fitted-modules window bumps one generation
// counter for the whole application; each page carries the generation it last
// acted on. A page whose counter is behind is re-placed on its next frame and
// then agrees again - which is what makes this work for a page that is not
// even being drawn when the key is pressed: it catches up whenever it is next
// opened, rather than needing to be found and told.
inline bool pageNeedsReset(std::uint32_t& seenGen, std::uint32_t currentGen) {
    if (seenGen == currentGen) { return false; }
    seenGen = currentGen;
    return true;
}

// THE CORNER GRIP A PAGE CAN BE RESIZED BY, and one a user can find (0.99.16).
// ImGui's own resize zones are still there, but they are a 4 px band on each
// edge and a corner grip the cabinet draws transparent, and a near miss lands
// on the page's body - which MOVES the window. "It needs to be able to resize
// the window" was a user who had tried. This grip is a square covering the
// cabinet's bottom-right margin plus a little of the corner of the well.
// `margin` is the cabinet margin drawCabinet reported.
inline float pageGripSize(float margin) { return margin + 10.0f; }

// The size a grip drag asks for: the size the page had when the drag began,
// plus how far the pointer has moved since, held to the page floor.
inline void pageGripResize(float startW, float startH, float dx, float dy, float& w, float& h) {
    w = startW + dx;
    h = startH + dy;
    clampPageSize(w, h);
}

// THE HARD CEILING ON A PAGE'S OWN CONTROL DECK, when that page has one: the
// deck may never claim more than half of the body it was handed, because the
// other half is the reason the page exists - the module list, the map, the
// scope, whatever the deck is a set of controls FOR.
//
// Written down here, ImGui-free, because a page's deck had already grown
// silently past this line once before anyone measured it. The PLUGIN STORE's
// upper deck (the ADD ALL key, the state banner and the three control wells)
// came out TALLER THAN THE WHOLE PAGE on the Pixel Tablet emulator at UI
// scale 2.0 - the MODULE LIST and the DATA PLATE were pushed past the bottom
// edge of a face that (until that page's own fix) could not even scroll to
// reach them. See PluginStoreView::upperDeckHeight() and
// tests/test_plugin_store_deck.cpp, which pins a real draw() at both the
// tablet's own body size and a desktop one against exactly this rule.
//
// ONE NUMBER, not a per-page fraction: half is the point at which a "deck"
// stops being a set of controls beside the content and starts being the
// content, so it is the same line for every page that ever measures itself
// against it rather than a figure to be argued down page by page.
inline constexpr float kPageDeckMaxBodyFraction = 0.5f;

// `bodyH` is the page's own body height - whatever a page's draw() was
// handed as `height`, already in that page's own scaled pixels, so the
// caller passes gui::px() figures straight through with nothing further to
// convert.
inline float pageDeckHeightCap(float bodyH) {
    return bodyH * kPageDeckMaxBodyFraction;
}

}  // namespace cascade::gui

#endif  // CASCADE_GUI_PAGE_GEOMETRY_HPP
