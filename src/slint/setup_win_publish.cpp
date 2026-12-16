// setup_win_publish.cpp - see setup_win_publish.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_win_publish.hpp"

#include <memory>
#include <source_location>
#include <utility>
#include <vector>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"
#include "safe_text.hpp"

namespace foxsdr::setupwin {

namespace {
slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }
}  // namespace

void publishView(SetupWindow& win, const cascade::core::setup::SetupView& v, unsigned& lastGeneration, bool force) {
    if (!force && v.generation == lastGeneration) { return; }
    lastGeneration = v.generation;
    win.set_screen(ss(cascade::core::setup::screenName(v.screen)));
    win.set_window_title(ss(v.windowTitle));
    win.set_step_number(v.stepNumber);
    win.set_step_count(v.stepCount);
    win.set_step_line(ss(v.stepLine));
    win.set_head(ss(v.title));
    win.set_lead(ss(v.subtitle));
    {
        std::vector<SetupRow> rows;
        for (const auto& r : v.rows) { rows.push_back(SetupRow{r.state, ss(r.label), ss(r.text)}); }
        win.set_rows(std::make_shared<slint::VectorModel<SetupRow>>(std::move(rows)));
    }
    win.set_panel_shown(v.panel.shown);
    win.set_panel_tone(v.panel.tone);
    win.set_panel_icon(v.panel.icon);
    win.set_panel_title(ss(v.panel.title));
    win.set_panel_text(ss(v.panel.text));
    {
        std::vector<slint::SharedString> notes;
        for (const auto& n : v.notes) { notes.push_back(ss(n)); }
        win.set_notes(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(notes)));
    }
    {
        std::vector<SetupItem> items;
        for (const auto& i : v.items) {
            SetupItem it;
            it.id = ss(i.id);
            it.title = ss(i.title);
            it.sub = ss(i.sub);
            it.tag = ss(i.tag);
            it.group = ss(i.group);
            it.state = ss(i.state);
            it.icon = i.icon;
            it.tone = i.tone;
            it.selected = i.selected;
            it.ticked = i.ticked;
            it.enabled = i.enabled;
            it.dim = i.dim;
            it.action_id = ss(i.actionId);
            it.action_label = ss(i.actionLabel);
            items.push_back(std::move(it));
        }
        win.set_items(std::make_shared<slint::VectorModel<SetupItem>>(std::move(items)));
    }
    {
        std::vector<SetupBtn> buttons;
        for (const auto& b : v.buttons) { buttons.push_back(SetupBtn{ss(b.id), ss(b.label), b.kind, b.enabled}); }
        win.set_buttons(std::make_shared<slint::VectorModel<SetupBtn>>(std::move(buttons)));
    }
    win.set_can_back(v.canBack);
    win.set_back_label(ss(v.backLabel));
    win.set_foot_note(ss(v.footNote));
    win.set_busy(v.busy);
    win.set_progress(static_cast<float>(v.progress));
    {
        std::vector<slint::SharedString> cs;
        for (const auto& c : v.countries) { cs.push_back(ss(c)); }
        win.set_countries(std::make_shared<slint::VectorModel<slint::SharedString>>(std::move(cs)));
    }
    win.set_country_show_at(v.countryShowAt);
    win.set_country_index(v.countryIndex);
    win.set_town(ss(v.town));
    win.set_country_label(ss(cascade::i18n::tr("Country")));
    win.set_find_label(ss(cascade::i18n::tr("Find")));
    win.set_privacy_line(ss(v.privacyLine));
    win.set_usage_reports(v.usageReports);
    win.set_plugin_count(v.pluginCount);
    win.set_setup_line(ss(v.setupLine));
    win.set_legal_line(ss(v.legalLine));
    win.set_included_line(ss(v.includedLine));
}

void wireActions(SetupWindow& win, std::function<void(const std::string&, int, const std::string&)> onAct) {
    win.on_act([onAct = std::move(onAct)](slint::SharedString id, int n, slint::SharedString text) { onAct(std::string(id), n, std::string(text)); });
}

}  // namespace foxsdr::setupwin
