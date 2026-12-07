// kit_publish_menus.cpp - THE PLUGIN MENUS' TWO MODES, the publisher's half (0.99.119; core/plugin_menus.hpp, plugin_menus_logic.hpp, ui/plugin_menus.slint).
//
// SIMPLE: the DECODE panel is "Your plugins" (a row each) and a plugin has ONE page "plugin:<file>" whose tabs are today's windows. Nothing is copied: the page's
// `kind` is the shown section's kind, so the bodies, their fills and their key handlers in kit_publish.cpp serve both modes; today's ids ("map:<name>",
// "module:<file>" ...) are read as sections of that page (aim, findPage, openPage). EXPERT is the publisher as it was.
//
// Nothing here starts, stops or tunes a plugin except the keys that do so today (a row's Start / Stop and the page's).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "kit_publish.hpp"
#include "safe_text.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

#include "core/i18n.hpp"
#include "core/plugin_ui_data.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::slintkit {

namespace {

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }
template <class T> std::shared_ptr<slint::Model<T>> model(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

// the words of the read-back seams (never translated: a script reads them)
const char* seamSection(Section s) {
    switch (s) {
        case Section::Map: return "Map";
        case Section::Table: return "Table";
        case Section::Instrument: return "Instrument";
        case Section::Picture: return "Picture";
        case Section::Output: return "Output";
        case Section::Settings: return "Settings";
        case Section::About: break;
    }
    return "About";
}

// What the plugin is doing, in Simple's words: fittedStateSentence's cases (kit_logic.cpp) with "plugin" and "installed" for "module" and "fitted".
std::string simpleStateSentence(const PluginRow& m, bool receiverRunning) {
    switch (fittedState(m, receiverRunning)) {
        case FittedState::Refused: return m.error.empty() ? std::string(cascade::i18n::tr("The host refused this file and recorded no reason.")) : m.error;
        case FittedState::Stopped: return cascade::i18n::tr("You stopped this plugin. It stays installed and does nothing until you start it again.");
        case FittedState::NoSignal: return cascade::i18n::tr("Installed, and it takes no signal. Nothing is sent to this plugin; it works through the capabilities listed above.");
        case FittedState::Fed: return cascade::i18n::tr("Installed and being fed. The receiver is running and this plugin can decode at the rate it is producing.");
        case FittedState::Idle:
            return cascade::i18n::tr("Installed, and idle. Nothing is using this plugin, so it is not running and costs nothing. It starts by itself when you open its window or its map, and goes quiet again 30 seconds after you finish with it. Tick KEEP RUNNING to have it run all the time.");
        case FittedState::NotFed: break;
    }
    const std::string& detail = !m.idleDetail.empty() ? m.idleDetail : m.idle;
    if (!receiverRunning) {
        if (m.fed) { return cascade::i18n::tr("Installed, and fed nothing because the receiver is stopped. It can decode at the rate the receiver is set to, so starting the receiver is all this needs."); }
        if (!detail.empty()) { return cascade::core::formatText(cascade::i18n::tr("Installed, and fed nothing because the receiver is stopped. There is a second reason as well: %s"), detail.c_str()); }
        return cascade::i18n::tr("Installed, and fed nothing because the receiver is stopped.");
    }
    if (!detail.empty()) { return detail; }
    return cascade::i18n::tr("Installed, and not being fed. No reason was recorded for it.");
}

std::string simpleDateText(std::int64_t unixSeconds) {
    if (unixSeconds <= 0) { return std::string(); }
    const std::time_t tt = static_cast<std::time_t>(unixSeconds);
    std::tm tmv{};
#if defined(_WIN32)
    if (localtime_s(&tmv, &tt) != 0) { return std::string(); }
#else
    if (localtime_r(&tt, &tmv) == nullptr) { return std::string(); }
#endif
    char b[48];
    std::strftime(b, sizeof(b), "%Y-%m-%d", &tmv);
    return cascade::core::formatText(cascade::i18n::tr("installed %s"), b);
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------------------
void KitPublisher::setMenus(bool simple) {
    simpleMenus_ = simple;
    ui_.set_menus_switch_shown(true);
    ui_.set_menus_simple(simple);
    ui_.global<::Tour>().set_simple_menus(simple);
}

std::vector<PluginRow> KitPublisher::rowsWithTitles() const {
    std::vector<PluginRow> rows = kit_.lists().rows;
    for (PluginRow& r : rows) {
        if ((r.caps & CASCADE_CAP_INSTRUMENT) == 0u || !r.instrumentTitle.empty()) { continue; }
        const cascade::core::HostInstrument* in = kit_.instrumentOf(r.name, std::string());
        r.instrumentTitle = in != nullptr ? in->title : r.name;
    }
    return rows;
}

bool KitPublisher::hasSettingsFor(const PluginRow& r) const {
    if (!r.loaded) { return false; }
    const SettingsSet* set = settingsFor(kit_.lists().settings, r.file);
    if (set != nullptr && !set->fields.empty()) { return true; }
    if (!r.stopped && !cascade::core::plateCommands(r.commands).empty()) { return true; }
    return r.decoder || offersSetup(&r) || runsOnFor(r, radioMask_).shown();
}

void KitPublisher::selectSection(Page& p, Section s) {
    const PluginRow* r = rowByFile(kit_.lists().rows, p.file);
    p.section = s;
    p.kind = sectionKind(s);
    p.title = p.plugin;
    if (r != nullptr) {
        if (s == Section::Map) { p.title = mapTitle(r->name); }
        else if (s == Section::Picture) { p.title = imageTitle(r->name); }
        else if (s == Section::Table) {
            const cascade::core::HostPanel* panel = kit_.panelOf(r->name, std::string());
            p.title = !r->panelTitle.empty() ? r->panelTitle : panel != nullptr ? panel->title : r->name;
        } else if (s == Section::Instrument) {
            const cascade::core::HostInstrument* in = kit_.instrumentOf(r->name, std::string());
            p.title = !r->instrumentTitle.empty() ? r->instrumentTitle : in != nullptr ? in->title : r->name;
        }
    }
    lastSection_[p.file] = s;
}

KitPublisher::Page* KitPublisher::pluginPage(const std::string& file) {
    const std::string id = pluginPageId(file);
    for (Page& p : pages_) { if (p.id == id) { return &p; } }
    const PluginRow* r = rowByFile(kit_.lists().rows, file);
    if (r == nullptr) { return nullptr; }
    Page p;
    p.id = id;
    p.simple = true;
    p.plugin = r->name;
    p.file = r->file;
    p.tx = 60.f + 24.f * static_cast<float>(pages_.size() % 6);
    p.ty = 40.f + 24.f * static_cast<float>(pages_.size() % 6);
    const std::vector<Section> sections = sectionsOf(*r, hasSettingsFor(*r));
    const auto last = lastSection_.find(file);
    const Section want = last != lastSection_.end() && std::find(sections.begin(), sections.end(), last->second) != sections.end() ? last->second : defaultSection(*r, hasSettingsFor(*r));
    pages_.push_back(std::move(p));
    selectSection(pages_.back(), want);
    syncOpenSet();
    return &pages_.back();
}

void KitPublisher::openSimple(const std::string& file, Section s) {
    Page* p = pluginPage(file);
    if (p == nullptr) { return; }
    selectSection(*p, s);
    syncOpenSet();
    if (p->torn) { p->rolled = false; return; }
    const std::string id = p->id;
    showPage(id);
}

// Today's id, in Simple: the section of the plugin's page that it names, chosen and returned as that page's id. Anything else (and everything in Expert) is returned as it is.
std::string KitPublisher::aim(const std::string& id) {
    if (!simpleMenus_) { return id; }
    const WindowRef w = parseWindowId(id, kit_.lists().rows);
    if (!w.ok || w.pluginPage) { return id; }
    for (const Page& p : pages_) { if (p.id == id) { return id; } }   // a part torn off into a window of its own keeps its id
    Page* p = pluginPage(w.file);
    if (p == nullptr) { return id; }
    selectSection(*p, w.section);
    syncOpenSet();
    return pluginPageId(w.file);
}

std::string KitPublisher::pageWord(const Page& p) const { return p.simple ? p.plugin + "[" + seamSection(p.section) + "]" : p.title; }

// ---------------------------------------------------------------------------------------------------------------------------------
// THE SWITCH: the open tabs become the other mode's (plugin_menus_logic planToSimple / planToExpert). No plugin is started or stopped and nothing is tuned.
void KitPublisher::switchMenus(bool simple) {
    if (simple == simpleMenus_) { return; }
    std::vector<OpenTab> tabs;
    for (const Page& p : pages_) { tabs.push_back(OpenTab{p.id, p.torn, p.section}); }
    const int shown = currentPage();
    const int view = ui_.get_view_index();
    const std::string front = shown >= 0 ? pages_[static_cast<std::size_t>(shown)].id : std::string();
    const std::vector<PluginRow> rows = rowsWithTitles();
    const MenuPlan plan = simple ? planToSimple(tabs, front, outputFilter_, rows) : planToExpert(tabs, front, outputFilter_, rows);
    const std::vector<Page> before = pages_;
    setMenus(simple);
    pages_.erase(std::remove_if(pages_.begin(), pages_.end(), [&](const Page& p) { return std::find(plan.close.begin(), plan.close.end(), p.id) != plan.close.end(); }), pages_.end());
    outputFilter_ = plan.outputFilter;
    for (const PlannedPage& a : plan.add) {
        const PluginRow* r = rowByFile(rows, a.file);
        if (r == nullptr) { continue; }
        if (simple) {
            if (Page* p = pluginPage(a.file)) { selectSection(*p, a.section); }
            continue;
        }
        std::string title = r->name;
        switch (a.section) {
            case Section::Map: title = mapTitle(r->name); break;
            case Section::Picture: title = imageTitle(r->name); break;
            case Section::Instrument: title = r->instrumentTitle.empty() ? r->name : r->instrumentTitle; break;
            case Section::Table: { const cascade::core::HostPanel* panel = kit_.panelOf(r->name, std::string()); title = !r->panelTitle.empty() ? r->panelTitle : panel != nullptr ? panel->title : r->name; } break;
            case Section::Output: title = cascade::i18n::tr("Decoder output"); break;
            case Section::About: title = r->caps != 0u ? r->name : r->file; break;
            case Section::Settings: break;
        }
        const bool output = a.section == Section::Output;
        Page& p = openPage(a.id, sectionKind(a.section), output ? std::string() : r->name, output ? std::string() : r->file, title);
        if (a.torn) {
            for (const Page& old : before) {
                if (old.id == a.rectFrom) { p.torn = true; p.rolled = old.rolled; p.tx = old.tx; p.ty = old.ty; p.tw = old.tw; p.th = old.th; }
            }
        }
    }
    syncOpenSet();
    // what was in front stays in front; what the plan moved takes its place
    if (view >= 3) {
        ui_.set_view_index(0);
        const std::string want = !plan.front.empty() ? plan.front : front;
        for (std::size_t i = 0; i < pages_.size(); ++i) { if (pages_[i].id == want && !pages_[i].torn) { ui_.set_view_index(3 + static_cast<int>(i)); } }
    }
}

// A part torn off in Simple that is docked again goes back into its plugin's page.
bool KitPublisher::dockSimple(int index) {
    if (!simpleMenus_ || index < 0 || index >= static_cast<int>(pages_.size())) { return false; }
    const Page& p = pages_[static_cast<std::size_t>(index)];
    if (p.simple) { return false; }
    const WindowRef w = parseWindowId(p.id, kit_.lists().rows);
    if (!w.ok) { return false; }
    const std::string id = p.id, file = w.file;
    const Section section = w.section;
    closePage(id);
    openSimple(file, section);
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// What a plugin's ONE page shows over and instead of the page of its section's kind (pageModel has filled that already).
void KitPublisher::fillSimple(const Page& p, PageTab& t, const FoxReceiverState& state, std::string& sig) {
    const PluginRow* r = rowByFile(kit_.lists().rows, p.file);
    t.simple = true;
    t.title = ss(p.plugin);
    t.chip = ss("");
    t.chip_tone = ChipTone::Neutral;
    const std::vector<Section> sections = r != nullptr ? sectionsOf(*r, hasSettingsFor(*r)) : std::vector<Section>{Section::About};
    Section section = p.section;
    if (std::find(sections.begin(), sections.end(), section) == sections.end()) { section = Section::About; }   // (the plugin lost it: refused, removed)
    ::SimpleHead head{};
    head.name = ss(p.plugin);
    std::string maker;
    if (r != nullptr) {
        maker = r->author;
        if (!r->version.empty()) { maker += (maker.empty() ? std::string() : "  \xC2\xB7  ") + cascade::core::formatText(cascade::i18n::tr("version %s"), r->version.c_str()); }
    }
    head.maker = ss(maker);
    const SimpleKey key = r != nullptr ? simpleKey(*r) : SimpleKey::None;
    head.key = ss(key == SimpleKey::Start ? cascade::i18n::tr("Start") : key == SimpleKey::Stop ? cascade::i18n::tr("Stop") : "");
    head.key_tip = ss(key == SimpleKey::Start ? cascade::i18n::tr("Start tunes the radio to the plugin's first preset unless it is already there.")
                      : key == SimpleKey::Stop ? cascade::i18n::tr("Stop this plugin. Nothing is removed.") : "");
    std::vector<slint::SharedString> words;
    int current = 0;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        words.push_back(ss(sectionWord(sections[i])));
        if (sections[i] == section) { current = static_cast<int>(i); }
        sig += std::to_string(static_cast<int>(sections[i]));
    }
    head.sections = model(std::move(words));
    head.current = current;
    head.own_window = sectionIsData(section) && !p.torn && r != nullptr && r->loaded && !r->stopped;
    t.head = head;

    // the presets, once, over every section; the settings are a section of their own, so the fold is not drawn
    fillPrelude(p, t, sig);
    t.has_settings = false;
    t.runs_on = model(std::vector<::RunsOnKey>{});
    t.remove_label = ss("");

    if (section == Section::Settings && r != nullptr) {
        t.kind = 14;
        fillModule(p, t, state, sig);   // its commands and "Set up what it needs", in the order on_page_module_command reads them
        const RunsOnModel ro = runsOnFor(*r, radioMask_);
        std::vector<::RunsOnKey> keys;
        for (const RunsOnKey& k : ro.keys) {
            ::RunsOnKey x{};
            x.label = ss("R" + std::to_string(k.radio));
            x.accessible = ss(cascade::core::formatText(cascade::i18n::tr("Radio %d: %s"), k.radio, r->name.c_str()));
            x.on = k.on;
            keys.push_back(x);
        }
        t.runs_on = model(std::move(keys));
        t.runs_on_label = ss(ro.shown() ? cascade::i18n::tr("Runs on") : "");
        t.runs_on_tip = ss(ro.shown() ? cascade::i18n::tr("The radio this plugin listens to. Choose another to move it there.") : "");
        t.mute_shown = r->decoder;
        t.mutes = r->mutes;
        sig += "set" + std::to_string(ro.shown() ? ro.current : 0) + (r->mutes ? "M" : "");
    } else if (section == Section::About) {
        if (t.kind != 7) { t.kind = 7; fillModule(p, t, state, sig); }
        // "plugin" and "installed" on every Simple screen, never "module" or "fitted"; the permission ticks and what the plugin reaches stay here, its keys are on Settings
        ::ModuleModel m = t.module;
        m.commands = model(std::vector<slint::SharedString>{});
        if (r == nullptr) {
            m.sentence = ss(cascade::i18n::tr("This plugin is no longer installed."));
        } else {
            const bool running = (state.flags & FOXAPI_RX_RUNNING) != 0u;
            m.sentence = ss(simpleStateSentence(*r, running));
            if (std::string(m.settings_note).size() > 0) { m.settings_note = ss(cascade::i18n::tr("Radio settings lets this plugin change the mode, bandwidth, squelch, gains, sample rate, volume and mute, and start or stop the receiver. It is separate from receiver control.")); }
            if (r->loaded) {
                m.reach_lead = ss(cascade::i18n::tr("Declared by the maker, not enforced. An installed plugin is loaded into this application's own process and runs with every privilege the application has: there is no sandbox and no permission model. This list is what the plugin says it PROVIDES, not a limit on what it can take."));
                if ((r->caps & (CASCADE_CAP_HOST_CLIENT | CASCADE_CAP_TX_AUDIO)) == 0u) { m.reach_note = ss(cascade::i18n::tr("The only permissions this console enforces are the per-plugin tune, radio-settings and transmit grants, and this plugin asks for none of them. Nothing else in the list is a gate.")); }
            }
            m.fitted_text = ss(simpleDateText(r->fittedAtUnix));
            const bool armed = armedRemove_ == r->file && nowMs_ - armedAtMs_ < 5000;
            t.remove_label = ss(armed ? cascade::i18n::tr("Confirm delete") : cascade::i18n::tr("Remove"));
            t.remove_tip = ss(cascade::i18n::tr("Removing deletes the plugin's file and nothing else. Its settings and permissions are remembered, so installing the same file again finds them as they were. Press twice to remove."));
            sig += armed ? "rm2" : "rm1";
        }
        t.module = m;
        sig += std::string(m.sentence);
    } else if (r != nullptr && sectionIsData(section) && (!r->loaded || r->stopped)) {
        bool nothing = false;
        if (section == Section::Table) { const auto* panel = kit_.panelOf(p.plugin, p.title); nothing = panel == nullptr || panel->rows.empty(); }
        else if (section == Section::Picture) { const auto* img = kit_.imageOf(p.plugin); nothing = img == nullptr || img->width == 0u; }
        else if (section == Section::Instrument) { const auto* in = kit_.instrumentOf(p.plugin, p.title); nothing = in == nullptr || !in->have; }
        if (nothing) { t.kind = 15; t.note_text = ss(cascade::i18n::tr("Start the plugin to see this.")); }
    }
    sig += "s" + std::to_string(t.kind) + std::to_string(current) + maker + std::string(head.key) + (head.own_window ? "w" : "");
}

// ---------------------------------------------------------------------------------------------------------------------------------
// "Your plugins" (empty in Expert, so nothing of it stays on the window).
void KitPublisher::publishSimpleList(const FoxReceiverState& state, bool outputOffered) {
    const bool running = (state.flags & FOXAPI_RX_RUNNING) != 0u;
    const KitLists& k = kit_.lists();
    const bool search = simpleMenus_ && k.rows.size() > kSimpleSearchAbove;
    if (!search) { simpleSearch_.clear(); }
    const int shown = currentPage();
    const std::string frontFile = shown >= 0 && pages_[static_cast<std::size_t>(shown)].simple ? pages_[static_cast<std::size_t>(shown)].file : std::string();
    std::vector<::SimpleRow> out;
    std::vector<std::string> files;
    std::string sig = simpleMenus_ ? "S" : "E";
    if (simpleMenus_) {
        for (const SimpleEntry& e : simpleList(k.rows, running, simpleSearch_)) {
            ::SimpleRow row{};
            row.name = ss(e.name);
            row.group = ss(e.group);
            row.show_group = e.showGroup;
            row.state = ss(simpleStateWord(e.state));
            row.lamp = e.state == SimpleState::Running ? LampState::Green : e.state == SimpleState::Waiting ? LampState::Yellow : e.state == SimpleState::Problem ? LampState::Red : LampState::Off;
            row.key = ss(e.key == SimpleKey::Start ? cascade::i18n::tr("Start") : e.key == SimpleKey::Stop ? cascade::i18n::tr("Stop") : "");
            row.key_tip = ss(e.key == SimpleKey::Start ? cascade::i18n::tr("Start tunes the radio to the plugin's first preset unless it is already there.")
                             : e.key == SimpleKey::Stop ? cascade::i18n::tr("Stop this plugin. Nothing is removed.") : "");
            row.open = e.file == frontFile;
            sig += e.file + "|" + e.name + e.group + (e.showGroup ? "G" : "") + std::to_string(static_cast<int>(e.state)) + std::to_string(static_cast<int>(e.key)) + (row.open ? "o" : "") + ";";
            files.push_back(e.file);
            out.push_back(std::move(row));
        }
    }
    listFiles_ = std::move(files);
    if (sigs_.changed("simple-rows", sig)) { ui_.set_simple_rows(model(std::move(out))); }
    ui_.set_simple_search_shown(search);
    ui_.set_simple_search(ss(simpleSearch_));
    ui_.set_simple_empty_text(ss(simpleMenus_ && k.rows.empty() ? cascade::i18n::tr("You have no plugins. Get plugins shows what you can add.") : ""));
    ui_.set_simple_output_shown(simpleMenus_ && outputOffered);
    ui_.set_menus_get_chip(ss(simpleMenus_ && storeLit_ ? storeChip_ : std::string()));
    ui_.set_menus_get_tone(storeChipTone_);
}

std::string KitPublisher::menusListLine() const {
    if (!simpleMenus_) { return std::string(); }
    const bool running = (state_.flags & FOXAPI_RX_RUNNING) != 0u;
    static const char* const states[] = {"Running", "Waiting", "Stopped", "Problem"};
    static const char* const keys[] = {"-", "Start", "Stop"};
    std::string s;
    for (const SimpleEntry& e : simpleList(kit_.lists().rows, running, simpleSearch_)) {
        s += (s.empty() ? "" : "; ") + e.name + "=" + states[static_cast<int>(e.state)] + "/" + keys[static_cast<int>(e.key)];
    }
    return s;
}

// ---------------------------------------------------------------------------------------------------------------------------------
void KitPublisher::wireMenus() {
    const auto fileAt = [this](int i) -> std::string { return i >= 0 && i < static_cast<int>(listFiles_.size()) ? listFiles_[static_cast<std::size_t>(i)] : std::string(); };
    const auto rowOfPage = [this](int i) -> const PluginRow* { return i >= 0 && i < static_cast<int>(pages_.size()) ? rowOf(pages_[static_cast<std::size_t>(i)]) : nullptr; };
    // the same call, and the same rule, as the Fitted modules row's key
    const auto run = [this](const PluginRow* r) {
        if (r == nullptr || !r->loaded) { return; }
        if (fittedOffersStart(*r)) { land_.pressed(r->file, nowMs_); }
        kit_.startStop(r->file, !fittedOffersStart(*r));
    };
    auto& ev = ui_.global<::MenuEvents>();
    ev.on_mode_chosen([this](bool simple) {
        if (simple == simpleMenus_) { return; }
        switchMenus(simple);
        if (menusSink_) { menusSink_(simple); }
    });
    ev.on_get_plugins([this] { openStorePage(); });
    ev.on_row_open([this, fileAt](int i) {
        const std::string file = fileAt(i);
        const PluginRow* r = rowByFile(kit_.lists().rows, file);
        if (r == nullptr) { return; }
        Page* p = pluginPage(file);   // the section it was last on this session, else its usual one
        if (p == nullptr) { return; }
        if (p->torn) { p->rolled = false; return; }
        const std::string id = p->id;
        showPage(id);
    });
    ev.on_row_key([this, fileAt, run](int i) { run(rowByFile(kit_.lists().rows, fileAt(i))); });
    ev.on_head_key([rowOfPage, run](int i) { run(rowOfPage(i)); });
    ev.on_search([this](slint::SharedString text) { simpleSearch_ = std::string(text); });
    ev.on_all_output([this] {
        outputFilter_.clear();
        openPage("output", 1, "", "", cascade::i18n::tr("Decoder output"));
        showPage("output");
    });
    ev.on_section([this, rowOfPage](int i, int tab) {
        const PluginRow* r = rowOfPage(i);
        if (r == nullptr) { return; }
        const std::vector<Section> sections = sectionsOf(*r, hasSettingsFor(*r));
        if (tab < 0 || tab >= static_cast<int>(sections.size())) { return; }
        selectSection(pages_[static_cast<std::size_t>(i)], sections[static_cast<std::size_t>(tab)]);
        syncOpenSet();
    });
    ev.on_own_window([this](int i) {
        if (i < 0 || i >= static_cast<int>(pages_.size())) { return; }
        const Page from = pages_[static_cast<std::size_t>(i)];
        if (!from.simple || !sectionIsData(from.section)) { return; }
        const std::vector<PluginRow> rows = rowsWithTitles();
        const PluginRow* r = rowByFile(rows, from.file);
        if (r == nullptr) { return; }
        const std::string id = windowIdFor(*r, from.section);
        for (Page& p : pages_) { if (p.id == id) { p.torn = true; p.rolled = false; return; } }
        Page w;
        w.id = id;
        w.kind = from.kind;
        w.plugin = from.plugin;
        w.file = from.file;
        w.title = from.title;
        w.torn = true;
        w.tx = 60.f + 24.f * static_cast<float>(pages_.size() % 6);
        w.ty = 40.f + 24.f * static_cast<float>(pages_.size() % 6);
        pages_.push_back(std::move(w));
        syncOpenSet();
    });
    ev.on_remove([this, rowOfPage](int i) {
        const PluginRow* r = rowOfPage(i);
        if (r == nullptr) { return; }
        if (armedRemove_ == r->file && nowMs_ - armedAtMs_ < 5000) {
            FoxCommand c{}; c.op = FOXAPI_OP_STORE_REMOVE; std::snprintf(c.text, sizeof(c.text), "%s", r->file.c_str());
            kit_.submit(c);
            armedRemove_.clear();
        } else { armedRemove_ = r->file; armedAtMs_ = nowMs_; }
    });
    ev.on_mute([this, rowOfPage](int i, bool on) { const PluginRow* r = rowOfPage(i); if (r != nullptr) { kit_.setMute(r->file, on); } });
    ev.on_runs_on([this, rowOfPage](int i, int radio) {
        const PluginRow* r = rowOfPage(i);
        if (r != nullptr && radio >= 1 && radio <= 8) { kit_.setPluginRadio(r->file, radio, !r->stopped); }
    });
}

}  // namespace foxsdr::slintkit
