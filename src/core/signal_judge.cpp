// signal_judge.cpp - see signal_judge.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/signal_judge.hpp"

#include <algorithm>
#include <cmath>

namespace cascade::core::signal {

void SignalLook::clear() {
    entries_.clear();
    n_ = 0;
    spanHz_ = 0.0;
}

void SignalLook::addStep(const float* binsDb, std::size_t n, double centreHz, double spanHz) {
    if (binsDb == nullptr || n < 16 || !(spanHz > 0.0) || !std::isfinite(centreHz)) { return; }
    if (!entries_.empty() && (n != n_ || std::fabs(spanHz - spanHz_) > 1.0)) { return; }   // one geometry per look
    const double binHz = spanHz / static_cast<double>(n);
    const double firstHz = centreHz - spanHz / 2.0 + binHz / 2.0;
    // THE FLOOR of this frame: the 20th percentile of the middle of it (first_sound.cpp scoreFrame reads its frames the same way).
    std::vector<float> levels;
    levels.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double off = std::fabs(firstHz + static_cast<double>(i) * binHz - centreHz);
        if (off <= 0.45 * spanHz && off > kDcHalfHz && std::isfinite(binsDb[i])) { levels.push_back(binsDb[i]); }
    }
    if (levels.size() < 16) { return; }
    const std::size_t k = levels.size() / 5;
    std::nth_element(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(k), levels.end());
    const float floorDb = levels[k];
    Entry e;
    e.centreHz = centreHz;
    e.rel.resize(n);
    for (std::size_t i = 0; i < n; ++i) { e.rel[i] = std::isfinite(binsDb[i]) ? binsDb[i] - floorDb : 0.0f; }
    if (entries_.empty()) {
        n_ = n;
        spanHz_ = spanHz;
    }
    entries_.push_back(std::move(e));
}

std::vector<float> SignalLook::background() const {
    const std::size_t n = n_;
    // THE RADIO'S OWN BACKGROUND: per offset from the centre, the 25th percentile over the centres. A station is at one frequency, so it is in the low quarter of
    // an offset's values only if it sits there in at most a quarter of the centres.
    std::vector<float> background(n, 0.0f);
    if (entries_.size() >= kMinStepsForBackground) {
        std::vector<float> column(entries_.size());
        const std::size_t q = entries_.size() / 4;
        for (std::size_t i = 0; i < n; ++i) {
            for (std::size_t s = 0; s < entries_.size(); ++s) { column[s] = entries_[s].rel[i]; }
            std::nth_element(column.begin(), column.begin() + static_cast<std::ptrdiff_t>(q), column.end());
            background[i] = column[q];
        }
    }
    return background;
}

Place SignalLook::at(double hz) const {
    Place out;
    if (entries_.empty()) { return out; }
    const double binHz = spanHz_ / static_cast<double>(n_);
    const std::vector<float> background = this->background();
    const std::size_t window = std::max<std::size_t>(3, static_cast<std::size_t>(std::lround(kWindowHz / binHz)));
    const double reach = kPlaceSlackHz + kWindowHz / 2.0;
    for (const Entry& e : entries_) {
        if (std::fabs(hz - e.centreHz) + reach > kUsableHalf * spanHz_) { continue; }
        out.judged = true;
        const double firstHz = e.centreHz - spanHz_ / 2.0 + binHz / 2.0;
        const std::size_t from = static_cast<std::size_t>(std::max(0.0, std::ceil((hz - reach - firstHz) / binHz)));
        const std::size_t to = static_cast<std::size_t>(std::max(0.0, std::floor((hz + reach - firstHz) / binHz)));
        for (std::size_t i = from; i + window <= to + 1 && i + window <= n_; ++i) {
            std::size_t usable = 0, above = 0;
            double power = 0.0;
            for (std::size_t k = i; k < i + window; ++k) {
                if (std::fabs(firstHz + static_cast<double>(k) * binHz - e.centreHz) <= kDcHalfHz) { continue; }   // the radio's own centre spike
                const float r = e.rel[k] - background[k];
                ++usable;
                if (r > kBinAboveDb) { ++above; }
                power += std::pow(10.0, static_cast<double>(r) / 10.0);
            }
            if (3 * usable < window || static_cast<double>(above) < kWindowFraction * static_cast<double>(usable)) { continue; }
            if (10.0 * std::log10(power / static_cast<double>(usable)) >= kSignalMinDb) { out.heard = true; }
        }
    }
    return out;
}

