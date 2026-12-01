// notices_publish.cpp - the new window's host for plugins' notices (notices_publish.hpp). SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notices_publish.hpp"

#include <ctime>

#include "core/i18n.hpp"
#include "core/list_age.hpp"
#include "safe_text.hpp"

namespace foxsdr::slintnotices {

namespace {

using cascade::i18n::tr;

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }

::NoticeRowModel toModel(const Row& r) {
    ::NoticeRowModel m{};
    m.file = ss(r.file);
    m.id = ss(r.id);
    m.title = ss(r.title);
    m.body = ss(r.body);
    m.tick = ss(r.tickLabel);
    m.state = ss(r.state);
    m.note = ss(r.note);
    m.can_tick = r.canTick;
    m.can_withdraw = r.canWithdraw;
    m.can_not_now = r.canNotNow;
    return m;
}

std::shared_ptr<slint::Model<::NoticeRowModel>> rowModel(const std::vector<Row>& rows) {
    std::vector<::NoticeRowModel> out;
    out.reserve(rows.size());
    for (const Row& r : rows) { out.push_back(toModel(r)); }
    return std::make_shared<slint::VectorModel<::NoticeRowModel>>(std::move(out));
}

void addSig(std::string& sig, const std::vector<Row>& rows) {
    for (const Row& r : rows) {
        for (const std::string* s : {&r.file, &r.id, &r.title, &r.body, &r.tickLabel, &r.state, &r.note}) {
            sig += *s;
            sig += '\x1f';
        }
        sig += r.canTick ? '1' : '0';
        sig += r.canWithdraw ? '1' : '0';
        sig += r.canNotNow ? '1' : '0';
    }
}

std::string stateWords(const std::vector<Row>& rows) {
    std::string out;
    for (const Row& r : rows) {
        out += (r.legal ? std::string("legal") : r.id) + (r.state.empty() ? std::string() : " " + r.state) + (r.canTick ? " [tick]" : "") +
               (r.canWithdraw ? " [withdraw]" : "") + (r.canNotNow ? " [not-now]" : "") + ",";
    }
    return out;
}

}  // namespace

NoticesPublisher::NoticesPublisher(MainWindow& ui, foxsdr::slintkit::PluginKit& kit) : ui_(ui), kit_(kit) {}

void NoticesPublisher::wire() {
    ui_.global<::Notices>().on_act([this](slint::SharedString what, slint::SharedString file, slint::SharedString id) {
        act(std::string(what), std::string(file), std::string(id));
    });
}

void NoticesPublisher::act(const std::string& what, const std::string& file, const std::string& id) {
    if (what == "continue") {
        std::vector<PlanRow> now = !blockedPlan_.empty() ? blockedPlan_ : (plan_ ? plan_() : std::vector<PlanRow>{});
        flow_.proceed(now);
    } else if (what == "cancel") {
        flow_.cancel();
    } else if (what == "close") {
        flow_.close();
    } else if (what == "notnow") {
        flow_.notNow(file, id);
    } else if (what == "accept" || what == "withdraw") {
        const std::string key = file + '\x1f' + id;
        if (kit_.answerNotice(file, id, what == "accept")) {
            failed_.erase(key);
            flow_.answered(file, id);
        } else {
            failed_.insert(key);
            flow_.answerFailed(file, id);
        }
        flow_.tick(feed(), nowMs_);   // the module says where it stands now
    }
    publishSheet();
}

void NoticesPublisher::holdPress(const Press& what, std::function<void(bool)> send, bool askFirst) {
    if (refresh_.has_value()) { return; }   // (one press at a time: the first one's read is still on its way)
    blockedPlan_.clear();
    const ListState s = list_ ? list_() : ListState{};
    // A transfer in flight, or nothing to ask the catalogue with: the press is judged now, and the engine refuses it as it always did.
    if (!askFirst || !list_ || !askAgain_ || s.transfer != 0) {
        judge(what, std::move(send), false, false, std::string());
        return;
    }
    Refresh r;
    r.press = what;
    r.send = std::move(send);
    r.seq = s.readSeq;
    r.startedMs = nowMs_;
    refresh_ = std::move(r);
    if (!askAgain_()) {
        Refresh back = std::move(*refresh_);
        refresh_.reset();
        judge(back.press, std::move(back.send), false, false, std::string());
    }
}

void NoticesPublisher::pressBlockedUpdate(const std::string& catalogueId, std::function<void(bool)> send, bool askFirst) {
    if (refresh_.has_value()) { return; }
    const Press what{PressKind::One, catalogueId};
    const ListState s = list_ ? list_() : ListState{};
    if (!askFirst || !list_ || !askAgain_ || s.transfer != 0) {
        judge(what, std::move(send), false, true, catalogueId);
        return;
    }
    Refresh r;
    r.press = what;
    r.send = std::move(send);
    r.seq = s.readSeq;
    r.startedMs = nowMs_;
    r.blocked = true;
    r.blockedId = catalogueId;
    refresh_ = std::move(r);
    if (!askAgain_()) {
        Refresh back = std::move(*refresh_);
        refresh_.reset();
        judge(back.press, std::move(back.send), false, true, back.blockedId);
    }
}

void NoticesPublisher::buildBlockedPlan(const std::string& catalogueId) {
    PlanRow r;
    r.key = catalogueId;
    r.name = catalogueId;
    for (const cascade::core::InstalledNoticeFact& f : feed().store.installed) {
        if (f.catalogueKey != catalogueId) { continue; }
        r.name = f.name;
        r.legal = legalText(f);
        break;
    }
    blockedPlan_ = {r};
}

