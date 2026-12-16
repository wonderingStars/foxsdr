// radio_reporter.cpp - see radio_reporter.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/radio_reporter.hpp"

#include "core/radio_message.hpp"
#include "core/stall_context.hpp"
#include "core/report_send_guard.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/crash_upload.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/rtl_tuner_case.hpp"
#include "core/telemetry.hpp"
#include "core/thread_beats.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using nlohmann::json;

namespace cascade::core::radioreport {

namespace {

constexpr std::size_t kMaxFailBytes = 16384;
constexpr std::size_t kMaxFirstSessionBytes = 8192;
constexpr std::size_t kMaxJournalBytes = 4096;
constexpr std::int64_t kMaxT = 2592000;
// HOW LONG THE END OF THE PROCESS (or a new configure) WAITS for the reporter's own threads before it leaves one that is inside a file call to finish by itself (lane E27: quit is bounded).
constexpr std::chrono::milliseconds kWriterStopWait{500};   // the writer: first for what is still queued, then for its thread
constexpr std::chrono::milliseconds kFlushStopWait{250};    // the flush thread, inside a force-to-disk
constexpr std::chrono::milliseconds kBatchStopWait{300};    // the sender thread, its transfer already cancelled
// HOW LONG configure() (the start of a run, before the control thread runs) waits for what it queued: on a healthy disk the queue is on disk when it returns.
constexpr std::chrono::milliseconds kConfigureWait{2000};
// HOW LONG stats() and runBatchNow() (tests; nothing in the product's pass calls them) wait for the writer before they look.
constexpr std::chrono::milliseconds kLookWait{10000};

std::mutex g_hookMu;
std::function<void()> g_diskHook;   // TEST SEAM (Reporter::setDiskHookForTest)
void diskHook() {
    std::function<void()> h;
    { std::lock_guard<std::mutex> lk(g_hookMu); h = g_diskHook; }
    if (h) { h(); }
}
std::function<void()> g_flushHook;  // TEST SEAM (Reporter::setFlushHookForTest): called immediately before every force-to-disk of the queue's files
void flushHook() {
    std::function<void()> h;
    { std::lock_guard<std::mutex> lk(g_hookMu); h = g_flushHook; }
    if (h) { h(); }
}

std::function<void()> g_fileCallHook;   // TEST SEAM (Reporter::setFileCallHookForTest): a slow disk - called immediately before every file-system call on the reports folder
void fileCall() {
    std::function<void()> h;
    { std::lock_guard<std::mutex> lk(g_hookMu); h = g_fileCallHook; }
    if (h) { h(); }
}

// TEST SEAM (Reporter::setFileFaultHookForTest): a delete or a replace that fails, as one does on Windows while another thread has the file open.
std::function<bool(const char*, const std::string&)> g_fileFaultHook;
bool fileFault(const char* op, const fs::path& p) {
    std::function<bool(const char*, const std::string&)> h;
    { std::lock_guard<std::mutex> lk(g_hookMu); h = g_fileFaultHook; }
    return h && h(op, p.string());
}
// Deletes a file; true when it is gone (or never was).
bool removeFile(const fs::path& p, std::error_code& ec) {
    fileCall();
    if (fileFault("remove", p)) { ec = std::make_error_code(std::errc::permission_denied); return false; }
    ec.clear();
    (void)fs::remove(p, ec);
    return !ec;
}

fs::path pathOf(const std::string& utf8) { return fs::path(std::u8string(utf8.begin(), utf8.end())); }
std::string utf8Of(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

std::string dumpJson(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string readAll(const fs::path& p) {
    fileCall();
    std::ifstream in(p, std::ios::binary);
    if (!in) { return std::string(); }
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Appends `data`; with `flush` it is also forced to the disk before this returns. WITHOUT `flush` the bytes are the operating system's when this returns (WriteFile / write has
// completed), which is what an event needs before a call that can hang or take the process down: a killed process loses nothing the system already holds (contract 3.9, C2).
// The force-to-disk (power loss, a crashed system) is then done by the reporter's own disk thread (Disk::queueFlush): the engine's threads never wait for it, because a slow disk,
// a virus scan or a synced profile makes one flush take seconds (field freeze 2026-11-25, 0.99.114: the control thread stalled 5458 ms here, under the reporter's lock).
bool appendDurable(const fs::path& p, const std::string& data, bool flush = true) {
    fileCall();
#if defined(_WIN32)
    HANDLE h = ::CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return false; }
    DWORD wrote = 0;
    const BOOL ok = ::WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &wrote, nullptr);
    BOOL synced = TRUE;
    if (flush) {
        flushHook();
        synced = ::FlushFileBuffers(h);
    }
    ::CloseHandle(h);
    return ok && synced && wrote == data.size();
#else
    const int fd = ::open(p.c_str(), O_WRONLY | O_APPEND | O_CREAT, 0600);
    if (fd < 0) { return false; }
    const ssize_t n = ::write(fd, data.data(), data.size());
    int synced = 0;
    if (flush) {
        flushHook();
        synced = ::fsync(fd);
    }
    ::close(fd);
    return n == static_cast<ssize_t>(data.size()) && synced == 0;
#endif
}

// Forces what an earlier appendDurable(.., flush=false) wrote to the disk. Opens the file again (a flush through any handle covers the file's cached data); a file that is gone
// by now (sent and deleted, replaced) needs nothing.
void flushFile(const fs::path& p) {
#if defined(_WIN32)
    HANDLE h = ::CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    flushHook();
    (void)::FlushFileBuffers(h);
    ::CloseHandle(h);
#else
    const int fd = ::open(p.c_str(), O_WRONLY | O_APPEND);
    if (fd < 0) { return; }
    flushHook();
    (void)::fsync(fd);
    ::close(fd);
#endif
}

// Replaces the file whole: a temporary file, forced to disk, then renamed over it.
// THE TEMPORARY NAME IS UNIQUE TO THIS CALL (review of fix/freezes, must-fix 3): it used to be `<name>.tmp`, so two writers of one file (the caller's state save and the batch thread's
// position, or a retry) removed and renamed each other's temporary file. The replace is retried a few times, because on Windows it fails while another thread has the target open (the
// caller reading a position file the batch thread is replacing); only then the old delete-and-rename. False when the file could not be replaced: the caller must look at it.
std::atomic<unsigned long long> g_tmpSeq{0};
// `attempts`: the caller's own thread (the state save, a failure file) holds the reporter's lock across this and keeps to a few milliseconds; the batch thread's position write may wait longer.
// `deleteFallback` (final review of fix/freezes, R4): false for a REWRITE of a file that already holds a report (a queued failure's withheld-text form). If the atomic
// replace fails the original is left in place and the rewrite is retried later: the delete-then-rename below could lose the report when the rename then failed too.
// `flushNow` false (a failure file written on the engine's thread): the temporary file is not forced to the disk before the replace; the caller queues the final file for the disk thread.
bool writeAtomic(const fs::path& p, const std::string& data, int attempts = 12, bool deleteFallback = true, bool flushNow = true) {
    fs::path tmp = p;
    tmp += "." + std::to_string(g_tmpSeq.fetch_add(1, std::memory_order_relaxed)) + "." +
           std::to_string(static_cast<unsigned long long>(std::hash<std::thread::id>{}(std::this_thread::get_id()) % 1000000ull)) + ".tmp";
    std::error_code ec;
    (void)fs::remove(tmp, ec);
    if (!appendDurable(tmp, data, flushNow)) { (void)fs::remove(tmp, ec); return false; }
    for (int attempt = 0; attempt < attempts; ++attempt) {
        fileCall();
        if (fileFault("rename", p)) {
            ec = std::make_error_code(std::errc::permission_denied);
        } else {
            ec.clear();
            fs::rename(tmp, p, ec);
        }
        if (!ec) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(3 + (attempt % 7)));
    }
    std::error_code ec2;
    if (deleteFallback && !fileFault("remove", p) && fs::remove(p, ec2) && !fileFault("rename", p)) {
        fs::rename(tmp, p, ec2);
        if (!ec2) { return true; }
    }
    (void)fs::remove(tmp, ec);
    return false;
}

// THE REPORTER'S DISK THREAD: the one place a force-to-disk happens for what the engine's threads wrote. They write (to the operating system: a killed process loses nothing) and
// queue the file's name here; this thread opens it again and forces it to the disk. One thread, started on first use; the queued names are de-duplicated (a file queued twice
// before the thread reaches it is forced once). A queue still waiting when the reporter is shut down is dropped: the bytes are the system's already.
struct Disk : std::enable_shared_from_this<Disk> {
    std::mutex m;
    std::condition_variable cv;
    std::vector<fs::path> toFlush;
    bool busy = false;                 // a flush is out of the queue and running
    bool stop = false;
    std::mutex lifeMu;                 // the thread's start and join
    std::thread th;

    void run() {
        std::unique_lock<std::mutex> lk(m);
        for (;;) {
            cv.wait(lk, [this] { return stop || !toFlush.empty(); });
            if (stop) { return; }
            fs::path f = std::move(toFlush.front());
            toFlush.erase(toFlush.begin());
            busy = true;
            lk.unlock();
            flushFile(f);
            lk.lock();
            busy = false;
            cv.notify_all();
        }
    }
    // Takes only this struct's own short locks and never waits for the disk: safe under the reporter's lock, on any thread.
    void queueFlush(const fs::path& p) {
        {
            std::lock_guard<std::mutex> lk(m);
            if (std::find(toFlush.begin(), toFlush.end(), p) == toFlush.end()) { toFlush.push_back(p); }
        }
        cv.notify_one();
        std::unique_lock<std::mutex> lf(lifeMu, std::try_to_lock);
        if (lf.owns_lock() && !th.joinable()) { th = std::thread([self = shared_from_this()] { self->run(); }); }   // (a shutdown in progress: the name waits for the next call)
    }
    // BOUNDED: a thread still inside a force-to-disk after `bound` is left to finish by itself (it owns this struct) and true is returned: the owner takes a new Disk.
    bool stopThread(std::chrono::milliseconds bound) {
        std::lock_guard<std::mutex> lf(lifeMu);
        bool abandoned = false;
        {
            std::unique_lock<std::mutex> lk(m);
            stop = true;
            toFlush.clear();
            cv.notify_all();
            abandoned = !cv.wait_for(lk, bound, [this] { return !busy; });
        }
        if (th.joinable()) { if (abandoned) { th.detach(); } else { th.join(); } }
        if (!abandoned) {
            std::lock_guard<std::mutex> lk(m);
            stop = false;
        }
        return abandoned;
    }
    // Test seam: true when nothing is queued and nothing is running, within `ms`.
    bool waitIdle(int ms) {
        std::unique_lock<std::mutex> lk(m);
        return cv.wait_for(lk, std::chrono::milliseconds(ms), [this] { return toFlush.empty() && !busy; });
    }
};

// ONE PIECE OF FILE WORK for the reporter's writer thread, made by whoever admitted it and done in the order admitted.
struct WriteOp {
    enum class Kind { JournalRow, FailRow, State, Purge, RetryDeferred, Sweep };
    Kind kind = Kind::State;
    std::string text;                 // JournalRow: the message's line, without the newline; FailRow: the failure file's whole text
    std::string sessionId;            // JournalRow: the session it was admitted in (the segment's name) ...
    std::int64_t sessionStart = 0;    // ... and that session's start (the segment's header)
    std::int64_t atEpoch = 0;         // FailRow: the event's time (the file's name)
    bool urgent = false;              // a row to send at once: the sender is told when it IS on disk
    bool deleteIfFailed = false;      // State: the file must not keep what it held, so a rewrite that fails deletes it
    std::uint64_t seq = 0;
    bool row() const { return kind == Kind::JournalRow || kind == Kind::FailRow; }
};

// The writer thread's mailbox. Its mutex is held for list work only, never across a file call, so nobody waits for a disk to get at it. One per writer thread: a thread abandoned inside a
// file call keeps its own, and the next writer gets a new one.
struct WriterBox {
    std::mutex m;
    std::condition_variable cv;
    std::deque<WriteOp> q;
    std::size_t rows = 0, rowBytes = 0;     // admitted and not yet written (the one being written included): what the memory bound counts
    std::uint64_t pushed = 0, done = 0;     // the newest operation's number, and the newest finished
    bool busy = false, stop = false, exited = false;
    bool behind = false;                    // a caller's brief wait ran out: nobody waits again until the queue has been emptied
};

std::string dayOf(std::int64_t epoch) {
    std::time_t t = static_cast<std::time_t>(epoch);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return buf;
}

std::int64_t systemNow() {
    return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

bool textRefusalCode(const std::string& code) {
    return code == "path-in-text" || code == "address-in-text" || code == "serial-in-text" || code == "frequency-in-text";
}

// A queued first-session record with the trigger `at-quit` that a session other than this one made.
bool atQuitOfAnotherSession(const json& env, const std::string& currentSession) {
    const auto body = env.find("body");
    if (body == env.end() || !body->is_object()) { return false; }
    const auto trigger = body->find("trigger");
    if (trigger == body->end() || !trigger->is_string() || trigger->get<std::string>() != "at-quit") { return false; }
    const auto made = env.find("sessionId");
    return made == env.end() || !made->is_string() || made->get<std::string>() != currentSession;
}

// The contract's section 4, verbatim: a key matching it refuses the whole message, whatever its value.
bool forbiddenKey(const std::string& keyIn) {
    static const std::regex kForbidden(
        "freq|hertz|hz$|centre|center|tuned|bookmark|position|latitude|longitude|gps|ipaddr|hostname|username|filename|folder|decoded|callsign|password|secret|^(lat|lon|lng|ip|user|path|file|token)$");
    std::string k = keyIn;
    for (char& c : k) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); } }
    return std::regex_search(k, kForbidden);
}

