// channels_publish.cpp - see channels_publish.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "channels_publish.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <source_location>
#include <utility>

#include "core/app_commands.hpp"
#include "core/channel_ui.hpp"
#include "core/i18n.hpp"
#include "core/wire_a_ops.hpp"
#include "plugin_kit.hpp"
#include "safe_text.hpp"

namespace foxsdr::slintchannels {

namespace cu = cascade::core::channelui;
using cascade::i18n::tr;

namespace {

// the engine's CHANNEL op (core/wire_a_ops.hpp)
constexpr long long kSetPlan = 0, kNext = 1, kPrevious = 2, kGoTo = 3, kLeave = 4;
// menu ids: a family, a variant of the family with several, help
constexpr int kIdFamily = ChannelsPublisher::kMenuFirst;
constexpr int kIdVariant = ChannelsPublisher::kMenuFirst + 10;
constexpr int kIdHelp = ChannelsPublisher::kMenuFirst + 30;

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

MenuEntry entry(MenuItemKind kind, int id, const std::string& label, const std::string& hint = std::string(), bool checked = false) {
    return MenuEntry{kind, id, ss(label), ss(hint), checked, true, 0.f};
}

}  // namespace

struct ChannelsPublisher::Impl {
    Env env;
    foxsdr::slintkit::LiveTable table;
    cu::Control shown;
    std::string shownTooltip;
    bool published = false;
    std::string lastNote;

    explicit Impl(Env e) : env(std::move(e)), table(env.api, env.session) {}

    int selected() const { const int r = env.selectedRadio ? env.selectedRadio() : 1; return r < 1 ? 1 : r; }
    std::string fact(int radio, const char* tail) {
        std::string out;
        if (!table.fact("fact.channel." + std::to_string(radio) + "." + tail, out)) { out.clear(); }
        return out;
    }
    std::string activePlan(int radio) { return fact(radio, "plan"); }
    double tuned(int radio) const { return env.tunedHz ? env.tunedHz(radio) : 0.0; }

    void send(long long what, const std::string& text, std::uint32_t radio = 0) {
        if (!env.submit) { return; }
        FoxCommand c{};
        c.structSize = sizeof(c);
        c.op = FOXAPP_OP_CHANNEL;
        c.ival[0] = what;
        if (text.size() >= sizeof(c.text)) { return; }   // a plan id and a label are far shorter than the slot
        std::memcpy(c.text, text.data(), text.size());
        env.submit(c, radio);
    }
    // enter a plan, at a channel of it when one is named (one retune, not two)
    void enter(const std::string& planId, const std::string& label, std::uint32_t radio = 0) {
        send(kSetPlan, label.empty() ? planId : planId + "\t" + label, radio);
    }

    void say(const std::string& sentence) {
        lastNote = sentence;
        if (env.note) { env.note(sentence); }
    }

    std::string tooltipFor(const cu::Control& c) const {
        if (c.mode == cu::Mode::On) {
            std::string t = tr("Wheel: previous or next channel. Click the number to type one. Right-click for all channel plans.");
            if (c.away) { t = std::string(tr("The radio is tuned away from this channel.")) + " " + t; }
            return t;
        }
        if (c.mode == cu::Mode::Offer) {
            return std::string(c.text) + "\n" + tr("Press to tune by channel from here. Nothing is retuned until you press. Right-click for all channel plans.");
        }
        return tr("Tune by channel number: CB, PMR446, marine VHF and others. The list has a Help entry.");
    }

