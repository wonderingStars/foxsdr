// run_mark.hpp - THE RUN'S OWN SHORT RECORD OF HOW IT WAS ENDING, beside the settings file (lane E26).
//
// WHY. "This run ended cleanly" used to be one field, telemetryCleanExit, inside config.json, and it reached the disk only through the LAST of the
// teardown's settings saves. That save is queued behind the final-state save and the two share one bound (ConfigWriter::kSaveBound, 1500 ms): a disk,
// an antivirus or a cloud-sync folder that held config.json past it lost the mark, the process then ended with code 0, the sentinel judged that clean
// and wrote nothing, and the next start counted a run the person had ended normally as an unexplained exit.
//
// WHAT THIS IS. A second, tiny file, "<settings file>.run", appended to - never rewritten - so no late write can put an older state over a newer one:
//
//     foxsdr-run 1
//     <session start, epoch seconds> quit-asked       the person (or the program for them) asked the run to end
//     <session start> clean                           the last third-party code is gone: the same moment as the settings' own mark
//     <session start> save-bound                      the last settings save did not land within its bound
//     <session start> quit-bound                      the quit did not finish within its bound and the program ended itself
//     <session start> session-ending                  Windows said it was ending the session (WM_ENDSESSION)
//
// WHAT IT NEVER DOES. `clean` is written no earlier than the settings' own clean mark: after the plugins are released. So a crash, a kill or a freeze
// anywhere before it still leaves the run unclean. `quit-asked` does not make a run clean; it only lets the next start say WHY it cannot tell more.
// A line counts only for the run whose start it names (config.json's telemetrySessionStarted), so a record left by another run says nothing.
//
// BOUNDED. Every write runs on a worker and is waited for at most kMarkBound; a disk that does not answer costs that and no more.
//
// NOT SENT. The file never leaves the computer. What the next start concludes from it goes into the same bare counters as before (core/exit_cause.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_RUN_MARK_HPP
#define CASCADE_CORE_RUN_MARK_HPP

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace cascade::core::runmark {

enum class Word { QuitAsked, Clean, SaveBound, QuitBound, SessionEnding };

// What one run's lines said.
struct State {
    bool quitAsked = false;
    bool clean = false;
    bool saveBound = false;
    bool quitBound = false;
    bool sessionEnding = false;
};

// THE SETTINGS' CLEAN-EXIT MARKER AS THE NEXT START READS IT: ended when the settings file says so, or when the run's record says it finished
// closing - the file's own mark rides on the teardown's last save, which a slow disk can lose.
inline bool endedCleanly(bool settingsSayEnded, const State& record) { return settingsSayEnded || record.clean; }

// "<configPath>.run"; empty for an empty path (a hermetic run keeps no record).
std::string pathFor(const std::string& configPath);

// The words the file's lines carry.
const char* wordText(Word w);

// What the file at `path` says about the run that began at `started`. Nothing for a missing or unreadable file, or for started == 0 (an older
// build's run, which wrote no start): every flag false.
State read(const std::string& path, std::uint64_t started);

// THE WRITER of this process's record. One per process (global()); safe from any thread.
class Writer {
public:
    // The longest any one write of the record is waited for. Spent on the teardown path by `quit-asked`, `clean` and `save-bound`
    // (HangWatchdog::kShutdownBoundedWaitsMs charges all three; tests/test_shutdown_budget.cpp).
    static constexpr std::chrono::milliseconds kMarkBound{250};

    Writer();
    ~Writer();
    Writer(const Writer&) = delete;
    Writer& operator=(const Writer&) = delete;

    // A run begins: the file is started afresh for it. False when it did not land within the bound (the run goes on).
    bool arm(const std::string& path, std::uint64_t started);
    // The run's record is complete: later notes do nothing.
    void disarm();
    bool armed() const;
    // Appends one line, once (a second note of the same word does nothing and answers true). False when not armed, or when the line did not
    // land within `wait`.
    bool note(Word w, std::chrono::milliseconds wait = kMarkBound);

    static Writer& global();

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace cascade::core::runmark

#endif  // CASCADE_CORE_RUN_MARK_HPP
