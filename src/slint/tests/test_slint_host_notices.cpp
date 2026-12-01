// test_slint_host_notices.cpp - the new window's rules for plugins' notices (../notices_logic.hpp), with no window.
//
//   H1  which commands are a press that fetches, and which plugins it concerns
//   H2  step 1: shown only for plugins that have a legal notice, one sheet for several; a press with none is sent at once
//   H3  Cancel sends nothing; Continue sends once; a notice that changed meanwhile is shown again and nothing is sent
//   H4  step 2: after the batch, once the modules are in place - only what was asked for, only notices waiting, no tick set; it waits for a module and for a
//       state that is not known yet, and gives up
//   H5  "Not now" sends nothing and leaves the notice unanswered; the last one closes the sheet; a failed answer is said
//   H6  the Notices heading: the legal notice first (with the site sentence for a site's plugin), then each notice with its state and what may be done
//   H7  the search rows
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/app_commands.hpp"
#include "core/list_age.hpp"
#include "notices_logic.hpp"
#include "test_check.hpp"

// Equality, with both sides printed when they differ.
#define CHECK_EQ(a, b)                                                                                                   \
    do {                                                                                                                 \
        const auto va = (a);                                                                                             \
        const auto vb = (b);                                                                                             \
        CHECK(va == vb);                                                                                                 \
        if (!(va == vb)) { std::printf("      left:  %s\n      right: %s\n", shown(va).c_str(), shown(vb).c_str()); }    \
    } while (0)

namespace n = foxsdr::slintnotices;
namespace cc = cascade::core;

