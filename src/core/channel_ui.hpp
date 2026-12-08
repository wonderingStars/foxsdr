// THE RULES OF THE "Channels" CONTROL, shared by both windows, the command palette, the frequency box and the band-plan strip. The channel tables and the
// channel mode itself are core/channel_plans.hpp and the engine's CHANNEL op: nothing here adds or changes a plan, a frequency or a mode, and nothing here tunes.
// It answers: what the plans are called (as people say them), which plan covers a frequency and which channel is nearest, what the control reads, which channel a
// typed text means, and which plan a band of the band-plan strip leads to. Receive only.
//
// THE OFFER RULE. A plan COVERS a frequency when it lies within half a channel of the plan's channels: channels no more than 50 kHz apart form one block (so CB's
// 20 kHz gaps are inside the CB band, and MURS's five frequencies are not 2.8 MHz of MURS). Only the frequencies the plan TUNES count: the coast side of a marine
// two-frequency channel is not offered, because entering the plan there would tune the ship's frequency 4.6 MHz away. Where two plans cover one frequency the
// first of the table wins (PMR446 analogue before digital, FRS before GMRS). The nearest channel exactly between two is the earlier one in the plan's table.
//
// Pure: no window, no engine, no file, no thread.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "core/channel_plans.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::channelui {

// One plan of a family, and what it is called where the family has more than one ("" otherwise).
struct Variant {
    const char* id;
    const char* name;
};

// A plan as people say it. `name` is the list's, `shortName` the control's ("CB 19", "PMR 8", "Marine 16"); both go through tr().
struct Family {
    const char* name;
    const char* shortName;
    const char* word;                     // a title's ("CB channel 19", "PMR446 channel 8")
    std::vector<Variant> plans;           // the first is the one a plain "cb" / "pmr" / "marine" means
    std::vector<const char*> words;       // what a typed query may call it (lower case, longest first)
};

inline const std::vector<Family>& families() {
    static const std::vector<Family> f = {
        {FOX_TR_NOOP("CB 27 MHz"), "CB", "CB", {{"cb-cept-40", ""}}, {"cb"}},   // not-translated: "CB" is what people call it
        {"PMR446", "PMR", "PMR446",                                       // not-translated: the band's own name
         {{"pmr446-analogue", FOX_TR_NOOP("Analogue, 16 channels")}, {"pmr446-digital-12k5", FOX_TR_NOOP("Digital 12.5 kHz, 16 channels")}, {"pmr446-digital-6k25", FOX_TR_NOOP("Digital 6.25 kHz, 32 channels")}},
         {"pmr446", "pmr"}},
        {FOX_TR_NOOP("Marine VHF"), FOX_TR_NOOP("Marine"), FOX_TR_NOOP("Marine VHF"), {{"marine-vhf-itu", ""}}, {"marine vhf", "marine"}},
        {"FRS", "FRS", "FRS", {{"frs-us", ""}}, {"frs"}},      // not-translated: the service's initials
        {"GMRS", "GMRS", "GMRS", {{"gmrs-us", ""}}, {"gmrs"}},  // not-translated: the service's initials
        {"MURS", "MURS", "MURS", {{"murs-us", ""}}, {"murs"}},  // not-translated: the service's initials
    };
    return f;
}

inline const Family* familyOfPlan(const std::string& planId) {
    for (const Family& f : families()) {
        for (const Variant& v : f.plans) { if (planId == v.id) { return &f; } }
    }
    return nullptr;
}

inline std::string familyName(const Family& f) { return cascade::i18n::tr(f.name); }

// The regions the data states (ChannelPlan::region), as the window's language says them.
inline const char* const kRegions[] = {FOX_TR_NOOP("Europe (CEPT)"), FOX_TR_NOOP("USA"), FOX_TR_NOOP("International")};

// The region the data states for the family's first plan ("Europe (CEPT)", "USA", "International").
inline std::string regionOf(const Family& f) {
    const tuning::ChannelPlan* p = f.plans.empty() ? nullptr : tuning::findPlan(f.plans.front().id);
    if (p == nullptr) { return {}; }
    for (const char* r : kRegions) { if (p->region == r) { return cascade::i18n::tr(r); } }
    return p->region;
}

// The variant's own name ("Analogue, 16 channels"), "" for a family with one plan.
inline std::string variantName(const std::string& planId) {
    const Family* f = familyOfPlan(planId);
    if (f == nullptr) { return {}; }
    for (const Variant& v : f->plans) { if (planId == v.id && v.name[0] != '\0') { return cascade::i18n::tr(v.name); } }
    return {};
}

