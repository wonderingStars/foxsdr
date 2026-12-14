// SIMPLE PLUGIN MENUS (0.99.119; src/slint/plugin_menus_logic.hpp): the state word and key of a plugin's row, the sections of its one
// page, today's window ids read back, the list as it is drawn, and what the open tabs become when the mode changes - both ways.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "plugin_menus_logic.hpp"
#include "core/plugin_abi.h"
#include "core/plugin_menus.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <string>
#include <vector>

using namespace foxsdr::slintkit;

namespace {

PluginRow row(const char* name, const char* file, std::uint32_t caps) {
    PluginRow r;
    r.name = name;
    r.file = file;
    r.caps = caps;
    r.loaded = true;
    r.decoder = (caps & (CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER | CASCADE_CAP_IMAGE_DECODER)) != 0u;
    return r;
}

std::vector<PluginRow> bench() {
    return {row("Aircraft", "adsb.dll", CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PANEL | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_PRESET),
            row("Pager", "pocsag.dll", CASCADE_CAP_DECODER | CASCADE_CAP_PRESET),
            row("Slow TV", "sstv.dll", CASCADE_CAP_DECODER | CASCADE_CAP_IMAGE_DECODER)};
}

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

const PlannedPage* added(const MenuPlan& p, const std::string& id) {
    for (const PlannedPage& a : p.add) { if (a.id == id) { return &a; } }
    return nullptr;
}

void defaults() {
    using namespace cascade::core;
    // the saved key: only the two words are kept
    CHECK(pluginMenusSaved("simple") == "simple");
    CHECK(pluginMenusSaved("expert") == "expert");
    CHECK(pluginMenusSaved("") == "");
    CHECK(pluginMenusSaved("Simple") == "");
    CHECK(pluginMenusSaved("beginner") == "");
    CHECK(std::string(pluginMenusWord(PluginMenus::Simple)) == "simple");
    CHECK(std::string(pluginMenusWord(PluginMenus::Expert)) == "expert");
    // a chosen mode is the mode; never chosen follows the one constant for an existing profile
    CHECK(effectivePluginMenus("simple") == PluginMenus::Simple);
    CHECK(effectivePluginMenus("expert") == PluginMenus::Expert);
    CHECK(effectivePluginMenus("") == kPluginMenusForExistingProfile);
    CHECK(effectivePluginMenus("nonsense") == kPluginMenusForExistingProfile);
}

void states() {
    PluginRow r = row("Pager", "pocsag.dll", CASCADE_CAP_DECODER);
    r.fed = true;
    CHECK(simpleState(r, true) == SimpleState::Running);
    CHECK(simpleState(r, false) == SimpleState::Waiting);   // the receiver is stopped
    r.fed = false;
    CHECK(simpleState(r, true) == SimpleState::Waiting);    // on, but nothing reaches it
    r.asleep = true;
    CHECK(simpleState(r, true) == SimpleState::Stopped);    // idle because nothing uses it
    r.asleep = false;
    r.stopped = true;
    r.fed = true;
    CHECK(simpleState(r, true) == SimpleState::Stopped);
    r.stopped = false;
    r.switchedOff = true;
    CHECK(simpleState(r, true) == SimpleState::Problem);
    r.switchedOff = false;
    r.integrity = "changed";
    CHECK(simpleState(r, true) == SimpleState::Problem);
    r.integrity.clear();
    r.loaded = false;
    CHECK(simpleState(r, true) == SimpleState::Problem);
    // a module that takes no signal and is on is running whatever the receiver does; asleep, it is stopped
    PluginRow map = row("Layer", "layer.dll", CASCADE_CAP_TRACK_SOURCE);
    CHECK(simpleState(map, false) == SimpleState::Running);
    map.asleep = true;
    CHECK(simpleState(map, false) == SimpleState::Stopped);

    CHECK(std::string(simpleStateWord(SimpleState::Running)) == "Running");
    CHECK(std::string(simpleStateWord(SimpleState::Waiting)) == "Waiting");
    CHECK(std::string(simpleStateWord(SimpleState::Stopped)) == "Stopped");
    CHECK(std::string(simpleStateWord(SimpleState::Problem)) == "Problem");
}

void keys() {
    PluginRow r = row("Pager", "pocsag.dll", CASCADE_CAP_DECODER);
    CHECK(simpleKey(r) == SimpleKey::Stop);
    r.stopped = true;
    CHECK(simpleKey(r) == SimpleKey::Start);
    r.stopped = false;
    r.asleep = true;
    CHECK(simpleKey(r) == SimpleKey::Start);
    r.loaded = false;
    CHECK(simpleKey(r) == SimpleKey::None);
}

void sections() {
    const std::vector<PluginRow> rows = bench();
    const std::vector<Section> adsb = sectionsOf(rows[0], true);
    CHECK((adsb == std::vector<Section>{Section::Map, Section::Table, Section::Output, Section::Settings, Section::About}));
    CHECK((sectionsOf(rows[1], false) == std::vector<Section>{Section::Output, Section::About}));
    CHECK((sectionsOf(rows[2], true) == std::vector<Section>{Section::Picture, Section::Output, Section::Settings, Section::About}));
    PluginRow dial = row("Dial", "dial.dll", CASCADE_CAP_INSTRUMENT);
    CHECK((sectionsOf(dial, false) == std::vector<Section>{Section::Instrument, Section::About}));
    PluginRow refused = rows[0];
    refused.loaded = false;
    CHECK((sectionsOf(refused, true) == std::vector<Section>{Section::About}));

    // opens where today's "land on" rule would: table, instrument, picture, map, output, About
    CHECK(defaultSection(rows[0], true) == Section::Table);
    CHECK(defaultSection(rows[1], true) == Section::Output);
    CHECK(defaultSection(rows[2], false) == Section::Picture);
    CHECK(defaultSection(dial, false) == Section::Instrument);
    CHECK(defaultSection(row("Layer", "layer.dll", CASCADE_CAP_TRACK_SOURCE), false) == Section::Map);
    CHECK(defaultSection(row("Preset", "p.dll", CASCADE_CAP_PRESET), true) == Section::About);
    CHECK(defaultSection(refused, false) == Section::About);

    CHECK(sectionKind(Section::Map) == 5);
    CHECK(sectionKind(Section::Table) == 3);
    CHECK(sectionKind(Section::Instrument) == 4);
    CHECK(sectionKind(Section::Picture) == 2);
    CHECK(sectionKind(Section::Output) == 1);
    CHECK(sectionKind(Section::Settings) == 14);
    CHECK(sectionKind(Section::About) == 7);
    CHECK(sectionIsData(Section::Map) && sectionIsData(Section::Table) && sectionIsData(Section::Instrument) && sectionIsData(Section::Picture));
    CHECK(!sectionIsData(Section::Output) && !sectionIsData(Section::Settings) && !sectionIsData(Section::About));
    CHECK(std::string(sectionWord(Section::Table)) == "Table");
    CHECK(std::string(sectionWord(Section::About)) == "About");
}

void ids() {
    std::vector<PluginRow> rows = bench();
    rows.push_back(row("Dial", "dial.dll", CASCADE_CAP_INSTRUMENT));
    rows.back().instrumentTitle = "Needle";
    CHECK(pluginPageId("adsb.dll") == "plugin:adsb.dll");
    CHECK(windowIdFor(rows[0], Section::Map) == "map:Aircraft");
    CHECK(windowIdFor(rows[0], Section::Table) == "panel:Aircraft");
    CHECK(windowIdFor(rows[2], Section::Picture) == "image:Slow TV");
    CHECK(windowIdFor(rows[3], Section::Instrument) == "instrument:Dial|Needle");
    CHECK(windowIdFor(rows[0], Section::About) == "module:adsb.dll");
    CHECK(windowIdFor(rows[0], Section::Output) == "output");
    CHECK(windowIdFor(rows[0], Section::Settings) == "");

    const WindowRef map = parseWindowId("map:Aircraft", rows);
    CHECK(map.ok && !map.pluginPage && map.section == Section::Map && map.file == "adsb.dll");
    const WindowRef dial = parseWindowId("instrument:Dial|Needle", rows);
    CHECK(dial.ok && dial.section == Section::Instrument && dial.file == "dial.dll");
    const WindowRef mod = parseWindowId("module:pocsag.dll", rows);
    CHECK(mod.ok && mod.section == Section::About && mod.file == "pocsag.dll");
    const WindowRef page = parseWindowId("plugin:sstv.dll", rows);
    CHECK(page.ok && page.pluginPage && page.file == "sstv.dll");
    CHECK(!parseWindowId("output", rows).ok);
    CHECK(!parseWindowId("fitted", rows).ok);
    CHECK(!parseWindowId("map:Nobody", rows).ok);
    CHECK(!parseWindowId("module:nobody.dll", rows).ok);
    CHECK(!parseWindowId("instrument:Demonstration|Meter", rows).ok);   // the demonstration instrument is no plugin's: its page stays as it is
    CHECK(!parseWindowId("", rows).ok);
}

void list() {
    std::vector<PluginRow> rows = bench();
    rows[0].category = "Aircraft";
    rows[1].category = "Paging";
    rows[1].stopped = true;
    rows.push_back(row("Broken", "broken.dll", 0u));   // refused: still a row
    rows.back().loaded = false;
    const std::vector<SimpleEntry> all = simpleList(rows, true, "");
    CHECK(all.size() == 4u);
    if (all.size() == 4u) {
        // grouped by category, the table's order inside a group, no category as OTHER
        CHECK(all[0].name == "Slow TV" && all[0].group == "OTHER" && all[0].showGroup);
        CHECK(all[1].name == "Broken" && all[1].group == "OTHER" && !all[1].showGroup);
        CHECK(all[2].name == "Aircraft" && all[2].group == "Aircraft" && all[2].showGroup);
        CHECK(all[3].name == "Pager" && all[3].group == "Paging" && all[3].showGroup);
        CHECK(all[1].state == SimpleState::Problem && all[1].key == SimpleKey::None);
        CHECK(all[3].state == SimpleState::Stopped && all[3].key == SimpleKey::Start && all[3].file == "pocsag.dll");
        CHECK(all[0].state == SimpleState::Waiting && all[0].key == SimpleKey::Stop);
    }
    // no category anywhere: no headings
    const std::vector<SimpleEntry> flat = simpleList(bench(), true, "");
    CHECK(flat.size() == 3u && flat[0].name == "Aircraft" && flat[0].group.empty() && !flat[0].showGroup);
    // the search is by name, any case
    const std::vector<SimpleEntry> found = simpleList(rows, true, "pAg");
    CHECK(found.size() == 1u && found[0].name == "Pager" && found[0].showGroup);
    CHECK(simpleList(rows, true, "zzz").empty());
    CHECK(simpleList({}, true, "").empty());
    CHECK(kSimpleSearchAbove == 12u);
}

void toSimple() {
    const std::vector<PluginRow> rows = bench();
    // two windows of one plugin docked, plus its module page: ONE page, on the section that was in front
    {
        const std::vector<OpenTab> tabs = {{"output"}, {"map:Aircraft"}, {"panel:Aircraft"}, {"module:adsb.dll"}, {"store"}};
        const MenuPlan p = planToSimple(tabs, "map:Aircraft", "", rows);
        CHECK(p.add.size() == 1u);
        const PlannedPage* a = added(p, "plugin:adsb.dll");
        CHECK(a != nullptr && a->section == Section::Map && a->file == "adsb.dll" && !a->torn);
        CHECK(p.close.size() == 3u && has(p.close, "map:Aircraft") && has(p.close, "panel:Aircraft") && has(p.close, "module:adsb.dll"));
        CHECK(!has(p.close, "output") && !has(p.close, "store"));
        CHECK(p.front == "plugin:adsb.dll");
    }
    // not in front: the plugin's usual section when its window is among them
    {
        const std::vector<OpenTab> tabs = {{"map:Aircraft"}, {"panel:Aircraft"}, {"store"}};
        const MenuPlan p = planToSimple(tabs, "store", "", rows);
        const PlannedPage* a = added(p, "plugin:adsb.dll");
        CHECK(a != nullptr && a->section == Section::Table);
        CHECK(p.front.empty());   // what was in front stays in front
    }
    // only the module page was open: the page opens on About
    {
        const MenuPlan p = planToSimple({{"module:pocsag.dll"}}, "module:pocsag.dll", "", rows);
        const PlannedPage* a = added(p, "plugin:pocsag.dll");
        CHECK(a != nullptr && a->section == Section::About);
        CHECK(p.front == "plugin:pocsag.dll");
    }
    // the output filtered to one plugin becomes that plugin's Output section; the filter goes
    {
        const MenuPlan p = planToSimple({{"output"}}, "output", "Pager", rows);
        const PlannedPage* a = added(p, "plugin:pocsag.dll");
        CHECK(a != nullptr && a->section == Section::Output);
        CHECK(has(p.close, "output"));
        CHECK(p.front == "plugin:pocsag.dll");
        CHECK(p.outputFilter.empty());
    }
    // all output stays as it is; the Fitted modules tab closes (the list replaces it)
    {
        const MenuPlan p = planToSimple({{"output"}, {"fitted"}, {"patch"}}, "fitted", "", rows);
        CHECK(p.add.empty());
        CHECK(p.close.size() == 1u && has(p.close, "fitted"));
    }
    // torn windows stay as they are
    {
        const MenuPlan p = planToSimple({{"map:Aircraft", true}, {"module:pocsag.dll"}}, "module:pocsag.dll", "", rows);
        CHECK(!has(p.close, "map:Aircraft"));
        CHECK(added(p, "plugin:adsb.dll") == nullptr);
        CHECK(added(p, "plugin:pocsag.dll") != nullptr);
    }
}

void toExpert() {
    const std::vector<PluginRow> rows = bench();
    // the page becomes the plugin's windows, the one that was in front in front
    {
        const MenuPlan p = planToExpert({{"plugin:adsb.dll", false, Section::Map}, {"store"}}, "plugin:adsb.dll", "", rows);
        CHECK(has(p.close, "plugin:adsb.dll") && p.close.size() == 1u);
        CHECK(added(p, "map:Aircraft") != nullptr && added(p, "panel:Aircraft") != nullptr);
        CHECK(added(p, "module:adsb.dll") == nullptr);
        CHECK(p.add.size() == 2u);
        CHECK(p.front == "map:Aircraft");
    }
    // About becomes the module page, in front
    {
        const MenuPlan p = planToExpert({{"plugin:adsb.dll", false, Section::About}}, "plugin:adsb.dll", "", rows);
        CHECK(added(p, "module:adsb.dll") != nullptr && added(p, "panel:Aircraft") != nullptr);
        CHECK(p.front == "module:adsb.dll");
    }
    // Output becomes the decoder output filtered to the plugin
    {
        const MenuPlan p = planToExpert({{"plugin:pocsag.dll", false, Section::Output}}, "plugin:pocsag.dll", "", rows);
        CHECK(added(p, "output") != nullptr);
        CHECK(p.outputFilter == "Pager");
        CHECK(p.front == "output");
    }
    // ...but an "All output" tab that is already open is not narrowed behind the person's back by a page that is not in front
    {
        const MenuPlan p = planToExpert({{"output"}, {"plugin:pocsag.dll", false, Section::Output}}, "output", "", rows);
        CHECK(p.outputFilter.empty());
    }
    // Settings: the plugin's main window; with none, its module page
    {
        const MenuPlan p = planToExpert({{"plugin:adsb.dll", false, Section::Settings}}, "plugin:adsb.dll", "", rows);
        CHECK(p.front == "panel:Aircraft");
        const MenuPlan q = planToExpert({{"plugin:pocsag.dll", false, Section::Settings}}, "plugin:pocsag.dll", "", rows);
        CHECK(added(q, "module:pocsag.dll") != nullptr && q.front == "module:pocsag.dll");
    }
    // a stopped plugin, or one that did not load: its module page and nothing else (opening its windows starts nothing in Expert either)
    {
        std::vector<PluginRow> stopped = rows;
        stopped[0].stopped = true;
        const MenuPlan p = planToExpert({{"plugin:adsb.dll", false, Section::Map}}, "plugin:adsb.dll", "", stopped);
        CHECK(p.add.size() == 1u && added(p, "module:adsb.dll") != nullptr && p.front == "module:adsb.dll");
    }
    // a torn-off plugin page becomes the torn window of its section, in the same place; its other windows dock
    {
        const MenuPlan p = planToExpert({{"plugin:adsb.dll", true, Section::Map}}, "store", "", rows);
        const PlannedPage* map = added(p, "map:Aircraft");
        const PlannedPage* table = added(p, "panel:Aircraft");
        CHECK(map != nullptr && map->torn && map->rectFrom == "plugin:adsb.dll");
        CHECK(table != nullptr && !table->torn);
        CHECK(p.front.empty());
    }
    // a page of a plugin that is gone is closed and nothing opens for it
    {
        const MenuPlan p = planToExpert({{"plugin:gone.dll", false, Section::About}}, "plugin:gone.dll", "", rows);
        CHECK(has(p.close, "plugin:gone.dll") && p.add.empty());
    }
}

// CLOSING A PLUGIN'S OWN WINDOW (0.99.120, lane PW1; owner, 9 Dec 2026: "when you close the window of a plugin the plugin should close"). The close key of a torn-off page: a plugin's
// MAIN open window stops the plugin and takes its other pages with it; a secondary view closes alone; the pages that are not a plugin's own window close alone as they always did.
void closing() {
    std::vector<PluginRow> rows = bench();                       // Aircraft: table + map; Pager: no window of its own; Slow TV: a picture
    rows.push_back(row("Dial", "dial.dll", CASCADE_CAP_INSTRUMENT));
    rows.back().instrumentTitle = "Needle";
    rows.push_back(row("Twin", "twin.dll", CASCADE_CAP_INSTRUMENT));
    const auto closeIds = [](const WindowClose& c) { return c.close; };

    // the only window of a plugin is its last one: closing it stops the plugin
    {
        const WindowClose c = closeOfWindow("image:Slow TV", {"image:Slow TV"}, rows);
        CHECK(c.stops && c.file == "sstv.dll");
        CHECK((closeIds(c) == std::vector<std::string>{"image:Slow TV"}));
    }
    // a table and a map: the table is the main window, the map a secondary view
    {
        const std::vector<std::string> open = {"panel:Aircraft", "map:Aircraft", "output"};
        const WindowClose map = closeOfWindow("map:Aircraft", open, rows);
        CHECK(!map.stops && map.file.empty());
        CHECK((closeIds(map) == std::vector<std::string>{"map:Aircraft"}));
        const WindowClose table = closeOfWindow("panel:Aircraft", open, rows);
        CHECK(table.stops && table.file == "adsb.dll");
        CHECK(table.close.size() == 2u && has(table.close, "panel:Aircraft") && has(table.close, "map:Aircraft"));   // the Decoder output is the host's: it stays
        CHECK(!has(table.close, "output"));
    }
    // the map alone is the plugin's last window: closing it stops the plugin
    {
        const WindowClose c = closeOfWindow("map:Aircraft", {"map:Aircraft", "image:Slow TV"}, rows);
        CHECK(c.stops && c.file == "adsb.dll");
        CHECK((closeIds(c) == std::vector<std::string>{"map:Aircraft"}));   // another plugin's picture window is not this plugin's
    }
    // Simple mode: the plugin's one page is the main window; a part torn off it is a secondary view
    {
        const std::vector<std::string> open = {"plugin:adsb.dll", "map:Aircraft"};
        const WindowClose part = closeOfWindow("map:Aircraft", open, rows);
        CHECK(!part.stops);
        const WindowClose page = closeOfWindow("plugin:adsb.dll", open, rows);
        CHECK(page.stops && page.file == "adsb.dll" && page.close.size() == 2u && has(page.close, "map:Aircraft"));
        const WindowClose alone = closeOfWindow("plugin:sstv.dll", {"plugin:sstv.dll"}, rows);
        CHECK(alone.stops && alone.file == "sstv.dll");
    }
    // the module's info page is the host's page about the plugin: closing it never stops the plugin, but it goes with the plugin when the plugin is stopped
    {
        const WindowClose info = closeOfWindow("module:adsb.dll", {"module:adsb.dll"}, rows);
        CHECK(!info.stops && info.close.size() == 1u);
        const WindowClose info2 = closeOfWindow("module:adsb.dll", {"module:adsb.dll", "panel:Aircraft"}, rows);
        CHECK(!info2.stops);
        const WindowClose table = closeOfWindow("panel:Aircraft", {"module:adsb.dll", "panel:Aircraft"}, rows);
        CHECK(table.stops && table.close.size() == 2u && has(table.close, "module:adsb.dll"));
    }
    // two windows of one rank have no clear main one: the first to close closes alone, the last stops the plugin
    {
        // (a second instrument of the same plugin is the same file: the id carries the title)
        const std::vector<std::string> open = {"instrument:Dial|Needle", "instrument:Dial|Spare"};
        const WindowClose first = closeOfWindow("instrument:Dial|Needle", open, rows);
        CHECK(!first.stops && first.close.size() == 1u);
        const WindowClose last = closeOfWindow("instrument:Dial|Needle", {"instrument:Dial|Needle"}, rows);
        CHECK(last.stops && last.file == "dial.dll");
    }
    // pages that are no plugin's own window close alone and stop nothing
    for (const char* id : {"output", "fitted", "store", "details", "transmit", "patch-presets", "map:Nobody", "module:nobody.dll", "instrument:Demonstration|Meter"}) {
        const WindowClose c = closeOfWindow(id, {id, "panel:Aircraft"}, rows);
        CHECK(!c.stops && c.file.empty());
        CHECK(c.close.size() == 1u && c.close[0] == id);
    }
}

}  // namespace

int main() {
    defaults();
    states();
    keys();
    sections();
    ids();
    list();
    toSimple();
    toExpert();
    closing();
    return testSummary("test_slint_host_plugin_menus");
}
