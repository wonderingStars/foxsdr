// input_script.hpp - a scripted pointer and keyboard for bounded test runs.
// No ImGui.
//
// WHY THIS EXISTS. The patch page's nodes are operated directly - a close key,
// a resize grip, a frequency box on a node's face - and until now the only way
// to exercise that was to drive the operating system's cursor from a harness.
// On this desk that is the owner's own mouse, and a harness has already landed
// clicks on the wrong window more than once. This feeds events straight into
// ImGui's input queue inside the process instead: nothing outside the app is
// touched, and a script can aim at a node by its position ON THE PATCH rather
// than on the screen, so it does not care where the page happened to open.
//
// ONLY IN A BOUNDED --frames RUN (see AppWindow::run), off unless
// FOXSDR_INPUT_SCRIPT names a file, like every other test hook here.
//
// AND NOTHING OUTSIDE REACHES IT (2026-10-01): while a script runs, the real
// mouse and keyboard are dropped from ImGui's queue (applyInputScript), so a
// click on a test window that opened under someone's pointer cannot land in
// the middle of a scripted gesture.
//
// The format, one step per line; '#' starts a comment, except in a text
// step, which types the whole rest of its line - '#' included:
//
//   <frame> world <x> <y>     pointer to patch-canvas (world) coordinates
//   <frame> screen <x> <y>    pointer to ImGui screen coordinates
//   <frame> down | up         left button
//   <frame> rdown | rup       right button (the counter's menu, 2026-09-25)
//   <frame> wheel <n>         the wheel, n notches (> 0 away from the user)
//   <frame> wheelh <n>        the horizontal wheel (> 0 scrolls left)
//   <frame> ctrlwheel <n>     the wheel with Ctrl held (a touchpad pinch)
//   <frame> shiftwheel <n>    the wheel with Shift held (slides the passband, 0.99.82)
//   <frame> key <name>        tap a key: enter, delete, backspace, escape,
//                             tab, m (the Mute key, lane MU1), ctrl+a, ctrl+v (the REAL clipboard - for a
//                             check by hand of what the desk's clipboard
//                             pastes; a test uses "paste" below instead)
//   <frame> text <chars...>   type the rest of the line
//   <frame> paste <chars...>  put the rest of the line on the SCRIPTED clipboard
//                             (gui/paste_files.hpp - never the desk's) and tap
//                             Ctrl+V, so the paste runs through Dear ImGui's
//                             own shortcut, filter and buffer checks (2026-10-29)
//   <frame> sleep <ms>        hold the frame loop for 1..5000 ms of real time,
//                             so a step after it is really that much later -
//                             a long press is a duration, and a bounded run's
//                             frames are not a clock (2026-09-30)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_GUI_INPUT_SCRIPT_HPP
#define CASCADE_GUI_INPUT_SCRIPT_HPP

#include <sstream>
#include <string>
#include <vector>