    void refresh() {
        if (env.ui == nullptr) { return; }
        const int radio = selected();
        const std::string plan = activePlan(radio);
        const std::string label = plan.empty() ? std::string() : fact(radio, "label");
        const double hz = plan.empty() ? 0.0 : std::strtod(fact(radio, "freqHz").c_str(), nullptr);
        const cu::Control c = cu::control(plan, label, hz, tuned(radio));
        const std::string tip = tooltipFor(c);
        if (published && c.mode == shown.mode && c.text == shown.text && c.away == shown.away && c.planId == shown.planId && tip == shownTooltip) {
            shown = c;
            return;
        }
        auto& m = env.ui->global<ChannelModel>();
        if (c.mode != cu::Mode::On) { m.set_editing(false); }
        m.set_mode(c.mode == cu::Mode::On ? 2 : c.mode == cu::Mode::Offer ? 1 : 0);
        m.set_text(ss(c.text));
        m.set_tooltip(ss(tip));
        m.set_away(c.away);
        shown = c;
        shownTooltip = tip;
        published = true;
    }

    std::vector<MenuEntry> plansMenu() {
        const cu::Family* active = cu::familyOfPlan(activePlan(selected()));
        std::vector<MenuEntry> e;
        e.push_back(entry(MenuItemKind::Heading, 0, tr("Channel plans")));
        const auto& all = cu::families();
        for (std::size_t i = 0; i < all.size(); ++i) {
            const bool several = all[i].plans.size() > 1;
            e.push_back(entry(several ? MenuItemKind::Submenu : MenuItemKind::Radio, kIdFamily + static_cast<int>(i), cu::familyName(all[i]), cu::regionOf(all[i]), !several && active == &all[i]));
        }
        e.push_back(entry(MenuItemKind::Separator, 0, std::string()));
        e.push_back(entry(MenuItemKind::Item, kIdHelp, tr("Help")));
        return e;
    }

