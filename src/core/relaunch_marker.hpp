// relaunch_marker.hpp - the mark a software-renderer relaunch leaves on its second process.
//
// 0.99.90 merge, engine extraction (docs/engine-merge-0.99.90.md). On master this lived in
// gui/software_gl.{hpp,cpp} and main() read it. Here the claim of the single-instance name is a
// step of process boot (engine/process_boot.cpp, claimInstance), which is the engine library's,
// and the engine library may not reach into gui/: so the one function boot needs - take the mark,
// once, and clear it - lives in core, and gui/software_gl.hpp forwards to it under master's names.
// Everything else about the software renderer (loading Mesa, starting the second process, telling
// the person) stays in gui/software_gl.*: the window application's, and nothing the headless
// engine can reach.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_RELAUNCH_MARKER_HPP
#define CASCADE_CORE_RELAUNCH_MARKER_HPP

#include <cstddef>
#include <string>

namespace cascade::core {

// The variable that marks the second process, holding the first one's process id: the first one
// keeps the primary-instance claim (core/tester_link.hpp) while it waits, so the second is the
// primary instance in all but name.
inline constexpr const char* kSoftwareGlRelaunchEnv = "FOXSDR_SOFTGL_RELAUNCH";

// In the second process, once, in the instance-claim step of process boot: whether this process is
// one, and the first one's id in `parent`. The variable is cleared, so that nothing this process
// starts inherits it. Always false off Windows (there is no relaunch there).
bool takeSoftwareGlRelaunchMarker(std::string& parent);

// ---------------------------------------------------------------------------
// WHY THE FIRST PROCESS GAVE UP ON THE GRAPHICS DRIVER (0.99.118, fix lane E, cause 9)
// ---------------------------------------------------------------------------
// The `softgl` issue report is written by the SECOND process, which never saw why the first one handed over. The first one names the reason in a second
// variable next to the mark, as ONE WORD OF A FIXED LIST - never free text, never a driver's message - and the second logs it. A word not on the list
// is dropped (the variable is only ever read through parseSoftwareGlReason).
inline constexpr const char* kSoftwareGlReasonEnv = "FOXSDR_SOFTGL_WHY";

enum class SoftwareGlReason {
    Unknown,             // no reason was handed over
    ApiUnavailable,      // GLFW_API_UNAVAILABLE: no OpenGL driver at all (the original field case: only Windows' own GDI renderer)
    VersionUnavailable,  // GLFW_VERSION_UNAVAILABLE
    FormatUnavailable,   // GLFW_FORMAT_UNAVAILABLE
    OldOpenGl,           // the driver's OpenGL is older than 3.0
};
const char* softwareGlReasonCode(SoftwareGlReason r);         // "api-unavailable", "version-unavailable", "format-unavailable", "old-opengl", "unknown"
SoftwareGlReason parseSoftwareGlReason(const char* code);     // anything off the list is Unknown

// In the second process: the reason the first one handed over (read, validated and cleared by takeSoftwareGlRelaunchMarker); Unknown when none.
SoftwareGlReason softwareGlRelaunchReason();

// ---------------------------------------------------------------------------
// THE GRAPHICS-FAULT MARKER (0.99.118, fix lane E, cause 4)
// ---------------------------------------------------------------------------
// The software renderer is used when the window cannot be made or OpenGL is older than 3.0. A graphics driver that crashes MINUTES into a session (four
// 0.99.117 reports: ig11icd64, igxelpicd64, ig9icd64 on Intel iGPUs, all Microsoft Store installs that run cascade.exe) was remembered by nothing, so the
// same PC crashed again at every start. When the crash handler sees that the faulting module is a graphics-card vendor's driver (isGraphicsDriverModule)
// it leaves this small file in FoxSDR's per-machine folder (the diagnostics base folder, %LOCALAPPDATA%\FoxSDR, not the roaming settings), and the
// next start - of either program - draws without the graphics card and says so once.
//
// A FREEZE INSIDE THE DRIVER LEAVES IT TOO (0.99.119, fix lane H3): the classic window's watchdog writes the same file when the stalled window thread's top
// frame is in such a driver, and takes it back if that was the session's first and the window comes back (HangWatchdog::setGraphicsFaultMarkerPath). The new
// window has no freeze watchdog of its own, so it reads the marker and never writes one for a freeze.
//
// WHAT IT HOLDS: the driver module's FILE NAME, how many such crashes and freezes there have been, the module's PE time stamp and image size at the time (to see a
// driver update), and whether the person has been told. No path, no machine name, no user name; it is never sent.
//
// HOW IT CLEARS (it must not trap a PC on slow graphics for ever): (1) a driver update - the module on disk (System32\<name>) no longer has the time
// stamp and size the marker holds; (2) the person's own switch: FOXSDR_GL=hardware clears it at that start (and the graphics card is used; a crash
// again writes it again); (3) deleting the file. FOXSDR_GL=software changes nothing about it.
//
// A crash writes it from the crash handler: allocation-free there (crash_handler.cpp formats the same text by hand; parse/render here are the healthy-path twins,
// and tests/test_crash_capture.cpp proves a handler-written file parses).
inline constexpr const char* kGraphicsFaultMarkerName = "graphics-fault.txt";

struct GraphicsFaultMarker {
    bool present = false;          // a readable marker with a driver module name
    std::string module;            // the driver's file name, e.g. "ig11icd64.dll"
    unsigned long count = 0;       // crashes and freezes in a graphics driver recorded
    unsigned long stamp = 0;       // PE TimeDateStamp of the module when it faulted; 0 = not read
    unsigned long imageSize = 0;   // its SizeOfImage; 0 = not read
    bool noticeShown = false;      // the person has been told
};

// diagBaseDir() + the marker's name; empty when there is no per-machine folder.
std::string graphicsFaultMarkerPath();
// The five-line text form; a text that is not a marker, or names a module that is not a plain "<name>.dll", is not present.
GraphicsFaultMarker parseGraphicsFaultMarker(const std::string& text);
std::string renderGraphicsFaultMarker(const GraphicsFaultMarker& m);
// Healthy path only (allocates, opens files).
GraphicsFaultMarker readGraphicsFaultMarker(const std::string& path);
bool writeGraphicsFaultMarker(const std::string& path, const GraphicsFaultMarker& m);
void clearGraphicsFaultMarker(const std::string& path);

// The driver module as it is on disk now: found, and its PE time stamp and image size. `parseDriverImage` is the pure half (the first bytes of the file).
struct DriverIdentity {
    bool found = false;
    unsigned long stamp = 0;
    unsigned long imageSize = 0;
};
DriverIdentity parseDriverImage(const unsigned char* bytes, std::size_t size);
DriverIdentity readDriverIdentity(const std::string& module);   // System32\<module>; not found elsewhere (Windows only)

// What the person asked for with FOXSDR_GL (a wanted software renderer is not undone, a wanted graphics card is).
enum class GlChoice { Unset, Software, Hardware };

enum class GraphicsStartRule {
    NotRemembered,      // no marker: nothing changes
    Remembered,         // a driver crash is remembered: start on the software renderer
    DriverChanged,      // the driver on disk is not the one that crashed: the marker is cleared, the graphics card is tried again
    ChoseHardware,      // FOXSDR_GL=hardware: the marker is cleared, the graphics card is used
    ChoseSoftware,      // FOXSDR_GL=software: software anyway; the marker is left as it is and nothing is said
};
struct GraphicsStartDecision {
    GraphicsStartRule rule = GraphicsStartRule::NotRemembered;
    bool software = false;      // start on the software renderer because of the marker
    bool clearMarker = false;
    bool showNotice = false;    // say it, once (the marker's `notice` is then set)
};
GraphicsStartDecision decideGraphicsStart(const GraphicsFaultMarker& m, const DriverIdentity& now, GlChoice choice);

// The log line for a decision (fixed words, the module's file name and the count; no path); empty when there is nothing to say (no marker, FOXSDR_GL=software).
std::string graphicsStartLine(const GraphicsStartDecision& d, const GraphicsFaultMarker& m);

// THE NOTICE the person reads once (English only, like the window-failed message: it is shown before there is a window, a font or a language chosen,
// and by both programs). `module` is the driver's file name.
std::string graphicsNoticeTitle();
std::string graphicsNoticeText(const std::string& module);

// The marker after the person has been told (written back by the caller).
inline GraphicsFaultMarker withNoticeShown(GraphicsFaultMarker m) {
    m.noticeShown = true;
    return m;
}

}  // namespace cascade::core

#endif  // CASCADE_CORE_RELAUNCH_MARKER_HPP