// The press goes ahead on the list as it stands: the sheet of its legal notices if it concerns any, else it is sent.
void NoticesPublisher::judge(Press press, std::function<void(bool)> send, bool listInHand, bool blocked, const std::string& blockedId) {
    std::vector<PlanRow> plan;
    if (blocked) {
        buildBlockedPlan(blockedId);
        plan = blockedPlan_;
    } else {
        blockedPlan_.clear();
        plan = plan_ ? plan_() : std::vector<PlanRow>{};
    }
    flow_.press(press, plan, [send = std::move(send), listInHand] { send(listInHand); });
    publishSheet();
}

// The read failed (or never answered): nothing is fetched. One plain sentence, and the person chooses.
void NoticesPublisher::judgeStale(Press press, std::function<void(bool)> send, bool blocked, const std::string& blockedId, const std::string& why,
                                  std::int64_t readTime) {
    if (blocked) {
        buildBlockedPlan(blockedId);
    } else {
        blockedPlan_.clear();
    }
    const std::string line = cascade::core::listStaleSentence(why.empty() ? tr("no reason was given") : why, readTime, static_cast<std::int64_t>(std::time(nullptr)));
    flow_.pressStale(press, line, [send = std::move(send)] { send(true); });
    publishSheet();
}

void NoticesPublisher::stepRefresh() {
    if (!refresh_.has_value() || !list_) { return; }
    const ListState s = list_();
    const bool readEnded = s.readSeq != refresh_->seq && s.transfer == 0;
    const bool planReady = refresh_->blocked || s.planSeq == s.readSeq;
    if (readEnded && !planReady && refresh_->endedMs < 0) { refresh_->endedMs = nowMs_; }
    const bool planLate = readEnded && !planReady && nowMs_ - refresh_->endedMs > kPlanWaitMs;
    const bool timedOut = nowMs_ - refresh_->startedMs > kRefreshWaitMs;
    if (!((readEnded && (planReady || planLate)) || timedOut)) { return; }
    Refresh r = std::move(*refresh_);
    refresh_.reset();
    if (readEnded && !s.failed) {
        judge(r.press, std::move(r.send), false, r.blocked, r.blockedId);
    } else {
        judgeStale(r.press, std::move(r.send), r.blocked, r.blockedId, readEnded ? s.error : tr("the catalogue did not answer in time"), s.readTime);
    }
}

void NoticesPublisher::tick(std::int64_t nowMs) {
    nowMs_ = nowMs;
    stepRefresh();
    flow_.tick(feed(), nowMs);
    publishSheet();
}

void NoticesPublisher::publishSheet() {
    const Sheet& s = flow_.sheet();
    if (published_ && s == shown_) { return; }
    published_ = true;
    shown_ = s;
    auto&& g = ui_.global<::Notices>();
    if (s.open) {
        std::vector<::NoticeSectionModel> sections;
        for (const Section& sec : s.sections) {
            ::NoticeSectionModel m{};
            m.name = ss(sec.name);
            m.rows = rowModel(sec.rows);
            sections.push_back(std::move(m));
        }
        g.set_step(s.step);
        g.set_title(ss(s.title));
        g.set_intro(ss(s.intro));
        g.set_sections(std::make_shared<slint::VectorModel<::NoticeSectionModel>>(std::move(sections)));
        g.set_primary(ss(s.primary));
        g.set_secondary(ss(s.secondary));
    }
    g.set_open(s.open);
}

std::vector<Row> NoticesPublisher::rowsOf(const std::string& file) {
    std::vector<Row> rows = headingRows(feed(), file);
    for (Row& r : rows) {
        if (!r.legal && failed_.count(r.file + '\x1f' + r.id) != 0) { r.note = tr("The plugin could not record this answer. Nothing has changed."); }
    }
    return rows;
}

std::shared_ptr<slint::Model<::NoticeRowModel>> NoticesPublisher::headingModel(const std::string& file, std::string& sig) {
    const std::vector<Row> rows = rowsOf(file);
    addSig(sig, rows);
    return rowModel(rows);
}

std::shared_ptr<slint::Model<::NoticeRowModel>> NoticesPublisher::headingModelForKey(const std::string& catalogueKey, std::string& sig) {
    return headingModel(fileForKey(feed(), catalogueKey), sig);
}

std::vector<SearchRow> NoticesPublisher::searchRows() { return foxsdr::slintnotices::searchRows(feed()); }

bool NoticesPublisher::stateOf(const std::string& what, std::string& out) {
    if (what == "notices.open") {
        out = flow_.sheet().open ? "1" : "0";
        return true;
    }
    if (what == "notices.refreshing") {
        out = refresh_.has_value() ? "1" : "0";
        return true;
    }
    if (what == "notices.step") {
        out = std::to_string(flow_.sheet().open ? flow_.sheet().step : 0);
        return true;
    }
    if (what == "notices.sheet") {
        out.clear();
        if (flow_.sheet().open) {
            for (const Section& s : flow_.sheet().sections) { out += s.name + "[" + stateWords(s.rows) + "];"; }
        }
        if (out.empty()) { out = "-"; }
        return true;
    }
    if (what.rfind("notices.heading.", 0) == 0) {
        const std::string name = what.substr(16);
        std::string file = fileForKey(feed(), name);
        if (file.empty()) { file = name; }
        out = stateWords(rowsOf(file));
        if (out.empty()) { out = "-"; }
        return true;
    }
    return false;
}

}  // namespace foxsdr::slintnotices
