// plugin_window_close.hpp - WHEN CLOSING A PLUGIN'S OWN WINDOW STOPS THE PLUGIN (0.99.120, lane PW1).
//
// THE ORDER. Owner, 9 Dec 2026: "when you close the window of a plugin the plugin should close". Until 0.99.119 closing a plugin's window only
// hid the window (the Legacy window) or took the page off the screen (the new window), and the plugin went on decoding with nothing to show
// for it; the user believed it was off.
//
// THE RULE, shared by both windows so they cannot disagree. A plugin can have several windows of its own (a table and a map, two
// instruments). Closing the plugin's MAIN window stops the plugin - exactly as its Stop key does (FOXAPI_OP_DECODER_STOP: processing ends, its
// other windows close, the run state is stored as stopped, a recording is closed and a granted transmit window ended by the engine's own stop
// path, which this rule calls and does not change). Closing a SECONDARY view closes that view only.
//
//   * The main window is the highest in this order among the plugin's own windows that are open: its one page (the new window's Simple
//     mode), then its table, then its instrument, then its picture, then its map (the order the SHOW key of the Fitted modules row has used
//     since 0.99.117).
//   * Two open windows of the same rank have no clear main one: the first to close closes alone, and the LAST open window stops the plugin.
//   * A window that is the only one open is the last one: it stops the plugin.
//
// PURE: no window toolkit, no engine. tests/test_plugin_window_close.cpp holds it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <vector>

namespace cascade::core {

// The kinds of window a plugin owns, MOST MAIN FIRST.
enum class OwnWindowKind : int {
    Page = 0,     // the plugin's one page (the new window's Simple plugin menus)
    Panel = 1,    // its table
    Instrument = 2,
    Image = 3,    // its picture
    Map = 4,
};

// Does closing a window of kind `closing` stop the plugin, when `othersOpen` are the kinds of the plugin's OTHER own windows that are open?
// True for the last window, and for a window more main than every other one open; false when any other open window is as main or more.
inline bool closingStopsPlugin(OwnWindowKind closing, const std::vector<OwnWindowKind>& othersOpen) {
    for (const OwnWindowKind other : othersOpen) {
        if (static_cast<int>(other) <= static_cast<int>(closing)) { return false; }
    }
    return true;
}

}  // namespace cascade::core