Finding SignalLook::finding() const {
    Finding out;
    out.steps = entries_.size();
    if (entries_.empty()) { return out; }
    const std::size_t n = n_;
    const double binHz = spanHz_ / static_cast<double>(n);
    out.backgroundKnown = entries_.size() >= kMinStepsForBackground;
    const std::vector<float> background = this->background();
    const std::size_t window = std::max<std::size_t>(3, static_cast<std::size_t>(std::lround(kWindowHz / binHz)));
    if (window >= n) { return out; }
    const double need = out.backgroundKnown ? kSignalMinDb : kLoneStepMinDb;
    double bestDb = -1.0e9;
    std::size_t bestStart = 0;
    std::size_t bestEntry = 0;
    std::vector<float> r(n);
    std::vector<int> bad(n + 1), above(n + 1);
    std::vector<double> power(n + 1);
    for (std::size_t s = 0; s < entries_.size(); ++s) {
        const Entry& e = entries_[s];
        const double firstHz = e.centreHz - spanHz_ / 2.0 + binHz / 2.0;
        bad[0] = above[0] = 0;
        power[0] = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            r[i] = e.rel[i] - background[i];
            const double off = std::fabs(firstHz + static_cast<double>(i) * binHz - e.centreHz);
            const bool usable = off <= kUsableHalf * spanHz_ && off > kDcHalfHz;
            bad[i + 1] = bad[i] + (usable ? 0 : 1);
            above[i + 1] = above[i] + (usable && r[i] > kBinAboveDb ? 1 : 0);
            power[i + 1] = power[i] + std::pow(10.0, static_cast<double>(r[i]) / 10.0);
        }
        for (std::size_t i = 0; i + window <= n; ++i) {
            if (bad[i + window] != bad[i]) { continue; }
            if (static_cast<double>(above[i + window] - above[i]) < kWindowFraction * static_cast<double>(window)) { continue; }
            const double db = 10.0 * std::log10((power[i + window] - power[i]) / static_cast<double>(window));
            if (db > bestDb) {
                bestDb = db;
                bestStart = i;
                bestEntry = s;
            }
        }
    }
    if (!(bestDb >= need)) { return out; }
    // Where it is: the run of bins around the best window that stands 3 dB or more over the floor.
    const Entry& e = entries_[bestEntry];
    const double firstHz = e.centreHz - spanHz_ / 2.0 + binHz / 2.0;
    const auto stands = [&](std::size_t i) {
        const double off = std::fabs(firstHz + static_cast<double>(i) * binHz - e.centreHz);
        return off <= kUsableHalf * spanHz_ && off > kDcHalfHz && (e.rel[i] - background[i]) > 3.0f;
    };
    std::size_t lo = bestStart;
    std::size_t hi = bestStart + window - 1;
    while (lo > 0 && stands(lo - 1)) { --lo; }
    while (hi + 1 < n && stands(hi + 1)) { ++hi; }
    out.heard = true;
    out.aboveFloorDb = bestDb;
    out.hz = firstHz + (static_cast<double>(lo) + static_cast<double>(hi)) / 2.0 * binHz;
    out.widthHz = static_cast<double>(hi - lo + 1) * binHz;
    return out;
}

Finding judgeFrame(const float* binsDb, std::size_t n, double centreHz, double spanHz) {
    SignalLook look;
    look.addStep(binsDb, n, centreHz, spanHz);
    return look.finding();
}

}  // namespace cascade::core::signal