bool hasForbiddenKey(const json& j) {
    if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (forbiddenKey(it.key()) || hasForbiddenKey(it.value())) { return true; }
        }
    } else if (j.is_array()) {
        for (const json& x : j) { if (hasForbiddenKey(x)) { return true; } }
    }
    return false;
}

// The fields of a journal body the text rules apply to (the Worker's `text` and `model` types, plus firmware and library).
const std::set<std::string>& textFieldNames() {
    static const std::set<std::string> s = {"model", "reason", "antenna", "usbHost", "cpu", "gpu", "usbHosts", "sdr", "firmware", "library"};
    return s;
}

// Defence in depth over EVERY string in a body: a path or a hertz number is never acceptable anywhere (an address is checked only on the text
// fields, where a four-part version cannot be mistaken for one).
bool stringHoldsForbiddenText(const std::string& s) { return pathInText(s) || frequencyInText(s); }

bool anyStringForbidden(const json& j) {
    if (j.is_string()) { return stringHoldsForbiddenText(j.get<std::string>()); }
    if (j.is_object()) { for (auto it = j.begin(); it != j.end(); ++it) { if (anyStringForbidden(it.value())) { return true; } } }
    if (j.is_array()) { for (const json& x : j) { if (anyStringForbidden(x)) { return true; } } }
    return false;
}

// A close that is not the user's doing (contract 3.7): these carry `sleptSec` and are followed by `radio_back` when the radio is listed again.
bool uncleanCause(const std::string& cause) { return cause == "died" || cause == "unplugged" || cause == "fault" || cause == "error" || cause == "other"; }
// A radio_found of one of these says the radio is on the bus (contract 3.2); the other words say it is not, or that nobody looked.
bool onTheBus(const std::string& binding) { return binding == "usable" || binding == "wrong-driver" || binding == "vendor-missing"; }
constexpr std::int64_t kBackWithinMs = 120000;   // contract 3.14

bool inList(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

const std::vector<std::string>& kindsOfJournal() {
    static const std::vector<std::string> k = {"radio_found", "radio_open", "radio_settings", "radio_stream", "radio_recovery", "radio_close", "radio_back", "session_end", "session_fault", "session_env"};
    return k;
}

std::string fieldKey(const std::string& radioKey, const std::string& kind, const std::string& word) { return radioKey + "|" + kind + "|" + word; }

// A message the sender will post, with what is needed to take it off the queue afterwards.
struct Item {
    bool isFail = false;
    fs::path file;            // the failure file, or the journal segment
    std::size_t line = 0;     // the journal line's index (0-based, after the header)
    std::string kind;
    std::string text;         // the JSON to post
    std::string radioKey;
    bool degraded = false;
    std::int64_t eventEpoch = 0;
    json env;                 // the message as stored (without `age`)
};

}  // namespace

const char* triggerWord(Trigger t) {
    switch (t) {
        case Trigger::StartupRestore: return "startup-restore";
        case Trigger::UserPick: return "user-pick";
        case Trigger::SavedRetry: return "saved-retry";
        case Trigger::PatchRadio: return "patch-radio";
        case Trigger::AutoReopen: return "auto-reopen";
        case Trigger::Other: break;
    }
    return "other";
}

Event& Event::text(const std::string& name, const std::string& raw, std::size_t maxChars) {
    std::string serial = radio.serial;
    // a `reason` is a sentence built for the screen, in the window's language: it leaves in English (radio_fail does the same). Done BEFORE the scrub and
    // the cut, which would leave part of a translation that no longer matches.
    fields.emplace_back(name, FieldValue(scrubText(name == "reason" ? cascade::i18n::englishOf(raw) : raw, serial, maxChars)));
    return *this;
}

Transport makeRealTransport(const std::shared_ptr<UploadCancel>& cancel, const std::string& profileDir) {
    return [cancel, profileDir](const std::string& url, const std::string& body) {
        PostResult out;
        // THE ONE GATE (report_send_guard.hpp): a test, a drive or a CI run never sends a report off this computer. Refused here means nothing was
        // attempted, so the sender keeps the message and backs off, exactly as for a machine with no network.
        if (!outsideSendRefusal(url, profileDir).empty()) { return out; }
        const RawPostResult r = postBounded(url, body, cancel, /*captureBody=*/true);
        out.attempted = r.attempted;
        out.status = r.status;
        out.retryAfterSec = r.retryAfterSeconds;
        out.body = r.body;
        return out;
    };
}

// ===========================================================================
// The reporter
// ===========================================================================

struct Reporter::Impl {
    Options o;
    bool on = false;
    fs::path dir;
    std::shared_ptr<UploadCancel> cancel = std::make_shared<UploadCancel>();

    // THE STEADY CLOCK has a lock of its own: driver threads ask for it, and nothing that asks may wait behind the disk work `mu` covers.
    mutable std::mutex clockMu;
    std::function<std::int64_t()> steadyClock;   // Options::steadyMs; empty: std::chrono::steady_clock
    std::int64_t steadyNow() const {
        std::function<std::int64_t()> clock;
        {
            std::lock_guard<std::mutex> lk(clockMu);
            clock = steadyClock;
        }
        if (clock) { return clock(); }
        return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }
    // WHEN THE PC LAST SLEPT AND WOKE (contract 3.7). A lock of its own too: a suspend notice arrives on the OS's callback, which Windows waits for before it sleeps. `sleepArmed` is the
    // Usage gate: nothing is recorded while it is off, and the record is cleared whenever the gate is set (rule R: nothing noted while the switch was OFF is ever sent).
    mutable std::mutex sleepMu;
    cascade::core::sys::SleepRecord sleep;
    bool sleepArmed = false;
    void setSleepArmed(bool armed) {
        std::lock_guard<std::mutex> lk(sleepMu);
        sleep.clear();
        sleepArmed = armed;
    }
    // THE RADIOS WHOSE RETURN IS BEING WATCHED FOR (contract 3.14), by radio key: an unclean close that was queued, until the key is listed again or 120 s have passed. Under `mu`.
    struct BackWatch {
        RadioIdentity radio;
        std::string cause;
        std::int64_t closedMs = 0;
    };
    std::map<std::string, BackWatch> backWatch;
    // ALL STATE. NEVER HELD ACROSS A FILE CALL (lane E27; 0.99.117 froze for 28 s in appendJournal on the engine's control thread, under this lock): the file work of a call is queued for the
    // writer thread, and the writer takes this lock only to read or count. The one exception is configure(), the start of a run, which reads state.json. Tagged: a freeze report names who
    // holds it (core/stall_context.hpp).
    mutable stall::TaggedMutex mu{"radio-reporter"};
    std::mutex batchMu;          // one batch at a time
    // DELETES THAT COULD NOT BE DONE and positions that could not be saved (review of fix/freezes, must-fix 3). A file whose delete failed (another thread had it open) is never listed
    // for sending while it waits here, and the delete is tried again at the start of every batch; a position that could not be written is kept in memory and read before the file.
    std::mutex retryMu;
    std::set<fs::path> deferredDeletes;
    std::map<fs::path, std::size_t> unsavedPos;
    // Raised when Usage reporting goes OFF: a batch that began before it sends no journal line that was read before it.
    std::atomic<unsigned long long> optOutGen{0};
    // The disk thread: forces to the disk what the writer wrote (never waited for by anyone).
    std::shared_ptr<Disk> disk = std::make_shared<Disk>();
    mutable std::mutex diskPtrMu;   // `disk` is replaced when a flush thread is abandoned
    std::shared_ptr<Disk> diskNow() const { std::lock_guard<std::mutex> lk(diskPtrMu); return disk; }
    void queueFlush(const fs::path& p) { diskNow()->queueFlush(p); }

    // ------------------------------------------------------------------ THE WRITER THREAD (lane E27)
    std::weak_ptr<Impl> selfRef;             // for the writer thread, which owns the reporter while it runs
    mutable std::mutex writerLifeMu;         // `box` and `writerThread`
    std::shared_ptr<WriterBox> box = std::make_shared<WriterBox>();
    std::thread writerThread;
    bool backlogSaid = false;                // under `mu`: the line about dropped rows is written once per backlog
    // the writer thread's own: the segment being appended to (configure() sets them while no writer runs)
    int segNo = 0;
    std::size_t segBytes = 0;
    bool segReady = false;
    std::string segSession;
    std::string activeSegment;
    std::size_t appendsSinceSweep = 0;

