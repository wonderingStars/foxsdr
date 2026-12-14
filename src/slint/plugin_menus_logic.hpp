// plugin_menus_logic.hpp - SIMPLE PLUGIN MENUS, THE PURE RULES: what a plugin's row says, which key it carries, which sections its one
// page has, how today's window ids become sections, the list as it is drawn, and what happens to the open tabs when the mode changes.
// No Slint type and no engine header (kit_logic.hpp's rows), so it is tested without a window (tests/test_slint_host_plugin_menus.cpp).
//
// Nothing here starts, stops or tunes anything: Simple mode calls what an existing control calls.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "kit_logic.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace foxsdr::slintkit {

// ---- the row: one state word and at most one key ----
enum class SimpleState { Running, Waiting, Stopped, Problem };
SimpleState simpleState(const PluginRow& r, bool receiverRunning);
const char* simpleStateWord(SimpleState s);   // translated: Running, Waiting, Stopped, Problem

// The same rule as the key on the Fitted modules row (fittedOffersStart): none for a module that did not load.
enum class SimpleKey { None, Start, Stop };
SimpleKey simpleKey(const PluginRow& r);

// ---- one page per plugin: its sections, in tab order ----
enum class Section { Map, Table, Instrument, Picture, Output, Settings, About };
std::vector<Section> sectionsOf(const PluginRow& r, bool hasSettings);
const char* sectionWord(Section s);                          // translated tab label
int sectionKind(Section s);                                  // the page kind that draws it (pages.slint): 5, 3, 4, 2, 1, 14, 7
Section defaultSection(const PluginRow& r, bool hasSettings);  // the page "land on" would choose (land_logic's order); About when it has none
bool sectionIsData(Section s);                               // Map, Table, Instrument, Picture: a window of the plugin's own data

std::string pluginPageId(const std::string& file);           // "plugin:<file>"
std::string windowIdFor(const PluginRow& r, Section s);      // today's id of that section: "map:<name>", "panel:<name>", "instrument:<name>|<title>", "image:<name>", "module:<file>", "output"; "" for Settings

// Today's page id, read back: which plugin and which section. `file` is filled from the rows; ok = false for anything that is not one plugin's page.
struct WindowRef {
    bool ok = false;
    bool pluginPage = false;   // "plugin:<file>": section is not part of the id
    Section section = Section::About;
    std::string file;
};
WindowRef parseWindowId(const std::string& id, const std::vector<PluginRow>& rows);

// ---- closing a plugin's own window (0.99.120, lane PW1; core/plugin_window_close.hpp holds the rule) ----
// The close control of a TORN-OFF window (page_chrome_close). A page that is not one plugin's own window - the Decoder output, the Fitted
// modules list, the module's info page ("module:<file>"), the store, the details - closes alone, as before. A plugin's own window (its one
// page, or a part: table, instrument, picture, map) is looked at against the plugin's other open windows (`openIds`, every open page id):
// the main one stops the plugin and takes every open page of that plugin with it; a secondary view closes alone.
struct WindowClose {
    bool stops = false;                 // the plugin is to be stopped, as its Stop key does
    std::string file;                   // ...this one (the module file); "" when nothing stops
    std::vector<std::string> close;     // the ids of the pages to close, `id` first
};
WindowClose closeOfWindow(const std::string& id, const std::vector<std::string>& openIds, const std::vector<PluginRow>& rows);

// ---- "Your plugins" ----
inline constexpr std::size_t kSimpleSearchAbove = 12;   // the search box appears with MORE than this many plugins
struct SimpleEntry {
    std::string name, file, group;
    bool showGroup = false;
    SimpleState state = SimpleState::Stopped;
    SimpleKey key = SimpleKey::None;
};
// Every installed plugin (refused ones too), grouped by category as the drawer groups them; `query` filters by name, any case.
std::vector<SimpleEntry> simpleList(const std::vector<PluginRow>& rows, bool receiverRunning, const std::string& query);

// ---- the mode changes: what the open tabs become ----
struct OpenTab {
    std::string id;
    bool torn = false;
    Section section = Section::About;   // of a "plugin:<file>" page
};
struct PlannedPage {
    std::string id;                     // "plugin:<file>" or today's window id
    Section section = Section::About;
    std::string file;
    bool torn = false;
    std::string rectFrom;               // the torn page whose place on the screen this one takes
};
struct MenuPlan {
    std::vector<std::string> close;     // ids to close
    std::vector<PlannedPage> add;       // pages to open, in order
    std::string front;                  // the id to bring to the front, "" = leave it
    std::string outputFilter;           // the decoder output filter afterwards
};
MenuPlan planToSimple(const std::vector<OpenTab>& tabs, const std::string& front, const std::string& outputFilter, const std::vector<PluginRow>& rows);
MenuPlan planToExpert(const std::vector<OpenTab>& tabs, const std::string& front, const std::string& outputFilter, const std::vector<PluginRow>& rows);

}  // namespace foxsdr::slintkit
