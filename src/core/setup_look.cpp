// setup_look.cpp - see setup_look.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_look.hpp"

#include "core/config.hpp"
#include "core/window_handover.hpp"

namespace cascade::core::setup {

bool saveUiLookToFile(const std::string& configPath, Look look) {
    if (configPath.empty()) { return false; }
    AppConfig cfg;
    std::string err;
    if (!ConfigStore::load(configPath, cfg, err)) { cfg = AppConfig{}; err.clear(); }   // a new profile has no file yet
    cfg.uiLook = lookWord(look);
    return ConfigStore::save(configPath, cfg, err);
}

LookResult setLook(Look look, const LookPorts& p) {
    LookResult r;
    r.look = look;
    r.classic = look == Look::Classic;
    // store 1
    if (p.saveUiLook) {
        r.uiLookSaved = p.saveUiLook(look);
    } else if (!p.configPath.empty()) {
        r.uiLookSaved = saveUiLookToFile(p.configPath, look);
    }
    // store 2: SV1's writer, told EVERY look
    r.viewBound = static_cast<bool>(p.saveViewChoice);
    if (r.viewBound) { r.viewSaved = p.saveViewChoice(look); }
    // store 3
    if (!p.configPath.empty()) {
        if (p.saveWindowChoice) {
            r.windowSaved = p.saveWindowChoice(p.configPath, r.classic);
        } else {
            r.windowSaved = handover::writeChoice(p.configPath, r.classic ? handover::Window::Legacy : handover::Window::New);
        }
    }
    return r;
}

bool lookStoresAgree(Look look, const LookStores& s) {
    if (s.uiLook != lookWord(look)) { return false; }
    if (s.simple >= 0 && (s.simple == 1) != (look == Look::Simple)) { return false; }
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
