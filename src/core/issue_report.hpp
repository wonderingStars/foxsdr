// issue_report.hpp - a report of something that went wrong for the person and that the
// program carried on from, filed so that it reaches foxsdr.com the way a crash does.
//
// WHY (owner's rule, 2026-10-28: "if a user has an issue we need to know about it,
// regardless"). The crash feed carried crashes, freezes and sentinel endings - the ways
// the program STOPS. A fault the program handles never stopped it, so it never reached
// the feed: two Intel UHD machines had the graphics driver refuse a second OpenGL window
// through October 2026, the map "vanished" session after session, every page was folded
// inside the main window as designed, and the website saw nothing. The survey of
// 2026-10-28 found twenty-five more places like it. The health-event count
// (core/health_events.hpp, `recovered.<word>`) says HOW MANY installs met a fault; it
// cannot carry the log that says WHY, and it goes with usage reporting, not with
// Diagnostics.
//
// WHAT. One report per RECOVERED-FROM WORD per session (the vocabulary is the closed list
// in health_events.hpp, so an issue is a fixed word and a fixed sentence, never free
// text), written into the same reports folder as a crash report, under the same consent
// (the Diagnostics switch: crash_handler.hpp activeCrashDir), and carried by the same
// uploader (core/crash_upload.cpp) to the same endpoint, where it is listed as a fault the
// application SURVIVED - never as a death, never in a fix's regression count, never as an
// alert of a crash. Its shape is the freeze report's minus the stacks: a header, the
// application context, the process uptime and the recent log. The log is the point: for
// the refused window it carries the GLFW line with the driver's Win32 error code.
//
// Once a session per word: the words that repeat by themselves (a ring that overflows
// overflows again) would otherwise file a report a minute, and the uploader's own limits
// (one of a signature a day, five a day) would then spend the day's budget on one word.
// The SIGNATURE is the word alone, so every install's report of one issue is one row on
// the feed, across versions, with the reports counted under it.
//
// Filed from health_events.cpp wherever a recovered-from word is counted, and from
// nowhere else: a new issue is a new word there, which the tests already hold to
// PRIVACY.md, the Worker and the survey of counting sites. Never from a fault handler:
// every caller is a healthy thread, and this allocates and takes the log ring's lock.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_ISSUE_REPORT_HPP
#define CASCADE_CORE_ISSUE_REPORT_HPP

#include <chrono>
#include <functional>
#include <string>

#include "core/health_events.hpp"

