// ui_scale.hpp - ONE INTERFACE SCALE FACTOR, S, that every hard-coded layout
// pixel and every drawn font size is routed through, so the whole bench grows
// or shrinks together instead of drifting apart the way a font-only raise
// always has (see gui/fonts.hpp's own history of chasing kMenuWidth and the
// frequency axis pitch across three separate size increases).
//
// WHY THIS EXISTS. A tester on a 4K monitor: "I am having trouble seeing it
// on a big 4k monitor. The fonts are too small. I tried other settings in the
// View tab but couldn't make it bigger." There was no such setting. GLFW
// already makes this process per-monitor DPI aware (win32_init.c calls
// SetProcessDpiAwarenessContext itself during glfwInit — nothing in this
// application needs to ask for that), so on a 4K panel at Windows' own 150%
// or 200% scaling the window already renders at full native resolution with
// no OS stretching; it is simply a small window on a very big, very sharp
// screen, and until now nothing in the product read Windows' own scale
// number or offered a way to override it.
//
// THE MODEL. S is the product of two independent things, and a user's own
// choice always wins where they have made one:
//
//   - "auto" (the default): S follows the MONITOR the window is currently
//     on, continuously — GLFW's content-scale callback fires on every DPI
//     change, including one from being dragged to a different monitor, and
//     S becomes exactly dpi/96 with no snapping. On an ordinary 96 dpi
//     (100%) monitor this is exactly 1.0f, bit-for-bit, which is the whole
//     of the "must not change anything at S=1.0" guarantee: nothing else in
//     this file, or in any caller, can introduce drift at that value because
//     every scaled quantity is a plain multiply by a float that IS 1.0f.
//
//   - a fixed choice — 100/125/150/175/200/250 percent, offered in Display
//     settings as "Interface size" (the View tab a tester actually opened;
//     Display is the first section of SYSTEM since 0.99.74) and by
//     Ctrl+=/Ctrl+-/Ctrl+0 — pins S to that value on every monitor,
//     ignoring what Windows reports. This is the override the tester asked
//     for: "allow people to increase the size of the font" when Windows'
//     own number is not what they want, or is not being read correctly by
//     whatever compositor they are running.
//
// WHAT S DRIVES. Two kinds of quantity, and there is no third:
//
//   - A FONT SIZE passed to PushFont/CalcTextSizeA. Dear ImGui 1.92 draws a
//     loaded face at ANY requested size with no atlas cost (gui/fonts.hpp's
//     own header says so) — it is genuinely rasterised at that size, not
//     stretched — so multiplying the size argument by S is the whole of
//     "rebuilt at size*S, not blurry FontGlobalScale": fonts::uiPx() and its
//     three siblings below are that multiplication, done in one place so a
//     call site can never scale a size argument by hand and get it wrong.
//
//   - A HARD-CODED LAYOUT PIXEL that is not derived from a font size at all
//     — a column width, a key inset, an axis tick pitch, a window's minimum
//     size. px() is that multiplication. Everything ImGui derives from its
//     own style (WindowPadding, ScrollbarSize, ItemSpacing...) is scaled a
//     different way, once, by ImGui::GetStyle().ScaleAllSizes(S) against a
//     saved un-scaled snapshot (gui/app_window.cpp, applyPendingUiScale) —
//     never by px(), which would double it.
//
// PURE ARITHMETIC, NO ImGui AND NO WIN32 TYPES, for the same reason
// gui/app_window.hpp's rail geometry is pure: this header is included from
// that header and from test files that construct none of either.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_UI_SCALE_HPP
#define CASCADE_GUI_UI_SCALE_HPP

#include <algorithm>
#include <string>

