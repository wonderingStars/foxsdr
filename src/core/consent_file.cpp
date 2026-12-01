// consent_file.cpp - see consent_file.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/consent_file.hpp"

#include <condition_variable>
#include <filesystem>

#include <nlohmann/json.hpp>

#include "core/config.hpp"
#include "core/thread_beats.hpp"

namespace cascade::core::consent {

namespace {

using nlohmann::json;
namespace fs = std::filesystem;

std::mutex& hookMutex() {
    static std::mutex m;
    return m;
}
const void*& hookOwner() {
    static const void* o = nullptr;
    return o;
}
std::function<bool(const std::string&)>& hookFn() {
    static std::function<bool(const std::string&)> f;
    return f;
}

std::mutex& hookMutexForLooks() {
    static std::mutex m;
    return m;
}
std::function<void()>& lookHook() {
    static std::function<void()> f;   // TEST SEAM (Watch::setLookHookForTest)
    return f;
}
std::function<void()>& lookDoneHook() {
    static std::function<void()> f;   // TEST SEAM (Watch::setLookDoneHookForTest)
    return f;
}
void callLookHook(std::function<void()>& (*which)()) {
    std::function<void()> h;
    { std::lock_guard<std::mutex> lk(hookMutexForLooks()); h = which(); }
    if (h) { h(); }
}

std::string dumpLikeSerialize(const json& j) { return j.dump(4, ' ', false, json::error_handler_t::replace) + "\n"; }

}  // namespace

const std::vector<std::string>& usageKeys() {
    static const std::vector<std::string> k = {
        "telemetryEnabled",     "telemetryChoiceUnread", "telemetryInstallId",   "telemetryLaunches",    "telemetryCrashes",    "telemetryExitsDied",
        "telemetryExitsKilled", "telemetryExitsEnded",  "telemetryExitsUnknown", "telemetryFirstRun",  "telemetryFirstVersion",
        "telemetryPending"};
    return k;
}

const std::vector<std::string>& switchKeys() {
    static const std::vector<std::string> k = {"diagnosticsEnabled", "updateCheckEnabled"};
    return k;
}

const std::vector<std::string>& testerKeys() {
    static const std::vector<std::string> k = {"testerUsageCurrent", "testerUsagePending"};
    return k;
}

std::mutex& ioMutex() {
    static std::mutex m;
    return m;
}

bool readFields(const std::string& path, Fields& out) {
    out = Fields{};
    AppConfig c;
    std::string err;
    std::error_code ec;
    if (path.empty() || !fs::is_regular_file(fs::u8path(path), ec)) { return false; }
    if (!ConfigStore::load(path, c, err)) { return false; }
    out.ok = true;
    out.usageEnabled = c.telemetryEnabled;
    out.installId = c.telemetryInstallId;
    out.diagnostics = c.diagnosticsEnabled;
    out.updateCheck = c.updateCheckEnabled;
    return true;
}

std::string overlay(const std::string& text, const std::string& path, Role role) {
    AppConfig disk;
    std::string err;
    std::error_code ec;
    if (path.empty() || !fs::is_regular_file(fs::u8path(path), ec) || !ConfigStore::load(path, disk, err)) { return text; }
    json mine = json::parse(text, nullptr, false);
    if (mine.is_discarded() || !mine.is_object()) { return text; }
    const json theirs = json::parse(ConfigStore::serialize(disk), nullptr, false);
    if (theirs.is_discarded() || !theirs.is_object()) { return text; }
    auto lay = [&](const std::vector<std::string>& keys) {
        for (const std::string& k : keys) {
            const auto it = theirs.find(k);
            if (it != theirs.end()) { mine[k] = *it; }
        }
    };
    if (role == Role::Second) {
        lay(usageKeys());
        lay(switchKeys());
        lay(testerKeys());
    } else {
        const std::string memoryId = mine.value("telemetryInstallId", std::string());
        const bool pendingStands = disk.telemetryEnabled && !disk.telemetryInstallId.empty() && disk.telemetryInstallId == memoryId;
        mine["telemetryEnabled"] = disk.telemetryEnabled;
        mine["telemetryChoiceUnread"] = disk.telemetryChoiceUnread;
        mine["telemetryInstallId"] = disk.telemetryInstallId;
        lay(switchKeys());
        if (!pendingStands) { mine["telemetryPending"] = std::string(); }
    }
    return dumpLikeSerialize(mine);
}

bool writeGuarded(const std::string& path, const std::string& text, Role role, std::string& error) {
    std::lock_guard<std::mutex> lk(ioMutex());
    return ConfigStore::writeFile(path, overlay(text, path, role), error);
}

std::function<bool(const std::string&, const std::string&, std::string&)> guardedWriter(std::shared_ptr<std::atomic<int>> role) {
    return [role](const std::string& path, const std::string& text, std::string& error) {
        const int r = role->load();
        if (r < 0) { return ConfigStore::writeFile(path, text, error); }
        return writeGuarded(path, text, r == 0 ? Role::Holder : Role::Second, error);
    };
}

namespace {
bool mergeOnce(const std::string& path, const std::string& sourceText, const std::vector<std::string>& keys, std::string& error) {
    std::lock_guard<std::mutex> lk(ioMutex());
    error.clear();
    std::error_code ec;
    AppConfig disk;
    ConfigStore::LoadReport report;
    if (!ConfigStore::load(path, disk, error, &report)) {
        error = "the settings file could not be read, so the switch was not written into it: " + error;
        return false;
    }
    // Nothing there at all (and no dated copy standing in for it): the document is written whole. A file that is missing beside a copy is merged
    // into the copy's settings, never replaced by a document of defaults.
    if (report.recoveredFrom.empty() && fs::status(fs::u8path(path), ec).type() == fs::file_type::not_found) {
        return ConfigStore::writeFile(path, sourceText, error);
    }
    json base = json::parse(ConfigStore::serialize(disk), nullptr, false);
    const json src = json::parse(sourceText, nullptr, false);
    if (base.is_discarded() || !base.is_object() || src.is_discarded() || !src.is_object()) {
        error = "the switch could not be merged into the settings file";
        return false;
    }
    for (const std::string& k : keys) {
        const auto it = src.find(k);
        if (it != src.end()) { base[k] = *it; }
    }
    return ConfigStore::writeFile(path, dumpLikeSerialize(base), error);
}
}  // namespace

// A READER OF THE FILE REFUSES THE REPLACE: on Windows the rename over the settings file fails while anything has it open for reading. Since lane E27 the watch's look is on a thread of its
// own, so a look asked for a moment before a click can be reading while the click's write replaces the file; a click lost that way would be undone by the next look. The write is tried again,
// the pauses doubling (20 ms to 640 ms, about 1.3 s in all), with the I/O mutex let go between tries.
constexpr int kMergeRetries = 6;
constexpr std::chrono::milliseconds kMergeFirstPause{20};

bool mergeKeys(const std::string& path, const std::string& sourceText, const std::vector<std::string>& keys, std::string& error) {
    for (int attempt = 0;; ++attempt) {
        if (mergeOnce(path, sourceText, keys, error)) { return true; }
        if (attempt >= kMergeRetries) { return false; }
        std::this_thread::sleep_for(kMergeFirstPause * (1 << attempt));
    }
}

// How long the destructor waits for a reader inside a file call before it leaves it to finish by itself.
constexpr std::chrono::milliseconds kReaderStopWait{250};

struct Watch::Core {
    std::string path;
    mutable std::mutex m;                 // held for the bookkeeping only, never across a file call
    mutable std::condition_variable cv;
    std::uint64_t asked = 0;              // the newest ticket given out
    std::uint64_t answered = 0;           // every ticket up to this one is answered by `last`
    bool force = false;                   // a request waiting for a look asked for the fields to be parsed whatever the stamp says
    bool stop = false, exited = false, abandoned = false;
    Look last;
    // the reader thread's own: what it knows of the file
    bool have = false;
    std::uint64_t size = 0;
    std::int64_t time = 0;
    Fields cached;
    std::uint64_t change = 0;

