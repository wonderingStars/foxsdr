// issue_report.cpp - see the header.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/issue_report.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <string>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/crash_handler.hpp"
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/leak_on_purpose.hpp"
#include "core/thread_beats.hpp"
#include "core/thread_beats.hpp"

namespace cascade::core::issue {

namespace {

using health::Recovered;

// THE SENTENCES, in the enum's order. Each says what the person met and what the program
// did, in the words PRIVACY.md's "Recovered from" table uses, so a reader of the feed and
// a reader of the privacy page meet the same description. No word of any sentence comes
// from the machine: no device, no file, no frequency, no message from a driver.
constexpr const char* kSentences[health::kRecoveredCount] = {
    // Audio
    "the sound output stopped and the watchdog restarted it",
    // Reopen
    "a SoapySDR radio's driver faulted and the radio was reopened by itself",
    // SrcThread
    "a radio driver's read never returned when the receiver was stopped, and the thread "
    "was let go rather than freeze the window",
    // VendorCall
    "a call into a SoapySDR vendor module did not return in time and was let go",
    // RingDrop
    "the radio delivered samples faster than they were taken off and some were dropped",
    // DspExc
    "the signal-processing thread threw an error that was caught, and the receiver stopped "
    "rather than the program",
    // CfgSave
    "the settings file could not be written",
    // EnumChild
    "the helper that lists SoapySDR radios died and was contained",
    // PluginApi
    "a plugin's call into FoxSDR threw an error and was answered with a default",
    // WebRoute
    "a web-interface handler threw an error and the server answered with a failure",
    // PatchLoad
    "a saved patch loaded with connections left out",
    // SdrEnum
    "the SDRplay service did not answer a scan, and the scan was let go",
    // SdrLost
    "the SDRplay API session was lost and SDRplay is shut for the rest of the session",
    // AudioLead
    "the audio buffer was made deeper because this computer fell behind",
    // Viewport
    "the graphics driver refused a second window for a page torn off the main one, and every "
    "page is kept inside the main window instead",
    // ReaderLeak
    "a radio driver's reader did not stop when asked and was let go; the radio is left to the "
    "operating system until FoxSDR is restarted",
    // CloseLeak
    "a sound device did not close in time and the close was left to finish on its own",
    // LinkStranded
    "the SDRplay driver was still delivering samples after it was told to stop, and its link was "
    "left behind rather than torn down under it",
    // StreamRestart
    "a radio's sample stream stopped and a restart was started",
    // TunerRetry
    "the RTL-SDR's tuner refused a command and accepted it on a retry",
    // LateCall
    "a radio driver took seconds to answer a request, and other changes were held until it did",
    // ScanLimit
    "the search for radios ran out of time: some drivers were skipped, or the bus was walked "
    "inside the application instead of in its helper",
    // UsbStuck
    "a USB device did not answer its probe and was left out of the list of radios",
    // RatesDefault
    "a radio's firmware did not list its sample rates and a built-in default list was used instead",
    // GainRefused
    "the radio refused the remembered automatic gain and stays on manual gain",
    // PpmRefused
    "the radio refused its frequency correction, which is therefore not applied",
    // IqFileGone
    "the saved recording did not reopen at start-up and the signal generator runs instead",
    // CatalogueBad
    "a kept plugin catalogue was unreadable and was ignored until the next fetch",
    // CatStop
    "the CAT control server could not stop all of its connections in time and gave up waiting",
    // FileKept
    "a damaged settings, bookmarks or markers file could not be set aside, so nothing is saved "
    "over it this session",
    // TakeHeader
    "a recording could not be finalised when it ended and keeps the header it was opened with",
    // SentinelGone
    "the watcher that reports an ending FoxSDR cannot report itself did not start, or ended "
    "early, so such an ending this session would go unreported",
    // DisplayWatch
    "FoxSDR could not subscribe to the screen's on and off state, so drawing continues while "
    "the screen is off",
    // DevLatch (field-early-warning: master's pair after the survey's words)
    "the SDRplay service reported a stream failure and FoxSDR marked the radio as failed until it is started again",
    // SoftGl
    "the window is drawn by FoxSDR's own software OpenGL renderer, because the graphics driver's could not be used (or because it was asked for)",
    // PluginFault (the engine-extraction branch's five: plugin containment 6.28, per-thread watchdog 6.27)
    "a plugin faulted inside a call FoxSDR made into it, and FoxSDR absorbed the fault and switched "
    "the plugin off for the rest of the session",
    // PluginQuarantine
    "a plugin was switched off for the rest of the session after it faulted, threw an exception or "
    "never returned from a call",
    // PluginWedge
    "a plugin's call never returned and was let go, or the plugin could not be unloaded because a "
    "call into it was still running",
    // PluginOveruse
    "a plugin kept FoxSDR waiting longer than the time a call into it is allowed",
    // ThreadWedge
    "one of FoxSDR's worker threads stopped answering its watchdog for longer than its allowance "
    "and was reported by name",
    // CompanionCrash (engine fixes 7: the four words of a plugin's companion program, filed only while core/companion_fault.hpp's switch is on)
    "a program that a plugin runs beside FoxSDR ended unexpectedly, and the plugin carried on without it",
    // CompanionStall
    "a program that a plugin runs beside FoxSDR stopped answering, and the plugin stopped it",
    // CompanionBreak
    "the link between a plugin and a program it runs beside FoxSDR broke, and the plugin carried on without it",
    // CompanionGaveUp
    "a plugin stopped restarting a program it runs beside FoxSDR, after it kept failing",
    // StreamBack (the outcome words of a native radio's recovery, diagnosis 2026-11-23)
    "a radio's sample stream stopped, FoxSDR restarted it, and samples flowed again",
    // StreamFail
    "a radio's sample stream stopped and restarting it did not bring it back; the radio was closed",
    // UsbReopen
    "a radio stopped answering on USB, FoxSDR closed and reopened it, and samples flowed again",
    // UsbReopenFail
    "a radio stopped answering on USB and reopening it did not bring it back; the radio was closed",
    // PluginLoad
    "a plugin would not load, and FoxSDR carried on without it",
};
static_assert(sizeof(kSentences) / sizeof(kSentences[0]) == health::kRecoveredCount,
              "every recovered-from word has an issue sentence");

// One bit per word: set when its report has been filed this process. Atomic, so two
// threads meeting the same word at once file one report between them.
static_assert(health::kRecoveredCount <= 64, "one bit per word");
std::atomic<std::uint64_t> g_filed{0};
// The words met BEFORE THE START-UP DECISION (capture not yet armed or refused: the settings are not read yet): filed by filePendingIssueReports if the decision is ON, dropped if it is OFF.
// From the decision on, a word met while capture is off is NOT kept (0.99.115, brief 79: nothing from a switched-off period is ever sent, also after it is switched on again).
std::atomic<std::uint64_t> g_pending{0};
// True once the start-up decision has been made (filePendingIssueReports or discardPendingIssueReports ran).
std::atomic<bool> g_decided{false};
// The sequence field of the file name, so two words filed in one second are two files.
std::atomic<unsigned> g_seq{0};
// The reports written and not yet taken by takeNewlyFiled(): the window's cue to sweep.
std::atomic<unsigned> g_newlyFiled{0};

std::string stamp() {
    const std::time_t t = std::time(nullptr);
#if defined(_WIN32)
    std::tm tmv{};
    localtime_s(&tmv, &t);
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%04d%02d%02d-%02d%02d%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                  tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return buf;
#else
    // The Linux crash handler's own naming: epoch seconds.
    return std::to_string(static_cast<long long>(t));
#endif
}

unsigned long long processId() {
#if defined(_WIN32)
    return ::GetCurrentProcessId();
#else
    return static_cast<unsigned long long>(::getpid());
#endif
}

}  // namespace

const char* issueSentence(Recovered word) {
    const std::size_t i = static_cast<std::size_t>(word);
    return i < health::kRecoveredCount ? kSentences[i] : "";
}

std::string issueReason(Recovered word) {
    const char* w = health::recoveredWord(word);
    if (w == nullptr || w[0] == '\0') { return std::string(); }
    return std::string(kIssueReasonPrefix) + w + " - " + issueSentence(word);
}

namespace {
// FNV-1a, 64 bits, over `key`: a fixed function of fixed words. Sixteen upper-case hex digits, the width the crash and freeze signatures have.
std::string signatureOfKey(const std::string& key) {
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ull;
    }
    static const char kHex[] = "0123456789ABCDEF";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kHex[h & 0xFu];
        h >>= 4;
    }
    return out;
}