    std::shared_ptr<WriterBox> boxNow() const { std::lock_guard<std::mutex> lk(writerLifeMu); return box; }
    // Queues one piece of file work. Takes only the mailbox's short locks: safe under `mu`, on any thread, with any disk.
    void push(WriteOp op) {
        std::lock_guard<std::mutex> life(writerLifeMu);
        {
            std::lock_guard<std::mutex> lk(box->m);
            // ONE STATE WRITE WAITS AT A TIME, at the back: it writes the state as it is when its turn comes, after every row queued before it
            if (op.kind == WriteOp::Kind::State) {
                for (auto it = box->q.begin(); it != box->q.end(); ++it) {
                    if (it->kind == WriteOp::Kind::State) { op.deleteIfFailed = op.deleteIfFailed || it->deleteIfFailed; box->q.erase(it); break; }
                }
            }
            op.seq = ++box->pushed;
            if (op.row()) { ++box->rows; box->rowBytes += op.text.size(); }
            box->q.push_back(std::move(op));
        }
        box->cv.notify_all();
        if (!writerThread.joinable()) {
            if (std::shared_ptr<Impl> self = selfRef.lock()) {
                writerThread = std::thread([self, w = box] { self->writerRun(w); });
            }
        }
    }
    void pushKind(WriteOp::Kind k) { WriteOp op; op.kind = k; push(std::move(op)); }
    // The OFF edge: what is queued and not yet written belongs to the period that has just ended and is never written.
    void discardQueued() {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::lock_guard<std::mutex> lk(w->m);
        for (const WriteOp& op : w->q) { if (op.row()) { --w->rows; w->rowBytes -= op.text.size(); } }
        w->q.clear();
    }
    // True when the memory kept for rows not yet written is full.
    bool backlogFull() const {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::lock_guard<std::mutex> lk(w->m);
        return w->rows >= o.maxPendingRows || w->rowBytes >= o.maxPendingBytes;
    }
    std::uint64_t pushedNow() const {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::lock_guard<std::mutex> lk(w->m);
        return w->pushed;
    }
    // THE BRIEF WAIT (contract 3.9, C2: an event reaches the operating system before a call that can hang or take the process down). Called WITHOUT `mu`, after something was queued. While the
    // disk keeps up the writer is done in well under a millisecond, so the caller returns with its row written, as it always did. A disk that does not keep up costs one wait of settleMs and
    // then none until the writer has emptied its queue.
    void settle(std::uint64_t target) {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::unique_lock<std::mutex> lk(w->m);
        if (w->behind || o.settleMs <= 0) { return; }
        if (!w->cv.wait_for(lk, std::chrono::milliseconds(o.settleMs), [&] { return w->done >= target || (w->q.empty() && !w->busy); })) { w->behind = true; }
    }
    // True when the writer has nothing queued and nothing running, within `bound`. Never call it holding `mu`.
    bool writerIdle(std::chrono::milliseconds bound) const {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::unique_lock<std::mutex> lk(w->m);
        return w->cv.wait_for(lk, bound, [&] { return w->q.empty() && !w->busy; });
    }
    std::size_t rowsUnwritten() const {
        const std::shared_ptr<WriterBox> w = boxNow();
        std::lock_guard<std::mutex> lk(w->m);
        return w->rows;
    }
    void writerRun(const std::shared_ptr<WriterBox>& w) {
        std::unique_lock<std::mutex> lk(w->m);
        for (;;) {
            w->cv.wait(lk, [&] { return w->stop || !w->q.empty(); });
            if (w->stop) { break; }
            WriteOp op = std::move(w->q.front());
            w->q.pop_front();
            w->busy = true;
            lk.unlock();
            try {
                // THE HEARTBEAT (core/thread_beats.hpp): one piece of disk work is the registration's life, as a DiskJob's is; a disk that never answers is reported by the watchdog's poll.
                cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);
                beat.beat("disk");
                execute(op);
            } catch (...) {
                std::lock_guard<stall::TaggedMutex> g(mu);
                ++st.guardRefused;
            }
            lk.lock();
            w->busy = false;
            w->done = op.seq;
            if (op.row() && w->rows > 0) { --w->rows; w->rowBytes -= std::min(w->rowBytes, op.text.size()); }
            if (w->q.empty()) { w->behind = false; }
            w->cv.notify_all();
        }
        w->exited = true;
        w->cv.notify_all();
    }
    void execute(const WriteOp& op) {
        switch (op.kind) {
            case WriteOp::Kind::JournalRow:
            case WriteOp::Kind::FailRow: writeRow(op); break;
            case WriteOp::Kind::State: writeState(op.deleteIfFailed); break;
            case WriteOp::Kind::Purge: purgeFiles(); break;
            case WriteOp::Kind::RetryDeferred: retryDeferred(); break;
            case WriteOp::Kind::Sweep: sweepBounds(); break;
        }
    }
    // The end of a run: a bounded time for what is queued, then the thread is stopped; one still inside a file call is left to finish by itself. What was not written is counted.
    void stopWriter() {
        (void)writerIdle(kWriterStopWait);
        std::size_t unwritten = 0;
        {
            std::lock_guard<std::mutex> life(writerLifeMu);
            const std::shared_ptr<WriterBox> w = box;
            bool exited = true;
            {
                std::unique_lock<std::mutex> lk(w->m);
                w->stop = true;
                unwritten = w->rows;
                w->q.clear();
                w->cv.notify_all();
                if (writerThread.joinable()) { exited = w->cv.wait_for(lk, kWriterStopWait, [&] { return w->exited; }); }
            }
            if (writerThread.joinable()) { if (exited) { writerThread.join(); } else { writerThread.detach(); } }
            box = std::make_shared<WriterBox>();
        }
        if (unwritten > 0) {
            std::lock_guard<stall::TaggedMutex> g(mu);
            st.quitUnwritten = std::max<std::uint64_t>(st.quitUnwritten, unwritten);
        }
    }
    std::int64_t nowLocked() const { std::lock_guard<stall::TaggedMutex> g(mu); return now(); }

    bool isDeferred(const fs::path& p) {
        std::lock_guard<std::mutex> lk(retryMu);
        return deferredDeletes.count(p) != 0;
    }
    // Deletes `p`, or - when it cannot be deleted now - holds it back from every listing until it can be. True when it is gone.
    bool removeOrDefer(const fs::path& p) {
        std::error_code ec;
        if (removeFile(p, ec)) { return true; }
        std::lock_guard<std::mutex> lk(retryMu);
        deferredDeletes.insert(p);
        return false;
    }
    void retryDeferred() {
        std::vector<fs::path> todo;
        {
            std::lock_guard<std::mutex> lk(retryMu);
            todo.assign(deferredDeletes.begin(), deferredDeletes.end());
        }
        for (const fs::path& p : todo) {
            std::error_code ec;
            if (removeFile(p, ec)) {
                std::lock_guard<std::mutex> lk(retryMu);
                deferredDeletes.erase(p);
            }
        }
    }
    // (There is no anonymous form of a failure report from 0.99.115: a failure whose file carries no install id, or another one, is consumed unsent by runBatch.)

    // USAGE REPORTING IS OFF (the id is empty): EVERYTHING queued goes - the journal, the first-session lines AND every queued radio failure report, whether it carries the install id or is
    // the anonymous form an earlier version (0.99.109 to 0.99.114) queued with Usage reporting off. The owner's decision of 2026-11-24 ("off sends nothing") reversed the rule of 2026-11-15
    // that every failed radio open reaches him whatever the switch says. A file that cannot be deleted now is held back from every listing, and is deleted again at the next start while Usage
    // reporting is still off: the re-scan rule, so no marker file is kept; the send-time rule in runBatch posts none of it meanwhile.
    // IT FORGETS EVERYTHING ABOUT RADIO FAILURES, not only the files (review 73 of lane 62, should-fix 1): a failure the daily bound HELD (it sits in `held` and in state.json with its serial,
    // reason and log lines), the counters that would later appear in a report (`dropped`, the per-radio attempt numbers, the day's bound counts) and an armed urgent send. After OFF then ON
    // the first thing a report can describe is a failure that happened after the ON. The caller writes state.json afterwards (setIdentity does; configure writes it once it has loaded it).
    // Called with `mu` held, from setIdentity (the opt-out) and from configure (a start with Usage reporting already off). What is in memory goes at once; the files are deleted by the writer
    // (purgeFiles), after whatever it is writing now and before anything queued later. Nothing of the old period can be posted in between: a send is judged against the CURRENT id (runBatch).
    void purgeForOptOut() {
        pushKind(WriteOp::Kind::Purge);
        envSent = false;
        firstSessionSent = 0;
        firstSessionLastAt = -1;
        firstSessionAtQuit = false;
        lastStreamAt.clear();
        openKeys.clear();
        backWatch.clear();
        forgetFailureMemory();
    }
    void purgeFiles() {   // (the writer thread; no lock)
        for (const Seg& g : listSegments()) { removeOrDefer(g.path); removeOrDefer(posPathOf(g.path)); }
        segReady = false;
        for (const fs::path& f : listFailFiles()) { removeOrDefer(f); }
    }
    void forgetFailureMemory() {
        held.clear();
        dropped.clear();
        failAttempt.clear();
        openAttempt.clear();
        recoveryAttempt.clear();
        streamToday.clear();
        firstSeen.clear();
        onceSaid.clear();
        failAdmitted = 0;
        journalAdmitted = 0;
        urgent = false;
    }

    void retryUnsaved() {
        std::map<fs::path, std::size_t> todo;
        {
            std::lock_guard<std::mutex> lk(retryMu);
            todo = unsavedPos;
        }
        for (const auto& kv : todo) {
            if (writeAtomic(posPathOf(kv.first), std::to_string(kv.second), 40)) {
                std::lock_guard<std::mutex> lk(retryMu);
                const auto it = unsavedPos.find(kv.first);
                if (it != unsavedPos.end() && it->second <= kv.second) { unsavedPos.erase(it); }
            }
        }
    }
    Identity id;
    std::string sessionId;
    std::int64_t sessionStart = 0;
    std::uint64_t seq = 0;
    Stats st;

    // the day's bound state (persisted)
    std::string day;
    std::string stateId;                             // the install id state.json was written for ("" for a file of version 1)
    int failAdmitted = 0;
    int journalAdmitted = 0;
    std::set<std::string> firstSeen;                 // "key|class" and "key|kind|word"
    std::set<std::string> onceSaid;                  // "key|once|version": the notes said once (Event::once); not cleared by the day's roll-over
    std::map<std::string, long long> dropped;        // per radio key, not yet said on a sent event
    std::map<std::string, long long> streamToday;    // per radio key
    long long refusedTotal = 0;

    struct Pending {
        std::string kind, key;
        json body;
        std::int64_t t = 0;
        std::int64_t atEpoch = 0;
        std::string cls;      // reasonClass for failures
        bool isFail = false;
        bool urgent = false;  // send as soon as it is on disk (not persisted: a held message goes with the next batch)
    };
    std::map<std::string, Pending> held;

    // per process
    std::map<std::string, long long> failAttempt, openAttempt, recoveryAttempt;
    std::map<std::string, std::int64_t> lastStreamAt;
    std::vector<std::string> openKeys;
    bool envSent = false;
    int firstSessionSent = 0;
    std::int64_t firstSessionLastAt = -1;
    bool firstSessionAtQuit = false;

    // sender
    std::thread worker;
    std::atomic<bool> running{false};
    // "Something may be queued", IN MEMORY, so that poll() on the engine's pass needs no directory listing. True at start (the folder may hold what an earlier
    // session left), set by admit(), cleared by the batch thread under `mu` when its own listing finds nothing.
    std::atomic<bool> maybeQueued{true};
    std::int64_t nextBatchAt = 0;
    std::int64_t backoffUntil = 0;
    int failStreak = 0;
    bool urgent = false;
    bool configuredOnce = false;
    struct PreFail { FailureInput in; std::vector<std::string> ring; std::int64_t at; std::uint64_t order = 0; };
    struct PreEvent { Event ev; std::int64_t at; std::uint64_t order = 0; };
    std::uint64_t preOrder = 0;   // arrival order across both lists: they are filed in it, so a failure never gets a lower seq than the open start before it
    std::vector<PreFail> preFails;
    std::vector<PreEvent> preEvents;

    std::int64_t now() const { return o.nowEpoch ? o.nowEpoch() : systemNow(); }

    // ------------------------------------------------------------------ state file
    fs::path statePath() const { return dir / "state.json"; }

    // The state is written FOR an install id (version 2, "id"): a state file of another id, or of an older version that wrote none (0.99.114), is not trusted at the next start - what it holds
    // cannot be shown to belong to a period in which Usage reporting was on (0.99.115, brief 79, review minor 8).
    json stateJson() const {
        json j;
        j["v"] = 2;
        j["id"] = id.installId;
        j["day"] = day;
        j["failAdmitted"] = failAdmitted;
        j["journalAdmitted"] = journalAdmitted;
        j["firstSeen"] = json(firstSeen);
        j["once"] = json(onceSaid);
        j["dropped"] = json(dropped);
        j["streamToday"] = json(streamToday);
        j["refused"] = refusedTotal;
        json h = json::object();
        for (const auto& kv : held) {
            json e;
            e["kind"] = kv.second.kind;
            e["key"] = kv.second.key;
            e["body"] = kv.second.body;
            e["t"] = kv.second.t;
            e["at"] = kv.second.atEpoch;
            e["cls"] = kv.second.cls;
            e["fail"] = kv.second.isFail;
            h[kv.first] = std::move(e);
        }
        j["held"] = std::move(h);
        return j;
    }
    // The state is written by the writer thread, as it is when the write's turn comes (a failure the daily bound is holding is there at the next start). Replaced atomically; the force-to-disk
    // is the disk thread's.
    void saveState() { pushKind(WriteOp::Kind::State); }
    // Used where the file must NOT keep what it held (a switch-off, a clearing at an edge): a rewrite that failed is deleted instead (held back from every listing and retried at each batch if the
    // delete fails too), so a failed write can never leave a held failure behind (review minor 5).
    void saveStateOrDelete() {
        WriteOp op;
        op.kind = WriteOp::Kind::State;
        op.deleteIfFailed = true;
        push(std::move(op));
    }
    void writeState(bool deleteIfFailed) {   // (the writer thread)
        std::string text;
        {
            std::lock_guard<stall::TaggedMutex> g(mu);
            text = dumpJson(stateJson());
        }
        if (writeAtomic(statePath(), text, 12, true, /*flushNow=*/false)) { queueFlush(statePath()); return; }
        {
            std::lock_guard<stall::TaggedMutex> g(mu);
            ++st.guardRefused;
        }
        if (deleteIfFailed) { removeOrDefer(statePath()); }
    }

    // R10 (security review 2): a field of the saved state with the wrong type (a hand edit, a file from another version) used to throw out of start-up from json::value(). The file is
    // now a damaged file: a plain sentence in the log, and the state a fresh run has (nothing a person set lives here: counters, today's date and what was held back to send).
    void loadState() {
        try {
            loadStateChecked();
        } catch (const json::exception&) {
            day.clear();
            failAdmitted = 0;
            journalAdmitted = 0;
            refusedTotal = 0;
            firstSeen.clear();
            onceSaid.clear();
            dropped.clear();
            streamToday.clear();
            held.clear();
            diagLogf("radio reports: the saved state file could not be read (a field has the wrong type), so it starts fresh");
        }
    }

    void loadStateChecked() {
        const std::string text = readAll(statePath());
        if (text.empty()) { return; }
        const json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (!j.is_object()) { return; }
        day = j.value("day", std::string());
        failAdmitted = j.value("failAdmitted", 0);
        journalAdmitted = j.value("journalAdmitted", 0);
        refusedTotal = j.value("refused", 0LL);
        stateId = j.value("id", std::string());
        if (j.contains("firstSeen") && j["firstSeen"].is_array()) {
            for (const json& x : j["firstSeen"]) { if (x.is_string()) { firstSeen.insert(x.get<std::string>()); } }
        }
        if (j.contains("once") && j["once"].is_array()) {
            for (const json& x : j["once"]) { if (x.is_string()) { onceSaid.insert(x.get<std::string>()); } }
        }
        if (j.contains("dropped") && j["dropped"].is_object()) {
            for (auto it = j["dropped"].begin(); it != j["dropped"].end(); ++it) { if (it.value().is_number()) { dropped[it.key()] = it.value().get<long long>(); } }
        }
        if (j.contains("streamToday") && j["streamToday"].is_object()) {
            for (auto it = j["streamToday"].begin(); it != j["streamToday"].end(); ++it) { if (it.value().is_number()) { streamToday[it.key()] = it.value().get<long long>(); } }
        }
        if (j.contains("held") && j["held"].is_object()) {
            for (auto it = j["held"].begin(); it != j["held"].end(); ++it) {
                const json& e = it.value();
                if (!e.is_object() || !e.contains("body")) { continue; }
                Pending p;
                p.kind = e.value("kind", std::string());
                p.key = e.value("key", std::string());
                p.body = e["body"];
                p.t = e.value("t", 0LL);
                p.atEpoch = e.value("at", 0LL);
                p.cls = e.value("cls", std::string());
                p.isFail = e.value("fail", false);
                held[it.key()] = std::move(p);
            }
        }
    }

    // ------------------------------------------------------------------ envelope
    json envelopeFor(const Pending& p) {
        json e;
        e["schema"] = kSchema;
        e["kind"] = p.kind;
        e["installId"] = id.installId;
        e["sessionId"] = sessionId;
        e["seq"] = seq++;
        e["t"] = std::clamp<std::int64_t>(p.t, 0, kMaxT);
        e["radioKey"] = p.key;
        if (id.synthetic) { e["synthetic"] = 1; }   // contract 1.3: the Worker and the site drop it
        e["body"] = p.body;
        return e;
    }

    // ------------------------------------------------------------------ folder bounds
    struct Seg {
        fs::path path;
        std::int64_t ss = 0;
        std::string sid;
        int n = 0;
        std::size_t lines = 0;
        std::size_t pos = 0;
    };

    static fs::path posPathOf(const fs::path& seg) { fs::path p = seg; p.replace_extension(".pos"); return p; }

    std::vector<Seg> listSegments() {
        diskHook();
        fileCall();
        std::vector<Seg> out;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = utf8Of(it->path().filename());
            if (name.rfind("journal-", 0) != 0 || it->path().extension() != ".jsonl") { continue; }
            if (isDeferred(it->path())) { continue; }   // a delete is waiting for it to be closed: it is not a queue any more
            Seg s;
            s.path = it->path();
            const std::string text = readAll(s.path);
            const std::size_t nl = text.find('\n');
            const json hdr = json::parse(text.substr(0, nl), nullptr, false);
            if (hdr.is_object()) {
                const auto ssIt = hdr.find("ss");   // (R10: a header whose "ss" is not a number is a header with none)
                if (ssIt != hdr.end() && ssIt->is_number_integer()) { s.ss = ssIt->get<long long>(); }
            }
            // journal-<sid>.<n>.jsonl
            const std::string stem = name.substr(0, name.size() - 6);
            const std::size_t dot = stem.rfind('.');
            if (dot != std::string::npos) {
                s.n = std::atoi(stem.c_str() + dot + 1);
                s.sid = stem.substr(8, dot - 8);
            }
            std::size_t lines = 0;
            for (std::size_t i = nl == std::string::npos ? text.size() : nl + 1; i < text.size(); ++i) { if (text[i] == '\n') { ++lines; } }
            s.lines = lines;
            const std::string pos = readAll(posPathOf(s.path));
            s.pos = pos.empty() ? 0 : static_cast<std::size_t>(std::strtoull(pos.c_str(), nullptr, 10));
            {
                std::lock_guard<std::mutex> lk(retryMu);
                const auto u = unsavedPos.find(s.path);
                if (u != unsavedPos.end() && u->second > s.pos) { s.pos = u->second; }   // a position that could not be written is still taken
            }
            out.push_back(std::move(s));
        }
        std::sort(out.begin(), out.end(), [](const Seg& a, const Seg& b) {
            if (a.ss != b.ss) { return a.ss < b.ss; }
            if (a.sid != b.sid) { return a.sid < b.sid; }
            return a.n < b.n;
        });
        return out;
    }

    std::vector<fs::path> listFailFiles() {
        diskHook();
        fileCall();
        std::vector<fs::path> out;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string name = utf8Of(it->path().filename());
            if (name.rfind("fail-", 0) == 0 && it->path().extension() == ".json" && !isDeferred(it->path())) { out.push_back(it->path()); }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    void countDropped(const std::string& key) {   // (the writer thread, which holds no lock)
        std::lock_guard<stall::TaggedMutex> g(mu);
        ++dropped[key];   // the empty key counts the keyless lines (contract 3.12)
        ++st.overflowDropped;
    }
    void countExpired(std::uint64_t n) {
        std::lock_guard<stall::TaggedMutex> g(mu);
        st.expired += n;
    }

    void dropSegment(const Seg& s) {
        const std::string text = readAll(s.path);
        std::size_t nl = text.find('\n');
        std::size_t idx = 0;
        while (nl != std::string::npos && nl + 1 < text.size()) {
            const std::size_t next = text.find('\n', nl + 1);
            if (next == std::string::npos) { break; }
            if (idx >= s.pos) {
                const json m = json::parse(text.substr(nl + 1, next - nl - 1), nullptr, false);
                countDropped(m.is_object() ? m.value("radioKey", std::string()) : std::string());
            }
            ++idx;
            nl = next;
        }
        removeOrDefer(s.path);
        removeOrDefer(posPathOf(s.path));
    }

    void dropFailFile(const fs::path& f) {
        const json w = json::parse(readAll(f), nullptr, false);
        std::string key;
        if (w.is_object() && w.contains("msg") && w["msg"].is_object()) { key = w["msg"].value("radioKey", std::string()); }
        countDropped(key);
        removeOrDefer(f);
    }

    static std::string segmentName(const std::string& sid, int n) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "journal-%s.%d.jsonl", sid.c_str(), n);
        return buf;
    }

    // The folder's three bounds (contract 3.9): 200 failure files, 4 MiB, 14 days. The OLDEST is dropped and counted.
    void sweepBounds() {   // (the writer thread)
        const std::int64_t t = nowLocked();
        std::vector<fs::path> fails = listFailFiles();
        for (const fs::path& f : fails) {
            const json w = json::parse(readAll(f), nullptr, false);
            const std::int64_t q = w.is_object() ? w.value("q", 0LL) : 0;
            if (q > 0 && t - q > o.maxAgeSec) { countExpired(1); dropFailFile(f); }
        }
        fails = listFailFiles();
        while (fails.size() > o.maxFailFiles) { dropFailFile(fails.front()); fails.erase(fails.begin()); }
        std::vector<Seg> segs = listSegments();
        const std::string active = activeSegment;
        for (const Seg& s : segs) {
            if (utf8Of(s.path.filename()) == active) { continue; }
            if (s.pos >= s.lines) {   // fully taken
                removeOrDefer(s.path);
                removeOrDefer(posPathOf(s.path));
                continue;
            }
            if (s.ss > 0 && t - s.ss > o.maxAgeSec + 1) { countExpired(s.lines - s.pos); dropSegment(s); }
        }
        segs = listSegments();
        auto folderBytes = [this]() {
            std::uintmax_t total = 0;
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                std::error_code e2;
                const auto sz = it->file_size(e2);
                if (!e2) { total += sz; }
            }
            return total;
        };
        while (folderBytes() > o.maxFolderBytes) {
            bool dropped1 = false;
            for (const Seg& s : segs) {
                if (utf8Of(s.path.filename()) == active) { continue; }
                dropSegment(s);
                dropped1 = true;
                break;
            }
            if (!dropped1) {
                std::vector<fs::path> f2 = listFailFiles();
                if (f2.empty()) { break; }
                dropFailFile(f2.front());
            }
            segs = listSegments();
        }
    }

    // ------------------------------------------------------------------ writing (the writer thread)
    bool writeFailFile(const std::string& text, std::int64_t atEpoch) {
        diskHook();   // (the test seam: the durable append of a failure, as slow as a disk can make it)
        // A NAME NOTHING HOLDS YET: two failures of one second must never share a file (the replace would overwrite the first); a taken name is drawn again.
        char name[96];
        std::error_code ec;
        for (int draw = 0; draw < 16; ++draw) {
            std::snprintf(name, sizeof(name), "fail-%012lld-%s.json", static_cast<long long>(atEpoch), randomHex(8).c_str());
            fileCall();
            if (!fs::exists(dir / name, ec)) { break; }
        }
        // The temporary file is not forced to the disk here: the replaced file is written and the disk thread forces it.
        const bool ok = writeAtomic(dir / name, text, 12, true, /*flushNow=*/false);
        if (ok) { queueFlush(dir / name); }
        return ok;
    }

    bool appendJournal(const WriteOp& op) {
        if (!segReady || segSession != op.sessionId) {
            segNo = 0;
            segBytes = 0;
            segReady = true;
            segSession = op.sessionId;
        }
        bool rotated = false;
        if (segBytes >= o.segmentBytes) { ++segNo; segBytes = 0; rotated = true; }
        activeSegment = segmentName(op.sessionId, segNo);
        if (rotated) { sweepBounds(); }
        const fs::path seg = dir / activeSegment;
        std::string data;
        std::error_code ec;
        fileCall();
        if (!fs::exists(seg, ec)) {
            json h;
            h["hdr"] = 1;
            h["ss"] = op.sessionStart;
            data = dumpJson(h) + "\n";
        }
        data += op.text + "\n";
        // In the system's hands when this returns (a killed process loses nothing); the disk thread forces it to the disk (contract 3.9, C2).
        const bool ok = appendDurable(seg, data, /*flush=*/false);
        if (ok) { segBytes += data.size(); queueFlush(seg); }
        return ok;
    }

    void writeRow(const WriteOp& op) {
        const bool isFail = op.kind == WriteOp::Kind::FailRow;
        const bool ok = isFail ? writeFailFile(op.text, op.atEpoch) : appendJournal(op);
        // "SOMETHING MAY BE QUEUED" IS SET AFTER THE FILE IS WRITTEN (review of fix/freezes, finding 4). It was set before: the batch thread clears the bit and then lists the
        // folder, and a listing that ran between this store and the write found nothing and left the bit false with a failure report on disk - the next batch five minutes
        // out, nothing sent until another event came. With the store after the write, every interleaving ends with the bit true or a listing that sees the file: the batch
        // thread's clear is always BEFORE its listing, and this store is always AFTER the file exists.
        if (ok) { maybeQueued.store(true, std::memory_order_release); }
        {
            std::lock_guard<stall::TaggedMutex> g(mu);
            if (!ok) { ++st.guardRefused; }
            else if (isFail) { ++st.failuresQueued; }
            else { ++st.journalQueued; }
            // A MESSAGE TO SEND AT ONCE is asked for here, when it is on disk: a pass that looked between its admission and this write found nothing to send.
            if (ok && op.urgent) { urgent = true; nextBatchAt = 0; }
        }
        if (++appendsSinceSweep >= 64 || isFail) { appendsSinceSweep = 0; sweepBounds(); }
    }

    // Takes a prepared message into the queue (the daily bound has already said yes). Memory only, under `mu`: the writer writes it, in the order taken.
    void admit(Pending p, bool isFail) {
        // NO ANONYMOUS FORM from 0.99.115 (owner's decision of 2026-11-24; review 73 of lane 62): with Usage reporting off nothing is filed, whatever route led here (a held failure released at
        // a day's end, at the quit or at a start included). The journal never had one.
        if (id.installId.empty()) { return; }
        // THE MEMORY BOUND (lane E27): a disk that does not keep up must not grow the queue in memory without end, and must not hold the caller. The NEWEST row is dropped and counted in its
        // radio's `dropped`, which the next message of that radio that is taken carries.
        if (backlogFull()) {
            ++dropped[p.key];
            ++st.backlogDropped;
            if (!backlogSaid) {
                backlogSaid = true;
                diagWarnf("radio reports: the disk is not keeping up, so new report rows are being dropped (they are counted in the next report that is queued)");
            }
            return;
        }
        backlogSaid = false;
        // what the bound kept off the wire is said on THIS event of the same radio
        // (the keyless kinds that may carry `dropped` - contract 3.12 - take the count kept under the empty key: lines lost to the folder's bounds)
        const bool keylessCarries = p.key.empty() && (p.kind == "session_env" || p.kind == "session_end" || p.kind == "session_fault");
        if (!p.key.empty() || keylessCarries) {
            auto it = dropped.find(p.key);
            if (it != dropped.end() && it->second > 0) {
                p.body["dropped"] = std::min<long long>(it->second, 1000000);
                it->second = 0;
            }
        }
        const json env = envelopeFor(p);
        WriteOp op;
        op.kind = isFail ? WriteOp::Kind::FailRow : WriteOp::Kind::JournalRow;
        if (isFail) {
            json w;
            w["q"] = p.atEpoch;
            w["deg"] = 0;
            w["msg"] = env;
            op.text = dumpJson(w);
        } else {
            op.text = dumpJson(env);
        }
        op.sessionId = sessionId;
        op.sessionStart = sessionStart;
        op.atEpoch = p.atEpoch;
        op.urgent = p.urgent || isFail;
        push(std::move(op));
    }

    void releaseHeld() {
        if (held.empty()) { return; }
        std::map<std::string, Pending> h;
        h.swap(held);
        for (auto& kv : h) {
            const bool fail = kv.second.isFail;
            admit(std::move(kv.second), fail);
        }
    }

    void rollover() {
        const std::string today = dayOf(now());
        if (day == today) { return; }
        // the day rolled over: what the bound held is sent now, then the counts start again
        releaseHeld();
        day = today;
        failAdmitted = 0;
        journalAdmitted = 0;
        firstSeen.clear();
        streamToday.clear();
    }

    // The daily bound for one message (contract 2.3 and 3.9). `tripleKey` is "key|class" for failures and "key|kind|word" for events.
    void boundedAdmit(Pending p, const std::string& tripleKey, bool isFail) {
        rollover();
        const int limit = isFail ? o.failuresPerDay : o.journalPerDay;
        int& counter = isFail ? failAdmitted : journalAdmitted;
        const bool first = firstSeen.insert(tripleKey).second;
        if (counter < limit || first) {
            ++counter;
            admit(std::move(p), isFail);
        } else {
            auto it = held.find(tripleKey);
            if (it != held.end()) {
                // an earlier held one is replaced: it is the one not sent, and it is said
                ++dropped[p.key];   // (an empty key is the keyless lines' count, said on the next one of them)
                ++st.boundDropped;
            } else {
                ++st.boundHeld;
            }
            held[tripleKey] = std::move(p);
        }
        saveState();
    }

    // ------------------------------------------------------------------ sending
    bool queueEmpty() {
        if (!listFailFiles().empty()) { return false; }
        for (const Seg& s : listSegments()) { if (s.pos < s.lines) { return false; } }
        return true;
    }

    std::size_t limitFor(const std::string& kind) const {
        if (kind == "radio_fail") { return kMaxFailBytes; }
        if (kind == "first_session") { return kMaxFirstSessionBytes; }
        return kMaxJournalBytes;
    }

    // Shrinks a message that is over its kind's size (contract: 16,384 / 8,192 / 4,096): the log lines first, then the reason.
    std::string fitSize(json env) {
        const std::string kind = env.value("kind", std::string());
        const std::size_t cap = limitFor(kind);
        std::string text = dumpJson(env);
        while (text.size() > cap && env.contains("body") && env["body"].contains("logLines") && !env["body"]["logLines"].empty()) {
            json& ll = env["body"]["logLines"];
            ll.erase(ll.begin(), ll.begin() + static_cast<std::ptrdiff_t>(std::max<std::size_t>(1, ll.size() / 2)));
            text = dumpJson(env);
        }
        if (text.size() > cap && env.contains("body") && env["body"].contains("reason")) {
            env["body"]["reason"] = clipUtf8(env["body"]["reason"].get<std::string>(), 120);
            text = dumpJson(env);
        }
        return text;
    }

    // The same message with its free text taken out (the resend of contract 2.2).
    static json degrade(json env) {
        json& b = env["body"];
        const std::string kind = env.value("kind", std::string());
        if (kind == "radio_fail") {
            const std::string code = "withheld";
            b["reason"] = code;
            b["logLines"] = json::array();
        } else {
            for (const char* f : {"reason", "usbHost", "antenna", "gpu", "usbHosts"}) { b.erase(f); }
            if (b.contains("cpu")) { b["cpu"] = "other"; }
        }
        return env;
    }

    std::vector<Item> collect(std::int64_t t, int maxItems) {
        std::vector<Item> items;
        // failures first (they are urgent and few), oldest first
        for (const fs::path& f : listFailFiles()) {
            if (static_cast<int>(items.size()) >= maxItems) { return items; }
            const json w = json::parse(readAll(f), nullptr, false);
            if (!w.is_object() || !w.contains("msg") || !w["msg"].is_object()) {
                std::error_code ec;
                fs::remove(f, ec);   // an unreadable file is not a report
                continue;
            }
            Item it;
            it.isFail = true;
            it.file = f;
            it.kind = "radio_fail";
            it.env = w["msg"];
            it.degraded = w.value("deg", 0) != 0;
            it.radioKey = it.env.value("radioKey", std::string());
            it.eventEpoch = w.value("q", t);
            items.push_back(std::move(it));
        }
        for (const Seg& s : listSegments()) {
            if (s.pos >= s.lines) { continue; }
            const std::string text = readAll(s.path);
            std::size_t nl = text.find('\n');
            std::size_t idx = 0;
            while (nl != std::string::npos && nl + 1 < text.size()) {
                const std::size_t next = text.find('\n', nl + 1);
                if (next == std::string::npos) { break; }
                if (idx >= s.pos) {
                    if (static_cast<int>(items.size()) >= maxItems) { return items; }
                    Item it;
                    it.file = s.path;
                    it.line = idx;
                    it.env = json::parse(text.substr(nl + 1, next - nl - 1), nullptr, false);
                    if (it.env.is_object()) {
                        it.kind = it.env.value("kind", std::string());
                        it.radioKey = it.env.value("radioKey", std::string());
                        it.eventEpoch = s.ss + it.env.value("t", 0LL);
                    }
                    items.push_back(std::move(it));
                }
                ++idx;
                nl = next;
            }
        }
        return items;
    }

    // Marks one item as taken: a failure file is deleted, a journal line's position is written. FALSE when that could not be done now (review of fix/freezes, must-fix 3): a delete that
    // failed is held back from every listing and retried (removeOrDefer); a position that could not be written is kept in memory, read before the file, and retried at the next batch.
    // Either way the item is not sent a second time by this process; a batch that cannot save its place stops (see runBatch).
    bool advance(const Item& it) {
        if (it.isFail) { return removeOrDefer(it.file); }
        const std::size_t next = it.line + 1;
        if (writeAtomic(posPathOf(it.file), std::to_string(next), 40)) { return true; }
        std::lock_guard<std::mutex> lk(retryMu);
        std::size_t& held = unsavedPos[it.file];
        held = std::max(held, next);
        return false;
    }

    void backoff(std::int64_t t) {
        static const std::int64_t kSteps[] = {60, 300, 3600, 21600};
        const int i = std::min(failStreak, 3);
        ++failStreak;
        backoffUntil = t + kSteps[i];
    }

    int runBatch() {
        std::lock_guard<std::mutex> batchLock(batchMu);
        if (!on) { return 0; }
        if (!o.liveSend) {
            std::lock_guard<stall::TaggedMutex> lk(mu);
            ++st.suppressedByBuild;
            return 0;
        }
        int accepted = 0;
        std::vector<Item> items;
        std::int64_t t = 0;
        {
            std::lock_guard<stall::TaggedMutex> lk(mu);
            t = now();
            if (t < backoffUntil) { return 0; }
        }
        // What an earlier batch could not delete or save is done first (file calls: not under `mu`).
        retryDeferred();
        retryUnsaved();
        const unsigned long long optOutAtStart = optOutGen.load(std::memory_order_acquire);
        // THE FOLDER IS LISTED AND READ WITHOUT `mu` (review of fix/freezes, finding 4): this is the batch thread, and Reporter::event() on the calling thread (the engine's
        // pass, once a minute per open radio) waited for `mu` behind its directory listing and file reads - a pass stopped behind a slow disk. Safe without the lock: the
        // directory and options are fixed once configure() has run (it joins this thread first), a failure file appears whole (written to .tmp and renamed), a journal line
        // is counted only when its newline is there, and advance() below touches only files.
        items = collect(t, o.maxBatch);
        const Transport transport = o.transport ? o.transport : makeRealTransport(cancel, o.dir);
        for (Item& it : items) {
            if (cancel->cancelled()) { break; }
            std::int64_t sendNow = 0;
            bool expired = false;
            {
                std::lock_guard<stall::TaggedMutex> lk(mu);
                sendNow = now();
                if (it.env.is_object() && sendNow - it.eventEpoch > o.maxAgeSec) { ++st.expired; expired = true; }
            }
            if (!it.env.is_object() || expired) { if (!advance(it)) { return accepted; } continue; }   // (a file call: not under `mu`)
            bool resent = false;
            for (;;) {
                // WHAT MAY BE POSTED IS JUDGED AGAINST THE CURRENT INSTALL ID, read under `mu` at this moment (review of fix/freezes part 3, F5 to F7).
                //  - A journal or first-session line is posted only when it carries the CURRENT id: an opt-out (no id) or an id change makes every older line unsendable. It is consumed without being
                //    sent (it can never be sent), unless the opt-out has just deleted its segment, when it is left alone.
                //  - A radio_fail is posted only while Usage reporting is ON (owner's decision of 2026-11-24): with no current id it is consumed without being sent (its file is deleted, or held
                //    back and deleted later), and that holds again after a degraded resend or any other pass round this loop. When the id it carries is not the current one (an id change
                //    with Usage reporting still on) it is consumed unsent too: there is no anonymous form from 0.99.115, and an item this batch read before the change is not posted with the old id.
                std::string curId;
                std::string curSession;
                unsigned long long gen = 0;
                {
                    std::lock_guard<stall::TaggedMutex> lk(mu);
                    curId = id.installId;
                    curSession = sessionId;
                    gen = optOutGen.load(std::memory_order_acquire);
                }
                // A SWITCH-OFF SINCE THIS BATCH STARTED drops the rest of it (review 73 of lane 62, should-fix 2): whatever the batch read before the switch-off is not posted after it, even when
                // Usage reporting is ON again with a new id, and it is not put back in any queue. The purge has deleted its files (or hidden the ones it could not delete).
                if (it.isFail && gen != optOutAtStart) { return accepted; }
                if (it.isFail && curId.empty()) {
                    {
                        std::lock_guard<stall::TaggedMutex> lk(mu);
                        ++st.unsendable;
                    }
                    if (!advance(it)) { return accepted; }
                    break;
                }
                if (!it.isFail && gen != optOutAtStart) { break; }   // the segment is being deleted
                {
                    // A line or a failure report posts only under the CURRENT install id. One made under another id (an OFF period in between, a reset configuration) or in the anonymous form
                    // 0.99.109 to 0.99.114 queued with Usage reporting off can never be sent: it is consumed unsent (review 73, should-fix 2: no re-issue in the anonymous form).
                    const std::string itemId = (it.env.contains("installId") && it.env["installId"].is_string()) ? it.env["installId"].get<std::string>() : std::string();
                    // AN `at-quit` FIRST-SESSION RECORD IS FOR THE QUIT THAT MADE IT: a service that did not answer then loses it (0.99.119), so a later start does not send it.
                    if (curId.empty() || itemId != curId || (it.kind == "first_session" && atQuitOfAnotherSession(it.env, curSession))) {
                        {
                            std::lock_guard<stall::TaggedMutex> lk(mu);
                            ++st.unsendable;
                        }
                        if (!advance(it)) { return accepted; }
                        break;
                    }
                }
                json env = it.env;
                if (it.degraded) { env = degrade(env); }
                env["age"] = std::clamp<std::int64_t>(sendNow - it.eventEpoch, 0, kMaxT);
                const std::string text = fitSize(env);
                const PostResult res = transport(o.endpoint, text);
                std::unique_lock<stall::TaggedMutex> lk(mu);
                ++st.posts;
                const std::int64_t after = now();
                if (!res.attempted || res.status == 0 || res.status >= 500) { backoff(after); return accepted; }
                if (res.status >= 200 && res.status < 300) {
                    ++st.sent;
                    ++accepted;
                    failStreak = 0;
                    lk.unlock();
                    if (!advance(it)) { return accepted; }
                    break;
                }
                if (res.status == 429) { backoffUntil = after + static_cast<std::int64_t>(std::max<std::uint64_t>(res.retryAfterSec, 1)); return accepted; }
                std::string body = res.body;
                while (!body.empty() && (body.back() == '\n' || body.back() == '\r' || body.back() == ' ')) { body.pop_back(); }
                if (res.status == 400 && body == "bad id") {
                    // the Worker deployed today: not ready, so keep it and try again later
                    ++st.notReady;
                    backoff(after);
                    return accepted;
                }
                std::string code;
                if (body.rfind("refused: ", 0) == 0) { code = body.substr(9); }
                if ((res.status == 400 || res.status == 413) && !code.empty()) {
                    if (textRefusalCode(code) && !it.degraded && !resent && !(it.isFail && id.installId.empty())) {
                        // send it once more with the text withheld: the failure itself must still reach the owner (not when Usage reporting has been switched off meanwhile: it goes unsent, below)
                        it.degraded = true;
                        resent = true;
                        ++st.degradedResends;
                        lk.unlock();
                        if (it.isFail) {
                            json w = json::parse(readAll(it.file), nullptr, false);
                            if (w.is_object()) { w["deg"] = 1; writeAtomic(it.file, dumpJson(w), 12, false); }
                        }
                        continue;
                    }
                    ++st.refused;
                    ++refusedTotal;
                    lk.unlock();
                    if (!advance(it)) { return accepted; }
                    break;
                }
                // any other answer (a 400 that is not ours, a 403, a 404): the route is wrong or the service is not what we think; keep and back off
                backoff(after);
                return accepted;
            }
        }
        return accepted;
    }

    // A radio failure report exists only while Usage reporting is ON (an install id exists). With it off nothing is built, counted, queued or written: this is the gate nearest
    // the sender, and the one that holds for a failure filed before the queue was opened (it is filed at configure through here) and for every trigger.
    bool failuresAccepted() const { return on && !id.installId.empty(); }

    void fileFailureLocked(const FailureInput& in, const std::vector<std::string>& logRing, std::int64_t t) {
        if (!failuresAccepted()) { return; }
        const RadioIdentity rid = in.soundCard ? soundCardIdentity() : identify(in.driverKind, in.args, in.nativeLabel);
        if (in.countOnly) { ++failAttempt[rid.key]; return; }   // a retry inside a series: the ordinal moves, nothing is queued
            Impl::Pending p;
        p.kind = "radio_fail";
        p.key = rid.key;
        p.isFail = true;
        p.atEpoch = t;
        p.t = t - sessionStart;
        p.cls = in.reasonClass.empty() ? std::string("other") : in.reasonClass;
        json b;
        b["driver"] = rid.driver;
        b["model"] = rid.model;
        b["serial"] = rid.serial;
        if (!rid.library.empty()) { b["library"] = rid.library; }   // a SoapySDR radio: the vendor driver key ("SoapySDR uhd"), kept out of the model
        // IN ENGLISH WHATEVER LANGUAGE THE WINDOW IS IN: the sentence was built for the screen, and the site reads each language as a new reason.
        b["reason"] = scrubReason(cascade::i18n::englishOf(in.reason), rid.serial, 400);
        b["reasonClass"] = p.cls;
        // WHICH TUNER CHIP an RTL-SDR the built-in driver does not drive has ("E4000" / "unidentified", a fixed vocabulary read off the driver's own
        // sentence); absent on every other failure. It rides this report's gate: nothing is built with Usage reporting off.
        if (const char* tuner = cascade::core::rtltuner::reportWord(in.reason)) { b["tuner"] = tuner; }
        b["trigger"] = triggerWord(in.trigger);
        b["attempt"] = static_cast<long long>(std::clamp<long long>(++failAttempt[rid.key], 1, 10000));
        if (in.openMs >= 0) { b["openMs"] = std::min<long long>(in.openMs, 3600000); }
        if (in.sampleRateSps >= 0) { b["sampleRateSps"] = std::min<long long>(in.sampleRateSps, 1000000000); }
        b["superseded"] = in.superseded;
        b["diagOn"] = id.diagOn;
        b["logLines"] = radioLines(logRing, rid.serial, 40);
        b["v"] = clipUtf8(id.version.empty() ? std::string("unknown") : id.version, 48);
        if (!id.channel.empty()) { b["ch"] = id.channel; }
        if (id.updateChannel == "stable" || id.updateChannel == "beta") { b["uch"] = id.updateChannel; }
        b["os"] = clipUtf8(id.os.empty() ? std::string("unknown") : id.os, 40);
        b["arch"] = clipUtf8(id.arch.empty() ? std::string("unknown") : id.arch, 8);
        p.body = std::move(b);
        if (hasForbiddenKey(p.body) || anyStringForbidden(p.body)) { ++st.guardRefused; return; }
        urgent = true;
        boundedAdmit(std::move(p), rid.key + "|" + (in.reasonClass.empty() ? std::string("other") : in.reasonClass), /*isFail=*/true);
        nextBatchAt = 0;   // a failure is sent at once
    }

    void eventLocked(const Event& ev, std::int64_t t) {
    if (!on || id.installId.empty()) { return; }
        if (!inList(kindsOfJournal(), ev.kind)) { ++st.guardRefused; return; }
        if (ev.countOnly) { ++openAttempt[ev.radio.key]; return; }   // a start inside a retry series that is not sent: only the ordinal moves
        const bool radioKind = ev.kind != "session_env" && ev.kind != "session_end" && ev.kind != "session_fault";
        if (ev.kind == "session_env") {
            if (envSent) { return; }
            envSent = true;
        }
            Impl::Pending p;
        p.kind = ev.kind;
        p.key = radioKind ? ev.radio.key : std::string();
        p.atEpoch = t;
        p.t = ev.atSec >= 0 ? ev.atSec : t - sessionStart;
        json b = json::object();
        if (radioKind) {
            b["driver"] = ev.radio.driver;
            b["model"] = ev.radio.model;
            b["serial"] = ev.radio.serial;
            if (!ev.radio.library.empty()) { b["library"] = ev.radio.library; }   // the vendor driver key of a SoapySDR radio (an event's own `library` field below replaces it)
        }
        b["v"] = clipUtf8(id.version.empty() ? std::string("unknown") : id.version, 48);
        if (ev.kind == "session_env") {
            b["os"] = clipUtf8(id.os.empty() ? std::string("unknown") : id.os, 40);
            b["arch"] = clipUtf8(id.arch.empty() ? std::string("unknown") : id.arch, 8);
            if (!id.channel.empty()) { b["ch"] = id.channel; }
            if (id.updateChannel == "stable" || id.updateChannel == "beta") { b["uch"] = id.updateChannel; }
            if (id.window == "new" || id.window == "legacy") { b["window"] = id.window; }
            b["launches"] = static_cast<long long>(std::clamp<std::uint64_t>(id.launches, 1, 1000000));
            b["diagOn"] = id.diagOn;
        }
        std::string word = ev.word;
        for (const auto& f : ev.fields) {
            const std::string& name = f.first;
            if (forbiddenKey(name)) { ++st.guardRefused; return; }
            json v;
            if (const auto* x = std::get_if<std::string>(&f.second)) { v = *x; if (name == "note") { word = *x; } }
            else if (const auto* l = std::get_if<long long>(&f.second)) { v = *l; }
            else if (const auto* d = std::get_if<double>(&f.second)) { v = *d; }
            else if (const auto* bo = std::get_if<bool>(&f.second)) { v = *bo; }
            else if (const auto* vs = std::get_if<std::vector<std::string>>(&f.second)) { v = *vs; }
            else if (const auto* vl = std::get_if<std::vector<long long>>(&f.second)) { v = *vl; }
            // a text field is scrubbed whatever the caller did, and a value that still fails is left out
            if (textFieldNames().count(name) != 0 && name != "model") {
                if (v.is_string()) {
                    v = scrubText(v.get<std::string>(), ev.radio.serial, 400);
                } else if (v.is_array()) {
                    json kept = json::array();
                    for (const json& x : v) { if (x.is_string()) { kept.push_back(scrubText(x.get<std::string>(), ev.radio.serial, 64)); } }
                    v = std::move(kept);
                }
            }
            b[name] = std::move(v);
        }
        if (ev.kind == "radio_stream") {
            // at most one per radio per minute (five after the day's 500th): a faster caller is coarsened, not sent
            const bool note = b.contains("note") && b["note"].is_string() && !b["note"].get<std::string>().empty();
            // A DRIVER'S TROUBLE (transfer errors, a stall: radio_events.hpp noteStreamTrouble) is not coarsened into the routine minute: it passes, and the daily
            // bound (first and last of a run of them, the rest counted in `dropped`) is what keeps a loop of them from flooding.
            const bool trouble = (b.contains("usbErrors") && b["usbErrors"].is_number() && b["usbErrors"].get<long long>() > 0) ||
                                 (b.contains("stalls") && b["stalls"].is_number() && b["stalls"].get<long long>() > 0);
            auto last = lastStreamAt.find(p.key);
            const int window = (streamToday[p.key] >= o.streamWidenAfter) ? 300 : 60;
            if (!note && !trouble && last != lastStreamAt.end() && t - last->second < window - 1) { return; }
            if (!trouble) { lastStreamAt[p.key] = t; }
            ++streamToday[p.key];
        }
        if (ev.kind == "radio_open" && ev.word == "start") {
            b["attempt"] = static_cast<long long>(std::clamp<long long>(++openAttempt[p.key], 1, 10000));
        } else if (ev.kind == "radio_open") {
            b["attempt"] = static_cast<long long>(std::clamp<long long>(openAttempt[p.key], 1, 10000));
        }
        if (ev.kind == "radio_recovery" && ev.word == "start") {
            b["attempt"] = static_cast<long long>(std::clamp<long long>(++recoveryAttempt[p.key], 1, 10000));
        } else if (ev.kind == "radio_recovery") {
            b["attempt"] = static_cast<long long>(std::clamp<long long>(recoveryAttempt[p.key], 1, 10000));
        }
        // `band` is a NAME from the contract's list, never a number: a value that is not one of them is a frequency in disguise and refuses the event
        if (b.contains("band")) {
            static const std::vector<std::string> kBands = {"lf", "mf", "hf", "vhf-low", "fm-broadcast", "air-band", "vhf-high", "uhf", "l-band", "shf", "other"};
            if (!b["band"].is_string() || !inList(kBands, b["band"].get<std::string>())) { ++st.guardRefused; return; }
        }
        p.body = std::move(b);
        if (hasForbiddenKey(p.body) || anyStringForbidden(p.body)) { ++st.guardRefused; return; }
        for (const std::string& name : textFieldNames()) {
            if (!p.body.contains(name) || !p.body[name].is_string()) { continue; }
            if (!textCode(p.body[name].get<std::string>(), ev.radio.serial).empty()) { ++st.guardRefused; return; }
        }
        // SLEEP AND REPLUG (contract 3.7 and 3.14), on every close that is not the user's doing, whoever filed it (the driver, the engine, the sweeper)
        if (ev.kind == "radio_close" && !p.key.empty() && p.body.contains("cause") && p.body["cause"].is_string()) {
            const std::string cause = p.body["cause"].get<std::string>();
            if (uncleanCause(cause)) {
                const std::int64_t nowMs = steadyNow();
                const long long openSec = p.body.contains("openSec") && p.body["openSec"].is_number_integer() ? p.body["openSec"].get<long long>() : 0;
                long long slept = -1;
                {
                    std::lock_guard<std::mutex> lk(sleepMu);
                    slept = sleep.sleptSecFor(nowMs - openSec * 1000 - 999, nowMs);   // `openSec` is whole seconds: the open may be up to 999 ms earlier
                }
                if (slept >= 0) { p.body["sleptSec"] = slept; }
                backWatch[p.key] = BackWatch{ev.radio, cause, nowMs};
            }
        }
        const bool sighting = ev.kind == "radio_found" && p.body.contains("binding") && p.body["binding"].is_string() && onTheBus(p.body["binding"].get<std::string>());
        p.urgent = ev.urgent;
        if (ev.urgent) { urgent = true; nextBatchAt = 0; }
        if (ev.kind == "session_env") {
            // once a session and never bounded
            rollover();
            admit(std::move(p), false);
            saveState();
            return;
        }
        // A NOTE SAID ONCE (Event::once): said before by this version about this radio, nothing is queued. The mark is written with the day's state by boundedAdmit; one
        // an earlier version left is replaced.
        if (!ev.once.empty()) {
            const std::string prefix = p.key + "|" + ev.once + "|";
            const std::string mark = prefix + id.version;
            if (onceSaid.count(mark) != 0) { return; }
            for (auto it = onceSaid.lower_bound(prefix); it != onceSaid.end() && it->compare(0, prefix.size(), prefix) == 0;) { it = onceSaid.erase(it); }
            onceSaid.insert(mark);
        }
        boundedAdmit(std::move(p), fieldKey(ev.radio.key, ev.kind, word), /*isFail=*/false);
        if (sighting) { seenLocked(ev.radio.key, t); }   // after its radio_found, so the two are queued in that order
    }

    // THE RADIO WITH THIS KEY IS ON THE BUS. If a close of it is being watched and no more than 120 s have passed, one radio_back says how long it was; either way the watch is over.
    void seenLocked(const std::string& key, std::int64_t t) {
        const auto it = backWatch.find(key);
        if (it == backWatch.end()) { return; }
        const BackWatch w = it->second;
        backWatch.erase(it);
        const std::int64_t ms = steadyNow() - w.closedMs;
        if (ms < 0 || ms > kBackWithinMs) { return; }
        Event ev;
        ev.kind = "radio_back";
        ev.radio = w.radio;
        ev.word = w.cause;
        ev.set("backSec", static_cast<long long>(ms / 1000)).set("cause", w.cause);
        eventLocked(ev, t);
    }

    void reapWorker() {
        if (worker.joinable() && !running.load()) { worker.join(); }
    }

    void startBatchThread(const std::shared_ptr<Impl>& self) {
        reapWorker();
        if (worker.joinable()) { return; }
        running.store(true);
        worker = std::thread([self]() {
            self->runBatch();
            {
                // THE ONLY LISTING OF THE FOLDER FOR "IS ANYTHING LEFT" (was poll()'s, on the engine's pass), on this thread and not under `mu`. The bit is cleared
                // BEFORE the listing and set again when the listing finds something, so an admit() that lands in between keeps its bit.
                self->maybeQueued.store(false, std::memory_order_release);
                if (!self->queueEmpty()) { self->maybeQueued.store(true, std::memory_order_release); }
            }
            self->running.store(false);
        });
    }
};

