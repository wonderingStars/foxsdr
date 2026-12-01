// tour_counts.hpp - WHERE THE FIRST-LAUNCH TOUR'S COUNTS GO (0.99.118): into the usage ledger (core/health_events.hpp), and nowhere else. The tour's rules (tour_logic.hpp) hand their
// counts to an output and know nothing of reporting; the window gives that output these two functions. No Slint here, so tests/test_off_period_engine.cpp drives the real pair against the
// real engine's switches.
//
// WHAT IS COUNTED: that the tour was started, that it was finished, and at which step it was skipped (0 = the radio check, 1..8 the stops). Nothing else. THE LEDGER IS THE GATE: it keeps a
// count only while Usage reporting AND Diagnostics are on, and drops everything it holds when Usage reporting is switched off.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>

#include "tour_logic.hpp"

namespace foxsdr::slinttour {

// One count (Flow::Hooks::note). Never throws on a step that is not one: it counts nothing.
void countIntoUsageLedger(CountKind kind, int step);

// The ledger's counting period (Flow::Hooks::period): a new one begins whenever what was counted stops standing.
std::uint64_t usageCountingPeriod();

}  // namespace foxsdr::slinttour
