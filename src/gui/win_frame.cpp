// win_frame.cpp - see the header for why the title bar goes and what has to
// be put back when it does.
#include "gui/win_frame.hpp"

#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/breadcrumb.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/session_end_watch.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <GLFW/glfw3.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>

#include <windowsx.h>
#endif

namespace cascade::gui::frame {

namespace {

CaptionLayout g_layout;

// Written by the window procedure (the GUI thread) and read by the frame loop
// on that same thread, but ALSO readable from a diagnostic on another thread,
// so it is atomic rather than a plain unsigned. See displayChangeCount().
std::atomic<unsigned> g_displayChanges{0};

// How many modal window loops have started (0.99.64). See modalLoopCount().
std::atomic<unsigned> g_modalLoops{0};

// The session's display as Windows last reported it. See displayPower().
std::atomic<DisplayPower> g_displayPower{DisplayPower::Unknown};

#ifdef _WIN32
HWND g_hwnd = nullptr;
WNDPROC g_previous = nullptr;

// GUID_SESSION_DISPLAY_STATUS, spelled out from Microsoft's "Power Setting GUIDs"
// page (2B84C20E-AD23-4DDF-93DB-05FFBD7EFCA5) rather than taken from WinNT.h's
// DEFINE_GUID, whose definition only exists in a translation unit that includes
// <initguid.h> first.
const GUID kSessionDisplayStatus = {
    0x2B84C20E, 0xAD23, 0x4DDF, {0x93, 0xDB, 0x05, 0xFF, 0xBD, 0x7E, 0xFC, 0xA5}};

LRESULT CALLBACK frameProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_POWERBROADCAST:
        // THE SESSION'S DISPLAY WENT OFF, ON OR DIM (gui/display_power.hpp), recorded
        // and passed on. A setting this window did not register for, a malformed
        // one, or any other power event is left exactly as it was.
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const auto* s = reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam);
            if (IsEqualGUID(s->PowerSetting, kSessionDisplayStatus) &&
                s->DataLength >= sizeof(DWORD)) {
                DWORD v = 0;
                std::memcpy(&v, s->Data, sizeof v);
                g_displayPower.store(displayPowerFromData(v), std::memory_order_relaxed);
            }
        }
        break;
    case WM_DISPLAYCHANGE:
        // COUNTED AND PASSED ON. See displayChangeCount() in the header: the
        // frames immediately after a display change can legitimately stall
        // inside the driver's present call for seconds, and the application
        // pauses its hang watchdog for a bounded grace when it sees this number
        // move. Nothing is handled here - GLFW and the backend still get the
        // message exactly as before.
        g_displayChanges.fetch_add(1u, std::memory_order_relaxed);
        break;
    case WM_ENDSESSION:
        // THE SESSION IS ENDING (a log off or a shutdown), told to the sentinel
        // and passed on: with wParam TRUE "the Windows session can end any time
        // after all applications have returned from processing this message"
        // (WM_ENDSESSION). Windows then ends the process from outside - nothing
        // after this line is certain to run - and the sentinel, which sees the
        // exit from another process, uses this flag to keep that ending out of
        // the reports it sends (core/sentinel.hpp, class Session). Nothing is
        // handled here: GLFW and the backend still get the message. The sentinel is
        // told, and the run's own record (core/run_mark.hpp) is written before this
        // returns, for the start that finds no report because Windows ended the
        // watcher too (core/session_end_watch.hpp).
        if (wParam != 0) { core::noteWindowsSessionEnding(); }
        break;
    case WM_ENTERSIZEMOVE:
    case WM_ENTERMENULOOP:
        // COUNTED AND PASSED ON. See modalLoopCount() in the header: these are
        // sent from INSIDE the operating system's own loop, which does not return
        // until the person lets go of the window or closes the menu.
        g_modalLoops.fetch_add(1u, std::memory_order_relaxed);
        // AND TOLD TO THE SENTINEL (core/breadcrumb.hpp, kUserPaced): from here
        // until the loop ends the window draws nothing and nothing is wrong, so
        // an ending in that time is not "the window had stopped drawing".
        core::breadcrumb::setActivity(core::breadcrumb::kUserPaced, true);
        break;
    case WM_EXITSIZEMOVE:
    case WM_EXITMENULOOP:
        // The person has let go. Not counted - modalLoopCount() counts loops, and
        // one loop is one ENTER - and passed on like the rest.
        core::breadcrumb::setActivity(core::breadcrumb::kUserPaced, false);
        break;
    case WM_NCHITTEST: {
        // THE FRAME ANSWERS FIRST. The window keeps a real, if invisible,
        // sizing frame, so the operating system's own hit test already knows
        // an edge from a corner, and ImGui's backend underneath it answers
        // HTTRANSPARENT for a viewport that wants no input. Only a point the
        // system calls CLIENT is ours to reconsider: on the rail it is the
        // caption, unless it is on one of the rail's keys.
        const LRESULT below = CallWindowProcW(g_previous, hwnd, msg, wParam, lParam);
        if (below != HTCLIENT) { return below; }
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &pt);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const Zone zone =
            hitZone(static_cast<float>(pt.x), static_cast<float>(pt.y),
                    static_cast<float>(rc.right), static_cast<float>(rc.bottom), 0.0f, g_layout,
                    IsZoomed(hwnd) != FALSE);
        return zone == Zone::Caption ? HTCAPTION : HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
        // THE WORK AREA, NOT THE SCREEN. GLFW's handler below fills the
        // minimum tracking size and, for a window it considers decorated,
        // nothing else - so the system's own default applied, and for a style
        // with no caption that default is the whole monitor (measured here:
        // a client 1440 tall on a 1392 work area, the bottom 48 px under the
        // taskbar). The box is measured from the window as it stands - the
        // frame the system actually gave it - so it is exact at any DPI.
        const LRESULT below = CallWindowProcW(g_previous, hwnd, msg, wParam, lParam);
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        RECT wr{};
        RECT cr{};
        POINT origin{0, 0};
        if (mon != nullptr && GetMonitorInfoW(mon, &mi) && GetWindowRect(hwnd, &wr) &&
            GetClientRect(hwnd, &cr) && ClientToScreen(hwnd, &origin)) {
            const Box box = maximisedBox(mi.rcMonitor.left, mi.rcMonitor.top, mi.rcWork.left,
                                         mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom,
                                         origin.x - wr.left, origin.y - wr.top,
                                         wr.right - (origin.x + cr.right),
                                         wr.bottom - (origin.y + cr.bottom));
            MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMaxPosition.x = box.x;
            mmi->ptMaxPosition.y = box.y;
            mmi->ptMaxSize.x = box.w;
            mmi->ptMaxSize.y = box.h;
        }
        return below;
    }
    case WM_NCLBUTTONDOWN:
        // A DOUBLE-CLICK ON THE RAIL FILLS THE SCREEN, or restores it, as a
        // title bar's does. The system would send WM_NCLBUTTONDBLCLK for that
        // - but only to a window class registered with CS_DBLCLKS, which
        // GLFW's is not, so the second click is recognised here: within the
        // desktop's double-click time and distance of the last press on the
        // caption. (`near` is a Windows macro; hence `nearby`.)
        if (wParam == HTCAPTION) {
            static DWORD lastTime = 0;
            static POINT lastAt{0, 0};
            const DWORD now = GetMessageTime();
            const POINT at{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            const bool quick = lastTime != 0 && (now - lastTime) <= GetDoubleClickTime();
            const bool nearby = std::abs(at.x - lastAt.x) <= GetSystemMetrics(SM_CXDOUBLECLK) &&
                                std::abs(at.y - lastAt.y) <= GetSystemMetrics(SM_CYDOUBLECLK);
            if (quick && nearby) {
                lastTime = 0;
                PostMessageW(hwnd, WM_SYSCOMMAND,
                             static_cast<WPARAM>(IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE), 0);
                return 0;
            }
            lastTime = now;
            lastAt = at;
        }
        break;
    case WM_NCRBUTTONUP:
        // THE SYSTEM MENU, on a right-click of the rail, exactly where a
        // framed window offers it. The items are enabled by state so the menu
        // does not offer to maximise a window that already is.
        if (wParam == HTCAPTION) {
            HMENU menu = GetSystemMenu(hwnd, FALSE);
            if (menu != nullptr) {
                const bool zoomed = IsZoomed(hwnd) != FALSE;
                EnableMenuItem(menu, SC_RESTORE, zoomed ? MF_ENABLED : MF_GRAYED);
                EnableMenuItem(menu, SC_MAXIMIZE, zoomed ? MF_GRAYED : MF_ENABLED);
                EnableMenuItem(menu, SC_SIZE, zoomed ? MF_GRAYED : MF_ENABLED);
                EnableMenuItem(menu, SC_MOVE, zoomed ? MF_GRAYED : MF_ENABLED);
                EnableMenuItem(menu, SC_MINIMIZE, MF_ENABLED);
                const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                               GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), 0,
                                               hwnd, nullptr);
                if (cmd != 0) { PostMessageW(hwnd, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0); }
            }
            return 0;
        }
        break;
    default:
        break;
    }
    return CallWindowProcW(g_previous, hwnd, msg, wParam, lParam);
}
#endif  // _WIN32

}  // namespace

