// plugin_notices.hpp - A PLUGIN'S NOTICES, AS DATA (CASCADE_CAP_NOTICES, 0.99.118; plugin_abi.h "Notices"; docs/PLUGIN-API.md "Notices").
//
// What crosses between the engine and its own window about notices: what a module declared (copied at load, so it outlives the module), what its own record says
// of each (asked through the module's get_state, on the interface's thread), what the catalogue says of each installed module (its legal notice) and which
// modules the plugin store has just fitted. THE WINDOW ALONE reads it, through the plugin UI port (core/plugin_ui_port.hpp), which no remote session can open.
//
// NOTHING HERE LEAVES THE PC. No field of any of these types goes into a table list, a fact, a report, a log line or the web page; keep it so
// (tests/test_engine_api_notices.cpp holds it).
//
// Data and one thread-safe board; no engine, no loader, no UI - the fence lets the interface include it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PLUGIN_NOTICES_HPP
#define CASCADE_CORE_PLUGIN_NOTICES_HPP

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "core/plugin_abi.h"

namespace cascade::core {

// One notice as a module declared it.
struct PluginNoticeSpec {
    std::string id;
    std::string title;
    std::string body;
    std::string tickLabel;
};

// The declared table read into copies. An entry the contract does not allow - another size, an id that is not 1..31 bytes of [A-Za-z0-9._-] or one already
// taken, a title or a tick that is empty, too long, more than one line or not UTF-8, a body that is empty, too long or not UTF-8 - is skipped, as a settings
// field is. Reads the plugin's memory: call it inside the load's guard.
std::vector<PluginNoticeSpec> noticeSpecsFrom(const CascadeNoticesApi* api);

// What a module's record says of one notice. Unknown: it could not say (a refused read, a fault, a state this host does not know) - never offered and never
// taken for an answer.
enum class NoticeStateKind : int { Unknown = -1, Unanswered = 0, Accepted = 1, Declined = 2 };

struct HostNotice {
    std::string id;
    std::string title;
    std::string body;
    std::string tickLabel;
    NoticeStateKind state = NoticeStateKind::Unknown;
    std::string date;  // "YYYY-MM-DD" or ""
    bool operator==(const HostNotice&) const = default;
};

// One loaded module that declares notices.
struct HostNoticeModule {
    std::string file;  // the module's file name (its key)
    std::string name;  // its declared name
    std::vector<HostNotice> notices;
    bool operator==(const HostNoticeModule&) const = default;
};

// What the catalogue and the install record say of one installed module.
struct InstalledNoticeFact {
    std::string file;          // the module's file name
    std::string catalogueKey;  // the store's key: the id, or "<id>@<site label>"
    std::string name;          // the catalogue's name
    std::string legalNotice;   // the maker's, verbatim ("" none)
    std::string site;          // "" for the official catalogue; else the site the module came from
    bool operator==(const InstalledNoticeFact&) const = default;
};

// One transfer of the plugin store that has ended. file "" : it failed and nothing new is in the folder.
struct NoticeArrival {
    std::string catalogueKey;
    std::string file;
};

// Everything one press brought (one Install or Update, or a whole Get Everything / Update All run), posted once the run is over and the plugins have been
// loaded again.
struct NoticeBatch {
    std::uint64_t seq = 0;  // 1, 2, 3...
    std::vector<NoticeArrival> arrivals;
};

struct NoticeBoardView {
    std::uint64_t revision = 0;
    std::vector<InstalledNoticeFact> installed;
    std::vector<NoticeBatch> batches;  // the newest few, oldest first
};

// THE ENGINE'S HALF, written on its pass and read on the interface's thread.
class NoticeBoard {
public:
    static constexpr std::size_t kBatchesKept = 8;

    void setInstalled(std::vector<InstalledNoticeFact> facts) {
        std::lock_guard<std::mutex> lk(mutex_);
        if (facts == view_.installed) { return; }
        view_.installed = std::move(facts);
        ++view_.revision;
    }
    void postBatch(std::vector<NoticeArrival> arrivals) {
        if (arrivals.empty()) { return; }
        std::lock_guard<std::mutex> lk(mutex_);
        NoticeBatch b;
        b.seq = ++batchSeq_;
        b.arrivals = std::move(arrivals);
        view_.batches.push_back(std::move(b));
        if (view_.batches.size() > kBatchesKept) { view_.batches.erase(view_.batches.begin()); }
        ++view_.revision;
    }
    std::uint64_t revision() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return view_.revision;
    }
    NoticeBoardView view() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return view_;
    }

private:
    mutable std::mutex mutex_;
    NoticeBoardView view_;
    std::uint64_t batchSeq_ = 0;
};

// What the window reads through the port. `revision` moves whenever anything in it does.
struct PluginNoticeFeed {
    std::uint64_t revision = 0;
    std::vector<HostNoticeModule> modules;  // the loaded modules that declare notices
    std::vector<std::string> loadedFiles;   // every module the plugin UI holds now, by file name
    NoticeBoardView store;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_PLUGIN_NOTICES_HPP