// ---------------------------------------------------------------------------

Reporter::Reporter() : p_(std::make_shared<Impl>()) { p_->selfRef = p_; }
Reporter::~Reporter() { shutdown(); }

void Reporter::configure(const Options& options) {
    shutdown();
    {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    Impl& s = *p_;
    s.o = options;
    {
        std::lock_guard<std::mutex> ck(s.clockMu);
        s.steadyClock = options.steadyMs;
    }
    s.id = options.identity;
    s.on = !options.dir.empty() && !options.endpoint.empty();
    s.dir = pathOf(options.dir);
    s.cancel = std::make_shared<UploadCancel>();
    s.sessionId = options.sessionId.empty() ? randomHex(16) : options.sessionId;
    s.sessionStart = options.sessionStartEpoch > 0 ? options.sessionStartEpoch : s.now();
    for (const Impl::PreFail& f : s.preFails) { s.sessionStart = std::min(s.sessionStart, f.at); }
    for (const Impl::PreEvent& e : s.preEvents) { s.sessionStart = std::min(s.sessionStart, e.at); }
    s.configuredOnce = true;
    s.seq = 0;
    s.held.clear();
    s.firstSeen.clear();
    s.onceSaid.clear();
    s.dropped.clear();
    s.streamToday.clear();
    s.failAttempt.clear();
    s.openAttempt.clear();
    s.recoveryAttempt.clear();
    s.lastStreamAt.clear();
    s.segNo = 0;
    s.segBytes = 0;
    s.segReady = false;   // (no writer runs here: shutdown() stopped it)
    s.activeSegment.clear();
    s.appendsSinceSweep = 0;
    s.backlogSaid = false;
    s.envSent = false;
    s.firstSessionSent = 0;
    s.firstSessionLastAt = -1;
    s.firstSessionAtQuit = false;
    s.nextBatchAt = 0;
    s.backoffUntil = 0;
    s.failStreak = 0;
    s.day.clear();
    s.failAdmitted = 0;
    s.journalAdmitted = 0;
    s.backWatch.clear();
    s.setSleepArmed(false);
    if (!s.on) { s.preFails.clear(); s.preEvents.clear(); return; }
    std::error_code ec;
    fileCall();
    fs::create_directories(s.dir, ec);
    if (ec) { s.on = false; s.preFails.clear(); s.preEvents.clear(); return; }
    s.setSleepArmed(s.failuresAccepted());
    // A START WITH USAGE REPORTING ALREADY OFF (review of fix/freezes part 3, F5): whatever an earlier session queued under an install id - a delete that failed at the opt-out, or a crash between
    // the opt-out and the delete - is purged now, before any batch can run, so a restart cannot send what the opt-out should have removed.
    if (s.id.installId.empty()) { s.purgeForOptOut(); }
    const bool hadState = fs::exists(s.statePath(), ec);
    s.loadState();
    const std::string dayLoaded = s.day;
    bool heldLoaded = !s.held.empty();
    // A STATE FILE THAT WAS NOT WRITTEN FOR THIS INSTALL ID IS NOT TRUSTED (review 73, minor 8; brief 79): 0.99.114 wrote none, and after OFF then ON the id is a new one. What it held back
    // cannot be shown to belong to a period in which Usage reporting was on, so it is dropped here and the file is rewritten without it.
    if (hadState && s.stateId != s.id.installId && (heldLoaded || !s.dropped.empty() || !s.streamToday.empty() || !s.firstSeen.empty() || !s.onceSaid.empty() || s.failAdmitted != 0 || s.journalAdmitted != 0)) {
        s.forgetFailureMemory();
        heldLoaded = true;
    }
    // A START WITH USAGE REPORTING OFF forgets what the state file held back (a failure the daily bound kept, the counts said on the next event): it was written while Usage reporting was on
    // (review 73, should-fix 1). The file is rewritten below without it.
    if (s.id.installId.empty() && (heldLoaded || !s.dropped.empty() || !s.streamToday.empty() || !s.firstSeen.empty() || !s.onceSaid.empty() || s.failAdmitted != 0 || s.journalAdmitted != 0)) {
        s.forgetFailureMemory();
        heldLoaded = true;
    }
    // what an earlier day held is released at THIS start; the day's counts of today start from what the file says
    s.rollover();
    if (!s.held.empty() && s.day == dayOf(s.now())) {
        // held from earlier in the same day by a run that ended without the quit flush (a crash): it is sent now, it is the last of its loop
        s.releaseHeld();
    }
    s.pushKind(WriteOp::Kind::Sweep);
    // the state file is written when there is something new to say (a new day, a released message, no file yet): the start-up is on the frame path's side
    // of the first window, and a forced write to disk for nothing is a stall a loaded machine feels
    if (!hadState || dayLoaded != s.day || heldLoaded) { s.saveStateOrDelete(); }
    // WHAT HAPPENED BEFORE THE QUEUE COULD BE OPENED (the start-up restore runs before Usage reporting is read): filed now, with the time it happened
    {
        std::vector<Impl::PreFail> pf;
        pf.swap(s.preFails);
        std::vector<Impl::PreEvent> pe;
        pe.swap(s.preEvents);
        // in the order they happened (field data 2026-11-19: every start-up failure had a lower seq than its own open start, 6 of 6)
        std::size_t fi = 0, ei = 0;
        while (fi < pf.size() || ei < pe.size()) {
            if (ei >= pe.size() || (fi < pf.size() && pf[fi].order < pe[ei].order)) { s.fileFailureLocked(pf[fi].in, pf[fi].ring, pf[fi].at); ++fi; }
            else { s.eventLocked(pe[ei].ev, pe[ei].at); ++ei; }
        }
    }
    }
    // The start of a run, before the control thread runs: on a healthy disk everything queued above is written when this returns.
    (void)p_->writerIdle(kConfigureWait);
}