// The name of the thread whose wedge was found last, when it is one of the inventory's (a word the program wrote, never anything from the machine); nullptr otherwise.
const char* wedgedThreadName() {
    const char* name = beats::Registry::lastWedgedName();
    if (name == nullptr) { return nullptr; }
    for (const beats::ThreadSpec* spec : beats::kAllThreads) {
        if (std::strcmp(spec->name, name) == 0) { return spec->name; }
    }
    return nullptr;
}
}  // namespace

std::string issueSignature(Recovered word) { return signatureOfKey(std::string("issue|") + health::recoveredWord(word)); }

std::string issueSignature(Recovered word, const char* detail) {
    if (detail == nullptr || detail[0] == '\0') { return issueSignature(word); }
    return signatureOfKey(std::string("issue|") + health::recoveredWord(word) + "|" + detail);
}

namespace {
// The one shape of a report. `withLog` is false only for a named report (fileNamedIssueReportOffThread): the section is there, with no line in it.
std::string composeReport(const std::string& reason, const std::string& signature, bool withLog) {
    std::string out;
    out.reserve(16384);
    // THE HEADER: the fields issueReportFieldNames() declares and PRIVACY.md lists, and
    // no others. No `code` (nothing faulted), no `address`, no `thread`.
    out += "kind: issue\n";
    out += "reason: " + reason + "\n";
    out += "signature: " + signature + "\n";
    // THE CONTEXT, the same bytes a crash or freeze report carries, and the window's
    // last-known state beside it, as the freeze report has it.
    out += "--- context ---\n";
    out += diagContextBlock();
    {
        char stateLine[192];
        const std::size_t n = renderWindowStateLine(stateLine, sizeof(stateLine));
        out.append(stateLine, n);
    }
    out += "--- process ---\n";
    out += "uptime-sec: " + std::to_string(static_cast<unsigned long long>(processUptimeSec())) + "\n";
    // THE LOG, which is what a report of a handled fault is for: the lines before it say
    // what the driver said.
    const std::vector<std::string> ring = withLog ? DiagLog::instance().ringSnapshotFor(DiagLog::ReportFamily::Diagnostics) : std::vector<std::string>();
    out += "--- log (last " + std::to_string(ring.size()) + " of " +
           std::to_string(static_cast<unsigned long long>(DiagLog::instance().linesWritten())) +
           " lines) ---\n";
    for (const std::string& line : ring) {
        out += line;
        out += '\n';
    }
    return out;
}
}  // namespace