namespace {

std::string shown(const std::string& v) { return v; }
std::string shown(std::size_t v) { return std::to_string(v); }
std::string shown(int v) { return std::to_string(v); }

n::PlanRow plan(const char* key, const char* name, const char* legal, bool getAll = false, bool updateAll = false) {
    n::PlanRow r;
    r.key = key;
    r.name = name;
    r.legal = legal;
    r.inGetAll = getAll;
    r.inUpdateAll = updateAll;
    return r;
}
const std::vector<n::PlanRow> kStore = {
    plan("pager", "Pager", "Pager law.", true, true),
    plan("plain", "Plain", "", true, false),
    plan("radio", "Radio", "Radio law.", true, false),
    plan("kept", "Kept", "Kept law.", false, false),   // installed and up to date: no run touches it
};

std::string joined(const std::vector<std::string>& v) {
    std::string out;
    for (const std::string& s : v) { out += s + ";"; }
    return out;
}
std::string names(const n::Sheet& s) {
    std::string out;
    for (const n::Section& sec : s.sections) {
        out += sec.name + "[";
        for (const n::Row& r : sec.rows) { out += (r.legal ? std::string("legal") : r.id) + ","; }
        out += "];";
    }
    return out;
}
n::Row first(const n::Sheet& s) { return s.sections.empty() || s.sections[0].rows.empty() ? n::Row{} : s.sections[0].rows[0]; }
n::Row rowOf(const n::Sheet& s, const std::string& id) {
    for (const n::Section& sec : s.sections) {
        for (const n::Row& r : sec.rows) {
            if (r.id == id) { return r; }
        }
    }
    return n::Row{};
}

cc::HostNotice notice(const char* id, const char* title, cc::NoticeStateKind st, const char* date = "") {
    cc::HostNotice h;
    h.id = id;
    h.title = title;
    h.body = std::string(title) + " body";
    h.tickLabel = std::string(title) + " tick";
    h.state = st;
    h.date = date;
    return h;
}

void testPress() {
    std::printf("H1 which commands are presses\n");
    FoxCommand c = cc::cmd::makeText(FOXAPI_OP_STORE_INSTALL, "pager", 1).c;
    auto p = n::pressOf(c, "pager");
    CHECK(p.has_value() && p->kind == n::PressKind::One && p->key == "pager");
    c = cc::cmd::makeText(FOXAPP_OP_STORE_UPDATE, "radio").c;
    p = n::pressOf(c, "radio");
    CHECK(p.has_value() && p->kind == n::PressKind::One && p->key == "radio");
    c = cc::cmd::makeText(FOXAPP_OP_STORE_ADD_ALL, "", 1, 0).c;
    p = n::pressOf(c, "");
    CHECK(p.has_value() && p->kind == n::PressKind::GetAll);
    c = cc::cmd::makeText(FOXAPP_OP_STORE_ADD_ALL, "", 0, 1).c;
    p = n::pressOf(c, "");
    CHECK(p.has_value() && p->kind == n::PressKind::UpdateAll);
    CHECK(!n::pressOf(cc::cmd::make(FOXAPI_OP_STORE_FETCH), "").has_value());
    CHECK(!n::pressOf(cc::cmd::make(FOXAPI_OP_STORE_CANCEL), "").has_value());
    CHECK(!n::pressOf(cc::cmd::makeText(FOXAPI_OP_STORE_REMOVE, "pager").c, "pager").has_value());

    CHECK_EQ(joined(n::keysOf({n::PressKind::GetAll, ""}, kStore)), std::string("pager;plain;radio;"));
    CHECK_EQ(joined(n::keysOf({n::PressKind::UpdateAll, ""}, kStore)), std::string("pager;"));
    CHECK_EQ(joined(n::keysOf({n::PressKind::One, "kept"}, kStore)), std::string("kept;"));
}

void testStepOne() {
    std::printf("H2, H3 step 1\n");
    {
        n::Flow f;
        int sent = 0;
        f.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
        CHECK_EQ(sent, 1);                 // no notice, no sheet
        CHECK(!f.sheet().open);
    }
    {
        n::Flow f;
        int sent = 0;
        f.press({n::PressKind::One, "pager"}, kStore, [&] { ++sent; });
        CHECK_EQ(sent, 0);                 // BEFORE ANYTHING IS FETCHED
        CHECK(f.sheet().open && f.sheet().step == 1);
        CHECK_EQ(names(f.sheet()), std::string("Pager[legal,];"));
        const n::Row r = first(f.sheet());
        CHECK_EQ(r.body, std::string("Pager law."));
        CHECK(!r.canTick && !r.canWithdraw && !r.canNotNow);   // nothing to answer here
        CHECK_EQ(f.sheet().primary, std::string("Continue"));
        CHECK_EQ(f.sheet().secondary, std::string("Cancel"));
        f.cancel();
        CHECK_EQ(sent, 0);                 // CANCEL INSTALLS NOTHING
        CHECK(!f.sheet().open);
        f.proceed(kStore);
        CHECK_EQ(sent, 0);
    }
    {
        n::Flow f;
        int sent = 0;
        f.press({n::PressKind::GetAll, ""}, kStore, [&] { ++sent; });
        CHECK_EQ(names(f.sheet()), std::string("Pager[legal,];Radio[legal,];"));   // ONE sheet, only those with a notice
        f.proceed(kStore);
        CHECK_EQ(sent, 1);
        CHECK(!f.sheet().open);
        f.proceed(kStore);
        CHECK_EQ(sent, 1);                 // once
    }
    {
        n::Flow f;
        int sent = 0;
        f.press({n::PressKind::UpdateAll, ""}, kStore, [&] { ++sent; });
        CHECK_EQ(names(f.sheet()), std::string("Pager[legal,];"));
        std::vector<n::PlanRow> changed = kStore;
        changed[0].legal = "Pager law, as amended.";
        f.proceed(changed);                // the words moved while the sheet was up: shown again, nothing sent
        CHECK_EQ(sent, 0);
        CHECK(f.sheet().open);
        CHECK_EQ(first(f.sheet()).body, std::string("Pager law, as amended."));
        f.proceed(changed);
        CHECK_EQ(sent, 1);
    }
}

cc::PluginNoticeFeed feedWith(std::uint64_t revision) {
    cc::PluginNoticeFeed feed;
    feed.revision = revision;
    return feed;
}

void testStepTwo() {
    std::printf("H4, H5 step 2\n");
    n::Flow f;
    int sent = 0;
    f.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
    CHECK_EQ(sent, 1);

    // A batch for something this window did not ask for (a remote install) opens nothing.
    cc::PluginNoticeFeed feed = feedWith(1);
    feed.loadedFiles = {"other.dll"};
    feed.modules = {{"other.dll", "Other", {notice("o1", "Other one", cc::NoticeStateKind::Unanswered)}}};
    feed.store.batches = {{1, {{"other", "other.dll"}}}};
    f.tick(feed, 1000);
    CHECK(!f.sheet().open);

    // The asked-for batch, before the module is in place: wait.
    feed.revision = 2;
    feed.store.batches.push_back({2, {{"plain", "plain-2.dll"}}});
    f.tick(feed, 2000);
    CHECK(!f.sheet().open);
    CHECK(f.waiting());

    // In place, but one state cannot be told yet: wait.
    feed.revision = 3;
    feed.loadedFiles = {"other.dll", "plain-2.dll"};
    feed.modules.push_back({"plain-2.dll", "Plain",
                            {notice("p.new", "Positions", cc::NoticeStateKind::Unknown), notice("p.old", "Upload", cc::NoticeStateKind::Accepted, "2026-11-20")}});
    f.tick(feed, 2100);
    CHECK(!f.sheet().open);

    // Known now: one section, only the waiting notice, nothing ticked.
    feed.revision = 4;
    feed.modules.back().notices[0].state = cc::NoticeStateKind::Unanswered;
    f.tick(feed, 2200);
    CHECK(f.sheet().open && f.sheet().step == 2);
    CHECK_EQ(names(f.sheet()), std::string("Plain[p.new,];"));
    CHECK(!f.waiting());
    {
        const n::Row r = first(f.sheet());
        CHECK(r.canTick && r.canNotNow && !r.canWithdraw);
        CHECK_EQ(r.title, std::string("Positions"));
        CHECK_EQ(r.tickLabel, std::string("Positions tick"));
        CHECK_EQ(r.state, std::string("Not answered"));
        CHECK_EQ(r.file, std::string("plain-2.dll"));
    }
    CHECK_EQ(f.sheet().primary, std::string("Close"));
    CHECK_EQ(f.sheet().secondary, std::string(""));

    // A failed answer is said, and the notice stands as it was.
    f.answerFailed("plain-2.dll", "p.new");
    CHECK(!first(f.sheet()).note.empty() && first(f.sheet()).canTick);
    // The tick taken: the module says accepted, and the row shows the date.
    f.answered("plain-2.dll", "p.new");
    feed.revision = 5;
    feed.modules.back().notices[0].state = cc::NoticeStateKind::Accepted;
    feed.modules.back().notices[0].date = "2026-12-01";
    f.tick(feed, 2300);
    CHECK(f.sheet().open);
    {
        const n::Row r = first(f.sheet());
        CHECK_EQ(r.state, std::string("Accepted on 2026-12-01"));
        CHECK(!r.canTick && !r.canNotNow && r.canWithdraw && r.note.empty());
    }
    f.close();
    CHECK(!f.sheet().open);
    f.tick(feed, 9000);
    CHECK(!f.sheet().open);   // it does not come back

    // "Not now" on every notice waiting closes the sheet; nothing was sent for it.
    f.press({n::PressKind::One, "pager"}, kStore, [&] { ++sent; });
    f.proceed(kStore);
    CHECK_EQ(sent, 2);
    feed.revision = 6;
    feed.loadedFiles.push_back("pager.dll");
    feed.modules.push_back({"pager.dll", "Pager", {notice("pos", "Positions", cc::NoticeStateKind::Unanswered), notice("up", "Upload", cc::NoticeStateKind::Unanswered)}});
    feed.store.batches.push_back({3, {{"pager", "pager.dll"}}});
    f.tick(feed, 10000);
    CHECK_EQ(names(f.sheet()), std::string("Pager[pos,up,];"));
    f.notNow("pager.dll", "pos");
    CHECK(f.sheet().open);
    {
        const n::Row r = rowOf(f.sheet(), "pos");
        CHECK(r.id == "pos" && !r.canTick && !r.canNotNow && !r.note.empty() && r.state == "Not answered");
    }
    f.notNow("pager.dll", "up");
    CHECK(!f.sheet().open);
    CHECK_EQ(sent, 2);

    // A declined notice and an accepted one are not asked again; a failed transfer opens nothing; a module that never arrives is given up.
    f.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
    feed.revision = 7;
    feed.modules[1].notices[0].state = cc::NoticeStateKind::Declined;
    feed.store.batches.push_back({4, {{"plain", "plain-2.dll"}}});
    f.tick(feed, 11000);
    CHECK(!f.sheet().open && !f.waiting());
    f.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
    feed.revision = 8;
    feed.store.batches.push_back({5, {{"plain", ""}}});
    f.tick(feed, 12000);
    CHECK(!f.sheet().open && !f.waiting());
    f.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
    feed.revision = 9;
    feed.store.batches.push_back({6, {{"plain", "never.dll"}}});
    f.tick(feed, 13000);
    CHECK(f.waiting());
    f.tick(feed, 13000 + n::Flow::kWaitMs + 1);
    CHECK(!f.waiting() && !f.sheet().open);

    // GET EVERYTHING: one sheet, a section for each plugin that has something waiting.
    n::Flow g;
    g.press({n::PressKind::GetAll, ""}, kStore, [&] { ++sent; });
    g.proceed(kStore);
    cc::PluginNoticeFeed all = feedWith(1);
    all.loadedFiles = {"pager.dll", "plain.dll", "radio.dll"};
    all.modules = {{"pager.dll", "Pager", {notice("pos", "Positions", cc::NoticeStateKind::Unanswered)}},
                   {"radio.dll", "Radio", {notice("send", "Sending", cc::NoticeStateKind::Unanswered)}}};
    all.store.batches = {{1, {{"pager", "pager.dll"}, {"plain", "plain.dll"}, {"radio", "radio.dll"}}}};
    g.tick(all, 100);
    CHECK_EQ(names(g.sheet()), std::string("Pager[pos,];Radio[send,];"));

    // A step 2 that comes ready while step 1 of another press is up waits for it.
    n::Flow h;
    h.press({n::PressKind::One, "plain"}, kStore, [&] { ++sent; });
    h.press({n::PressKind::One, "pager"}, kStore, [&] { ++sent; });
    cc::PluginNoticeFeed late = feedWith(1);
    late.loadedFiles = {"plain.dll"};
    late.modules = {{"plain.dll", "Plain", {notice("p", "P", cc::NoticeStateKind::Unanswered)}}};
    late.store.batches = {{1, {{"plain", "plain.dll"}}}};
    h.tick(late, 100);
    CHECK(h.sheet().open && h.sheet().step == 1);
    h.cancel();
    CHECK(h.sheet().open && h.sheet().step == 2);
}

void testHeadingAndSearch() {
    std::printf("H6, H7 the heading and the search rows\n");
    cc::PluginNoticeFeed feed = feedWith(1);
    feed.loadedFiles = {"pager.dll", "site.dll", "quiet.dll"};
    feed.store.installed = {{"pager.dll", "pager", "Pager Decoder", "Pager law.", ""},
                            {"site.dll", "x@example.org", "Site Thing", "Their words.", "https://example.org/index.json"},
                            {"quiet.dll", "quiet", "Quiet", "", ""}};
    feed.modules = {{"pager.dll", "Pager",
                     {notice("pos", "Positions", cc::NoticeStateKind::Unanswered), notice("up", "Upload", cc::NoticeStateKind::Accepted, "2026-11-20"),
                      notice("net", "Network", cc::NoticeStateKind::Declined, "2026-11-30"), notice("odd", "Odd", cc::NoticeStateKind::Unknown),
                      notice("nodate", "No date", cc::NoticeStateKind::Accepted)}}};
    std::vector<n::Row> rows = n::headingRows(feed, "pager.dll");
    CHECK_EQ(rows.size(), std::size_t{6});
    rows.resize(6);
    CHECK(rows[0].legal && rows[0].title == "Legal notice" && rows[0].body == "Pager law." && rows[0].state.empty() && !rows[0].canTick);
    CHECK(rows[1].canTick && !rows[1].canWithdraw && !rows[1].canNotNow && rows[1].state == "Not answered");
    CHECK(!rows[2].canTick && rows[2].canWithdraw && rows[2].state == "Accepted on 2026-11-20");
    CHECK(rows[3].canTick && !rows[3].canWithdraw && rows[3].state == "Declined on 2026-11-30");   // the same tick, to accept it after all
    CHECK(!rows[4].canTick && !rows[4].canWithdraw && !rows[4].state.empty());                     // cannot tell: nothing offered
    CHECK(rows[5].state == "Accepted" && rows[5].canWithdraw);
    std::vector<n::Row> site = n::headingRows(feed, "site.dll");
    CHECK_EQ(site.size(), std::size_t{1});
    site.resize(1);
    CHECK(site[0].body.find("example.org") != std::string::npos);
    CHECK(site[0].body.find("not from the FoxSDR catalogue") != std::string::npos);
    CHECK(site[0].body.find("Their words.") != std::string::npos);
    CHECK(n::headingRows(feed, "quiet.dll").empty());
    CHECK_EQ(n::fileForKey(feed, "pager"), std::string("pager.dll"));
    CHECK_EQ(n::fileForKey(feed, "nothing"), std::string(""));

    std::string found;
    for (const n::SearchRow& r : n::searchRows(feed)) { found += r.file + "=" + r.title + "/" + r.detail + ";"; }
    CHECK_EQ(found, std::string("pager.dll=Pager Decoder: Legal notice/notice;site.dll=Site Thing: Legal notice/notice;"
                                "pager.dll=Pager: Positions/notice;pager.dll=Pager: Upload/notice;pager.dll=Pager: Network/notice;"
                                "pager.dll=Pager: Odd/notice;pager.dll=Pager: No date/notice;"));
}

// ---- H8 ---------------------------------------------------------------------------------------------------------------------------------------
void testStale() {
    std::printf("H8 the list could not be read again: one plain sentence, Go on or Stop; nothing is sent before the person chooses\n");
    const std::string line = cc::listStaleSentence("the server returned HTTP 503", 1000, 1000 + 7 * 60);
    CHECK_EQ(line, std::string("The plugin list could not be read again (the server returned HTTP 503). The list in hand was read 7 minutes ago."));
    CHECK_EQ(cc::listAgeWords(1000, 1030), std::string("a minute ago"));
    CHECK_EQ(cc::listAgeWords(1000, 1000 + 3 * 3600), std::string("3 hours ago"));
    CHECK_EQ(cc::listAgeWords(1000, 1000 + 5 * 86400), std::string("5 days ago"));
    CHECK_EQ(cc::listAgeWords(0, 5000), std::string("at a time that was not kept"));
    {
        n::Flow f;
        int sent = 0, inHand = 0;
        f.pressStale({n::PressKind::One, "plain"}, line, [&] { ++sent; ++inHand; });
        CHECK_EQ(sent, 0);
        CHECK(f.sheet().open && f.sheet().step == 1);
        CHECK(f.sheet().intro.find("could not be read again") != std::string::npos && f.sheet().intro.find("7 minutes ago") != std::string::npos);
        CHECK(f.sheet().sections.empty());
        CHECK_EQ(f.sheet().primary, std::string("Go on with this list"));
        CHECK_EQ(f.sheet().secondary, std::string("Stop"));
        f.close();                         // (the sheet has no Close: only the two choices end it)
        CHECK(f.sheet().open);
        f.proceed(kStore);                 // GO ON: a press with no legal notice is sent, with the list in hand
        CHECK_EQ(sent, 1);
        CHECK_EQ(inHand, 1);
        CHECK(!f.sheet().open);
    }
    {
        n::Flow f;
        int sent = 0;
        f.pressStale({n::PressKind::One, "plain"}, line, [&] { ++sent; });
        f.cancel();                        // STOP
        CHECK_EQ(sent, 0);
        CHECK(!f.sheet().open);
        f.proceed(kStore);
        CHECK_EQ(sent, 0);
    }
    {
        n::Flow f;
        int sent = 0;
        f.pressStale({n::PressKind::One, "pager"}, line, [&] { ++sent; });
        f.proceed(kStore);                 // Go on, and the press has a legal notice: its own sheet comes next, still nothing fetched
        CHECK_EQ(sent, 0);
        CHECK(f.sheet().open);
        CHECK_EQ(names(f.sheet()), std::string("Pager[legal,];"));
        f.proceed(kStore);
        CHECK_EQ(sent, 1);
    }
}

}  // namespace

int main() {
    testPress();
    testStepOne();
    testStepTwo();
    testHeadingAndSearch();
    testStale();
    return testSummary("test_slint_host_notices");
}