bool Reporter::active() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return p_->on; }

void Reporter::setIdentity(const Identity& idn) {
    const std::uint64_t before = p_->pushedNow();
    {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    Impl& s = *p_;
    const bool hadId = !s.id.installId.empty();
    s.id = idn;
    if (!s.on) { return; }
    if (hadId && idn.installId.empty()) {
        // Usage reporting went OFF: the install id is deleted, so everything that carries it goes with it (purgeForOptOut). A segment that cannot be deleted now is held back from every
        // listing and retried (removeOrDefer), and what is posted is judged against the CURRENT id at the moment of the send (runBatch), so a batch that read lines before this point sends
        // none of them. The generation is raised AFTER the deletes have been requested and the rewrites made (review of fix/freezes part 3, F7): a batch that starts between the two
        // reads the old generation, lists nothing it can send (the id it reads under `mu` is already empty), and one that began earlier is stopped by the same id rule.
        s.setSleepArmed(false);
        s.discardQueued();   // what was admitted and not yet written is never written
        s.purgeForOptOut();
        s.saveStateOrDelete();   // what the daily bound held is gone from state.json too (a rewrite that fails deletes the file)
        s.optOutGen.fetch_add(1, std::memory_order_acq_rel);
    }
    if (!hadId && !idn.installId.empty()) {
        // THE ON EDGE: the same clearing runs again before anything is collected (belt and braces: a delete the OFF edge could not do is retried and done now), and the session of the ON period
        // begins at the ON: its own id, its own start, its numbering from the start (a report must not describe how long Usage reporting was off).
        s.pushKind(WriteOp::Kind::RetryDeferred);
        s.purgeForOptOut();
        s.saveStateOrDelete();
        s.sessionId = randomHex(16);
        s.sessionStart = s.now();
        s.seq = 0;
        s.envSent = false;
        s.setSleepArmed(true);   // from empty: a sleep heard while the switch was off is not this period's
    }
    }
    if (const std::uint64_t after = p_->pushedNow(); after != before) { p_->settle(after); }
}

