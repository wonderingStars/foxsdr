// plugin_pressure_text.cpp - see plugin_pressure_text.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_pressure_text.hpp"

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::pressure_text {

using cascade::i18n::tr;

std::string title() { return tr("This computer is short of processor time."); }
std::string body() {
    return tr("Some plugins that nothing is using are running and take processor time. Nothing changes unless you press a key. "
              "A plugin you close is only stopped, not removed: start it again from the plugin list.");
}
std::string unusedHead() { return tr("Running, and nothing is using them"); }
std::string inUseHead() { return tr("In use"); }
std::string closeKey() { return tr("Close these"); }
std::string keepKey() { return tr("Keep everything running"); }
std::string settingLabel() { return tr("Do not offer to close plugins when the computer is short"); }

std::string cost(std::uint32_t cpuPermille) {
    std::string out;
    if (cpuPermille == 0) { return tr("cost not measured"); }
    if (cpuPermille < 10) {
        cascade::core::formatUtf8(out, tr("less than %u %% of one processor"), 1u);
    } else if (cpuPermille < 1000) {
        cascade::core::formatUtf8(out, tr("about %u %% of one processor"), (cpuPermille + 5u) / 10u);
    } else {
        cascade::core::formatUtf8(out, tr("about %.1f processors"), static_cast<double>(cpuPermille) / 1000.0);
    }
    return out;
}

namespace {
std::string reasonWord(UseReason r) {
    switch (r) {
        case UseReason::OwnWindow: return tr("window open");
        case UseReason::MapPage: return tr("map page open");
        case UseReason::RadarScope: return tr("radar scope showing");
        case UseReason::PatchNode: return tr("patch node running");
        case UseReason::Speakers: return tr("playing audio");
        case UseReason::DecoderOutput: return tr("decoder output window open");
        case UseReason::Browser: return tr("browser connected");
        case UseReason::TextSink: return tr("wired to a Text sink");
        case UseReason::Standing: return tr("standing duty");
        case UseReason::Pinned: return tr("set to keep running");
        case UseReason::Keyed: return tr("holds a transmit key");
        // Recording, Reader and Schedule are never raised by the engine today (the plugin interface cannot say them); if one arrives it is still "in use".
        case UseReason::None:
        case UseReason::Recording:
        case UseReason::Reader:
        case UseReason::Schedule: break;
    }
    return std::string();
}
}  // namespace

std::string itemNote(const OfferItem& it) {
    std::string s = cost(it.cpuPermille);
    if (it.reason != UseReason::None) {
        const std::string why = reasonWord(it.reason);
        if (why.empty()) { return s + ", " + inUseHead(); }
        std::string line;
        cascade::core::formatUtf8(line, tr("in use: %s"), why.c_str());
        s += ", ";
        s += line;
    } else if (it.pinnedEarlier) {
        s += ", ";
        s += tr("set to keep running");
    }
    return s;
}

}  // namespace cascade::core::pressure_text
