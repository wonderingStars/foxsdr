// tour_counts.cpp - see tour_counts.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "tour_counts.hpp"

#include "core/health_events.hpp"

namespace foxsdr::slinttour {

namespace health = cascade::core::health;

static_assert(kStops == health::kTourLastSkipStep, "the tour's stops and the ledger's skip steps are the same eight");

void countIntoUsageLedger(CountKind kind, int step) {
    switch (kind) {
        case CountKind::Started: health::noteTourStarted(); return;
        case CountKind::Finished: health::noteTourFinished(); return;
        case CountKind::Skipped: health::noteTourSkipped(step); return;
    }
}

std::uint64_t usageCountingPeriod() { return health::globalLedger()->countingPeriod(); }

}  // namespace foxsdr::slinttour
