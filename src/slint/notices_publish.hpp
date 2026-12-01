// notices_publish.hpp - THE NEW WINDOW'S HOST FOR PLUGINS' NOTICES (0.99.118): the rules of notices_logic.hpp joined to the plugin UI port (through the plugin
// kit) and to ui/notices.slint - the sheet at Install / Update, the rows of a page's "Notices" heading, the search box's rows.
//
// THE ONLY WAY AN ANSWER REACHES A PLUGIN is act("accept" | "withdraw"), which only a press in this window raises.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <slint.h>

#include "main.h"
#include "notices_logic.hpp"
#include "plugin_kit.hpp"

namespace foxsdr::slintnotices {

class NoticesPublisher {
public:
    NoticesPublisher(MainWindow& ui, foxsdr::slintkit::PluginKit& kit);
    NoticesPublisher(const NoticesPublisher&) = delete;
    NoticesPublisher& operator=(const NoticesPublisher&) = delete;

    // Wires the Notices global's one callback (once).
    void wire();
    // Once a tick: the feed read, step 2 opened when it is due, the sheet handed to the window when it changed.
    void tick(std::int64_t nowMs);

    // The store as it stands: what Continue is judged against (the EXTEND publisher's last read).
    void setPlanSource(std::function<std::vector<PlanRow>()> source) { plan_ = std::move(source); }
    // THE NEWEST VERSION ON A PRESS (0.99.118): what the window waits on after it asks for the catalogue again, and the ask. Without them (a test of the rules alone) a
    // press is judged at once on the list in hand.
    void setListSource(std::function<ListState()> list, std::function<bool()> askAgain) {
        list_ = std::move(list);
        askAgain_ = std::move(askAgain);
    }
    // A PRESS OF INSTALL OR UPDATE. With `askFirst` the catalogue is read again first (the press acts on the list that read made, and the sheet is built from it); when the
    // read fails the person is asked whether to go on with the list in hand. `send(listInHand)` runs when the press goes ahead - at once, or on Continue.
    void holdPress(const Press& what, std::function<void(bool listInHand)> send, bool askFirst = true);
    // The Fitted modules page's UPDATE of a retired module, which the store page may not be open for: judged on what the port says of the installed module.
    void pressBlockedUpdate(const std::string& catalogueId, std::function<void(bool listInHand)> send, bool askFirst = true);

    // The "Notices" heading of the page of the module `file` ("" or an unknown file: no rows), as the window's structs, and a signature that moves when they do.
    std::shared_ptr<slint::Model<::NoticeRowModel>> headingModel(const std::string& file, std::string& sig);
    // The same for a catalogue key (the store's page of a fitted plugin).
    std::shared_ptr<slint::Model<::NoticeRowModel>> headingModelForKey(const std::string& catalogueKey, std::string& sig);
    std::vector<SearchRow> searchRows();

    // A bounded run reads these back: "notices.open", "notices.step", "notices.sheet" ("<plugin>[<id> <state>,...];..."), "notices.heading.<file or key>"
    // ("<id or legal> <state>,..."). False: not one of them.
    bool stateOf(const std::string& what, std::string& out);   // ("notices.refreshing": "1" while a press waits for the catalogue it asked for)

private:
    std::vector<Row> rowsOf(const std::string& file);
    void act(const std::string& what, const std::string& file, const std::string& id);
    void publishSheet();
    const cascade::core::PluginNoticeFeed& feed() { return kit_.noticeFeed(); }

    // The press that is waiting for the catalogue read it asked for.
    struct Refresh {
        Press press;
        std::function<void(bool)> send;
        std::uint64_t seq = 0;          // reads ended when the press was made
        std::int64_t startedMs = 0;
        std::int64_t endedMs = -1;      // the read ended, and the store's rows had not caught up yet
        bool blocked = false;           // the Fitted page's UPDATE: judged on the port's facts, not the store page's rows
        std::string blockedId;
    };
    static constexpr std::int64_t kRefreshWaitMs = 45000;   // a read's own timeouts are shorter; this is the window's last word
    static constexpr std::int64_t kPlanWaitMs = 1500;
    void stepRefresh();
    void judge(Press press, std::function<void(bool)> send, bool listInHand, bool blocked, const std::string& blockedId);
    void judgeStale(Press press, std::function<void(bool)> send, bool blocked, const std::string& blockedId, const std::string& why, std::int64_t readTime);
    void buildBlockedPlan(const std::string& catalogueId);
    std::function<ListState()> list_;
    std::function<bool()> askAgain_;   // true: the ask was sent (a bounded run that sends no store op says false, and the press is judged at once)
    std::optional<Refresh> refresh_;

    MainWindow& ui_;
    foxsdr::slintkit::PluginKit& kit_;
    Flow flow_;
    std::function<std::vector<PlanRow>()> plan_;
    std::vector<PlanRow> blockedPlan_;  // the plan of a blocked update's press, while its sheet is up
    std::set<std::string> failed_;      // "<file>\x1f<id>" whose last answer the module did not record
    Sheet shown_;
    bool published_ = false;
    std::int64_t nowMs_ = 0;
};

}  // namespace foxsdr::slintnotices
