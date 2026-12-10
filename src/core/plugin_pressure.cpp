// plugin_pressure.cpp - the advisor of plugin_pressure.hpp (lane TB1, 0.99.120). Pure: no clock, no thread, no plugin, and nothing here ever acts on one.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_pressure.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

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

UseReason classifyUse(const PressureDecoder& d) {
    // The order is the order the words are given in a log line: what the person is looking at first.
    if (d.use.window) { return UseReason::OwnWindow; }
    if (d.use.mapPage) { return UseReason::MapPage; }
    if (d.use.radarScope) { return UseReason::RadarScope; }
    if (d.use.patchNode) { return UseReason::PatchNode; }
    if (d.use.playingAudio) { return UseReason::Speakers; }
    if (d.use.decoderOutput) { return UseReason::DecoderOutput; }
    if (d.use.browserSession) { return UseReason::Browser; }
    if (d.use.textSink) { return UseReason::TextSink; }
    if (d.use.standing) { return UseReason::Standing; }
    if (d.recording) { return UseReason::Recording; }
    if (d.reader) { return UseReason::Reader; }
    if (d.scheduled) { return UseReason::Schedule; }
    if (d.keyed) { return UseReason::Keyed; }
    if (d.mode == PluginRun::Always && d.pinnedThisSession) { return UseReason::Pinned; }
    return UseReason::None;
}

bool loadSampleShort(const PressureLoad& now, std::uint64_t previousDropped) {
    if (now.droppedTotal > previousDropped) { return true; }
    if (now.processorsForDecoders > 0u && now.busyWorkers > now.processorsForDecoders) { return true; }
    return false;
}

bool pinnedEarlier(const PressureDecoder& d) { return d.mode == PluginRun::Always && !d.pinnedThisSession; }

std::size_t Offer::unusedCount() const {
    return static_cast<std::size_t>(std::count_if(items.begin(), items.end(), [](const OfferItem& i) { return i.reason == UseReason::None; }));
}

PluginPressureAdvisor::PluginPressureAdvisor(PressureConfig cfg) : cfg_(cfg) {}

void PluginPressureAdvisor::hide() {
    shown_ = false;
    offer_.items.clear();
}

void PluginPressureAdvisor::setEnabled(bool on) {
    cfg_.enabled = on;
    if (!on) { hide(); }
}

void PluginPressureAdvisor::keepEverything() {
    if (!shown_) { return; }
    std::vector<std::string> ids;
    for (const OfferItem& i : offer_.items) {
        if (i.reason == UseReason::None) { ids.push_back(i.id); }
    }
    std::sort(ids.begin(), ids.end());
    declined_.push_back(std::move(ids));
    hide();
}

void PluginPressureAdvisor::closedThese() { hide(); }

OfferEvent PluginPressureAdvisor::step(std::int64_t nowMs, const PressureLoad& load, const std::vector<PressureDecoder>& decoders) {
    // THE LOAD. The first reading of the counter is only a baseline. A short run survives a hole shorter than shortGapMs.
    const bool sample = haveDropped_ && loadSampleShort(load, lastDropped_);
    lastDropped_ = load.droppedTotal;
    haveDropped_ = true;
    if (sample) {
        if (shortSinceMs_ < 0) { shortSinceMs_ = nowMs; }
        lastShortMs_ = nowMs;
    } else if (shortSinceMs_ >= 0 && nowMs - lastShortMs_ >= cfg_.shortGapMs) {
        shortSinceMs_ = -1;
    }
    shortConfirmed_ = shortSinceMs_ >= 0 && nowMs - lastShortMs_ < cfg_.shortGapMs && nowMs - shortSinceMs_ >= cfg_.shortAfterMs;

    // THE SHORTAGE IS OVER: the notice goes away by itself, and a later shortage may be offered again.
    if (!sample && lastShortMs_ >= 0 && nowMs - lastShortMs_ >= cfg_.endAfterMs) {
        offeredThisShortage_ = false;
        if (shown_) {
            hide();
            return OfferEvent::Withdrawn;
        }
    }

    // WHAT COULD BE OFFERED NOW: every running decoder the user has not stopped, unused ones first, each group costliest first (ties by id; an
    // unknown cost, 0, last in its group).
    Offer now;
    for (const PressureDecoder& d : decoders) {
        if (!d.awake || d.mode == PluginRun::Stopped) { continue; }
        OfferItem it;
        it.id = d.id;
        it.name = d.name;
        it.cpuPermille = d.cpuPermille;
        it.reason = classifyUse(d);
        // An AUTO plugin nothing wants goes dormant by itself in 30 s: not offered, and not hurried.
        if (it.reason == UseReason::None && d.mode != PluginRun::Always) { continue; }
        it.preTicked = it.reason == UseReason::None;
        it.pinnedEarlier = it.preTicked && pinnedEarlier(d);
        now.items.push_back(std::move(it));
    }
    std::sort(now.items.begin(), now.items.end(), [](const OfferItem& a, const OfferItem& b) {
        const bool au = a.reason == UseReason::None;
        const bool bu = b.reason == UseReason::None;
        if (au != bu) { return au; }
        if (a.cpuPermille != b.cpuPermille) { return a.cpuPermille > b.cpuPermille; }
        return a.id < b.id;
    });
    const std::size_t unused = now.unusedCount();
    onlyInUseLeft_ = shortConfirmed_ && unused == 0 && !now.items.empty();

    if (shown_) {
        // The list follows the plugins. With nothing unused left the notice has nothing to offer: it goes (and is not made again in this shortage).
        if (unused == 0) {
            hide();
            return OfferEvent::Withdrawn;
        }
        offer_ = std::move(now);
        return OfferEvent::None;
    }

    if (!cfg_.enabled || !shortConfirmed_ || offeredThisShortage_ || unused == 0) { return OfferEvent::None; }
    // The same plugins the user already said "keep" to this session are not news; a plugin that was not in that set is.
    std::vector<std::string> ids;
    for (const OfferItem& i : now.items) {
        if (i.reason == UseReason::None) { ids.push_back(i.id); }
    }
    std::sort(ids.begin(), ids.end());
    for (const std::vector<std::string>& d : declined_) {
        if (std::includes(d.begin(), d.end(), ids.begin(), ids.end())) { return OfferEvent::None; }
    }
    offer_ = std::move(now);
    shown_ = true;
    offeredThisShortage_ = true;
    return OfferEvent::Shown;
}