namespace cascade::gui::uiscale {

// The fixed choices offered in Display settings and by Ctrl+=/Ctrl+-, as
// whole percent. Widest first is not required; kept ascending because that is
// the order the combo and the keyboard step through it in.
inline constexpr int kSteps[] = {100, 125, 150, 175, 200, 250};
inline constexpr int kStepCount = static_cast<int>(sizeof(kSteps) / sizeof(kSteps[0]));

// The config string for "follow the monitor" — AppConfig::interfaceScale's
// default, mirroring "auto" for languageSetting (core/i18n.hpp).
inline constexpr const char* kAuto = "auto";

// The offered step nearest `rawPercent`, clamped to the table's own ends. Pure
// so a test can pin it without a display; used only where a UI genuinely needs
// to snap to a step (Ctrl+= stepping up from an arbitrary "auto" value) — the
// "auto" scale itself is never snapped, see effectiveScale().
int nearestStep(int rawPercent);

// dpi/96 as a whole percent, rounded to the nearest integer: what "100%",
// "125%" etc. mean on a monitor reporting `dpi`. dpi == 0 is treated as 96
// (undetected, i.e. unscaled) rather than dividing by zero.
int dpiToPercent(unsigned dpi);

// `raw`, if it names "auto" or one of kSteps as decimal text ("125"); "auto"
// otherwise. A hand-edited config, or one written by a build that offered a
// step this one does not, degrades to auto rather than refusing to start or
// silently freezing on a percentage nothing here recognises.
std::string normalizeChoice(const std::string& raw);

// The scale factor `choice` resolves to when the monitor the window is on
// reports `monitorDpi` (96 = no Windows scaling, i.e. 100%). This is the
// entire rule in one pure function:
//   effectiveScale("auto", 96)  == 1.0f   exactly (the S=1 guarantee)
//   effectiveScale("auto", 144) == 1.5f   (a 150%-scaled monitor, followed)
//   effectiveScale("200", 96)   == 2.0f   (the user's own choice, any monitor)
float effectiveScale(const std::string& choice, unsigned monitorDpi);

// --- live state --------------------------------------------------------------
//
// One process-wide value, read every frame by fonts.cpp's scaled accessors
// and by every draw call site's px(). Set from two independent inputs — the
// user's saved/chosen setting and the monitor the window currently reports —
// either of which can move at runtime (a Display combo pick; a drag between
// monitors, via GLFW's content-scale callback in AppWindow::run).

// Records the user's choice (normalised). No-op, and factor() unchanged, if
// `choice` already normalises to what is already in force.
void setChoice(const std::string& choice);

// Records the monitor's current DPI (0 treated as 96). No-op if unchanged.
void setMonitorDpi(unsigned dpi);

// The live scale factor: effectiveScale(choice(), monitorDpi()), recomputed
// the moment either input changes — never stale between the two calls above
// and a caller reading factor().
float factor();

const std::string& choice();
unsigned monitorDpi();

// True exactly once after factor() has changed, then false again until the
// next change — for a caller (gui/app_window.cpp's applyPendingUiScale) that
// must rebuild something expensive (the ImGui style snapshot) only when the
// number actually moved, the same "dirty between frames" shape gui/fonts.hpp
// already uses for the interface language and theme.
bool consumeChanged();

// A hard-coded layout pixel, scaled by the live factor. v * 1.0f is v,
// bit-exact, for every finite v — the S=1 guarantee extends to every call
// site that uses this rather than its own arithmetic.
float px(float v);

// --- the first-launch window (AppWindow::run) --------------------------------
//
// The window's size and position at startup, before anything is shown. Wants
// `desiredW`x`desiredH` (1280*S x 720*S — see the caller), never smaller than
// `minW`x`minH` (the same floor glfwSetWindowSizeLimits enforces), and never
// LARGER than the monitor's own work area (`areaW`x`areaH` at `areaX`,
// `areaY`) — the work area is the one number here that is not a preference:
// a window bigger than its own screen cannot be dragged smaller to fit it
// (there is nothing past its edges to grab), while one narrower than its
// stated minimum is merely cramped. THE WORK AREA THEREFORE WINS, even over
// the minimum — checked again AFTER the minimum is applied (an Opus review,
// round 5, finding 5). Applying the minimum and stopping there, as round 4
// did, could put the minimum itself back over the area: 200% on a 1366x768
// laptop wants a 1248x800 minimum against a work area of roughly 1366x728
// with the taskbar taken out of it — the old order clamped 1440 down to
// 728, then raised it straight back to 800, twelve pixels past what the
// desktop actually has to give, and nothing ever moved the window to
// compensate (glfwSetWindowSize with no glfwSetWindowPos). An area of 0 (not
// yet known) disables that axis's clamp entirely, matching every existing
// caller's convention. `curX`/`curY` is wherever the window already is (GLFW
// places it before this runs); the result keeps the window's WHOLE rectangle
// inside the work area rather than only resizing it in place.
struct WindowGeometry {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

inline WindowGeometry firstLaunchWindowGeometry(int curX, int curY, int areaX, int areaY,
                                                int areaW, int areaH, int desiredW, int desiredH,
                                                int minW, int minH) {
    int w = desiredW;
    int h = desiredH;
    if (areaW > 0) { w = std::min(w, areaW); }
    if (areaH > 0) { h = std::min(h, areaH); }
    w = std::max(w, minW);
    h = std::max(h, minH);
    // The work area wins even over the minimum just applied - see the note
    // above for why a window that cannot fit both must give up the minimum,
    // not the screen.
    if (areaW > 0) { w = std::min(w, areaW); }
    if (areaH > 0) { h = std::min(h, areaH); }
    int x = curX;
    int y = curY;
    if (areaW > 0) { x = std::clamp(x, areaX, areaX + areaW - w); }
    if (areaH > 0) { y = std::clamp(y, areaY, areaY + areaH - h); }
    return WindowGeometry{x, y, w, h};
}

}  // namespace cascade::gui::uiscale

// ===========================================================================
// THE ANDROID BRANCH'S SCALE (merged 2026-11-11 from origin/android, lane android).
//
// The desktop's own interface-size machinery above (namespace uiscale) and the
// android branch's were written independently, in the same file, for two
// different questions:
//   - uiscale:  the user's choice and the monitor's DPI -> S (desktop).
//   - below:    the largest scale at which the 1280x720 layout still FITS a
//               phone/tablet screen, magnified by the user's own zoom step, and
//               the one px() every layout figure goes through on that platform.
// They live in different namespaces (cascade::gui::uiscale vs cascade::gui),
// share no name, and the desktop never calls setUiScale(), so on the desktop
// gui::px(v) == v bit for bit (gUiScale stays 1.0f). The Android window sets
// it once before the first frame. The android file's own comment, verbatim:
//
// | ui_scale.hpp - HOW BIG THE DESKTOP LAYOUT IS DRAWN ON A SCREEN THAT IS NOT
// | A DESKTOP.
// |
// | WHY THIS IS A DECISION AND NOT A CONSTANT. Every dimension in this interface
// | is a raw pixel count measured against a desktop window: the function rail's
// | column is kMenuWidth = 384 px, the tuning deck needs kDeckMinWindowW = 624 px
// | of client width before its volume dial is clipped away, the faces are
// | lettered at 21/19/20/17 px, and the window the desktop opens is 1280 x 720.
// | Those figures came off a ~96 dpi monitor at arm's length.
// |
// | A phone is neither of those things twice over. It has far MORE pixels than
// | the layout was drawn for (a Pixel 7 is 1080 x 2400 at 420 dpi) and far LESS
// | room, because they are packed at four times the density: drawn 1:1, a rail
// | key comes out about 4 mm across - under the 9 mm Android's own guidance puts
// | on a touch target, so unusable rather than merely small. Drawn at the full
// | density (x2.62 here) the layout is the right SIZE for a finger and no longer
// | FITS: 1080 physical pixels of height is 412 logical pixels at that scale,
// | against a layout that wants 720.
// |
// | So there are two numbers and the answer is between them, which is what this
// | file computes: THE LARGEST SCALE AT WHICH THE WHOLE DESKTOP LAYOUT STILL
// | FITS THE SCREEN, never magnified past the screen's own density (there is no
// | point drawing a 9 mm key as a 15 mm one) and never shrunk below 1:1 (below
// | that the lettering is smaller than it is on a monitor, on a screen held
// | closer, which is the one outcome that helps nobody).
// |
// | PURE ARITHMETIC ON FIVE NUMBERS IN, ONE OUT. No ImGui, no platform, no
// | getenv of its own - the override string is passed in - so the rule can be
// | checked without a phone, which is what tests/test_ui_scale.cpp does.
//
// WIRING NOTE: AppWindow was NOT ported onto PlatformWindow in this merge (see
// docs/android-handoff/README.md), so nothing on the desktop path reads this
// section yet; the android-only files and the instruments' px() calls do.
// ===========================================================================

#include <cstdlib>

namespace cascade::gui {

// THE SIZE THE LAYOUT WAS DRAWN FOR, which is the window src/main.cpp asks
// for: PlatformWindow::CreateInfo's 1280 x 720 defaults. It is deliberately
// NOT kMinWindowW x kMinWindowH (624 x 400) - that pair is the floor below
// which controls are CLIPPED AWAY, not the size at which the interface is
// whole. Fitting to the floor would report "it fits" for a screen on which
// every panel is cramped and scrolling, which is exactly the complaint this
// scale exists to answer.
inline constexpr float kLayoutRefW = 1280.0f;
inline constexpr float kLayoutRefH = 720.0f;

// Never smaller than the desktop's own pixels (see the header note), and
// never larger than any shipping screen's density - a scale above this says
// the configuration is being misread rather than that the screen is enormous.
inline constexpr float kUiScaleMin = 1.0f;
inline constexpr float kUiScaleMax = 4.0f;

// -- THE USER'S OWN MAGNIFICATION -------------------------------------------
//
// THE REPORT (Android tester, through the owner, 2026-09-21): "Much of the
// text is very small -even on a 14-inch display- and cannot be enlarged (I
// wear glasses...)", beside "Adjusting settings via the touchscreen is very
// difficult (even on a 14-inch screen)".
//
// Both follow from fittedUiScale's CAP. The fitted scale is the largest factor
// at which the 1280x720 layout still fits, capped at the screen's own density
// - and a 14-inch tablet at around 160 dpi reports a density of about 1.0, so
// the cap holds the interface at desktop sizes on a screen held at arm's
// length. The cap is right as a DEFAULT (it is what keeps the layout whole)
// and wrong as a limit, because it answers a question about pixels when the
// user's question is about eyes.
//
// So the user gets a multiplier on top of it. 100% is exactly today's
// behaviour, which is what makes this safe to ship: a user who never touches
// it sees no change at all.
inline constexpr int kUiZoomMinPercent = 100;
inline constexpr int kUiZoomMaxPercent = 250;
inline constexpr int kUiZoomStepPercent = 25;

inline int clampUiZoomPercent(int percent) {
    if (percent < kUiZoomMinPercent) { return kUiZoomMinPercent; }
    if (percent > kUiZoomMaxPercent) { return kUiZoomMaxPercent; }
    // Snapped to the step, so a hand-edited config cannot produce a size no
    // key in the interface can return from.
    const int steps = (percent - kUiZoomMinPercent + kUiZoomStepPercent / 2) / kUiZoomStepPercent;
    return kUiZoomMinPercent + steps * kUiZoomStepPercent;
}

// The fitted scale magnified by the user's choice, held inside the same
// absolute ceiling every other scale obeys: past 4x the layout stops being a
// layout, whoever asked for it.
inline float zoomedUiScale(float fitted, int percent) {
    if (!(fitted >= kUiScaleMin)) { fitted = kUiScaleMin; }  // NaN-safe
    const float scaled = fitted * (static_cast<float>(clampUiZoomPercent(percent)) / 100.0f);
    if (!(scaled <= kUiScaleMax)) { return kUiScaleMax; }
    if (!(scaled >= kUiScaleMin)) { return kUiScaleMin; }
    return scaled;
}

// FOXSDR_UI_SCALE, as getenv returns it: null when unset. Out-of-range and
// unparseable values are REFUSED rather than clamped, and refused silently
// enough that a typo cannot make the interface unusable - the caller falls
// back to the fitted scale. Returns 0.0f for "no usable override", which is
// never a legal scale.
inline float uiScaleOverride(const char* env) {
    if (env == nullptr || env[0] == '\0') { return 0.0f; }
    char* end = nullptr;
    const double v = std::strtod(env, &end);
    if (end == env) { return 0.0f; }  // nothing numeric at all
    // NaN fails both comparisons, which is the reading wanted here.
    if (!(v >= static_cast<double>(kUiScaleMin)) ||
        !(v <= static_cast<double>(kUiScaleMax))) {
        return 0.0f;
    }
    return static_cast<float>(v);
}

// THE RULE.
//
//   fbW, fbH      the drawable, in physical pixels (framebufferSize()).
//   densityCap    the screen's own density scale (dpi / 160), which is the
//                 largest magnification worth applying. Values below 1 are
//                 treated as 1: a screen that reports less than the Android
//                 baseline is reporting nothing useful.
//   env           FOXSDR_UI_SCALE, or null.
//
// A valid override wins outright, so the owner can put the fitted scale and
// the density scale side by side on one device without a rebuild.
inline float fittedUiScale(int fbW, int fbH, float densityCap, const char* env) {
    if (const float forced = uiScaleOverride(env); forced > 0.0f) { return forced; }

    // A framebuffer of zero is a window that has not been measured yet; 1:1 is
    // the answer that cannot be wrong in a way that hides the interface.
    if (fbW <= 0 || fbH <= 0) { return kUiScaleMin; }

    const float byWidth = static_cast<float>(fbW) / kLayoutRefW;
    const float byHeight = static_cast<float>(fbH) / kLayoutRefH;
    // The smaller of the two: a layout that fits the width and overflows the
    // height does not fit.
    float scale = byWidth < byHeight ? byWidth : byHeight;

    float cap = densityCap;
    if (!(cap >= kUiScaleMin)) { cap = kUiScaleMin; }  // NaN-safe
    if (!(cap <= kUiScaleMax)) { cap = kUiScaleMax; }
    if (scale > cap) { scale = cap; }
    if (!(scale >= kUiScaleMin)) { scale = kUiScaleMin; }  // NaN-safe
    return scale;
}

// --- THE FACTOR ITSELF, AND THE ONE MULTIPLICATION EVERY LAYOUT NUMBER MAKES -
//
// WHY THE FITTED SCALE WAS NOT ENOUGH ON ITS OWN. The first cut of this file
// computed the scale and handed it to Dear ImGui - ScaleAllSizes for the
// style's padding and spacing, FontScaleDpi for the type - and that scaled
// everything ImGui owns and NOTHING THIS APPLICATION OWNS. The interface is
// dimensioned in its own raw pixel counts: a 160-unit top bar, a 384 px rail
// column, a 126 px meter, a 22 px cabinet rail, a 152 px axis pitch. On the
// tablet emulator at x2 the result was an interface drawn at two sizes at
// once - desktop-sized brass carrying double-sized lettering - and the
// SAMPLE RATE and FRAME TIME meters, whose height is a face plus two lines of
// TEXT, grew past the bar's own unscaled height and were cut off by it.
//
// So there is one factor, set once before the first frame, and every hard
// figure in src/gui is multiplied by it AT THE POINT OF USE through px().
// Nothing is rewritten in scaled units and stored: the constants stay the
// desktop's own, which is what keeps them readable against the design
// reference they were measured from, and what makes px(v) == v exactly - the
// same bits, since multiplying a float by 1.0f is exact - on every desktop
// that does not ask for a scale.
//
// units() is the inverse, for the handful of places that receive a screen
// measurement from ImGui (an item's height, a bar's width) and have to ask a
// pure reference-unit rule about it.
//
// NOT ATOMIC, AND DELIBERATELY. It is written once, on the GUI thread, before
// the first frame; every read is on that same thread while it draws. An
// atomic here would put a fence in the middle of the layout arithmetic of
// every widget on the panel for a value that never changes.
namespace detail {
inline float gUiScale = 1.0f;
}

inline float uiScale() { return detail::gUiScale; }

// Refused rather than clamped outside the legal range, for the same reason
// uiScaleOverride refuses: a scale nobody meant must not quietly become one
// that hides the interface. Out-of-range, NaN and zero all leave 1:1.
inline void setUiScale(float scale) {
    if (!(scale >= kUiScaleMin) || !(scale <= kUiScaleMax)) { return; }
    detail::gUiScale = scale;
}

// A layout figure, in the desktop's own pixels, as it must be drawn here.
inline float px(float units) { return units * detail::gUiScale; }

// A screen measurement, back in the desktop's own pixels, so a pure rule
// written in those units can be asked about it.
inline float units(float pixels) { return pixels / detail::gUiScale; }

}  // namespace cascade::gui


#endif  // CASCADE_GUI_UI_SCALE_HPP