void Reporter::setLiveSend(bool on) {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    p_->o.liveSend = on && kRadioReportsLiveSend;
}

void Reporter::setNowSource(std::function<std::int64_t()> now) {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    p_->o.nowEpoch = std::move(now);
}

void Reporter::setDiagOn(bool on) {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    p_->id.diagOn = on;
}

Identity Reporter::identity() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return p_->id; }

bool Reporter::acceptsFailures() const {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    // before the queue is opened nothing is known yet: the failure is kept in memory and the gate is applied when it is filed (configure)
    return !p_->configuredOnce || p_->failuresAccepted();
}

void Reporter::fileFailure(const FailureInput& in, const std::vector<std::string>& logRing, Settle settle) {
    const std::uint64_t before = p_->pushedNow();
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        Impl& s = *p_;
        if (s.configuredOnce && !s.failuresAccepted()) { return; }   // Usage reporting is off: no report, nothing buffered, nothing written
        if (!s.configuredOnce) {   // before the queue is opened (the start-up restore runs first): kept in memory and filed at configure
            if (s.preFails.size() < 32) { s.preFails.push_back(Impl::PreFail{in, logRing, s.now(), s.preOrder++}); }
            return;
        }
        s.fileFailureLocked(in, logRing, s.now());
    }
    if (settle == Settle::Briefly) { if (const std::uint64_t after = p_->pushedNow(); after != before) { p_->settle(after); } }
}