std::string encodeOffer(std::uint64_t serial, const Offer& offer) {
    std::string out = std::to_string(serial);
    for (const OfferItem& it : offer.items) {
        std::string name = it.name;
        for (char& c : name) {
            if (c == '\t' || c == '\n' || c == '\r') { c = ' '; }
        }
        out += '\n';
        out += it.id;
        out += '\t';
        out += name;
        out += '\t';
        out += it.preTicked ? '1' : '0';
        out += '\t';
        out += std::to_string(it.cpuPermille);
        out += '\t';
        out += std::to_string(static_cast<int>(it.reason));
        out += '\t';
        out += it.pinnedEarlier ? '1' : '0';
    }
    return out;
}

bool decodeOffer(const std::string& text, WireOffer& out) {
    out = WireOffer{};
    if (text.empty()) { return false; }
    std::size_t at = 0;
    bool first = true;
    while (at <= text.size()) {
        std::size_t end = text.find('\n', at);
        if (end == std::string::npos) { end = text.size(); }
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        if (first) {
            first = false;
            char* stop = nullptr;
            out.serial = std::strtoull(line.c_str(), &stop, 10);
            if (stop == line.c_str() || out.serial == 0) { return false; }
            continue;
        }
        std::vector<std::string> f;
        std::size_t a = 0;
        while (true) {
            const std::size_t t = line.find('\t', a);
            if (t == std::string::npos) { f.push_back(line.substr(a)); break; }
            f.push_back(line.substr(a, t - a));
            a = t + 1;
        }
        if (f.size() != 6 || f[0].empty()) { continue; }
        OfferItem it;
        it.id = f[0];
        it.name = f[1];
        it.preTicked = f[2] == "1";
        it.cpuPermille = static_cast<std::uint32_t>(std::strtoul(f[3].c_str(), nullptr, 10));
        const long r = std::strtol(f[4].c_str(), nullptr, 10);
        it.reason = (r >= 0 && r <= static_cast<long>(UseReason::Keyed)) ? static_cast<UseReason>(r) : UseReason::Pinned;
        it.pinnedEarlier = f[5] == "1";
        out.items.push_back(std::move(it));
    }
    return !out.items.empty();
}

std::string costWords(std::uint32_t cpuPermille) {
    if (cpuPermille == 0) { return "cost not measured"; }
    char buf[64];
    if (cpuPermille < 10) { return "less than 1 % of one processor"; }
    if (cpuPermille < 1000) {
        std::snprintf(buf, sizeof(buf), "about %u %% of one processor", (cpuPermille + 5u) / 10u);
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "about %.1f processors", static_cast<double>(cpuPermille) / 1000.0);
    return buf;
}

const char* offerTitle() { return "This computer is short of processor time."; }
const char* offerBody() {
    return "Some plugins that nothing is using are running and take processor time. Nothing changes unless you press a key. "
           "A plugin you close is only stopped, not removed: start it again from the plugin list.";
}
const char* offerUnusedHead() { return "Running, and nothing is using them"; }
const char* offerInUseHead() { return "In use"; }
const char* offerCloseKey() { return "Close these"; }
const char* offerKeepKey() { return "Keep everything running"; }

std::string offerItemNote(const OfferItem& it) {
    std::string s = costWords(it.cpuPermille);
    if (it.reason != UseReason::None) {
        s += ", in use: ";
        s += useReasonWord(it.reason);
    } else if (it.pinnedEarlier) {
        s += ", set to keep running";
    }
    return s;
}

}  // namespace cascade::core
