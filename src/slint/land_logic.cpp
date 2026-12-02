// land_logic.cpp - see land_logic.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "land_logic.hpp"

#include "core/plugin_abi.h"

namespace foxsdr::slintkit {

bool hasOwnPage(std::uint32_t caps) {
    return (caps & (CASCADE_CAP_PANEL | CASCADE_CAP_INSTRUMENT | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE)) != 0u;
}

bool hasOwnPageForOutput(std::uint32_t caps) {
    return (caps & (CASCADE_CAP_PANEL | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE)) != 0u;
}

bool writesLines(std::uint32_t caps) {
    return (caps & (CASCADE_CAP_DECODER | CASCADE_CAP_IQ_DECODER)) != 0u;
}

LandKind landKindFor(std::uint32_t caps) {
    // the order of the Fitted modules SHOW key (KitPublisher::showModule): panel, instrument, picture, map
    if ((caps & CASCADE_CAP_PANEL) != 0u) { return LandKind::Panel; }
    if ((caps & CASCADE_CAP_INSTRUMENT) != 0u) { return LandKind::Instrument; }
    if ((caps & CASCADE_CAP_IMAGE_DECODER) != 0u) { return LandKind::Image; }
    if ((caps & CASCADE_CAP_TRACK_SOURCE) != 0u) { return LandKind::Map; }
    if (writesLines(caps)) { return LandKind::Output; }
    return LandKind::Module;
}

bool presetOpensOutput(std::uint32_t caps, std::uint32_t presetFlags) {
    return writesLines(caps) && (!hasOwnPageForOutput(caps) || (presetFlags & CASCADE_PRESET_SHOW_TEXT_OUTPUT) != 0u);
}

bool frontIsPluginsOwn(int pageKind, const std::string& pageFile, const std::string& outputFilter, const std::string& file, const std::string& name) {
    if (pageKind == 1) { return !outputFilter.empty() && outputFilter == name; }
    if (pageKind == 2 || pageKind == 3 || pageKind == 4 || pageKind == 5 || pageKind == 7) { return !file.empty() && pageFile == file; }
    return false;
}

std::vector<const DecoderLine*> outputLines(const std::deque<DecoderLine>& ring, const std::string& filter) {
    std::vector<const DecoderLine*> out;
    for (const DecoderLine& l : ring) {
        if (filter.empty() || l.plugin == filter) { out.push_back(&l); }
    }
    return out;
}

std::vector<DecoderLine> lastLinesOf(const std::deque<DecoderLine>& ring, const std::string& name, std::size_t n) {
    std::vector<DecoderLine> out;
    for (auto it = ring.rbegin(); it != ring.rend() && out.size() < n; ++it) {
        if (it->plugin == name) { out.push_back(*it); }
    }
    std::vector<DecoderLine> oldestFirst(out.rbegin(), out.rend());
    return oldestFirst;
}

void LandLedger::pressed(const std::string& file, std::int64_t nowMs) {
    if (!file.empty()) { entries_[file] = nowMs; }
}

bool LandLedger::take(const std::string& file, bool ready, std::int64_t nowMs) {
    const auto it = entries_.find(file);
    if (it == entries_.end()) { return false; }
    if (nowMs - it->second > kExpiryMs) { entries_.erase(it); return false; }
    if (!ready) { return false; }
    entries_.erase(it);
    return true;
}

std::vector<std::string> LandLedger::pending() const {
    std::vector<std::string> out;
    for (const auto& kv : entries_) { out.push_back(kv.first); }
    return out;
}

}  // namespace foxsdr::slintkit