std::string renderIssueReport(Recovered word) {
    // THE THREAD-WEDGE REPORT'S SIGNATURE CARRIES THE STUCK THREAD'S NAME (0.99.118: one word grouped every thread's wedge into one issue, so a "fixed" mark on it meant nothing).
    const std::string signature = std::string(health::recoveredWord(word)) == "threadwedge" ? issueSignature(word, wedgedThreadName()) : issueSignature(word);
    return composeReport(issueReason(word), signature, /*withLog=*/true);
}

// THE OFF-THREAD WRITER'S STATE. Writes still out (the test seam waits on it, and so does the shutdown's bounded flush) and the test's slow-disk hook.
//
// THE HOOK'S STATE IS LEAKED ON PURPOSE (core/leak_on_purpose.hpp; review of fix/freezes, finding 3c). A writer that is still running when main() returns - the shutdown
// waits for it at most flushWritesAtShutdown()'s bound, then goes on - would read a std::function and a mutex the C runtime had already destroyed: the exit-time crash
// family of signatures 929BF825 and 74EEC22D (a detached worker reading statics the static destructors have run). State that is never destroyed cannot be used after it is
// gone. Nothing else the writer touches has a destructor: the counters are atomics, the log (core/diag_log.cpp) and the thread registry (core/thread_beats.cpp) are leaked
// the same way, and the path and the text are the thread's own copies.
static std::atomic<unsigned> g_writesOut{0};
namespace {
struct HookBox {
    std::mutex mu;
    std::function<void()> fn;
    std::function<void()> beforeRename;   // TEST SEAM: called between the write of the temporary file and its rename
};
HookBox& hookBox() {
    static HookBox* const b = cascade::core::leakOnPurpose(new HookBox());
    return *b;
}
}  // namespace
static void callDiskHook() {
    std::function<void()> h;
    { std::lock_guard<std::mutex> lk(hookBox().mu); h = hookBox().fn; }
    if (h) { h(); }
}

