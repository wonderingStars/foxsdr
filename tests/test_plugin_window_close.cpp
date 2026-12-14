// test_plugin_window_close.cpp - WHEN CLOSING A PLUGIN'S OWN WINDOW STOPS THE PLUGIN (core/plugin_window_close.hpp, 0.99.120, lane PW1).
//
// The rule both FoxSDR windows share. Owner, 9 Dec 2026: "when you close the window of a plugin the plugin should close". A plugin's MAIN open window stops it (its
// one page, then its table, instrument, picture, map: most main first); a secondary view closes alone; two windows of one rank have no main one, so the last to
// close stops it; a window that is the only one open is the last one.
//
// BREAK-IT CHECKS, run while writing this: with the comparison in closingStopsPlugin turned from `<=` to `<` the "equal rank" block goes red (the first of two
// instruments stops the plugin); with it returning true always, the table-and-map block goes red (the map stops the plugin).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <vector>

#include "core/plugin_window_close.hpp"
#include "test_check.hpp"

using cascade::core::closingStopsPlugin;
using cascade::core::OwnWindowKind;
using K = OwnWindowKind;

int main() {
    // a window that is the only one open is the last one: it stops the plugin, whatever its kind
    for (const K k : {K::Page, K::Panel, K::Instrument, K::Image, K::Map}) { CHECK(closingStopsPlugin(k, {})); }

    // a table and a map: the table is the main window, the map a secondary view
    CHECK(closingStopsPlugin(K::Panel, {K::Map}));
    CHECK(!closingStopsPlugin(K::Map, {K::Panel}));

    // the order, most main first: page, table, instrument, picture, map
    CHECK(closingStopsPlugin(K::Page, {K::Panel, K::Instrument, K::Image, K::Map}));
    CHECK(closingStopsPlugin(K::Panel, {K::Instrument, K::Image, K::Map}));
    CHECK(closingStopsPlugin(K::Instrument, {K::Image, K::Map}));
    CHECK(closingStopsPlugin(K::Image, {K::Map}));
    CHECK(!closingStopsPlugin(K::Map, {K::Image}));
    CHECK(!closingStopsPlugin(K::Image, {K::Instrument}));
    CHECK(!closingStopsPlugin(K::Instrument, {K::Panel}));
    CHECK(!closingStopsPlugin(K::Panel, {K::Page}));

    // equal rank: no clear main window, so the first to close closes alone and the last stops the plugin
    CHECK(!closingStopsPlugin(K::Instrument, {K::Instrument}));
    CHECK(closingStopsPlugin(K::Instrument, {}));
    CHECK(!closingStopsPlugin(K::Panel, {K::Panel, K::Map}));

    // one more main window anywhere among the others is enough to keep the plugin running
    CHECK(!closingStopsPlugin(K::Image, {K::Map, K::Panel, K::Map}));
    CHECK(!closingStopsPlugin(K::Map, {K::Map, K::Map}));

    return testSummary("test_plugin_window_close");
}
