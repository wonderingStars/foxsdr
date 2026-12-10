// engine_plugin_pressure.cpp - THE "THIS COMPUTER IS SHORT" OFFER, THE ENGINE'S HALF (lane TB1, 0.99.120; the policy is core/plugin_pressure.hpp).
//
// THE PROGRAM NEVER CLOSES, SLEEPS OR STOPS A PLUGIN BECAUSE PROCESSORS ARE SHORT. Once an engine pass (four times a second at most) this reads the decoder
// threads' state and the plugins' use, hands them to the advisor, and publishes what it answers as one fact (fact.pluginPressure) for both windows to draw.
// The ONLY thing that closes a plugin is FOXAPP_OP_PLUGIN_PRESSURE "close these", sent by a person's key, and it goes through the plugin's own STOP
// (setPluginStopped: the stored state, startable again from the plugin list). Nothing here is sent anywhere, and nothing is added to the plugin interface.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cstdlib>
#include <thread>

#include "core/diag_log.hpp"
#include "core/plugin_pressure.hpp"
#include "engine/engine.hpp"

namespace cascade::engine {

using cascade::core::PluginRun;

namespace {

// A bounded run's stand-in for a short computer (FOXSDR_TEST_PRESSURE_SHORT=1): the dropped-stream counter rises at every reading. Never set in the product.
bool pressureStandInRequested() {
    static const bool on = [] {
        const char* s = std::getenv("FOXSDR_TEST_PRESSURE_SHORT");
        return s != nullptr && s[0] == '1';
    }();
    return on;
}

constexpr std::int64_t kPressureReadEveryMs = 250;
constexpr std::int64_t kPressureCostWindowMs = 1000;   // a cost rate is taken over at least this long

}  // namespace

void Engine::updatePluginPressure(std::int64_t nowMs, const std::string& playingKey, std::size_t browserSessions) {
    // A window-less host has nobody to offer to (and there AUTO is pinned: nothing is "unused" there).
    if (!frontEndPresent()) { return; }
    if (pressureLastMs_ >= 0 && nowMs - pressureLastMs_ < kPressureReadEveryMs) { return; }
    pressureLastMs_ = nowMs;
    pressureAdvisor_.setEnabled(!pluginPressureOfferOff_);

    // THE LOAD: the decoder threads' own state (core::PluginRunner::iqWorkerStates, DT2), summed over every radio's runner. A runner whose lock the DSP
    // thread held answers false (bounded wait): then this pass has no reading and the advisor is not stepped.
    cascade::core::PressureLoad load;
    bool haveLoad = false;
    if (testHooks_.pressureLoad != nullptr && testHooks_.pressureLoad(load)) {
        haveLoad = true;
    } else {
        pressureRows_.clear();
        bool all = true;
        std::vector<cascade::core::PluginRunner::IqWorkerState> rows;
        forEachRunner([&](const cascade::core::PluginRunner& r) {
            rows.clear();
            if (!r.iqWorkerStates(rows)) {
                all = false;
                return;
            }
            for (auto& w : rows) { pressureRows_.push_back(std::move(w)); }
        });
        if (all) {
            haveLoad = true;
            for (const auto& w : pressureRows_) {
                load.droppedTotal += w.shedFrames;
                if (w.ownThread && w.queueFill >= 0.5) { ++load.busyWorkers; }
            }
            const unsigned hc = std::thread::hardware_concurrency();
            load.processorsForDecoders = hc > 1u ? hc - 1u : 0u;   // (the DSP thread has one)
            if (pressureStandInRequested()) {
                static std::uint64_t made = 0;
                made += 1000u;
                load.droppedTotal += made;
            }
        }
    }
    if (!haveLoad) { return; }

    // THE COST OF EACH DECODER: its worker's time inside process() over the last second or more, as thousandths of one processor.
    for (const auto& w : pressureRows_) {
        PressureCost& m = pressureCost_[w.key];
        if (m.atMs == 0 || w.costNs < m.costNs) {   // first look, or the instance was rebuilt (its totals started again)
            m.costNs = w.costNs;
            m.atMs = nowMs;
            m.permille = 0;
        } else if (nowMs - m.atMs >= kPressureCostWindowMs) {
            const std::uint64_t perMille = (w.costNs - m.costNs) / static_cast<std::uint64_t>((nowMs - m.atMs) * 1000);   // ns / (ms * 1000) = thousandths
            m.permille = static_cast<std::uint32_t>(std::min<std::uint64_t>(perMille, 100000u));
            m.costNs = w.costNs;
            m.atMs = nowMs;
        }
    }

    // THE DECODERS: every loaded decoder the user has not stopped and the guard has not switched off, with what is using it.
    std::vector<cascade::core::PressureDecoder> decoders;
    const std::vector<cascade::core::LoadedPlugin>& plugins = pluginHost_.plugins();
    for (std::size_t i = 0; i < plugins.size() && i < apiPluginKeys_.size() && i < apiPluginIds_.size(); ++i) {
        const cascade::core::LoadedPlugin& p = plugins[i];
        if (!p.loaded || (p.decoder == nullptr && p.iqDecoder == nullptr && p.imageDecoder == nullptr)) { continue; }
        const std::string& key = apiPluginKeys_[i];
        const std::string& id = apiPluginIds_[i];
        if (key.empty() || id.empty()) { continue; }
        const PluginRun mode = pluginRunModeById(id);
        if (mode == PluginRun::Stopped || pluginIsQuarantinedId(id)) { continue; }
        const auto life = pluginLife_.find(id);
        const bool woken = mode == PluginRun::Always || (life != pluginLife_.end() && life->second.running);
        const bool asleep = std::find(pluginDormantIds_.begin(), pluginDormantIds_.end(), id) != pluginDormantIds_.end();
        cascade::core::PressureDecoder d;
        d.id = id;
        d.name = p.name;
        d.awake = woken && !asleep;
        d.mode = mode;
        d.pinnedThisSession = pluginPinnedThisSession_.count(id) != 0;
        d.use = pluginUseOfKeyed(p, key, id, playingKey, browserSessions);
        // What the plugin interface cannot tell the host stays false and is said so in the notes: a plugin writing its own file, or an outside program
        // reading its text over the program interface, shows no signal. The offer only ever LISTS; the person decides.
        d.keyed = (transmitter_.pluginKeyRequested() || transmitter_.pluginKeyed()) && txKeyedKey_ == key;
        if (const auto c = pressureCost_.find(key); c != pressureCost_.end()) { d.cpuPermille = c->second.permille; }
        decoders.push_back(std::move(d));
    }

    const cascade::core::OfferEvent ev = pressureAdvisor_.step(nowMs, load, decoders);
    if (ev == cascade::core::OfferEvent::Shown) {
        ++pressureSerial_;
        const cascade::core::Offer* o = pressureAdvisor_.offer();
        cascade::core::diagLogf("plugin: the computer is short of processor time; offered to close %zu plugin(s) nothing is using (nothing was closed)",
                                o != nullptr ? o->unusedCount() : std::size_t{0});
    } else if (ev == cascade::core::OfferEvent::Withdrawn) {
        cascade::core::diagLogf("plugin: the offer to close plugins went away by itself (nothing was closed)");
    }
    const cascade::core::Offer* o = pressureAdvisor_.offer();
    pressureFact_ = o != nullptr ? cascade::core::encodeOffer(pressureSerial_, *o) : std::string();
}

std::int32_t Engine::pluginPressureOp(std::int64_t what, std::int64_t serial, const std::string& ids) {
    if (what == 3 || what == 4) {   // the setting: 3 = do NOT offer
        const bool off = what == 3;
        if (off == pluginPressureOfferOff_) { return FOXAPI_NO_CHANGE; }
        pluginPressureOfferOff_ = off;
        pressureAdvisor_.setEnabled(!off);
        if (off) { pressureFact_.clear(); }
        return FOXAPI_OK;
    }
    const cascade::core::Offer* o = pressureAdvisor_.offer();
    if (o == nullptr || serial != static_cast<std::int64_t>(pressureSerial_)) { return FOXAPI_NO_CHANGE; }   // the offer this answers has gone
    if (what == 2) {
        pressureAdvisor_.keepEverything();
        pressureFact_.clear();
        cascade::core::diagLogf("plugin: the user chose to keep everything running");
        return FOXAPI_OK;
    }
    // CLOSE THESE: only ids the offer holds; each through the plugin's own STOP. A list naming anything else stops nothing else.
    std::vector<std::string> wanted;
    std::size_t at = 0;
    while (at <= ids.size()) {
        std::size_t end = ids.find('\n', at);
        if (end == std::string::npos) { end = ids.size(); }
        std::string one = ids.substr(at, end - at);
        at = end + 1;
        if (!one.empty() && one.back() == '\r') { one.pop_back(); }
        if (!one.empty()) { wanted.push_back(std::move(one)); }
    }
    std::vector<std::string> keys;   // (copied: stopping a plugin changes the lists these index)
    for (const cascade::core::OfferItem& item : o->items) {
        if (std::find(wanted.begin(), wanted.end(), item.id) == wanted.end()) { continue; }
        for (std::size_t i = 0; i < apiPluginIds_.size() && i < apiPluginKeys_.size(); ++i) {
            if (apiPluginIds_[i] == item.id) {
                keys.push_back(apiPluginKeys_[i]);
                break;
            }
        }
    }
    for (const std::string& key : keys) {
        cascade::core::diagLogf("plugin: %s closed at the user's request (the computer was short of processor time)", key.c_str());
        setPluginStopped(key, true);
    }
    pressureAdvisor_.closedThese();
    pressureFact_.clear();
    return FOXAPI_OK;
}

}  // namespace cascade::engine