namespace cascade::core::issue {

// The fixed sentence for a word: what happened, in the person's terms, and what the
// program did about it. One per word of health::Recovered; a word without one fails
// tests/test_issue_report.cpp.
const char* issueSentence(health::Recovered word);

// The report's `reason:` line: kIssueReasonPrefix (crash_handler.hpp), the word, " - ",
// the sentence. Fixed words and a fixed sentence - nothing from the machine.
std::string issueReason(health::Recovered word);

// The report's `signature:`: sixteen upper-case hex digits derived from the word alone,
// so one issue is one row on the feed whatever the version, machine or time.
std::string issueSignature(health::Recovered word);

// THE SAME, WITH A DETAIL (0.99.118): the word and one more fixed word, hashed over "issue|<word>|<detail>". Only the thread-wedge report has one: the inventory's own
// name of the stuck thread ("dsp", "device-scan"; core/thread_beats.hpp), so a wedge of one thread is a different issue from a wedge of another. Never a number, a path
// or anything from the machine. An empty or null detail gives the word's own signature.
std::string issueSignature(health::Recovered word, const char* detail);

// The whole report text as it would be filed now: the header (issueReportFieldNames in
// core/diag_report.hpp), the application context, the process block and the recent log.
std::string renderIssueReport(health::Recovered word);

// Files the report for `word` into activeCrashDir(), once per word per process. Returns
// the path written, or empty: capture is off (no directory, or Diagnostics off), this word
// was already filed this session, or the file could not be written. Never throws.
std::string fileIssueReport(health::Recovered word);

// THE SAME, WITH THE FILE WRITE ON A WORKER, for a caller that must not wait on a disk (the engine's control pass: freeze FA0B39E3 sat in this function's
// ofstream). The gates and the once-a-session bit are the same and are decided on the caller; the text is rendered on the caller (memory only: the log ring);
// only the open, write and flush are the worker's. Returns the path the worker will write, or empty when refused (capture off, already filed). The worker logs
// "issue report written", counts it for takeNewlyFiled(), and when the file could not be written gives the once-a-session bit back, exactly as the synchronous
// call does. The file is written under a temporary name and renamed, so a sweep never sees a short report. The SHUTDOWN waits for writers in flight, a bounded time
// (flushWritesAtShutdown below): the teardown itself raises issues (CatStop, CloseLeak, ReaderLeak), and they must be on disk when the process ends. A writer still running
// after the bound is abandoned and touches nothing that is destroyed at exit.
std::string fileIssueReportOffThread(health::Recovered word);

// A REPORT THAT NAMES WHAT FAILED (0.99.119): the word and `about`, a few public words the program put together - for `pluginload`, the plugin's catalogue id, its
// version and a reason word of the loader's closed list. `about` may hold letters, digits, space, '.', '_', '+' and '-' only (so no path can be in it) and at most
// kMaxAboutBytes; anything else files nothing. The reason line is issueReason(word) with " (<about>)", the signature is issueSignature(word, about), and the report
// carries NO log lines: the log names plugin files and carries what plugins write. Once per (word, about) a session, and at most kMaxNamedReports a session so
// that a folder of broken plugins cannot spend the uploader's five a day, which a crash report needs. Same consent (activeCrashDir) and off-thread write as
// fileIssueReportOffThread; nothing is kept for later when capture is off.
inline constexpr std::size_t kMaxAboutBytes = 120;
inline constexpr unsigned kMaxNamedReports = 3;
std::string fileNamedIssueReportOffThread(health::Recovered word, const std::string& about);

// True for a report that may leave this machine only while Usage reporting is on as well as Diagnostics: it names an installed plugin. Asked by the sender
// (core/crash_upload.cpp), so a report written before Usage was switched off is not sent after.
bool reasonNeedsUsageReporting(const std::string& reason);

// THE BOUNDED FLUSH (review of fix/freezes, finding 3b): waits until every queued write has finished or `boundMs` has passed, whichever is first; true when none is out. The
// bound is ONE deadline for the process (the first call that finds a write out sets it; every call waits only until that instant), so the teardown pays at most kShutdownFlushWait
// however many places ask.
// Charged in HangWatchdog::kShutdownBoundedWaitsMs and tests/test_shutdown_budget.cpp.
constexpr std::chrono::milliseconds kShutdownFlushWait{250};
bool flushWritesAtShutdown(unsigned boundMs = static_cast<unsigned>(kShutdownFlushWait.count()));

// TEST SEAMS. The hook is called on the worker immediately before its file call (a test binds one that sleeps: a slow disk). waitForWritesForTest returns true
// when every queued write has finished within `ms`.
void setDiskHookForTest(std::function<void()> hook);
// (also tests only) called on the worker between the write of the temporary file and its rename to the final name.
void setBeforeRenameHookForTest(std::function<void()> hook);
bool waitForWritesForTest(unsigned ms);

// Files the reports of the words met BEFORE capture was armed - at start-up, before the
// settings are read (a watcher that did not start, a display notification refused). Called
// where the Diagnostics switch is applied (main.cpp, and the Settings page); a no-op when
// nothing is pending or capture is still off.
void filePendingIssueReports();

// THE WORDS MET WHILE CAPTURE WAS OFF ARE FORGOTTEN, NOT KEPT (0.99.115, brief 79: nothing from a switched-off period is ever sent). Called at both edges of the Diagnostics
// switch; `filePendingIssueReports` does the same when capture is off at the moment it is asked, so a word met before the start-up decision is filed only if the decision is ON.
void discardPendingIssueReports();

// How many reports were written since the last call - and then none, until the next is
// written. The window's frame loop asks (AppWindow::crashUploadPoll) and sweeps the
// reports folder when the answer is not zero, so an issue report is SENT IN THE SESSION
// THAT WROTE IT (0.99.101) rather than at the next start: a person who met a fault and
// never opened FoxSDR again was never heard from. Any thread may file; one thread asks.
unsigned takeNewlyFiled();

// Forgets which words were filed or are pending, and what was newly filed, so a test can
// file the same word again.
void resetIssueReportsForTest();

}  // namespace cascade::core::issue

#endif  // CASCADE_CORE_ISSUE_REPORT_HPP
