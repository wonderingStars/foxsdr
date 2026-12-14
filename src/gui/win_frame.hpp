// win_frame.hpp - the operating system's title bar, taken off the main window,
// and the parts of it that have to be put back by hand when it goes.
//
// WHY THE TITLE BAR GOES. The application is drawn as one instrument: a brass
// cabinet with four screws and the panels sunk into it. Above that cabinet the
// operating system drew its own strip - a white bar with the name of the
// program, a minimise, a maximise and a close - in a style from a different
// decade and a different machine, and the user asked for it to go: "remove all
// the top bars and put the minimise, maximise and close on the metal". So the
// cabinet's own top rail carries the name, engraved, and three brass keys, and
// the window has no frame of its own at all.
//
// WHAT HAS TO BE PUT BACK. A window's title bar is not decoration; it is where
// the window is dragged from, double-clicked to fill the screen, right-clicked
// for its system menu, and where the desktop's own conveniences - snapping to
// an edge, shaking to clear the desktop, the keyboard's Win+arrow - are hooked
// in. Taking the bar off with GLFW_DECORATED alone loses every one of those.
// This module keeps them: the window keeps its sizing frame, its maximise and
// minimise boxes and its system menu, and only the CAPTION is taken off its
// style. The client area is then the ordinary one for that style, computed by
// the operating system as it computes every window's, and WM_NCHITTEST says
// which part of it is the caption: the cabinet's rail, minus its keys.
// Everything else - the move loop, the snap, the resize from the edges, the
// maximise on double-click, the system menu - is the operating system's own
// and is untouched.
//
// WHY NOT THE TEXTBOOK TRICK. 0.78.0 kept WS_CAPTION and answered
// WM_NCCALCSIZE with "the client is the whole window". On a user's laptop
// that came out with the picture shifted up by exactly one caption height and
// every control hit-tested a caption below where it was drawn: some part of
// that display path still sized the picture from the window's style, caption
// and all. A style with no caption in it gives such code nothing to be wrong
// about, which is a better guarantee than any message can give.
//
// THE HIT TEST IS ARITHMETIC, and it is here as a plain function so a test
// can check it without a window: a corner beats a caption, the keys are never
// the caption, and a maximised window has no borders (it cannot be resized and
// its edges are off the screen). The window procedure passes a zero border,
// since the system's own frame answers for the edges before this is asked;
// the border arithmetic is kept for a platform that has no such frame.
//
// WINDOWS ONLY. GLFW has no portable hook for a caption region, and X11 and
// Wayland answer the question in ways this application does not yet speak.
// install() returns false there, the window keeps the frame the desktop gave
// it, and the caller draws no keys - a window with two sets of controls is
// worse than one with the old set.
#pragma once

#include "gui/display_power.hpp"

struct GLFWwindow;