    // the variant of a menu id, "" when the id is none
    static std::string variantOfId(int id) {
        int n = id - kIdVariant;
        if (n < 0) { return {}; }
        for (const cu::Family& f : cu::families()) {
            if (f.plans.size() < 2) { continue; }
            if (n < static_cast<int>(f.plans.size())) { return f.plans[static_cast<std::size_t>(n)].id; }
            n -= static_cast<int>(f.plans.size());
        }
        return {};
    }
};

ChannelsPublisher::ChannelsPublisher(Env env) : p_(std::make_unique<Impl>(std::move(env))) {}
ChannelsPublisher::~ChannelsPublisher() = default;

void ChannelsPublisher::wire() {
    Impl& p = *p_;
    auto& m = p.env.ui->global<ChannelModel>();
    m.on_menu_requested([&p](float x, float y) { if (p.env.openMenu) { p.env.openMenu(p.plansMenu(), x, y); } });
    m.on_offer_clicked([&p] { if (p.shown.mode == cu::Mode::Offer) { p.enter(p.shown.planId, p.shown.label); } });
    m.on_step([&p](int dir) { p.send(dir > 0 ? kNext : kPrevious, std::string()); });
    m.on_leave([&p] { p.send(kLeave, std::string()); });
    m.on_number_clicked([&p] {
        auto& model = p.env.ui->global<ChannelModel>();
        model.set_editor_text(ss(p.shown.label));
        model.set_editing(true);
    });
    m.on_cancelled([&p] { p.env.ui->global<ChannelModel>().set_editing(false); });
    m.on_typed([&p](slint::SharedString text) {
        p.env.ui->global<ChannelModel>().set_editing(false);
        const std::string typed(text);
        if (p.shown.mode != cu::Mode::On || typed.find_first_not_of(" \t") == std::string::npos) { return; }
        const std::string label = cu::resolveChannel(p.shown.planId, typed);
        if (!label.empty()) { p.send(kGoTo, label); return; }
        const cu::Family* f = cu::familyOfPlan(p.shown.planId);
        p.say(cascade::core::formatText(tr("%s has no channel %s"), f != nullptr ? tr(f->shortName) : "", typed.c_str()));
    });
    p.refresh();
}

void ChannelsPublisher::tick(long tickNo) {
    if (!p_->published || tickNo % 3 == 0) { p_->refresh(); }
}

void ChannelsPublisher::menuActivated(int id) {
    Impl& p = *p_;
    if (id == kIdHelp) {
        if (p.env.openHelp) { p.env.openHelp(); }
        return;
    }
    if (const std::string v = Impl::variantOfId(id); !v.empty()) { p.enter(v, std::string()); return; }
    const int n = id - kIdFamily;
    const auto& all = cu::families();
    if (n >= 0 && n < static_cast<int>(all.size()) && all[static_cast<std::size_t>(n)].plans.size() == 1) { p.enter(all[static_cast<std::size_t>(n)].plans.front().id, std::string()); }
}

void ChannelsPublisher::submenuRequested(int id, float x, float y) {
    Impl& p = *p_;
    const int n = id - kIdFamily;
    const auto& all = cu::families();
    if (n < 0 || n >= static_cast<int>(all.size()) || all[static_cast<std::size_t>(n)].plans.size() < 2 || !p.env.openSubmenu) { return; }
    int next = kIdVariant;
    for (int i = 0; i < n; ++i) {
        if (all[static_cast<std::size_t>(i)].plans.size() > 1) { next += static_cast<int>(all[static_cast<std::size_t>(i)].plans.size()); }
    }
    const std::string active = p.activePlan(p.selected());
    std::vector<MenuEntry> e;
    for (const cu::Variant& v : all[static_cast<std::size_t>(n)].plans) { e.push_back(entry(MenuItemKind::Radio, next++, cu::variantName(v.id), std::string(), active == v.id)); }
    p.env.openSubmenu(std::move(e), id, x, y);
}

std::vector<SearchRow> ChannelsPublisher::searchRows(const std::string& query) {
    Impl& p = *p_;
    const int radio = p.selected();
    std::vector<SearchRow> out;
    for (const cu::Row& r : cu::searchRows(query, p.activePlan(radio), p.tuned(radio))) {
        out.push_back({cu::rowTitle(r), cu::rowDetail(r), [&p, r] { p.enter(r.planId, r.label); }, !r.label.empty()});
    }
    return out;
}

bool ChannelsPublisher::typedInFrequencyBox(const std::string& text) {
    Impl& p = *p_;
    const int radio = p.selected();
    const std::string active = p.activePlan(radio);
    const cu::Row r = cu::typedChannel(text, active, p.tuned(radio));
    if (!r.planId.empty()) { p.enter(r.planId, r.label); return true; }
    const std::string why = cu::typedRefusal(text, active, p.tuned(radio));
    if (why.empty()) { return false; }
    p.say(why);
    return true;
}

void ChannelsPublisher::bandClicked(int radio, const std::string& name, double loHz, double hiHz) {
    Impl& p = *p_;
    const std::string plan = cu::planForBand(name, loHz, hiHz);
    if (plan.empty()) { return; }
    const int r = radio > 0 ? radio : p.selected();
    p.enter(plan, cu::channelForBand(plan, p.tuned(r), loHz, hiHz), static_cast<std::uint32_t>(radio > 0 ? radio : 0));
}

std::string ChannelsPublisher::readState(const std::string& what, std::string& out) const {
    const Impl& p = *p_;
    if (what == "mode") { out = p.shown.mode == cu::Mode::On ? "on" : p.shown.mode == cu::Mode::Offer ? "offer" : "none"; return std::string(); }
    if (what == "text") { out = p.shown.text; return std::string(); }
    if (what == "offer") { out = p.shown.mode == cu::Mode::Offer ? p.shown.text : std::string(); return std::string(); }
    if (what == "note") { out = p.lastNote; return std::string(); }
    if (what == "away") { out = p.shown.away ? "1" : "0"; return std::string(); }
    if (what == "tooltip") { out = p.shownTooltip; return std::string(); }
    return "channels.<mode|text|offer|note|away|tooltip>, not " + what;
}

}  // namespace foxsdr::slintchannels
