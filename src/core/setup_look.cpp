// setup_look.cpp - see setup_look.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_look.hpp"

#include "core/config.hpp"
#include "core/window_handover.hpp"
#include "core/window_mode_store.hpp"

namespace cascade::core::setup {

bool saveUiLookToFile(const std::string& configPath, Look look) {
    if (configPath.empty()) { return false; }
    AppConfig cfg;
    std::string err;
    if (!ConfigStore::load(configPath, cfg, err)) { cfg = AppConfig{}; err.clear(); }   // a new profile has no file yet
    cfg.uiLook = lookWord(look);
    return ConfigStore::save(configPath, cfg, err);
}

// THE ONE RULE LIVES IN windowmode::setMode (core/window_mode_store.hpp, lane MS1): this is a thin call into it, the setup's way of handing it the three stores (0.99.121 join, 14 Dec 2026, decision of the
// main session - the owner can overrule it). Simple and Standard tell SV1's writer (Simple on, Standard off); the Classic (Legacy) choice leaves the Simple memory as it was, so a later return to the new
// window opens the face the person had. For Classic `viewSaved` is true when a writer is bound: there was nothing to write, and that is not a failure.
LookResult setLook(Look look, const LookPorts& p) {
    namespace wm = cascade::core::windowmode;
    LookResult r;
    r.look = look;
    r.classic = look == Look::Classic;
    r.viewBound = static_cast<bool>(p.saveViewChoice);
    r.viewSaved = r.viewBound && r.classic;
    wm::StorePorts ports;
    // store 1
    if (p.saveUiLook) {
        ports.setUiLook = [&](const std::string&) { r.uiLookSaved = p.saveUiLook(look); };
    } else if (!p.configPath.empty()) {
        ports.setUiLook = [&](const std::string&) { r.uiLookSaved = saveUiLookToFile(p.configPath, look); };
    }
    // store 2: SV1's writer, told Simple (on) and Standard (off); setMode does not call it for Classic
    if (r.viewBound) { ports.setSimple = [&](bool simple) { r.viewSaved = p.saveViewChoice(simple ? Look::Simple : Look::Standard); }; }
    // store 3
    if (!p.configPath.empty()) {
        ports.setWindowChoice = [&](handover::Window w) {
            if (p.saveWindowChoice) {
                r.windowSaved = p.saveWindowChoice(p.configPath, w == handover::Window::Legacy);
            } else {
                r.windowSaved = handover::writeChoice(p.configPath, w);
            }
        };
    }
    wm::setMode(look == Look::Simple ? wm::Face::Simple : look == Look::Standard ? wm::Face::Standard : wm::Face::Legacy, ports);
    return r;
}

bool lookStoresAgree(Look look, const LookStores& s) {
    if (s.uiLook != lookWord(look)) { return false; }
    // The Simple memory is free when Legacy is chosen (the Legacy choice leaves it as it was: a later return to the new window opens that face; core/window_mode_store.hpp agree()).
    if (look != Look::Classic && s.simple >= 0 && (s.simple == 1) != (look == Look::Simple)) { return false; }
    return s.legacy == (look == Look::Classic);
}

LookStores readLookStoresFromFiles(const std::string& configPath) {
    LookStores s;
    if (configPath.empty()) { return s; }
    AppConfig cfg;
    std::string err;
    if (ConfigStore::load(configPath, cfg, err)) { s.uiLook = cfg.uiLook; }
    s.legacy = handover::readChoice(configPath) == handover::Window::Legacy;
    return s;
}

}  // namespace cascade::core::setup