    Look look(bool forced) {   // (the reader thread, no lock)
        std::error_code ec;
        const fs::path p = fs::u8path(path);
        const std::uintmax_t sz = fs::is_regular_file(p, ec) ? fs::file_size(p, ec) : 0;
        const auto t = fs::last_write_time(p, ec);
        const std::int64_t stamp = ec ? 0 : static_cast<std::int64_t>(t.time_since_epoch().count());
        if (!have || forced || static_cast<std::uint64_t>(sz) != size || stamp != time) {
            Fields f;
            (void)readFields(path, f);
            // a file that could not be read this time keeps what was known (a write was under way); the stamp is not taken so the next look tries again
            if (f.ok || !have) {
                cached = f;
                size = static_cast<std::uint64_t>(sz);
                time = stamp;
                have = true;
            }
            ++change;
        }
        return Look{cached, change};
    }
};

Watch::Watch(std::string path) : core_(std::make_shared<Core>()) { core_->path = std::move(path); }

Watch::~Watch() {
    bool exited = true;
    {
        std::unique_lock<std::mutex> lk(core_->m);
        core_->stop = true;
        core_->abandoned = true;
        core_->cv.notify_all();
        if (reader_.joinable()) { exited = core_->cv.wait_for(lk, kReaderStopWait, [this] { return core_->exited; }); }
    }
    if (reader_.joinable()) { if (exited) { reader_.join(); } else { reader_.detach(); } }
}

void Watch::run(const std::shared_ptr<Core>& core) {
    std::unique_lock<std::mutex> lk(core->m);
    for (;;) {
        core->cv.wait(lk, [&core] { return core->stop || core->asked > core->answered; });
        if (core->stop) { break; }
        const std::uint64_t covers = core->asked;   // what was asked before this look STARTS is what it answers
        const bool forced = core->force;
        core->force = false;
        lk.unlock();
        Look result;
        bool made = false;
        try {
            // THE HEARTBEAT (core/thread_beats.hpp): one look is the registration's life, as a DiskJob's is; a disk that never answers is reported by the watchdog's poll.
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);
            beat.beat("disk");
            callLookHook(&lookHook);
            result = core->look(forced);
            callLookHook(&lookDoneHook);
            made = true;
        } catch (...) {
            // a look that threw answers nothing: the next request asks again
        }
        lk.lock();
        core->answered = covers;
        core->last = made ? result : Look{Fields{}, core->change, true};
        core->cv.notify_all();
    }
    core->exited = true;
    core->cv.notify_all();
}

