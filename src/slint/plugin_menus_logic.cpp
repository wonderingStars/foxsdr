// plugin_menus_logic.cpp - SIMPLE PLUGIN MENUS, THE PURE RULES (plugin_menus_logic.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "plugin_menus_logic.hpp"

#include "core/plugin_window_close.hpp"

#include "land_logic.hpp"
#include "core/plugin_abi.h"

#include <algorithm>
#include <cctype>
#include <map>

namespace foxsdr::slintkit {

SimpleState simpleState(const PluginRow& r, bool receiverRunning) {
    if (!r.loaded || r.switchedOff || !r.integrity.empty()) { return SimpleState::Problem; }
    if (r.stopped || r.asleep) { return SimpleState::Stopped; }
    const FittedState f = fittedState(r, receiverRunning);
    return f == FittedState::Fed || f == FittedState::NoSignal ? SimpleState::Running : SimpleState::Waiting;
}

const char* simpleStateWord(SimpleState s) {
    switch (s) {
        case SimpleState::Running: return cascade::i18n::tr("Running");
        case SimpleState::Waiting: return cascade::i18n::tr("Waiting");
        case SimpleState::Stopped: return cascade::i18n::tr("Stopped");
        case SimpleState::Problem: break;
    }
    return cascade::i18n::tr("Problem");
}

SimpleKey simpleKey(const PluginRow& r) {
    if (!r.loaded) { return SimpleKey::None; }
    return fittedOffersStart(r) ? SimpleKey::Start : SimpleKey::Stop;
}

std::vector<Section> sectionsOf(const PluginRow& r, bool hasSettings) {
    std::vector<Section> out;
    if (r.loaded) {
        if ((r.caps & CASCADE_CAP_TRACK_SOURCE) != 0u) { out.push_back(Section::Map); }
        if ((r.caps & CASCADE_CAP_PANEL) != 0u) { out.push_back(Section::Table); }
        if ((r.caps & CASCADE_CAP_INSTRUMENT) != 0u) { out.push_back(Section::Instrument); }
        if ((r.caps & CASCADE_CAP_IMAGE_DECODER) != 0u) { out.push_back(Section::Picture); }
        if (writesLines(r.caps)) { out.push_back(Section::Output); }
        if (hasSettings) { out.push_back(Section::Settings); }
    }
    out.push_back(Section::About);
    return out;
}

const char* sectionWord(Section s) {
    switch (s) {
        case Section::Map: return cascade::i18n::tr("Map");
        case Section::Table: return cascade::i18n::tr("Table");
        case Section::Instrument: return cascade::i18n::tr("Instrument");
        case Section::Picture: return cascade::i18n::tr("Picture");
        case Section::Output: return cascade::i18n::tr("Output");
        case Section::Settings: return cascade::i18n::tr("Settings");
        case Section::About: break;
    }
    return cascade::i18n::tr("About");
}

int sectionKind(Section s) {
    switch (s) {
        case Section::Map: return 5;
        case Section::Table: return 3;
        case Section::Instrument: return 4;
        case Section::Picture: return 2;
        case Section::Output: return 1;
        case Section::Settings: return 14;
        case Section::About: break;
    }
    return 7;
}

Section defaultSection(const PluginRow& r, bool) {
    if (!r.loaded) { return Section::About; }
    switch (landKindFor(r.caps)) {
        case LandKind::Panel: return Section::Table;
        case LandKind::Instrument: return Section::Instrument;
        case LandKind::Image: return Section::Picture;
        case LandKind::Map: return Section::Map;
        case LandKind::Output: return Section::Output;
        case LandKind::Module: break;
    }
    return Section::About;
}

bool sectionIsData(Section s) { return s == Section::Map || s == Section::Table || s == Section::Instrument || s == Section::Picture; }

std::string pluginPageId(const std::string& file) { return "plugin:" + file; }

std::string windowIdFor(const PluginRow& r, Section s) {
    switch (s) {
        case Section::Map: return "map:" + r.name;
        case Section::Table: return "panel:" + r.name;
        case Section::Instrument: return "instrument:" + r.name + "|" + (r.instrumentTitle.empty() ? r.name : r.instrumentTitle);
        case Section::Picture: return "image:" + r.name;
        case Section::Output: return "output";
        case Section::Settings: return std::string();
        case Section::About: break;
    }
    return "module:" + r.file;
}

WindowRef parseWindowId(const std::string& id, const std::vector<PluginRow>& rows) {
    WindowRef out;
    const std::size_t colon = id.find(':');
    if (colon == std::string::npos) { return out; }
    const std::string kind = id.substr(0, colon);
    std::string arg = id.substr(colon + 1);
    if (kind == "plugin" || kind == "module") {
        if (rowByFile(rows, arg) == nullptr) { return out; }
        out.ok = true;
        out.pluginPage = kind == "plugin";
        out.section = Section::About;
        out.file = arg;
        return out;
    }
    if (kind == "map") { out.section = Section::Map; }
    else if (kind == "panel") { out.section = Section::Table; }
    else if (kind == "image") { out.section = Section::Picture; }
    else if (kind == "instrument") { out.section = Section::Instrument; arg = arg.substr(0, arg.find('|')); }
    else { return out; }
    const PluginRow* r = rowByName(rows, arg);
    if (r == nullptr) { return out; }
    out.ok = true;
    out.file = r->file;
    return out;
}

namespace {
// The plugin's own window a page id names, for the close rule; false for everything else (a module's info page is the host's page about the module).
bool ownWindowOf(const std::string& id, const std::vector<PluginRow>& rows, std::string& file, cascade::core::OwnWindowKind& kind) {
    const WindowRef w = parseWindowId(id, rows);
    if (!w.ok) { return false; }
    file = w.file;
    if (w.pluginPage) { kind = cascade::core::OwnWindowKind::Page; return true; }
    switch (w.section) {
        case Section::Table: kind = cascade::core::OwnWindowKind::Panel; return true;
        case Section::Instrument: kind = cascade::core::OwnWindowKind::Instrument; return true;
        case Section::Picture: kind = cascade::core::OwnWindowKind::Image; return true;
        case Section::Map: kind = cascade::core::OwnWindowKind::Map; return true;
        default: return false;
    }
}
}  // namespace

WindowClose closeOfWindow(const std::string& id, const std::vector<std::string>& openIds, const std::vector<PluginRow>& rows) {
    WindowClose out;
    out.close.push_back(id);
    std::string file;
    cascade::core::OwnWindowKind kind = cascade::core::OwnWindowKind::Page;
    if (!ownWindowOf(id, rows, file, kind)) { return out; }
    std::vector<cascade::core::OwnWindowKind> others;
    std::vector<std::string> sameFile;   // every open page of this plugin, the module's info page too
    for (const std::string& other : openIds) {
        if (other == id) { continue; }
        const WindowRef w = parseWindowId(other, rows);
        if (!w.ok || w.file != file) { continue; }
        sameFile.push_back(other);
        std::string f;
        cascade::core::OwnWindowKind k = cascade::core::OwnWindowKind::Page;
        if (ownWindowOf(other, rows, f, k)) { others.push_back(k); }
    }
    if (!cascade::core::closingStopsPlugin(kind, others)) { return out; }
    out.stops = true;
    out.file = file;
    out.close.insert(out.close.end(), sameFile.begin(), sameFile.end());
    return out;
}

std::vector<SimpleEntry> simpleList(const std::vector<PluginRow>& rows, bool receiverRunning, const std::string& query) {
    const auto lower = [](std::string s) {
        for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
        return s;
    };
    const std::string wanted = lower(query);
    std::vector<const PluginRow*> shown;
    bool grouped = false;
    for (const PluginRow& r : rows) {
        if (!r.category.empty()) { grouped = true; }
        if (!wanted.empty() && lower(r.name).find(wanted) == std::string::npos) { continue; }
        shown.push_back(&r);
    }
    const auto groupOf = [&](const PluginRow& r) { return grouped ? (r.category.empty() ? std::string(cascade::i18n::tr("OTHER")) : r.category) : std::string(); };
    // the drawer's order: by category (a plugin with none first, as "" sorts), the table's order inside one
    if (grouped) { std::stable_sort(shown.begin(), shown.end(), [](const PluginRow* a, const PluginRow* b) { return a->category < b->category; }); }
    std::vector<SimpleEntry> out;
    std::string last;
    for (const PluginRow* r : shown) {
        SimpleEntry e;
        e.name = r->name;
        e.file = r->file;
        e.group = groupOf(*r);
        e.showGroup = grouped && e.group != last;
        last = e.group;
        e.state = simpleState(*r, receiverRunning);
        e.key = simpleKey(*r);
        out.push_back(std::move(e));
    }
    return out;
}

namespace {

bool holds(const std::vector<Section>& v, Section s) { return std::find(v.begin(), v.end(), s) != v.end(); }

const PluginRow* rowNamed(const std::vector<PluginRow>& rows, const std::string& name) { return name.empty() ? nullptr : rowByName(rows, name); }

}  // namespace

MenuPlan planToSimple(const std::vector<OpenTab>& tabs, const std::string& front, const std::string& outputFilter, const std::vector<PluginRow>& rows) {
    MenuPlan plan;
    plan.outputFilter = outputFilter;
    struct Found { std::vector<Section> open; bool inFront = false; Section frontSection = Section::About; };
    std::map<std::string, Found> found;
    std::vector<std::string> order;
    const auto take = [&](const std::string& file, Section s, const std::string& id) {
        auto it = found.find(file);
        if (it == found.end()) { it = found.emplace(file, Found{}).first; order.push_back(file); }
        it->second.open.push_back(s);
        if (id == front) { it->second.inFront = true; it->second.frontSection = s; }
        plan.close.push_back(id);
    };
    for (const OpenTab& t : tabs) {
        if (t.torn) { continue; }
        if (t.id == "fitted") { plan.close.push_back(t.id); continue; }   // the list replaces it
        if (t.id == "output") {
            const PluginRow* r = rowNamed(rows, outputFilter);
            if (r != nullptr) { take(r->file, Section::Output, t.id); plan.outputFilter.clear(); }
            continue;
        }
        const WindowRef w = parseWindowId(t.id, rows);
        if (w.ok && !w.pluginPage) { take(w.file, w.section, t.id); }
    }
    for (const std::string& file : order) {
        const Found& f = found[file];
        const PluginRow* r = rowByFile(rows, file);
        if (r == nullptr) { continue; }
        PlannedPage p;
        p.id = pluginPageId(file);
        p.file = file;
        const Section usual = defaultSection(*r, true);
        if (f.inFront) { p.section = f.frontSection; plan.front = p.id; }
        else if (holds(f.open, usual)) { p.section = usual; }
        else {
            // the first of its open windows, in tab order
            p.section = Section::About;
            for (const Section s : sectionsOf(*r, true)) { if (holds(f.open, s)) { p.section = s; break; } }
        }
        plan.add.push_back(std::move(p));
    }
    return plan;
}

MenuPlan planToExpert(const std::vector<OpenTab>& tabs, const std::string& front, const std::string& outputFilter, const std::vector<PluginRow>& rows) {
    MenuPlan plan;
    plan.outputFilter = outputFilter;
    bool outputOpen = false;
    for (const OpenTab& t : tabs) { if (t.id == "output") { outputOpen = true; } }
    bool filterTaken = false;
    for (const OpenTab& t : tabs) {
        const std::string prefix = "plugin:";
        if (t.id.rfind(prefix, 0) != 0) { continue; }
        plan.close.push_back(t.id);
        const PluginRow* r = rowByFile(rows, t.id.substr(prefix.size()));
        if (r == nullptr) { continue; }
        const bool inFront = t.id == front;
        const bool runs = r->loaded && !r->stopped;
        // the section the page was on, as a window of today's kind
        Section shown = runs ? t.section : Section::About;
        if (shown == Section::Settings) {
            const Section usual = defaultSection(*r, true);
            shown = sectionIsData(usual) ? usual : Section::About;
        }
        const auto addPage = [&](Section s) {
            PlannedPage p;
            p.id = windowIdFor(*r, s);
            p.section = s;
            p.file = r->file;
            if (t.torn && s == shown) { p.torn = true; p.rectFrom = t.id; }
            plan.add.push_back(std::move(p));
        };
        if (runs) { for (const Section s : sectionsOf(*r, false)) { if (sectionIsData(s)) { addPage(s); } } }
        if (shown == Section::About) { addPage(Section::About); }
        if (shown == Section::Output) {
            // the one Decoder output page: narrowed to this plugin when it was in front, or when no output page was open and none has taken it
            if (inFront || (!outputOpen && !filterTaken)) { plan.outputFilter = r->name; filterTaken = true; }
            bool already = false;
            for (const PlannedPage& p : plan.add) { if (p.id == "output") { already = true; } }
            if (!already && !outputOpen) { addPage(Section::Output); }
        }
        if (inFront && !t.torn) { plan.front = windowIdFor(*r, shown); }
    }
    return plan;
}

}  // namespace foxsdr::slintkit