// The write itself: written whole to a name the sweep does not read (`<name>.part`), flushed, closed, then RENAMED to its final name (review of fix/freezes, finding 3a). A
// sweep that lists the folder while this runs - another word's report landing on a slow disk starts one - therefore never sees an empty or half-written `issue-*.txt`, which it
// would refuse for good ("not a readable report"); and a writer that the process's exit kills leaves only a `.part` file, never a short report. True when the report is on disk.
static bool writeReportFile(const std::string& path, const std::string& text) {
    const std::string part = path + ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        if (!out) { return false; }
        out.write(text.data(), static_cast<std::streamsize>(text.size()));
        out.flush();
        if (!out) {
            out.close();
            std::error_code ec;
            std::filesystem::remove(part, ec);   // (a half-written report is not a report)
            return false;
        }
    }
    {
        std::function<void()> h;
        { std::lock_guard<std::mutex> lk(hookBox().mu); h = hookBox().beforeRename; }
        if (h) { h(); }
    }
    std::error_code ec;
    std::filesystem::rename(part, path, ec);
    if (ec) {
        std::error_code rm;
        std::filesystem::remove(part, rm);
        return false;
    }
    return true;
}

static std::string newReportPath(const std::string& dir) {
    return dir + "/issue-" + stamp() + "-" + std::to_string(processId()) + "-" + std::to_string(g_seq.fetch_add(1u) + 1u) + ".txt";
}

// THE FILE CALLS ARE A WORKER'S (freeze FA0B39E3: the control pass sat in an ofstream). The gates, the path and the text are the caller's and cost no disk; the
// worker opens, writes, logs and counts, or gives the once-a-session claim back, as the synchronous branch does. Returns `path`, or empty if no worker started.
static std::string writeOffThread(const std::string& path, const std::string& text, Recovered word, const std::function<void()>& giveBack) {
    g_writesOut.fetch_add(1u, std::memory_order_acq_rel);
    try {
        std::thread([path, text, word, giveBack]() {
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);
            beat.beat("disk");
            callDiskHook();
            if (writeReportFile(path, text)) {
                diagLogf("issue report written - %s (recovered.%s)", path.c_str(), health::recoveredWord(word));
                g_newlyFiled.fetch_add(1u, std::memory_order_acq_rel);
            } else {
                giveBack();
            }
            g_writesOut.fetch_sub(1u, std::memory_order_acq_rel);
        }).detach();
    } catch (...) {
        g_writesOut.fetch_sub(1u, std::memory_order_acq_rel);
        giveBack();
        return std::string();
    }
    return path;
}

static std::string fileImpl(Recovered word, bool offThread);

std::string fileIssueReport(Recovered word) { return fileImpl(word, false); }
std::string fileIssueReportOffThread(Recovered word) { return fileImpl(word, true); }

void setDiskHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(hookBox().mu);
    hookBox().fn = std::move(hook);
}

void setBeforeRenameHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(hookBox().mu);
    hookBox().beforeRename = std::move(hook);
}