// "CB 19", "PMR 8", "Marine 16"; "" for a plan this file does not know.
inline std::string shortText(const std::string& planId, const std::string& label) {
    const Family* f = familyOfPlan(planId);
    return f == nullptr ? std::string() : std::string(cascade::i18n::tr(f->shortName)) + " " + label;
}

namespace detail {

constexpr double kJoinHz = 50000.0;

inline bool covers(const tuning::ChannelPlan& p, double hz) {
    std::vector<double> f;
    f.reserve(p.channels.size());
    for (const tuning::PlanChannel& c : p.channels) { f.push_back(c.freqHz); }
    std::sort(f.begin(), f.end());
    const double pad = std::max(p.spacingHz, p.tuneBandwidthHz()) / 2.0;
    for (std::size_t i = 0; i < f.size();) {
        std::size_t j = i;
        while (j + 1 < f.size() && f[j + 1] - f[j] <= kJoinHz) { ++j; }
        if (hz >= f[i] - pad - 0.5 && hz <= f[j] + pad + 0.5) { return true; }
        i = j + 1;
    }
    return false;
}

inline const tuning::PlanChannel* nearestTuned(const tuning::ChannelPlan& p, double hz) {
    const tuning::PlanChannel* best = nullptr;
    double bd = 0.0;
    for (const tuning::PlanChannel& c : p.channels) {
        const double d = std::fabs(c.freqHz - hz);
        if (best == nullptr || d < bd - 0.5) { best = &c; bd = d; }
    }
    return best;
}

inline std::string squeezed(const std::string& s) {
    std::string out;
    for (const char c : s) {
        if (!std::isspace(static_cast<unsigned char>(c))) { out += static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    }
    return out;
}

inline bool allDigits(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

inline std::string withoutLeadingZeros(const std::string& s) {
    const std::size_t i = s.find_first_not_of('0');
    return i == std::string::npos ? std::string("0") : s.substr(i);
}

}  // namespace detail

// What to offer at a frequency: the plan that covers it and its nearest channel. planId "" = no plan covers it.
struct Offer {
    std::string planId;
    std::string label;
    double channelHz = 0.0;
};

inline Offer offerFor(double hz) {
    if (!std::isfinite(hz) || !(hz > 0.0)) { return {}; }
    for (const tuning::ChannelPlan& p : tuning::channelPlans()) {
        if (!detail::covers(p, hz)) { continue; }
        if (const tuning::PlanChannel* c = detail::nearestTuned(p, hz)) { return {p.id, c->label, c->freqHz}; }
    }
    return {};
}

// The label of the plan's channel a typed text means ("019" -> "19", "1" -> marine "01", "ais1" -> "AIS 1", "7" -> GMRS "G7"); "" when the plan has none.
inline std::string resolveChannel(const std::string& planId, const std::string& typed) {
    const tuning::ChannelPlan* p = tuning::findPlan(planId);
    const std::string want = detail::squeezed(typed);
    if (p == nullptr || want.empty()) { return {}; }
    for (const tuning::PlanChannel& c : p->channels) { if (detail::squeezed(c.label) == want) { return c.label; } }
    if (!detail::allDigits(want)) { return {}; }
    const std::string number = detail::withoutLeadingZeros(want);
    for (const tuning::PlanChannel& c : p->channels) {
        std::string l = detail::squeezed(c.label);
        if (!l.empty() && (l[0] == 'g' || l[0] == 'm')) { l.erase(0, 1); }   // the GMRS and MURS labels carry a letter
        if (detail::allDigits(l) && detail::withoutLeadingZeros(l) == number) { return c.label; }
    }
    return {};
}

enum class Mode { None, Offer, On };

// What the control reads.
struct Control {
    Mode mode = Mode::None;
    std::string text;        // "Channels", "CB: channel 19 is 27.185 MHz", "CB 19"
    std::string planId;      // the plan offered, or the plan in force
    std::string label;       // its channel
    bool away = false;       // on a plan, and the radio has since been tuned off the channel
};

using MhzText = std::function<std::string(double)>;

// `activePlan` / `activeLabel` / `activeHz` are the engine's fact.channel.<radio>.*, `tunedHz` the radio's tuned frequency.
inline Control control(const std::string& activePlan, const std::string& activeLabel, double activeHz, double tunedHz, const MhzText& mhz = {}) {
    Control c;
    if (familyOfPlan(activePlan) != nullptr) {
        c.mode = Mode::On;
        c.planId = activePlan;
        c.label = activeLabel;
        c.text = shortText(activePlan, activeLabel);
        c.away = activeHz > 0.0 && tunedHz > 0.0 && std::fabs(tunedHz - activeHz) > 500.0;
        return c;
    }
    const Offer o = offerFor(tunedHz);
    if (o.planId.empty()) {
        c.text = cascade::i18n::tr("Channels");
        return c;
    }
    c.mode = Mode::Offer;
    c.planId = o.planId;
    c.label = o.label;
    c.text = cascade::core::formatText(cascade::i18n::tr("%s: channel %s is %s"), cascade::i18n::tr(familyOfPlan(o.planId)->shortName), o.label.c_str(),
                                       (mhz ? mhz(o.channelHz) : tuning::channelMhzText(o.channelHz)).c_str());
    return c;
}

// ---- typed text --------------------------------------------------------------------------------------------------------------------------------

// One answer to a typed text: a plan, and a channel of it ("" = the plan itself).
struct Row {
    std::string planId;
    std::string label;
};

namespace detail {

struct Query {
    bool ok = false;
    const Family* family = nullptr;   // nullptr: "channel 16" / "channels"
    std::string channel;              // "" = none typed
};

inline Query parse(const std::string& text) {
    std::string s;
    for (const char c : text) {
        if (std::isspace(static_cast<unsigned char>(c))) { if (!s.empty() && s.back() != ' ') { s += ' '; } }
        else { s += static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    }
    if (!s.empty() && s.back() == ' ') { s.pop_back(); }
    // the word, then nothing, or a space and the channel, or the channel's digits at once ("cb19")
    const auto take = [&](const std::string& word, std::string& rest) {
        if (s.compare(0, word.size(), word) != 0) { return false; }
        if (s.size() == word.size()) { rest.clear(); return true; }
        const char next = s[word.size()];
        if (next == ' ') { rest = s.substr(word.size() + 1); return true; }
        if (next >= '0' && next <= '9') { rest = s.substr(word.size()); return true; }
        return false;
    };
    Query q;
    std::string rest;
    for (const Family& f : families()) {
        for (const char* w : f.words) {
            if (take(w, rest)) { q.ok = true; q.family = &f; q.channel = rest; return q; }
        }
    }
    for (const char* w : {"channels", "channel", "ch"}) {
        if (take(w, rest)) {
            q.ok = !(rest.empty() && std::string(w) == "ch");   // "ch" alone is the start of too many words
            q.channel = rest;
            return q;
        }
    }
    return q;
}

}  // namespace detail

// The rows a typed text finds, best first. `activePlan` is the radio's plan ("" none) and `tunedHz` its frequency: they decide what "channel 16" means first.
inline std::vector<Row> searchRows(const std::string& text, const std::string& activePlan, double tunedHz) {
    std::vector<Row> out;
    const detail::Query q = detail::parse(text);
    if (!q.ok) { return out; }
    const auto add = [&](const std::string& planId) {
        if (tuning::findPlan(planId) == nullptr) { return; }
        std::string label;
        if (!q.channel.empty()) {
            label = resolveChannel(planId, q.channel);
            if (label.empty()) { return; }
        }
        for (const Row& r : out) { if (r.planId == planId) { return; } }
        out.push_back({planId, label});
    };
    if (q.family != nullptr) {
        for (const Variant& v : q.family->plans) { add(v.id); }
        return out;
    }
    if (!q.channel.empty()) {
        add(activePlan);
        add(offerFor(tunedHz).planId);
    }
    for (const Family& f : families()) {
        bool have = false;   // a family already listed (by its variant in force) is not listed twice
        for (const Row& r : out) { if (familyOfPlan(r.planId) == &f) { have = true; } }
        if (!have) { add(f.plans.front().id); }
    }
    return out;
}

// What the frequency box tunes for a typed text: a plan word with a channel ("cb19", "pmr 8"; the variant in force is kept), or "ch 16" where there is a plan to
// mean - the one in force, else the one covering the tuned frequency. planId "" = this is not a channel.
inline Row typedChannel(const std::string& text, const std::string& activePlan, double tunedHz) {
    const detail::Query q = detail::parse(text);
    if (!q.ok || q.channel.empty()) { return {}; }
    const auto answer = [&](const std::string& planId) {
        const std::string label = resolveChannel(planId, q.channel);
        return label.empty() ? Row{} : Row{planId, label};
    };
    if (q.family == nullptr) {
        const std::string planId = familyOfPlan(activePlan) != nullptr ? activePlan : offerFor(tunedHz).planId;
        return planId.empty() ? Row{} : answer(planId);
    }
    if (familyOfPlan(activePlan) == q.family) {
        const Row r = answer(activePlan);
        if (!r.planId.empty()) { return r; }
    }
    for (const Variant& v : q.family->plans) {
        const Row r = answer(v.id);
        if (!r.planId.empty()) { return r; }
    }
    return {};
}

// A search row's title: "CB channel 19", "PMR446 channel 8 (Digital 6.25 kHz, 32 channels)"; the plan itself reads as the list reads it ("CB 27 MHz").
inline std::string rowTitle(const Row& r) {
    const Family* f = familyOfPlan(r.planId);
    if (f == nullptr) { return {}; }
    std::string t = r.label.empty() ? std::string(cascade::i18n::tr(f->name))
                                    : cascade::core::formatText(cascade::i18n::tr("%s channel %s"), cascade::i18n::tr(f->word), r.label.c_str());
    if (r.planId != f->plans.front().id) { t += " (" + variantName(r.planId) + ")"; }
    return t;
}

// A search row's second line: where the channel is (the plan's first when no channel is named) and the region.
inline std::string rowDetail(const Row& r) {
    const Family* f = familyOfPlan(r.planId);
    const tuning::ChannelPlan* p = tuning::findPlan(r.planId);
    if (f == nullptr || p == nullptr || p->channels.empty()) { return {}; }
    const tuning::PlanChannel* at = &p->channels.front();
    for (const tuning::PlanChannel& c : p->channels) { if (!r.label.empty() && c.label == r.label) { at = &c; } }
    return r.label.empty() ? regionOf(*f) : tuning::channelMhzText(at->freqHz) + ", " + regionOf(*f);
}

// The sentence for a typed text that names a channel nobody can tune ("CB has no channel 41"), "" for a text that is no channel at all or one typedChannel tunes.
inline std::string typedRefusal(const std::string& text, const std::string& activePlan, double tunedHz) {
    const detail::Query q = detail::parse(text);
    if (!q.ok || q.channel.empty() || !typedChannel(text, activePlan, tunedHz).planId.empty()) { return {}; }
    // only something shaped like a channel: it carries a digit
    if (std::none_of(q.channel.begin(), q.channel.end(), [](char c) { return c >= '0' && c <= '9'; })) { return {}; }
    const Family* f = q.family;
    if (f == nullptr) { f = familyOfPlan(familyOfPlan(activePlan) != nullptr ? activePlan : offerFor(tunedHz).planId); }
    if (f == nullptr) { return cascade::i18n::tr("Say which plan the channel is in, for example: cb 19"); }
    return cascade::core::formatText(cascade::i18n::tr("%s has no channel %s"), cascade::i18n::tr(f->shortName), q.channel.c_str());
}

// ---- the band-plan strip ------------------------------------------------------------------------------------------------------------------------

// What the strip's name is called when it can be pressed ("PMR446: tune by channel").
inline std::string bandActionLabel(const std::string& bandName) { return cascade::core::formatText(cascade::i18n::tr("%s: tune by channel"), bandName.c_str()); }

// The plan a band of the strip leads to: the band's name says the plan as a word of its own AND at least half of the band lies on the plan's channels. "" = none.
inline std::string planForBand(const std::string& bandName, double loHz, double hiHz) {
    if (!(hiHz > loHz)) { return {}; }
    std::string name;
    for (const char c : bandName) { name += static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    const auto hasWord = [&](const std::string& w) {
        const auto alnum = [&](std::size_t i) { return std::isalnum(static_cast<unsigned char>(name[i])) != 0; };
        for (std::size_t at = name.find(w); at != std::string::npos; at = name.find(w, at + 1)) {
            if ((at == 0 || !alnum(at - 1)) && (at + w.size() >= name.size() || !alnum(at + w.size()))) { return true; }
        }
        return false;
    };
    for (const Family& f : families()) {
        bool named = false;
        for (const char* w : f.words) { named = named || hasWord(w); }
        if (!named) { continue; }
        const tuning::ChannelPlan* p = tuning::findPlan(f.plans.front().id);
        if (p == nullptr) { continue; }
        constexpr int kSamples = 64;
        int on = 0;
        for (int i = 0; i < kSamples; ++i) {
            if (detail::covers(*p, loHz + (hiHz - loHz) * (static_cast<double>(i) + 0.5) / kSamples)) { ++on; }
        }
        if (on * 2 >= kSamples) { return p->id; }
    }
    return {};
}

// The channel a press on that band's name enters: the one nearest the tuned frequency when the radio is in the band, else the one nearest the band's middle.
inline std::string channelForBand(const std::string& planId, double tunedHz, double loHz, double hiHz) {
    const tuning::ChannelPlan* p = tuning::findPlan(planId);
    if (p == nullptr) { return {}; }
    const double at = tunedHz >= loHz && tunedHz <= hiHz ? tunedHz : (loHz + hiHz) / 2.0;
    const tuning::PlanChannel* c = detail::nearestTuned(*p, at);
    return c != nullptr ? c->label : std::string();
}

}  // namespace cascade::core::channelui
