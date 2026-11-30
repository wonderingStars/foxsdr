// setup_logic.cpp - see setup_logic.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "setup_logic.hpp"

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

#include <algorithm>

namespace foxsdr::slintsetup {
namespace {

namespace cs = cascade::core::setup;
using cascade::core::formatText;
using cascade::i18n::tr;
using foxsdr::slintlanek::kDim;
using foxsdr::slintlanek::kErr;
using foxsdr::slintlanek::kGood;
using foxsdr::slintlanek::kWarn;
using foxsdr::slintlanek::rChoice;
using foxsdr::slintlanek::rField;
using foxsdr::slintlanek::rHeading;
using foxsdr::slintlanek::rKey;
using foxsdr::slintlanek::rNote;
using foxsdr::slintlanek::rReadout;
using foxsdr::slintlanek::rTick;

// The table's words are English literals marked FOX_TR_NOOP: they are said in the window's language here.
std::string said(const std::string& s) { return s.empty() ? s : std::string(tr(s.c_str())); }

constexpr std::size_t kMostPlaces = 8;

const cs::Need* needOf(const View& v) {
    if (v.guide == nullptr || v.need < 0 || static_cast<std::size_t>(v.need) >= v.guide->needs.size()) { return nullptr; }
    return &v.guide->needs[static_cast<std::size_t>(v.need)];
}

const NeedFacts& factsOf(const View& v, std::size_t i) {
    static const NeedFacts none;
    return i < v.facts.size() ? v.facts[i] : none;
}

std::string joined(const std::vector<std::string>& names) {
    std::string out;
    for (const auto& n : names) { out += (out.empty() ? "" : ", ") + n; }
    return out;
}

void listRows(const View& v, std::vector<Row>& out) {
    out.push_back(rNote(tr("This plugin can use the things below. Choose one to be walked through it.")));
    for (std::size_t i = 0; i < v.guide->needs.size(); ++i) {
        const cs::Need& n = v.guide->needs[i];
        out.push_back(rHeading(said(n.title)));
        out.push_back(rReadout(tr("State"), stateWordOf(v, i)));
        out.push_back(rNote(said(n.why)));
        if (n.optional && !n.without.empty()) { out.push_back(rNote(std::string(tr("Optional.")) + " " + said(n.without))); }
        out.push_back(rKey("g.need." + std::to_string(i), formatText(tr("Set up: %s"), said(n.title).c_str())));
    }
}

void whatRows(const View& v, const cs::Need& n, std::vector<Row>& out) {
    const NeedFacts& f = factsOf(v, static_cast<std::size_t>(v.need));
    out.push_back(rHeading(said(n.title)));
    out.push_back(rNote(said(n.why)));
    if (n.optional) { out.push_back(rNote(std::string(tr("Optional.")) + " " + said(n.without))); }
    else if (!n.without.empty()) { out.push_back(rNote(said(n.without))); }
    const bool software = !cs::isSetupOnly(n.check);
    if (software) {
        out.push_back(rReadout(tr("Looks for"), joined(n.fileNames)));
        out.push_back(rReadout(tr("What it is"), said(n.kindLine)));
        out.push_back(rReadout(tr("Licence"), said(n.licence)));
    }
    if (!n.caution.empty()) { out.push_back(rNote(said(n.caution), kWarn)); }
    if (software) { out.push_back(rNote(tr("FoxSDR does not include or supply it."))); }
    const std::string state = stateWordOf(v, static_cast<std::size_t>(v.need));
    out.push_back(rReadout(tr("Right now"), state));
    if (f.checked && f.result.ready()) { out.push_back(rNote(f.result.sentence, kGood)); }
}

void getRows(const cs::Need& n, std::vector<Row>& out) {
    if (!n.publisher.empty()) { out.push_back(rReadout(tr("From"), said(n.publisher))); }   // a proper name is in no catalogue and comes back unchanged
    if (!n.pageUrl.empty()) { out.push_back(rReadout(tr("Address"), n.pageUrl)); }
    for (const auto& line : n.getNotes) { out.push_back(rNote(said(line))); }
    if (!n.pageUrl.empty()) {
        out.push_back(rKey("g.page", tr("Open the download page")));
        out.push_back(rNote(tr("FoxSDR downloads and installs nothing. The key opens that page in your web browser.")));
    }
}

// A setup need's settings, edited where the steps are read. A field that counts only under a tick shows once that tick is on.
void fieldRows(const cs::Need& n, const NeedFacts& f, std::vector<Row>& out) {
    const auto tickIsOn = [&](const std::string& key) {
        for (std::size_t i = 0; i < n.fields.size() && i < f.fields.size(); ++i) {
            if (n.fields[i].key == key) { return f.fields[i].value == "1"; }
        }
        return false;
    };
    bool any = false;
    for (std::size_t i = 0; i < n.fields.size(); ++i) {
        const cs::SetupField& s = n.fields[i];
        if (!s.when.empty() && !tickIsOn(s.when)) { continue; }
        const FieldNow now = i < f.fields.size() ? f.fields[i] : FieldNow{};
        if (!now.exists) {
            out.push_back(rNote(formatText(tr("This version of the plugin has no setting called \"%s\"."), s.label.c_str()), kWarn));
            continue;
        }
        any = true;
        const std::string id = "g.f." + s.key;
        if (now.tick) {
            out.push_back(rTick(id, s.label, now.value == "1"));
        } else if (!now.choices.empty()) {
            std::vector<std::string> options;
            int pick = -1;
            for (std::size_t c = 0; c < now.choices.size(); ++c) {
                options.push_back(now.choices[c].second);
                if (now.choices[c].first == now.value) { pick = static_cast<int>(c); }
            }
            out.push_back(rChoice(id, s.label, options, pick));
        } else {
            out.push_back(rField(id, s.label, now.value, now.hint));
            if (now.isPath && s.mustExist == 1) { out.push_back(rKey("g.browse." + s.key, formatText(tr("Choose the file for: %s"), s.label.c_str()))); }
        }
    }
    if (any) { out.push_back(rNote(tr("What you change here is saved in the plugin's own settings, where its other settings are too."))); }
}

void placeRows(const View& v, const cs::Need& n, std::vector<Row>& out) {
    const NeedFacts& f = factsOf(v, static_cast<std::size_t>(v.need));
    for (std::size_t i = 0; i < n.steps.size(); ++i) { out.push_back(rNote(std::to_string(i + 1) + ". " + said(n.steps[i]))); }
    fieldRows(n, f, out);
    if (!f.folder.empty()) {
        out.push_back(rReadout(tr("Folder"), f.folder));
        out.push_back(rKey("g.folder", tr("Open that folder")));
    }
    if (n.choosable) {
        // an older version of the plugin may not have the setting the choice is saved in
        const bool canSave = n.settingKey.empty() || f.settingExists;
        out.push_back(rKey("g.choose", tr("Choose the file..."), canSave));
        if (!canSave) {
            out.push_back(rNote(tr("This version of the plugin has no setting for the place. Update it in the Plugin store, or put the file in the folder above."), kWarn));
        } else {
            out.push_back(rNote(tr("The file is checked first. It is saved in the plugin's setting only if it passes. Nothing is copied or moved.")));
        }
    }
    if (f.choiceMade) {
        out.push_back(rNote(f.choice.sentence, f.choice.ready() ? kGood : kErr));
        if (f.choice.ready() && f.choiceSaved) { out.push_back(rNote(tr("Saved in the plugin's setting. Press Next to check it."), kGood)); }
        if (!f.choice.ready()) { out.push_back(rNote(tr("Nothing was saved."), kErr)); }
    }
    if (!n.settingKey.empty() && f.settingExists) { out.push_back(rReadout(tr("The setting now"), f.settingNow.empty() ? std::string(tr("(empty)")) : f.settingNow)); }
    if (!n.enableKey.empty() && f.enableExists) {
        out.push_back(rReadout(n.enableLabel, f.enableOn ? tr("On") : tr("Off")));
        if (!f.enableOn) { out.push_back(rKey("g.enable", formatText(tr("Turn on \"%s\""), n.enableLabel.c_str()))); }
    }
}

void checkRows(const View& v, const cs::Need& n, std::vector<Row>& out) {
    const NeedFacts& f = factsOf(v, static_cast<std::size_t>(v.need));
    out.push_back(rKey("g.check", tr("Check again"), !v.checking));
    if (v.checking) {
        out.push_back(rNote(tr("Checking...")));
        return;
    }
    if (!f.checked) {
        out.push_back(rNote(tr("Press Check again to check.")));
        return;
    }
    const bool cannot = f.result.status == cs::Status::CannotCheck;
    out.push_back(rReadout(tr("Result"), cannot ? tr("NOT CHECKED") : (f.result.ready() ? tr("PASS") : tr("FAIL"))));
    out.push_back(rNote(f.result.sentence, cannot ? kDim : (f.result.ready() ? kGood : kWarn)));
    if (!n.enableKey.empty() && f.enableExists && !f.enableOn) {
        out.push_back(rNote(formatText(tr("The plugin also needs \"%s\" turned on."), n.enableLabel.c_str()), kWarn));
        out.push_back(rKey("g.enable", formatText(tr("Turn on \"%s\""), n.enableLabel.c_str())));
    }
    const bool software = !cs::isSetupOnly(n.check);
    if (software) { out.push_back(rNote(tr("The check reads the file's headers. It does not load or run it."))); }
    for (std::size_t i = 0; i < f.result.lookedIn.size() && i < kMostPlaces; ++i) { out.push_back(rReadout(i == 0 ? tr("Looked in") : "", f.result.lookedIn[i])); }
    if (f.result.lookedIn.size() > kMostPlaces) { out.push_back(rNote(formatText(tr("and %d more places"), static_cast<int>(f.result.lookedIn.size() - kMostPlaces)))); }
    if (!f.result.ready() && !cannot) { out.push_back(rNote(software ? tr("Press Back to put it in place, then check again.") : tr("Press Back to change it, then check again."))); }
}

}  // namespace

View openView(const cs::Guide& guide) {
    View v;
    v.guide = &guide;
    v.need = guide.needs.size() > 1 ? -1 : 0;
    v.facts.assign(guide.needs.size(), NeedFacts{});
    return v;
}

std::string stateWordOf(const View& v, std::size_t need) {
    const NeedFacts& f = factsOf(v, need);
    if (!f.checked) { return v.checking ? tr("Checking...") : tr("Not checked"); }
    const bool optional = v.guide != nullptr && need < v.guide->needs.size() && v.guide->needs[need].optional;
    if (f.result.status == cs::Status::CannotCheck) { return tr("Cannot be checked here"); }
    if (f.result.ready()) {
        if (v.guide != nullptr && need < v.guide->needs.size() && !v.guide->needs[need].enableKey.empty() && f.enableExists && !f.enableOn) { return tr("Found, but not turned on"); }
        return tr("Ready");
    }
    return optional ? tr("Not set up (optional)") : tr("Needs setup");
}

std::vector<Row> buildRows(const View& v) {
    std::vector<Row> out;
    if (v.guide == nullptr) { return out; }
    const cs::Need* n = needOf(v);
    if (n == nullptr) {
        listRows(v, out);
    } else if (v.step <= 1) {
        whatRows(v, *n, out);
    } else if (v.step == 2) {
        getRows(*n, out);
    } else if (v.step == 3) {
        placeRows(v, *n, out);
    } else {
        checkRows(v, *n, out);
    }
    if (!v.notice.empty()) { out.push_back(rNote(v.notice, v.noticeTone)); }
    return out;
}

std::string titleOf(const View& v) { return v.guide == nullptr ? std::string() : formatText(tr("Set up %s"), v.guide->title.c_str()); }

std::string stepLineOf(const View& v) {
    if (needOf(v) == nullptr) { return std::string(); }
    const char* const software[kSteps] = {FOX_TR_NOOP("What is needed"), FOX_TR_NOOP("Where to get it"), FOX_TR_NOOP("Put it in place"), FOX_TR_NOOP("Check")};
    const char* const setup[kSteps] = {FOX_TR_NOOP("What is needed"), FOX_TR_NOOP("What to have ready"), FOX_TR_NOOP("Set it up"), FOX_TR_NOOP("Check")};
    const char* const* names = cs::isSetupOnly(needOf(v)->check) ? setup : software;
    const int s = std::clamp(v.step, 1, kSteps);
    return formatText(tr("Step %d of %d: %s"), s, kSteps, tr(names[s - 1]));
}

bool canBack(const View& v) {
    if (needOf(v) == nullptr) { return false; }
    return v.step > 1 || (v.guide != nullptr && v.guide->needs.size() > 1);
}

bool canNext(const View& v) { return needOf(v) != nullptr; }

std::string nextLabelOf(const View& v) { return v.step >= kSteps ? tr("Done") : tr("Next"); }

void goBack(View& v) {
    if (!canBack(v)) { return; }
    v.notice.clear();
    if (v.step > 1) {
        --v.step;
    } else {
        v.need = -1;
    }
}

bool goNext(View& v) {
    if (needOf(v) == nullptr) { return true; }
    v.notice.clear();
    if (v.step < kSteps) {
        ++v.step;
        return true;
    }
    if (v.guide->needs.size() > 1) {
        v.need = -1;
        v.step = 1;
        return true;
    }
    return false;
}

}  // namespace foxsdr::slintsetup
