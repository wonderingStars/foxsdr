// exit_why.hpp - WHY an unclean exit is `unknown` (lane E26; the classes are core/exit_cause.hpp's). A closed list: each has one lifetime counter in
// config.json (`telemetryExitsWhy`) and one bare number in the usage report, `exits_why_<id>`. Its own small header so the settings can name the
// list without the rule's.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_EXIT_WHY_HPP
#define CASCADE_CORE_EXIT_WHY_HPP

#include <array>
#include <cstddef>
#include <cstdint>

namespace cascade::core {

enum class ExitWhy {
    Unread = 0,       // the evidence has not been read (yet, or the run ended before it was)
    DiagOff,          // Diagnostics were off, or were switched off before the evidence was read
    OldBuild,         // the run before was a build that did not record when it began
    NoEvidence,       // everything was read: no report, and no record of a quit
    Unreadable,       // the reports folder could not be read, or this run may not read it
    UnclearReport,    // a watcher report that does not say how the run ended
    QuitUnfinished,   // the quit had begun and the run ended before its clean mark
    QuitBound,        // the quit did not finish within its bound and the program ended itself
    kCount
};

inline constexpr std::size_t kExitWhyCount = static_cast<std::size_t>(ExitWhy::kCount);

using ExitWhyCounts = std::array<std::uint64_t, kExitWhyCount>;

// "unread", "diag_off", ...: the keys of config.json's `telemetryExitsWhy` and the ends of the report's `exits_why_` names.
inline const char* exitWhyId(ExitWhy w) {
    switch (w) {
        case ExitWhy::DiagOff: return "diag_off";
        case ExitWhy::OldBuild: return "old_build";
        case ExitWhy::NoEvidence: return "no_evidence";
        case ExitWhy::Unreadable: return "unreadable";
        case ExitWhy::UnclearReport: return "unclear_report";
        case ExitWhy::QuitUnfinished: return "quit_unfinished";
        case ExitWhy::QuitBound: return "quit_bound";
        case ExitWhy::Unread: break;
        case ExitWhy::kCount: break;
    }
    return "unread";
}

}  // namespace cascade::core

#endif  // CASCADE_CORE_EXIT_WHY_HPP