// THE SHUTDOWN'S BOUNDED FLUSH. ONE deadline for the whole process: the first call that finds a write out sets it (now + the bound) and every call waits only until that same
// instant, so the teardown pays the bound once however many places ask (the engine's destructor asks again after the service's drain; by then the instant has usually passed).
static std::atomic<std::int64_t> g_flushDeadlineMs{0};
static std::int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool flushWritesAtShutdown(unsigned boundMs) {
    if (g_writesOut.load(std::memory_order_acquire) == 0u) { return true; }
    std::int64_t deadline = g_flushDeadlineMs.load(std::memory_order_acquire);
    if (deadline == 0) {
        const std::int64_t mine = steadyMs() + static_cast<std::int64_t>(boundMs);
        std::int64_t expected = 0;
        deadline = g_flushDeadlineMs.compare_exchange_strong(expected, mine, std::memory_order_acq_rel) ? mine : expected;
    }
    while (g_writesOut.load(std::memory_order_acquire) != 0u) {
        if (steadyMs() >= deadline) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

bool waitForWritesForTest(unsigned ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (g_writesOut.load(std::memory_order_acquire) != 0u) {
        if (std::chrono::steady_clock::now() >= until) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

static std::string fileImpl(Recovered word, bool offThread) {
    const std::size_t i = static_cast<std::size_t>(word);
    if (i >= health::kRecoveredCount) { return std::string(); }
    // Consent and a directory, both, or nothing is written - the crash handler's own
    // answer, so the Settings switch means the same thing for every report. A word met
    // before capture is armed (start-up, before the settings are read) waits for it.
    const std::uint64_t bit = 1ull << i;
    const std::string dir = activeCrashDir();
    if (dir.empty()) {
        if (!g_decided.load(std::memory_order_acquire)) { g_pending.fetch_or(bit, std::memory_order_acq_rel); }
        return std::string();
    }
    if ((g_filed.fetch_or(bit, std::memory_order_acq_rel) & bit) != 0) { return std::string(); }
    // THE ONCE-A-SESSION BIT STANDS FOR A REPORT THAT WAS WRITTEN (deep review of engine/stage4, batch A; docs/engine-stage4.md 6.31). It is taken above so that two
    // threads meeting one word file one report, and it is GIVEN BACK if the file does not get written: a reports folder that is briefly unwritable (a full disk,
    // a sync client's lock, a scanner) used to cost the word for the rest of the session, so the same fault met a minute later - folder recovered - was never
    // reported, against the rule that every handled fault is.
    const auto giveBack = [bit] { g_filed.fetch_and(~bit, std::memory_order_acq_rel); };   // (by value: the worker keeps its own copy)

    const std::string path = newReportPath(dir);
    const std::string text = renderIssueReport(word);
    if (offThread) { return writeOffThread(path, text, word, giveBack); }
    if (!writeReportFile(path, text)) {
        giveBack();
        return std::string();
    }
    diagLogf("issue report written - %s (recovered.%s)", path.c_str(), health::recoveredWord(word));
    g_newlyFiled.fetch_add(1u, std::memory_order_acq_rel);
    return path;
}

namespace {
// The (word, about) pairs filed this process. Leaked on purpose, as HookBox is: a writer that gives its pair back may run after main() has returned.
struct NamedBox {
    std::mutex mu;
    std::set<std::string> filed;
};
NamedBox& namedBox() {
    static NamedBox* const b = cascade::core::leakOnPurpose(new NamedBox());
    return *b;
}
bool aboutIsPlain(const std::string& about) {
    if (about.empty() || about.size() > kMaxAboutBytes) { return false; }
    for (const char c : about) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '.' || c == '_' || c == '+' || c == '-';
        if (!ok) { return false; }
    }
    return true;
}
}  // namespace

bool reasonNeedsUsageReporting(const std::string& reason) {
    return reason.rfind(std::string(kIssueReasonPrefix) + "pluginload - ", 0) == 0;
}

std::string fileNamedIssueReportOffThread(Recovered word, const std::string& about) {
    if (static_cast<std::size_t>(word) >= health::kRecoveredCount || !aboutIsPlain(about)) { return std::string(); }
    const std::string dir = activeCrashDir();
    if (dir.empty()) { return std::string(); }
    const std::string key = std::string(health::recoveredWord(word)) + "|" + about;
    {
        std::lock_guard<std::mutex> lk(namedBox().mu);
        if (namedBox().filed.size() >= kMaxNamedReports || !namedBox().filed.insert(key).second) { return std::string(); }
    }
    // (given back, as the word's bit is, when the file does not get written)
    const auto giveBack = [key] {
        std::lock_guard<std::mutex> lk(namedBox().mu);
        namedBox().filed.erase(key);
    };
    const std::string text = composeReport(issueReason(word) + " (" + about + ")", issueSignature(word, about.c_str()), /*withLog=*/false);
    return writeOffThread(newReportPath(dir), text, word, giveBack);
}

unsigned takeNewlyFiled() { return g_newlyFiled.exchange(0u, std::memory_order_acq_rel); }

void filePendingIssueReports() {
    // THIS CALL IS THE START-UP DECISION (and every later switch of Diagnostics asks it again): capture off means the words met before it are forgotten, not kept for a later ON.
    g_decided.store(true, std::memory_order_release);
    if (activeCrashDir().empty()) {
        g_pending.store(0ull, std::memory_order_release);
        return;
    }
    const std::uint64_t bits = g_pending.exchange(0ull, std::memory_order_acq_rel);
    for (std::size_t i = 0; i < health::kRecoveredCount; ++i) {
        if ((bits & (1ull << i)) != 0) { fileIssueReport(static_cast<Recovered>(i)); }
    }
}

void discardPendingIssueReports() {
    g_decided.store(true, std::memory_order_release);
    g_pending.store(0ull, std::memory_order_release);
}

void resetIssueReportsForTest() {
    g_flushDeadlineMs.store(0, std::memory_order_release);
    g_filed.store(0ull, std::memory_order_release);
    g_pending.store(0ull, std::memory_order_release);
    g_decided.store(false, std::memory_order_release);
    g_newlyFiled.store(0u, std::memory_order_release);
    std::lock_guard<std::mutex> lk(namedBox().mu);
    namedBox().filed.clear();
}

}  // namespace cascade::core::issue