std::uint64_t Watch::request(bool force) {
    std::lock_guard<std::mutex> lk(core_->m);
    if (force) { core_->force = true; }
    const std::uint64_t ticket = ++core_->asked;
    if (!reader_.joinable() && !core_->stop) {
        try {
            reader_ = std::thread([core = core_] { run(core); });
        } catch (...) {
            // no thread: nothing is answered, so nothing is sent (the callers fail closed); the next request tries again
        }
    }
    core_->cv.notify_all();
    return ticket;
}

bool Watch::answer(std::uint64_t ticket, Look& out) const {
    std::lock_guard<std::mutex> lk(core_->m);
    if (core_->answered < ticket) { return false; }
    out = core_->last;
    return true;
}

bool Watch::wait(std::uint64_t ticket, Look& out, std::chrono::milliseconds bound) {
    std::unique_lock<std::mutex> lk(core_->m);
    core_->cv.wait_for(lk, bound, [&] { return core_->answered >= ticket || core_->abandoned; });
    if (core_->answered < ticket) { return false; }
    out = core_->last;
    return true;
}

void Watch::abandonWaits() {
    std::lock_guard<std::mutex> lk(core_->m);
    core_->abandoned = true;
    core_->cv.notify_all();
}

void Watch::setLookHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(hookMutexForLooks());
    lookHook() = std::move(hook);
}

void Watch::setLookDoneHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(hookMutexForLooks());
    lookDoneHook() = std::move(hook);
}

void setSendHook(const void* owner, std::function<bool(const std::string&)> allow) {
    std::lock_guard<std::mutex> lk(hookMutex());
    hookOwner() = owner;
    hookFn() = std::move(allow);
}

void clearSendHook(const void* owner) {
    std::lock_guard<std::mutex> lk(hookMutex());
    if (hookOwner() == owner) {
        hookOwner() = nullptr;
        hookFn() = nullptr;
    }
}

bool sendVetoed(const std::string& url) {
    // The hook is called with the mutex held: clearSendHook (the engine's destructor) then waits for a send's look that is under way, instead of leaving it to run into a dead engine.
    std::lock_guard<std::mutex> lk(hookMutex());
    return hookFn() && !hookFn()(url);
}

}  // namespace cascade::core::consent