Zone hitZone(float x, float y, float width, float height, float border,
             const CaptionLayout& layout, bool maximised) {
    if (!(width > 0.0f) || !(height > 0.0f)) { return Zone::Client; }
    if (x < 0.0f || y < 0.0f || x >= width || y >= height) { return Zone::Client; }
    if (!maximised && border > 0.0f) {
        const bool left = x < border;
        const bool right = x >= width - border;
        const bool top = y < border;
        const bool bottom = y >= height - border;
        if (top && left) { return Zone::TopLeft; }
        if (top && right) { return Zone::TopRight; }
        if (bottom && left) { return Zone::BottomLeft; }
        if (bottom && right) { return Zone::BottomRight; }
        if (left) { return Zone::Left; }
        if (right) { return Zone::Right; }
        if (top) { return Zone::Top; }
        if (bottom) { return Zone::Bottom; }
    }
    if (y < layout.railHeight) {
        if (!layout.keys.empty() && layout.keys.contains(x, y)) { return Zone::Client; }
        return Zone::Caption;
    }
    return Zone::Client;
}

Box maximisedBox(long monitorX0, long monitorY0, long workX0, long workY0, long workX1,
                 long workY1, long frameLeft, long frameTop, long frameRight, long frameBottom) {
    const auto sane = [](long f) { return (f >= 0 && f <= 64) ? f : 0L; };
    frameLeft = sane(frameLeft);
    frameTop = sane(frameTop);
    frameRight = sane(frameRight);
    frameBottom = sane(frameBottom);
    Box b;
    b.x = workX0 - monitorX0 - frameLeft;
    b.y = workY0 - monitorY0 - frameTop;
    b.w = (workX1 - workX0) + frameLeft + frameRight;
    b.h = (workY1 - workY0) + frameTop + frameBottom;
    return b;
}

