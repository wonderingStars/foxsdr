// plugin_pressure.cpp - STUB of the offer half (lane TB1); the signal and load rules below are the real ones. Replaced in the next commit.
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

bool pinnedEarlier(const PressureDecoder&) { return false; }
std::size_t Offer::unusedCount() const { return 0; }
PluginPressureAdvisor::PluginPressureAdvisor(PressureConfig cfg) : cfg_(cfg) {}
OfferEvent PluginPressureAdvisor::step(std::int64_t, const PressureLoad&, const std::vector<PressureDecoder>&) { return OfferEvent::None; }
void PluginPressureAdvisor::keepEverything() {}
void PluginPressureAdvisor::closedThese() {}
void PluginPressureAdvisor::hide() {}
std::string costWords(std::uint32_t) { return ""; }
const char* offerTitle() { return ""; }
const char* offerBody() { return ""; }
const char* offerUnusedHead() { return ""; }
const char* offerInUseHead() { return ""; }
const char* offerCloseKey() { return ""; }
const char* offerKeepKey() { return ""; }
std::string offerItemNote(const OfferItem&) { return ""; }

}  // namespace cascade::core