namespace cascade::gui::frame {

// A rectangle in the window's own client pixels, y down.
struct Rect {
    float x0 = 0.0f;
    float y0 = 0.0f;
    float x1 = 0.0f;
    float y1 = 0.0f;
    bool contains(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
    bool empty() const { return !(x1 > x0 && y1 > y0); }
};

// What the draw code tells the hit test each frame: how tall the rail across
// the top is, and where the keys on it sit - the one part of the rail that
// must stay a control rather than a handle.
struct CaptionLayout {
    float railHeight = 0.0f;
    Rect keys;
    Rect control;   // 0.99.121: the mode key at the rail's left (gui/mode_key_layout.hpp), a control and never a handle; empty when the rail has none
};

enum class Zone {
    Client,
    Caption,
    Left,
    Right,
    Top,
    Bottom,
    TopLeft,
    TopRight,
    BottomLeft,
    BottomRight,
};

// Which part of the window a point in client pixels is on.
//
//   - BORDERS FIRST, corners before edges, and `border` pixels deep from every
//     side - a point in the rail's top eight pixels is a resize handle, not a
//     drag handle, exactly as on a framed window.
//   - A MAXIMISED WINDOW HAS NO BORDERS: pass border <= 0 or maximised true.
//   - THE RAIL IS THE CAPTION, except over its keys, which stay Client so the
//     click reaches the key.
//   - Everything else is Client.
Zone hitZone(float x, float y, float width, float height, float border,
             const CaptionLayout& layout, bool maximised);

// WHERE A MAXIMISED WINDOW GOES. A window whose style has no caption is
// maximised by the operating system to the WHOLE monitor, taskbar included -
// the treatment a borderless game window wants, and the wrong one here: on a
// screen with the taskbar at the bottom the lowest rows of the picture sat
// under it, and with the taskbar at the top it was the rail, keys and all,
// that a tester could not see. This is the box a captioned window gets: the
// work area, grown by the invisible sizing frame so that frame parks
// off-screen as it always has. Screen coordinates in, a position relative to
// the monitor's own origin out (which is what WM_GETMINMAXINFO takes); frame
// thicknesses outside 0..64 count as none.
struct Box {
    long x = 0;
    long y = 0;
    long w = 0;
    long h = 0;
};
Box maximisedBox(long monitorX0, long monitorY0, long workX0, long workY0, long workX1,
                 long workY1, long frameLeft, long frameTop, long frameRight, long frameBottom);

// Take the title bar off `window`, keeping the operating system's own move,
// resize, snap, maximise and system-menu behaviour. Returns false, changing
// nothing, where that is not possible - which is every platform but Windows.
bool install(GLFWwindow* window);

// Whether install() succeeded on this window: the draw code draws the keys
// only when it did.
bool installed();

// Where the rail and its keys are this frame, in client pixels.
void setCaptionLayout(const CaptionLayout& layout);

// The layout last set, for the code that draws it and for tests.
CaptionLayout captionLayout();

// HOW MANY TIMES THE DISPLAY HAS CHANGED UNDER THIS WINDOW, counted from the
// window procedure this module already owns.
//
// A monitor switched off, a resolution or scaling change, an adapter switch or
// a remote session taking the desktop over all stall PRESENTATION: the driver's
// SwapBuffers does not return until it has somewhere to present to, and on an
// AMD stack that has been measured at over five seconds - long enough for the
// hang watchdog to file a report against an application that is doing nothing
// wrong (0.96.3, "hang ntdll.dll @ cascade::gui::AppWindow::run", atio6axx.dll).
//
// WM_DISPLAYCHANGE is the notification, and GLFW offers no hook for it - its
// monitor callback fires for a monitor arriving or leaving and not for a mode
// change on one that stays. This module is already subclassing the window
// procedure for the caption, so the message costs one more case there.
//
// A COUNTER RATHER THAN A FLAG, so a caller that reads it once a frame can tell
// "it changed again while I was waiting" from "it has not changed since"; and
// monotonic, so no reader can clear it out from under another. Zero before
// install(), and on every platform but Windows.
unsigned displayChangeCount();

// HOW MANY MODAL WINDOW LOOPS HAVE STARTED UNDER THIS WINDOW (0.99.64): the
// operating system's move-and-size loop, entered when the window is dragged by
// its rail or resized by an edge, and its menu loop, entered by the rail's
// system menu. Both run INSIDE glfwPollEvents - the call does not return until
// the person lets go - so a frame that contains one is as long as the person held
// the window, and nothing in this program was slow (core/frame_timing.hpp: the
// time is a person's, not a frame's). The frame loop reads this before and after
// the pump; a change means the pump held one. Counted from the window procedure
// this module already owns, the way displayChangeCount() is, and monotonic for
// the same reason. Zero before install(), and on every platform but Windows,
// where the window manager moves the window and the pump never waits for it.
unsigned modalLoopCount();

// WHETHER THIS SESSION'S DISPLAY IS ON, OFF OR DIMMED (gui/display_power.hpp), as
// Windows last said through GUID_SESSION_DISPLAY_STATUS. install() registers the
// window for it, and Windows answers with the state at the time of registering;
// the window procedure records each change and passes the message on. Unknown
// before install(), until Windows has said, and on every platform but Windows.
DisplayPower displayPower();

// THE TEST SEAM: delivers a GUID_SESSION_DISPLAY_STATUS notification carrying
// `value` (0 off, 1 on, 2 dimmed) to `window`'s own window procedure, exactly as
// Windows sends one - so a bounded run exercises the real message path without
// a monitor to switch off. Does nothing before install() or off Windows.
void sendDisplayPowerForTest(GLFWwindow* window, unsigned value);

// The operating system's handle for `window` - its HWND on Windows, as a
// pointer so <windows.h> stays out of this header - or null (every other
// platform, or no window). For APIs that need an owner window for a dialog of
// their own: the Microsoft Store's update request (core/store_update.hpp).
void* nativeHandle(GLFWwindow* window);

}  // namespace cascade::gui::frame