bool install(GLFWwindow* window) {
#ifdef _WIN32
    if (window == nullptr) { return false; }
    if (g_hwnd != nullptr) { return true; }
    HWND hwnd = glfwGetWin32Window(window);
    if (hwnd == nullptr) { return false; }
    // THE CAPTION COMES OFF THE WINDOW'S STYLE, and nothing else changes.
    //
    // 0.78.0 kept WS_CAPTION and answered WM_NCCALCSIZE with "the client is
    // the whole window", which is the textbook way to hide a frame - and on
    // one user's machine the picture came out shifted up by exactly a
    // caption's height, every control sitting above the place it was
    // hit-tested, with a dark band where the caption would have been. Some
    // part of that machine's display path still sized the picture from the
    // window's STYLE, caption included, rather than from the client area the
    // window had declared. That cannot be argued with from here, so it is
    // not argued with: the style itself no longer says caption. What is left
    // is a plain resizable window - sizing frame, maximise and minimise
    // boxes, system menu - whose client area is the standard one for that
    // style on every driver, and which the system itself keeps consistent:
    // maximised, it parks the invisible frame off-screen as it does for any
    // window. The rail is made the caption by WM_NCHITTEST alone.
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    const LONG_PTR wanted = (style & ~static_cast<LONG_PTR>(WS_CAPTION)) | WS_THICKFRAME |
                            WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU;
    if (wanted != style) { SetWindowLongPtrW(hwnd, GWL_STYLE, wanted); }
    g_hwnd = hwnd;
    g_previous = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&frameProc)));
    // TOLD WHEN THIS SESSION'S DISPLAY GOES OFF (gui/display_power.hpp), after the
    // procedure above is in place so the state Windows reports on registering
    // reaches it. The registration lives as long as the window; a failure is
    // logged and costs only the pause - the application draws as it always did.
    if (RegisterPowerSettingNotification(hwnd, &kSessionDisplayStatus,
                                         DEVICE_NOTIFY_WINDOW_HANDLE) != nullptr) {
        cascade::core::diagLogf("display: watching this session's display state");
    } else {
        cascade::core::health::noteRecovered(cascade::core::health::Recovered::DisplayWatch);
        cascade::core::diagLogf(
            "display: could not watch this session's display state (error %lu) - drawing "
            "continues while the screen is off",
            GetLastError());
    }
    // Recompute the frame NOW, through the system's own WM_NCCALCSIZE for
    // the new style, rather than on the next move or resize.
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    // AND THEN A REAL RESIZE, one pixel out and back. The frame change above
    // grows the client into the old caption without moving the window, and
    // a tester's machine kept presenting the picture where the smaller
    // client had been until the window was resized by hand - the top of the
    // picture above the window, every click landing below its control. A
    // resize is what put it right for them, so a resize is what happens
    // here, before anything is shown.
    {
        RECT wr{};
        GetWindowRect(hwnd, &wr);
        const int w = wr.right - wr.left;
        const int h = wr.bottom - wr.top;
        const UINT flags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE;
        SetWindowPos(hwnd, nullptr, 0, 0, w, h + 1, flags);
        SetWindowPos(hwnd, nullptr, 0, 0, w, h, flags);
    }
    // THE GEOMETRY, ON RECORD. A report of controls that do not sit where
    // they are drawn is a geometry question, and these are the numbers that
    // answer it: what the window is, what the system says its client is, and
    // the DPI the frame was sized for.
    {
        RECT wr{};
        RECT cr{};
        POINT origin{0, 0};
        GetWindowRect(hwnd, &wr);
        GetClientRect(hwnd, &cr);
        ClientToScreen(hwnd, &origin);
        cascade::core::diagLogf(
            "frame: caption removed; window %ld,%ld %ldx%ld client %ldx%ld at %ld,%ld dpi %u",
            wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, cr.right, cr.bottom,
            origin.x, origin.y, GetDpiForWindow(hwnd));
    }
    return true;
