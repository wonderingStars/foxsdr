// notices_logic.hpp - THE NEW WINDOW'S RULES FOR PLUGINS' NOTICES (0.99.118; docs/PLUGIN-API.md "Notices"), as pure functions and one small state machine, with
// no Slint type and no engine header, so tests/test_slint_host_notices.cpp holds them without a window.
//
//   AT THE BUTTON   a press of Install or Update (or Get Everything / Update All) shows ONE sheet for the plugins it concerns that HAVE a notice:
//     step 1          before anything is fetched: each one's legal notice from the catalogue, with Continue and Cancel. Cancel sends nothing. Continue means
//                     "I have seen it" and answers nothing.
//     step 2          once the new modules are in place: every notice they declare that is waiting for an answer, each with its own tick (never set for the
//                     person) and "Not now" (which sends nothing).
//   AFTERWARDS      the plugin's page lists them under "Notices" (headingRows) with their state, and the search box finds them (searchRows).
//
// THE PLUGIN KEEPS THE CONSENT: nothing here stores an answer. A row's state is what the module said last, read from the feed the port hands out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "core/plugin_notices.hpp"
#include "foxsdr_api.h"

namespace foxsdr::slintnotices {

// One catalogue entry as the store's read sees it, for what a press concerns (extend_logic StoreModel::notice_rows).
struct PlanRow {
    std::string key;     // the catalogue key
    std::string name;
    std::string legal;   // the notice the page shows: the maker's legal notice, with the site sentence before it for a plugin from a site ("" none)
    bool inGetAll = false;     // Get Everything, pressed now, would fetch or update it
    bool inUpdateAll = false;  // Update All would update it
};

enum class PressKind { One, GetAll, UpdateAll };
struct Press {
    PressKind kind = PressKind::One;
    std::string key;  // One: the plugin's catalogue key
};

// What a command is, when it is a press that fetches modules: STORE_INSTALL, APP_STORE_UPDATE, APP_STORE_ADD_ALL. Nothing for any other.
std::optional<Press> pressOf(const FoxCommand& c, const std::string& text);
// The plugins the press concerns, by catalogue key.
std::vector<std::string> keysOf(const Press& press, const std::vector<PlanRow>& rows);

struct LegalSection {
    std::string key, name, legal;
    bool operator==(const LegalSection&) const = default;
};
// Those of them that have a legal notice: step 1's sections.
std::vector<LegalSection> legalOf(const Press& press, const std::vector<PlanRow>& rows);

// One notice as the sheet and the heading draw it.
struct Row {
    std::string file, id;      // "" for a legal notice: there is nothing to answer
    std::string title, body, tickLabel;
    std::string state;         // "Not answered", "Accepted on 2026-12-01", "Declined on ...", or why the state is not known ("" for a legal notice)
    std::string note;          // under the row: what "Not now" did, or that an answer could not be recorded
    bool legal = false;
    bool canTick = false;      // the box is offered, unticked
    bool canWithdraw = false;
    bool canNotNow = false;    // the sheet only
    bool operator==(const Row&) const = default;
};
struct Section {
    std::string name;
    std::vector<Row> rows;
    bool operator==(const Section&) const = default;
};
struct Sheet {
    bool open = false;
    int step = 0;  // 1 before the fetch, 2 after it
    std::string title, intro;
    std::vector<Section> sections;
    std::string primary;    // step 1 "Continue", step 2 "Close"
    std::string secondary;  // step 1 "Cancel", step 2 ""
    bool operator==(const Sheet&) const = default;
};

// A maker's notice as a page shows it: for a module from a site the user added, the sentence that says so comes first, as on the store's page.
std::string legalText(const cascade::core::InstalledNoticeFact& fact);

// THE "NOTICES" HEADING of the plugin whose module is `file`: its legal notice, then every notice it declares with its state. Empty: it has none.
std::vector<Row> headingRows(const cascade::core::PluginNoticeFeed& feed, const std::string& file);
// The loaded module (else the installed one) of a catalogue key; "" when it is not installed.
std::string fileForKey(const cascade::core::PluginNoticeFeed& feed, const std::string& catalogueKey);

// THE SEARCH BOX'S ROWS: one for each notice of each installed plugin, found by the word "notice" (the detail) or by its title.
struct SearchRow {
    std::string file;
    std::string title;   // "<plugin>: <the notice's title>"
    std::string detail;  // "notice"
};
std::vector<SearchRow> searchRows(const cascade::core::PluginNoticeFeed& feed);

// WHAT A PRESS WAITS ON after it asks for the catalogue again (ExtendPublisher::listState): the engine's own reads, counted as they END.
struct ListState {
    std::uint64_t readSeq = 0;   // catalogue reads that have ended, whatever they said (fact.store.readSeq)
    std::uint64_t planSeq = 0;   // the read the store page's rows (PlanRow) were made from
    int transfer = 0;            // 0 nothing in flight, 1 a catalogue read, 2 a download
    bool failed = false;         // the last read failed (fact.store.refreshFailed)
    std::string error;           // why, as the engine said it (LOCAL)
    std::int64_t readTime = 0;   // when the list in hand was read
};

class Flow {
public:
    // How long step 2 waits for a fetched module to be in place and to say its states.
    static constexpr std::int64_t kWaitMs = 15000;

