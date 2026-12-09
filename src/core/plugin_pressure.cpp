// plugin_pressure.cpp - the policy of plugin_pressure.hpp (lane TB1, 0.99.120). Pure: no clock, no thread, no plugin.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_pressure.hpp"

#include <algorithm>

namespace cascade::core {

const char* useReasonWord(UseReason r) {
    switch (r) {
        case UseReason::None: return "";
        case UseReason::OwnWindow: return "window open";
        case UseReason::MapPage: return "map page open";
        case UseReason::RadarScope: return "radar scope showing";
        case UseReason::PatchNode: return "patch node running";
        case UseReason::Speakers: return "playing audio";
        case UseReason::DecoderOutput: return "decoder output window open";
        case UseReason::Browser: return "browser connected";
        case UseReason::TextSink: return "wired to a Text sink";
        case UseReason::Standing: return "standing duty";
        case UseReason::Pinned: return "set to keep running";
        case UseReason::Recording: return "recording";
        case UseReason::Reader: return "read by another";
        case UseReason::Schedule: return "driven by a schedule";
        case UseReason::Keyed: return "holds a transmit key";
    }
    return "";
}

UseReason classifyUse(const PressureDecoder& d, const PressureConfig& cfg) {
    // The order is the order the words are given in a log line: what the person is looking at first.
    if (d.use.window) { return UseReason::OwnWindow; }
    if (d.use.mapPage) { return UseReason::MapPage; }
    if (d.use.radarScope && cfg.herdSignalsCount) { return UseReason::RadarScope; }
    if (d.use.patchNode) { return UseReason::PatchNode; }
    if (d.use.playingAudio) { return UseReason::Speakers; }
    if (d.use.decoderOutput && cfg.herdSignalsCount) { return UseReason::DecoderOutput; }
    if (d.use.browserSession && cfg.herdSignalsCount) { return UseReason::Browser; }
    if (d.use.textSink) { return UseReason::TextSink; }
    if (d.use.standing) { return UseReason::Standing; }
    if (d.recording) { return UseReason::Recording; }
    if (d.reader) { return UseReason::Reader; }
    if (d.scheduled) { return UseReason::Schedule; }
    if (d.keyed) { return UseReason::Keyed; }
    if (d.mode == PluginRun::Always && (cfg.pinnedAlwaysCounts || d.pinnedThisSession)) { return UseReason::Pinned; }
    return UseReason::None;
}

bool loadSampleShort(const PressureLoad& now, std::uint64_t previousDropped) {
    if (now.droppedTotal > previousDropped) { return true; }
    if (now.processorsForDecoders > 0u && now.busyWorkers > now.processorsForDecoders) { return true; }
    return false;
}

PluginPressurePolicy::PluginPressurePolicy(PressureConfig cfg) : cfg_(cfg) {}

bool PluginPressurePolicy::paused(const std::string& id) const {
    return std::any_of(paused_.begin(), paused_.end(), [&](const Paused& p) { return p.id == id; });
}

std::vector<std::string> PluginPressurePolicy::pausedIds() const {
    std::vector<std::string> out;
    out.reserve(paused_.size());
    for (const Paused& p : paused_) { out.push_back(p.id); }
    return out;
}

std::int64_t PluginPressurePolicy::roomAfterNowMs() const { return cfg_.roomAfterMs << backoffShift_; }

std::vector<PressureAction> PluginPressurePolicy::step(std::int64_t nowMs, const PressureLoad& load, const std::vector<PressureDecoder>& decoders) {
    std::vector<PressureAction> actions;
    const auto find = [&](const std::string& id) -> const PressureDecoder* {
        for (const PressureDecoder& d : decoders) {
            if (d.id == id) { return &d; }
        }
        return nullptr;
    };

    // 1. FORGET what no longer exists or what the user has stopped: a stop is the user's, and a removed plugin has nothing to wake.
    paused_.erase(std::remove_if(paused_.begin(), paused_.end(),
                                 [&](const Paused& p) {
                                     const PressureDecoder* d = find(p.id);
                                     return d == nullptr || d->mode == PluginRun::Stopped;
                                 }),
                  paused_.end());

    // 2. THE LOAD. The first reading of the counter is only a baseline. A short run survives a hole shorter than shortGapMs.
    const bool sample = haveDropped_ && loadSampleShort(load, lastDropped_);
    lastDropped_ = load.droppedTotal;
    haveDropped_ = true;
    if (sample) {
        if (shortSinceMs_ < 0) { shortSinceMs_ = nowMs; }
        lastShortMs_ = nowMs;
    } else if (shortSinceMs_ >= 0 && nowMs - lastShortMs_ >= cfg_.shortGapMs) {
        shortSinceMs_ = -1;
    }
    shortConfirmed_ = shortSinceMs_ >= 0 && nowMs - shortSinceMs_ >= cfg_.shortAfterMs && nowMs - lastShortMs_ < cfg_.shortGapMs;

    // The back-off is forgotten once a room wake has stayed up for the calm period.
    if (backoffShift_ > 0 && lastRoomWakeMs_ >= 0 && nowMs - lastRoomWakeMs_ >= cfg_.calmAfterMs) {
        backoffShift_ = 0;
        lastRoomWakeMs_ = -1;
    }

    // 3. A PAUSED PLUGIN THAT IS NOW IN USE WAKES AT ONCE, whatever the load and the settle pause: what the user is using is never starved.
    for (auto it = paused_.begin(); it != paused_.end();) {
        const PressureDecoder* d = find(it->id);
        if (d != nullptr && classifyUse(*d, cfg_) != UseReason::None) {
            actions.push_back({PressureStep::Wake, PressureWhy::NowInUse, it->id});
            it = paused_.erase(it);
            lastActionMs_ = nowMs;
        } else {
            ++it;
        }
    }

    // 4. SHORT: put ONE unused awake decoder to sleep, the most costly first (ties by id; an unknown cost, 0, last).
    const PressureDecoder* victim = nullptr;
    if (shortConfirmed_) {
        for (const PressureDecoder& d : decoders) {
            if (!d.awake || d.mode == PluginRun::Stopped || paused(d.id)) { continue; }
            if (classifyUse(d, cfg_) != UseReason::None) { continue; }
            if (victim == nullptr || d.costNs > victim->costNs || (d.costNs == victim->costNs && d.id < victim->id)) { victim = &d; }
        }
    }
    onlyInUseLeft_ = shortConfirmed_ && victim == nullptr;
    const bool settled = lastActionMs_ < 0 || nowMs - lastActionMs_ >= cfg_.settleMs;
    if (victim != nullptr && settled) {
        actions.push_back({PressureStep::Sleep, PressureWhy::Short, victim->id});
        paused_.push_back({victim->id, victim->costNs});
        lastActionMs_ = nowMs;
        // A sleep soon after a room wake means the room was not there: wait longer next time.
        if (lastRoomWakeMs_ >= 0 && nowMs - lastRoomWakeMs_ < cfg_.flapWindowMs) {
            backoffShift_ = std::min(backoffShift_ + 1, cfg_.maxBackoffShift);
            lastRoomWakeMs_ = -1;
        }
        return actions;
    }

    // 5. ROOM: nothing short for roomAfterNowMs, then ONE paused plugin wakes, the cheapest first, a settle pause apart.
    if (!shortConfirmed_ && !paused_.empty() && settled && lastShortMs_ >= 0 && nowMs - lastShortMs_ >= roomAfterNowMs() && actions.empty()) {
        auto cheapest = paused_.begin();
        for (auto it = paused_.begin(); it != paused_.end(); ++it) {
            if (it->costNs < cheapest->costNs || (it->costNs == cheapest->costNs && it->id < cheapest->id)) { cheapest = it; }
        }
        actions.push_back({PressureStep::Wake, PressureWhy::Room, cheapest->id});
        paused_.erase(cheapest);
        lastActionMs_ = nowMs;
        lastRoomWakeMs_ = nowMs;
    }
    return actions;
}

std::string pausedPluginSentence(const std::string& pluginName) {
    return pluginName + " is paused: this computer was short of processor time and nothing was using it. It starts again when you open it.";
}

}  // namespace cascade::core