#else
    (void)window;
    return false;
#endif
}

bool installed() {
#ifdef _WIN32
    return g_hwnd != nullptr;
#else
    return false;
#endif
}

void setCaptionLayout(const CaptionLayout& layout) { g_layout = layout; }

CaptionLayout captionLayout() { return g_layout; }

unsigned displayChangeCount() { return g_displayChanges.load(std::memory_order_relaxed); }

unsigned modalLoopCount() { return g_modalLoops.load(std::memory_order_relaxed); }

DisplayPower displayPower() { return g_displayPower.load(std::memory_order_relaxed); }

void sendDisplayPowerForTest(GLFWwindow* window, unsigned value) {
#ifdef _WIN32
    if (window == nullptr || g_hwnd == nullptr) { return; }
    HWND hwnd = glfwGetWin32Window(window);
    if (hwnd != g_hwnd) { return; }
    // POWERBROADCAST_SETTING ends in a one-byte Data array; the DWORD it carries
    // runs past it, so the block is sized for the header plus the DWORD.
    std::vector<unsigned char> block(offsetof(POWERBROADCAST_SETTING, Data) + sizeof(DWORD));
    auto* s = reinterpret_cast<POWERBROADCAST_SETTING*>(block.data());
    s->PowerSetting = kSessionDisplayStatus;
    s->DataLength = sizeof(DWORD);
    const DWORD v = value;
    std::memcpy(s->Data, &v, sizeof v);
    SendMessageW(hwnd, WM_POWERBROADCAST, PBT_POWERSETTINGCHANGE,
                 reinterpret_cast<LPARAM>(block.data()));
#else
    (void)window;
    (void)value;
#endif
}

void* nativeHandle(GLFWwindow* window) {
#ifdef _WIN32
    return window != nullptr ? static_cast<void*>(glfwGetWin32Window(window)) : nullptr;
#else
    (void)window;
    return nullptr;
#endif
}

}  // namespace cascade::gui::frame