void Reporter::countDropped(const std::string& radioKey, long long n) {
    if (radioKey.empty() || n <= 0) { return; }
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    if (!p_->on || p_->id.installId.empty()) { return; }
    p_->dropped[radioKey] += n;
    ++p_->st.boundDropped;
}

void Reporter::event(const Event& ev, Settle settle) {
    // A radio this copy has found or opened is remembered for the one thing that reads it: the window's message for one radio (core/radio_message.hpp), which
    // matches it against a keyed hash on this PC. Before the gate below, so a radio found before the reporter was configured counts. Nothing leaves the PC.
    if ((ev.kind == "radio_found" || ev.kind == "radio_open") && !ev.radio.key.empty()) {
        radiomessage::noteRadio(ev.radio.key, ev.radio.model, ev.radio.serial);
    }
    const std::uint64_t before = p_->pushedNow();
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        Impl& s = *p_;
        if (!s.configuredOnce) {
            if (s.preEvents.size() < 64) { s.preEvents.push_back(Impl::PreEvent{ev, s.now(), s.preOrder++}); }
            return;
        }
        s.eventLocked(ev, s.now());
    }
    if (settle == Settle::Briefly) { if (const std::uint64_t after = p_->pushedNow(); after != before) { p_->settle(after); } }
}

void Reporter::notePowerEvent(cascade::core::sys::PowerEvent e) {
    const std::int64_t now = p_->steadyNow();
    std::lock_guard<std::mutex> lk(p_->sleepMu);
    if (p_->sleepArmed) { p_->sleep.onEvent(e, now); }
}