namespace cascade::gui {

struct ScriptStep {
    enum class Verb { World, Screen, Down, Up, Key, Text, Wheel, RightDown, RightUp, WheelH, CtrlWheel, ShiftWheel, Sleep, Paste };
    long frame = 0;
    Verb verb = Verb::World;
    float x = 0.0f;
    float y = 0.0f;
    std::string arg;   // the key name, or the text to type
};

struct ScriptParse {
    std::vector<ScriptStep> steps;
    int bad = 0;       // lines that were not blank or comments and did not parse
};

inline const char* const kScriptKeys[] = {"enter", "delete", "backspace", "escape", "tab",
                                          "ctrl+a", "ctrl+v", "m"};

inline bool knownScriptKey(const std::string& k) {
    for (const char* n : kScriptKeys) {
        if (k == n) { return true; }
    }
    return false;
}

// Parses a script. Steps come back in file order; a script whose frames go
// BACKWARDS is refused line by line (counted in `bad`), because a step that
// can never run is a test that silently checks less than it says.
inline ScriptParse parseInputScript(const std::string& text) {
    ScriptParse out;
    std::istringstream in(text);
    std::string line;
    long lastFrame = -1;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        const auto hash = line.find('#');
        const std::string body = (hash == std::string::npos) ? line : line.substr(0, hash);
        std::istringstream s(body);
        ScriptStep st;
        std::string verb;
        if (!(s >> st.frame)) {
            // Blank or comment-only: not an error.
            std::string rest;
            if (std::istringstream(body) >> rest) { ++out.bad; }
            continue;
        }
        if (!(s >> verb) || st.frame < 0 || st.frame < lastFrame) {
            ++out.bad;
            continue;
        }
        bool ok = true;
        if (verb == "world" || verb == "screen") {
            st.verb = (verb == "world") ? ScriptStep::Verb::World : ScriptStep::Verb::Screen;
            ok = static_cast<bool>(s >> st.x >> st.y);
        } else if (verb == "down") {
            st.verb = ScriptStep::Verb::Down;
        } else if (verb == "up") {
            st.verb = ScriptStep::Verb::Up;
        } else if (verb == "rdown") {
            st.verb = ScriptStep::Verb::RightDown;
        } else if (verb == "rup") {
            st.verb = ScriptStep::Verb::RightUp;
        } else if (verb == "key") {
            st.verb = ScriptStep::Verb::Key;
            ok = static_cast<bool>(s >> st.arg) && knownScriptKey(st.arg);
        } else if (verb == "wheel") {
            // "wheel -3": three notches towards the user, as a mouse wheel
            // scrolling down a list gives (0.99.19).
            st.verb = ScriptStep::Verb::Wheel;
            ok = static_cast<bool>(s >> st.y) && st.y != 0.0f;
        } else if (verb == "wheelh") {
            // "wheelh 2": the HORIZONTAL wheel - a sideways two-finger
            // touchpad scroll (0.99.49); > 0 scrolls left, as ImGui has it.
            st.verb = ScriptStep::Verb::WheelH;
            ok = static_cast<bool>(s >> st.x) && st.x != 0.0f;
        } else if (verb == "ctrlwheel") {
            // "ctrlwheel 1": the wheel with Ctrl held - a touchpad pinch on
            // Windows arrives as exactly this (0.99.49).
            st.verb = ScriptStep::Verb::CtrlWheel;
            ok = static_cast<bool>(s >> st.y) && st.y != 0.0f;
        } else if (verb == "shiftwheel") {
            // "shiftwheel 1": the wheel with Shift held - on the spectrum and
            // the waterfall, the gesture that slides the passband along the
            // band instead of zooming (a request from a Linux user, 2026-10-18).
            st.verb = ScriptStep::Verb::ShiftWheel;
            ok = static_cast<bool>(s >> st.y) && st.y != 0.0f;
        } else if (verb == "sleep") {
            // Milliseconds in x; bounded so a typo cannot hang a test run.
            st.verb = ScriptStep::Verb::Sleep;
            ok = static_cast<bool>(s >> st.x) && st.x >= 1.0f && st.x <= 5000.0f;
        } else if (verb == "text" || verb == "paste") {
            // THE REST OF THE RAW LINE, not of the comment-stripped body: a
            // '#' is something to type here ("Channel #12"), and cutting the
            // payload at it typed "Channel " as a perfectly good step with
            // nothing counted in `bad`. The body is a prefix of the line, so
            // the stream's position in it is the same position in the line.
            // "paste" takes its text the same way: a path can hold a '#'.
            st.verb = (verb == "text") ? ScriptStep::Verb::Text : ScriptStep::Verb::Paste;
            const std::streamoff at = s.tellg();
            const std::size_t from =
                (at < 0) ? body.size() : static_cast<std::size_t>(at);
            // What follows the verb is whitespace, or the '#' that ended the
            // body. "5 text#12" stays what it always was, a text step with
            // nothing to type; otherwise one separating space is dropped,
            // exactly as before.
            if (from < line.size() && line[from] != '#') {
                st.arg = line.substr(from);
                if (!st.arg.empty() && st.arg.front() == ' ') { st.arg.erase(0, 1); }
            }
            ok = !st.arg.empty();
        } else {
            ok = false;
        }
        if (!ok) {
            ++out.bad;
            continue;
        }
        lastFrame = st.frame;
        out.steps.push_back(st);
    }
    return out;
}

}  // namespace cascade::gui

#endif  // CASCADE_GUI_INPUT_SCRIPT_HPP
