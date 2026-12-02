// notices_logic.cpp - the new window's rules for plugins' notices (notices_logic.hpp). SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notices_logic.hpp"

#include <algorithm>

#include "core/app_commands.hpp"
#include "core/i18n.hpp"
#include "core/plugin_repo_data.hpp"
#include "core/utf8_text.hpp"

namespace foxsdr::slintnotices {

namespace cc = cascade::core;
using cascade::i18n::tr;

namespace {

std::string keyOfRow(const std::string& file, const std::string& id) { return file + '\x1f' + id; }

const cc::HostNoticeModule* moduleOf(const cc::PluginNoticeFeed& feed, const std::string& file) {
    for (const cc::HostNoticeModule& m : feed.modules) {
        if (m.file == file) { return &m; }
    }
    return nullptr;
}

const cc::InstalledNoticeFact* factOfFile(const cc::PluginNoticeFeed& feed, const std::string& file) {
    for (const cc::InstalledNoticeFact& f : feed.store.installed) {
        if (f.file == file) { return &f; }
    }
    return nullptr;
}

bool loaded(const cc::PluginNoticeFeed& feed, const std::string& file) {
    return std::find(feed.loadedFiles.begin(), feed.loadedFiles.end(), file) != feed.loadedFiles.end();
}

std::string stateText(const cc::HostNotice& n) {
    switch (n.state) {
        case cc::NoticeStateKind::Unanswered: return tr("Not answered");
        case cc::NoticeStateKind::Accepted: return n.date.empty() ? std::string(tr("Accepted")) : cc::formatText(tr("Accepted on %s"), n.date.c_str());
        case cc::NoticeStateKind::Declined: return n.date.empty() ? std::string(tr("Declined")) : cc::formatText(tr("Declined on %s"), n.date.c_str());
        case cc::NoticeStateKind::Unknown: break;
    }
    return tr("The plugin has not said whether this has been answered.");
}

// A declared notice as a row: the box while it is not accepted (never ticked), the way back while it is, and nothing to press while the plugin cannot say.
Row declaredRow(const std::string& file, const cc::HostNotice& n) {
    Row r;
    r.file = file;
    r.id = n.id;
    r.title = n.title;
    r.body = n.body;
    r.tickLabel = n.tickLabel;
    r.state = stateText(n);
    r.canTick = n.state == cc::NoticeStateKind::Unanswered || n.state == cc::NoticeStateKind::Declined;
    r.canWithdraw = n.state == cc::NoticeStateKind::Accepted;
    return r;
}

Row legalRow(const std::string& text) {
    Row r;
    r.legal = true;
    r.title = tr("Legal notice");
    r.body = text;
    return r;
}

}  // namespace

std::optional<Press> pressOf(const FoxCommand& c, const std::string& text) {
    if (c.op == FOXAPI_OP_STORE_INSTALL || c.op == FOXAPP_OP_STORE_UPDATE) { return Press{PressKind::One, text}; }
    if (c.op == FOXAPP_OP_STORE_ADD_ALL) { return Press{c.ival[1] != 0 ? PressKind::UpdateAll : PressKind::GetAll, std::string()}; }
    return std::nullopt;
}

std::vector<std::string> keysOf(const Press& press, const std::vector<PlanRow>& rows) {
    std::vector<std::string> out;
    if (press.kind == PressKind::One) {
        out.push_back(press.key);
        return out;
    }
    for (const PlanRow& r : rows) {
        if (press.kind == PressKind::GetAll ? r.inGetAll : r.inUpdateAll) { out.push_back(r.key); }
    }
    return out;
}

std::vector<LegalSection> legalOf(const Press& press, const std::vector<PlanRow>& rows) {
    std::vector<LegalSection> out;
    for (const std::string& key : keysOf(press, rows)) {
        for (const PlanRow& r : rows) {
            if (r.key != key) { continue; }
            if (!r.legal.empty()) { out.push_back({r.key, r.name, r.legal}); }
            break;
        }
    }
    return out;
}

std::string legalText(const cc::InstalledNoticeFact& fact) {
    if (fact.site.empty()) { return fact.legalNotice; }
    const std::string host = cc::pluginSiteLabel(fact.site);
    std::string out = cc::formatText(tr("This plugin comes from %s, not from the FoxSDR catalogue. FoxSDR has not reviewed it."), host.empty() ? "?" : host.c_str());
    if (!fact.legalNotice.empty()) { out += "\n\n" + fact.legalNotice; }
    return out;
}

std::vector<Row> headingRows(const cc::PluginNoticeFeed& feed, const std::string& file) {
    std::vector<Row> out;
    if (file.empty()) { return out; }
    if (const cc::InstalledNoticeFact* f = factOfFile(feed, file)) {
        const std::string text = legalText(*f);
        if (!text.empty()) { out.push_back(legalRow(text)); }
    }
    if (const cc::HostNoticeModule* m = moduleOf(feed, file)) {
        for (const cc::HostNotice& n : m->notices) { out.push_back(declaredRow(file, n)); }
    }
    return out;
}

std::string fileForKey(const cc::PluginNoticeFeed& feed, const std::string& catalogueKey) {
    std::string installed;
    for (const cc::InstalledNoticeFact& f : feed.store.installed) {
        if (f.catalogueKey != catalogueKey) { continue; }
        if (loaded(feed, f.file)) { return f.file; }
        if (installed.empty()) { installed = f.file; }
    }
    return installed;
}

std::vector<SearchRow> searchRows(const cc::PluginNoticeFeed& feed) {
    std::vector<SearchRow> out;
    // ("notice" is the detail in every language, as the box's other details are plain words: it is what is typed to find them all.)
    const auto add = [&out](const std::string& file, const std::string& plugin, const std::string& title) {
        out.push_back({file, plugin + ": " + title, "notice"});
    };
    for (const cc::InstalledNoticeFact& f : feed.store.installed) {
        if (!legalText(f).empty()) { add(f.file, f.name, tr("Legal notice")); }
    }
    for (const cc::HostNoticeModule& m : feed.modules) {
        for (const cc::HostNotice& n : m.notices) { add(m.file, m.name, n.title); }
    }
    return out;
}

// ---- the flow ---------------------------------------------------------------------------------------------------------------------------

void Flow::press(const Press& press, const std::vector<PlanRow>& rows, std::function<void()> send) {
    std::vector<LegalSection> legal = legalOf(press, rows);
    if (legal.empty()) {
        for (const std::string& k : keysOf(press, rows)) { asked_.insert(k); }
        send();
        return;
    }
    held_ = Held{press, std::move(legal), rows, std::move(send)};
    rebuild();
}

void Flow::pressStale(const Press& press, const std::string& line, std::function<void()> send) {
    stale_ = Stale{press, line, std::move(send)};
    rebuild();
}

void Flow::proceed(const std::vector<PlanRow>& rowsNow) {
    if (stale_.has_value()) {
        // "Go on with this list": the press is judged on the list in hand, as any press is - the sheet of its legal notices if it concerns any, else it is sent.
        Stale s = std::move(*stale_);
        stale_.reset();
        rebuild();
        press(s.press, rowsNow, std::move(s.send));
        return;
    }
    if (!held_.has_value()) { return; }
    // CONTINUE IS FOR WHAT WAS READ. A notice that is new, or whose words moved, since the sheet was drawn is shown first. (One that has gone needs no reading:
    // the engine plans the run again from what is there.)
    const std::vector<LegalSection> now = legalOf(held_->press, rowsNow);
    const bool unread = std::any_of(now.begin(), now.end(), [&](const LegalSection& s) {
        return std::find(held_->shown.begin(), held_->shown.end(), s) == held_->shown.end();
    });
    if (unread) {
        held_->shown = now;
        held_->rows = rowsNow;
        rebuild();
        return;
    }
    Held held = std::move(*held_);
    held_.reset();
    // (The keys of the run as it was shown and as it stands: either may be what arrives.)
    for (const std::string& k : keysOf(held.press, held.rows)) { asked_.insert(k); }
    for (const std::string& k : keysOf(held.press, rowsNow)) { asked_.insert(k); }
    rebuild();
    held.send();
}

void Flow::cancel() {
    if (stale_.has_value()) {
        stale_.reset();
        rebuild();
        return;
    }
    if (!held_.has_value()) { return; }
    held_.reset();
    rebuild();
}

void Flow::tick(const cc::PluginNoticeFeed& feed, std::int64_t nowMs) {
    bool moved = false;
    if (!haveFeed_ || feed.revision != feed_.revision) {
        feed_ = feed;
        haveFeed_ = true;
        moved = true;
        for (const cc::NoticeBatch& b : feed_.store.batches) {
            if (b.seq <= batchSeen_) { continue; }
            batchSeen_ = b.seq;
            for (const cc::NoticeArrival& a : b.arrivals) {
                // ONLY WHAT THIS WINDOW'S OWN PRESS ASKED FOR raises a sheet: a transfer a remote session made is nobody's press here.
                if (asked_.erase(a.catalogueKey) != 0 && !a.file.empty()) { pending_.push_back({a.file, -1}); }
            }
        }
    }
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (it->until < 0) { it->until = nowMs + kWaitMs; }
        const cc::HostNoticeModule* m = moduleOf(feed_, it->file);
        const bool known = m == nullptr || std::none_of(m->notices.begin(), m->notices.end(),
                                                        [](const cc::HostNotice& n) { return n.state == cc::NoticeStateKind::Unknown; });
        if (!(loaded(feed_, it->file) && known) && nowMs <= it->until) {
            ++it;
            continue;
        }
        if (m != nullptr) {
            Waiting w;
            w.file = it->file;
            const cc::InstalledNoticeFact* f = factOfFile(feed_, it->file);
            w.name = f != nullptr && !f->name.empty() ? f->name : m->name;
            for (const cc::HostNotice& n : m->notices) {
                if (n.state != cc::NoticeStateKind::Unanswered) { continue; }
                w.ids.push_back(n.id);
                dismissed_.erase(keyOfRow(w.file, n.id));
            }
            if (!w.ids.empty()) {
                waitingNotices_.erase(std::remove_if(waitingNotices_.begin(), waitingNotices_.end(), [&](const Waiting& have) { return have.file == w.file; }),
                                      waitingNotices_.end());
                waitingNotices_.push_back(std::move(w));
                moved = true;
            }
        }
        it = pending_.erase(it);
    }
    if (moved) { rebuild(); }
}