void Reporter::noteRadioSeen(const std::string& radioKey) {
    const std::uint64_t before = p_->pushedNow();
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        p_->seenLocked(radioKey, p_->now());
    }
    if (const std::uint64_t after = p_->pushedNow(); after != before) { p_->settle(after); }
}

std::int64_t Reporter::steadyNowMs() const { return p_->steadyNow(); }

void Reporter::firstSession(const std::string& usageJson, const std::string& trigger) {
    const std::uint64_t before = p_->pushedNow();
    {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    Impl& s = *p_;
    if (!s.on || s.id.installId.empty() || s.id.launches != 1) { return; }
    // `at-quit` is the last word of an orderly quit (0.99.119): there is one of it, and neither the minute's spacing nor the six of a session holds it back.
    const bool atQuit = trigger == "at-quit";
    if (!atQuit && trigger != "after-minute" && trigger != "on-failure") { return; }
    if (atQuit ? s.firstSessionAtQuit : s.firstSessionSent >= 6) { return; }
    const std::int64_t t = s.now();
    if (!atQuit && s.firstSessionLastAt >= 0 && t - s.firstSessionLastAt < 60) { return; }
    const json u = json::parse(usageJson, nullptr, false);
    if (!u.is_object()) { return; }
    static const char* const kFields[] = {"v", "os", "arch", "launches", "crashes", "sessionSec", "sdr", "modes", "panels", "plugins", "ch",
                                          "first", "fv", "uch", "stalls", "health", "exits_died", "exits_killed", "exits_ended", "exits_unknown"};
    json b = json::object();
    for (const char* f : kFields) { if (u.contains(f)) { b[f] = u[f]; } }
    b["launches"] = 1;
    b["trigger"] = trigger;
    if (b.contains("sdr") && b["sdr"].is_string()) { b["sdr"] = scrubText(b["sdr"].get<std::string>(), std::string(), 64); }
    if (hasForbiddenKey(b) || anyStringForbidden(b)) { ++s.st.guardRefused; return; }
    Impl::Pending p;
    p.kind = "first_session";
    p.atEpoch = t;
    p.t = t - s.sessionStart;
    p.body = std::move(b);
    if (atQuit) {
        s.firstSessionAtQuit = true;
    } else {
        ++s.firstSessionSent;
        s.firstSessionLastAt = t;
    }
    s.rollover();
    p.urgent = trigger == "on-failure";
    s.admit(std::move(p), false);
    if (trigger == "on-failure") { s.urgent = true; s.nextBatchAt = 0; }
    s.saveState();
    }
    if (const std::uint64_t after = p_->pushedNow(); after != before) { p_->settle(after); }
}

void Reporter::setOpenRadios(const std::vector<std::string>& keys) {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    p_->openKeys = keys;
    if (p_->openKeys.size() > 8) { p_->openKeys.resize(8); }
}

std::vector<std::string> Reporter::openRadios() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return p_->openKeys; }

int Reporter::streamWindowSec(const std::string& radioKey) const {
    std::lock_guard<stall::TaggedMutex> lk(p_->mu);
    auto it = p_->streamToday.find(radioKey);
    return (it != p_->streamToday.end() && it->second >= p_->o.streamWidenAfter) ? 300 : 60;
}

void Reporter::setDiskHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(g_hookMu);
    g_diskHook = std::move(hook);
}

void Reporter::setFlushHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(g_hookMu);
    g_flushHook = std::move(hook);
}

void Reporter::setFileFaultHookForTest(std::function<bool(const char* op, const std::string& path)> hook) {
    std::lock_guard<std::mutex> lk(g_hookMu);
    g_fileFaultHook = std::move(hook);
}

void Reporter::setFileCallHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(g_hookMu);
    g_fileCallHook = std::move(hook);
}

bool Reporter::waitDiskIdleForTest(int maxMs) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
    if (!p_->writerIdle(std::chrono::milliseconds(maxMs))) { return false; }   // the writer first: what it writes is what the disk thread then forces
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();
    return p_->diskNow()->waitIdle(static_cast<int>(std::max<long long>(0, left)));
}

bool Reporter::writeAtomicForTest(const std::string& path, const std::string& data) { return writeAtomic(pathOf(path), data, 40); }

void Reporter::poll() {
    Impl& s = *p_;
    // TRY, NEVER WAIT: a pass that waited for the reporter is the freeze this exists to end (A488498B). (The batch thread no longer holds `mu` across a listing or a file
    // call, review of fix/freezes finding 4; an event's write on another thread still does - to the operating system only, never a flush to the disk (the disk thread's) - and a poll that finds the lock taken is the next pass's.)
    std::unique_lock<stall::TaggedMutex> lk(s.mu, std::try_to_lock);
    if (!lk.owns_lock()) { return; }
    if (!s.on) { return; }
    s.reapWorker();
    const std::int64_t t = s.now();
    if (s.running.load() || s.worker.joinable()) { return; }
    if (t < s.nextBatchAt && !s.urgent) { return; }
    if (!s.maybeQueued.load(std::memory_order_acquire)) { s.nextBatchAt = t + s.o.batchEverySec; s.urgent = false; return; }   // memory only: no listing here
    s.nextBatchAt = t + s.o.batchEverySec;
    s.urgent = false;
    if (!s.o.liveSend) { ++s.st.suppressedByBuild; return; }
    s.startBatchThread(p_);
}

int Reporter::runBatchNow() {
    (void)p_->writerIdle(kLookWait);   // (tests: what was admitted a moment ago is in the batch)
    return p_->runBatch();
}

void Reporter::flushAtQuit(int maxMs) {
    // ONE BOUND for the whole of it: the writer's last rows, then the last send. Quit is never delayed by a stuck disk or a stuck send.
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(0, maxMs));
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        if (!p_->on) { return; }
        p_->pushKind(WriteOp::Kind::RetryDeferred);   // a delete that failed earlier (an opt-out's) is tried once more before the process ends
        p_->releaseHeld();
        p_->saveState();
        p_->reapWorker();
    }
    if (!p_->writerIdle(std::chrono::milliseconds(std::max(0, maxMs)))) {
        const std::size_t n = p_->rowsUnwritten();
        {
            std::lock_guard<stall::TaggedMutex> lk(p_->mu);
            p_->st.quitUnwritten = n;
        }
        if (n > 0) { diagWarnf("radio reports: %zu report row(s) were not yet written when FoxSDR closed, because the disk did not answer within %d ms", n, maxMs); }
    }
    // A SEND ALREADY ON ITS WAY listed the queue before this quit's rows were written, and startBatchThread starts nothing while one runs. So it is waited for
    // first, inside the same bound, and the send below takes what it did not: the radio's close, session_end and the at-quit first_session record, which no
    // later start sends (atQuitOfAnotherSession).
    while (p_->running.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        if (!p_->o.liveSend) { return; }
        // (the bit, not a listing: the batch thread does the listing)
        if (p_->maybeQueued.load(std::memory_order_acquire)) { p_->startBatchThread(p_); }
    }
    // A bounded wait for the last send: quit is never delayed by a stuck one. The transfer is abortable, so the cancel ends it at once; a thread that
    // still has not returned is left to finish on its own (it owns what it uses).
    while (p_->running.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    if (p_->running.load()) {
        p_->cancel->cancel();
        const auto grace = std::chrono::steady_clock::now() + kBatchStopWait;
        while (p_->running.load() && std::chrono::steady_clock::now() < grace) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
    if (p_->worker.joinable()) {
        if (p_->running.load()) { p_->worker.detach(); } else { p_->worker.join(); }
    }
}

void Reporter::shutdown() {
    Impl& s = *p_;
    s.stopWriter();
    if (s.diskNow()->stopThread(kFlushStopWait)) {
        std::lock_guard<std::mutex> lk(s.diskPtrMu);
        s.disk = std::make_shared<Disk>();
    }
    if (s.worker.joinable()) {
        s.cancel->cancel();
        const auto grace = std::chrono::steady_clock::now() + kBatchStopWait;
        while (s.running.load() && std::chrono::steady_clock::now() < grace) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        if (s.running.load()) { s.worker.detach(); s.running.store(false); } else { s.worker.join(); }
    }
}

Stats Reporter::stats() const {
    (void)p_->writerIdle(kLookWait);   // (tests and nothing on the pass: the counts of what was admitted a moment ago)
    Stats st;
    bool on = false;
    {
        std::lock_guard<stall::TaggedMutex> lk(p_->mu);
        st = p_->st;
        on = p_->on;
    }
    if (on) {   // the folder is listed WITHOUT `mu`
        st.failFilesOnDisk = p_->listFailFiles().size();
        std::size_t pending = 0;
        for (const Impl::Seg& g : p_->listSegments()) { pending += g.lines > g.pos ? g.lines - g.pos : 0; }
        st.journalLinesPending = pending;
    }
    return st;
}

std::string Reporter::sessionId() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return p_->sessionId; }
std::int64_t Reporter::nowEpoch() const { return p_->now(); }
std::string Reporter::dir() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return utf8Of(p_->dir); }
std::size_t Reporter::heldCount() const { std::lock_guard<stall::TaggedMutex> lk(p_->mu); return p_->held.size(); }

Reporter& global() {
    static Reporter r;
    return r;
}

void noteFound(const std::string& driverKind, const std::string& args, const std::string& label, const std::string& binding, const std::string& source,
               const std::string& usbId) {
    Event ev;
    ev.kind = "radio_found";
    ev.radio = identify(driverKind, args, label);
    ev.word = binding;
    ev.set("binding", binding).set("source", source);
    if (!usbId.empty()) { ev.set("usbId", usbId); }
    global().event(ev);
}

void noteRecovery(const std::string& driverKind, const std::string& args, const char* phase, const std::string& what, const std::string& reason, long long ms) {
    Event ev;
    ev.kind = "radio_recovery";
    ev.radio = driverKind == "soundcard" ? soundCardIdentity() : identify(driverKind, args);
    const std::string ph = phase != nullptr ? phase : "start";
    ev.word = ph;
    ev.set("phase", ph).set("what", what);
    if (!reason.empty()) {
        ev.set("reasonClass", health::radioReportClassWord(driverKind, reason));
        ev.text("reason", reason, 400);
    }
    if (ms >= 0) { ev.set("ms", ms); }
    ev.urgent = ph == "gave-up";
    global().event(ev);
}

std::vector<std::string> readQueueFiles(const std::string& dir) {
    (void)global().waitDiskIdleForTest(5000);   // (tests: what a driver's report queued a moment ago is written before the folder is read; those calls wait for nothing)
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(pathOf(dir), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file()) { out.push_back(readAll(it->path())); }
    }
    return out;
}

}  // namespace cascade::core::radioreport