    // A press. With no legal notice among the plugins it concerns, `send` runs now; else step 1 opens and holds it.
    void press(const Press& press, const std::vector<PlanRow>& rows, std::function<void()> send);
    // THE LIST COULD NOT BE READ AGAIN (0.99.118, "the newest version on a press"): a press first asks for the catalogue again, and when that failed the person is told
    // so in one plain sentence, with how old the list in hand is, and chooses: "Go on with this list" (Continue: the held press is judged and sent as a press is,
    // with the list in hand) or "Stop" (Cancel: nothing is sent).
    void pressStale(const Press& press, const std::string& line, std::function<void()> send);
    // Continue, with the store as it stands NOW: if what would be fetched has a different set of notices (a catalogue read came in meanwhile), the sheet shows
    // the new ones and nothing is sent; else the held press is sent.
    void proceed(const std::vector<PlanRow>& rowsNow);
    void cancel();  // nothing is sent

    // Once a tick: the feed as the port hands it out. A batch that brings a module this window asked for opens step 2 when it has a notice waiting.
    void tick(const cascade::core::PluginNoticeFeed& feed, std::int64_t nowMs);

    // Step 2.
    void notNow(const std::string& file, const std::string& id);  // sends nothing
    void answerFailed(const std::string& file, const std::string& id);
    void answered(const std::string& file, const std::string& id);
    void close();  // everything still waiting is left unanswered

    const Sheet& sheet() const { return sheet_; }
    bool waiting() const { return !pending_.empty(); }

private:
    struct Held {
        Press press;
        std::vector<LegalSection> shown;
        std::vector<PlanRow> rows;
        std::function<void()> send;
    };
    struct Pending {
        std::string file;
        std::int64_t until = -1;  // set at the first tick that sees it
    };
    struct Waiting {
        std::string file;
        std::string name;
        std::vector<std::string> ids;
    };
    struct Stale {
        Press press;
        std::string line;
        std::function<void()> send;
    };
    void showLegal();
    void showStale();
    void rebuild();

    std::optional<Stale> stale_;
    std::optional<Held> held_;
    std::set<std::string> asked_;  // catalogue keys sent and not yet arrived
    std::uint64_t batchSeen_ = 0;
    std::vector<Pending> pending_;
    std::vector<Waiting> waitingNotices_;
    std::set<std::string> dismissed_;  // "<file>\x1f<id>" given "Not now"
    std::set<std::string> failed_;
    cascade::core::PluginNoticeFeed feed_;
    bool haveFeed_ = false;
    Sheet sheet_;
};

}  // namespace foxsdr::slintnotices