void Flow::notNow(const std::string& file, const std::string& id) {
    dismissed_.insert(keyOfRow(file, id));
    rebuild();
}

void Flow::answerFailed(const std::string& file, const std::string& id) {
    failed_.insert(keyOfRow(file, id));
    rebuild();
}

void Flow::answered(const std::string& file, const std::string& id) {
    failed_.erase(keyOfRow(file, id));
    dismissed_.erase(keyOfRow(file, id));
    rebuild();
}

void Flow::close() {
    if (held_.has_value() || stale_.has_value()) { return; }
    waitingNotices_.clear();
    dismissed_.clear();
    failed_.clear();
    rebuild();
}

void Flow::showLegal() {
    Sheet s;
    s.open = true;
    s.step = 1;
    s.title = tr("Notices");
    s.intro = tr("Read these before anything is fetched. Continue means you have seen them; it accepts nothing by itself. Cancel changes nothing.");
    for (const LegalSection& l : held_->shown) { s.sections.push_back({l.name, {legalRow(l.legal)}}); }
    s.primary = tr("Continue");
    s.secondary = tr("Cancel");
    sheet_ = std::move(s);
}

void Flow::showStale() {
    Sheet s;
    s.open = true;
    s.step = 1;
    s.title = tr("Plugin list");
    s.intro = stale_->line + " " + tr("Go on with the list you have, or stop and try again another time. Nothing has been fetched.");
    s.primary = tr("Go on with this list");
    s.secondary = tr("Stop");
    sheet_ = std::move(s);
}

void Flow::rebuild() {
    if (stale_.has_value()) {
        showStale();
        return;
    }
    if (held_.has_value()) {
        showLegal();
        return;
    }
    Sheet s;
    bool unanswered = false;  // a row "Not now" has not been said to
    bool any = false;
    for (const Waiting& w : waitingNotices_) {
        const cc::HostNoticeModule* m = moduleOf(feed_, w.file);
        if (m == nullptr) { continue; }  // (the modules are being loaded again: it comes back with them)
        Section section{w.name, {}};
        for (const std::string& id : w.ids) {
            for (const cc::HostNotice& n : m->notices) {
                if (n.id != id) { continue; }
                Row r = declaredRow(w.file, n);
                const std::string key = keyOfRow(w.file, id);
                const bool dismissed = dismissed_.count(key) != 0 && n.state == cc::NoticeStateKind::Unanswered;
                if (dismissed) {
                    r.canTick = false;
                    r.note = tr("Not now: it stays off. You can answer it at any time under Notices on the plugin's page.");
                } else {
                    unanswered = true;
                    r.canNotNow = n.state == cc::NoticeStateKind::Unanswered;
                }
                if (failed_.count(key) != 0) { r.note = tr("The plugin could not record this answer. Nothing has changed."); }
                any = true;
                section.rows.push_back(std::move(r));
            }
        }
        if (!section.rows.empty()) { s.sections.push_back(std::move(section)); }
    }
    if (any && !unanswered) {
        // "Not now" to every one of them: there is nothing left to say.
        waitingNotices_.clear();
        dismissed_.clear();
        failed_.clear();
        sheet_ = Sheet{};
        return;
    }
    if (!any) {
        sheet_ = Sheet{};
        return;
    }
    s.open = true;
    s.step = 2;
    s.title = tr("Notices");
    s.intro = tr("Each of these stays off until you accept its notice. Nothing is ticked for you, and you can answer at any time under Notices on the plugin's page.");
    s.primary = tr("Close");
    sheet_ = std::move(s);
}

}  // namespace foxsdr::slintnotices
