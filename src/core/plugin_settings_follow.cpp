// plugin_settings_follow.cpp - see the header.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_settings_follow.hpp"

#include <algorithm>

namespace cascade::core {

namespace {

// THE RENAMES MADE BEFORE THERE WAS A RECORD. A FoxSDR that has this rule records a plugin's name every time it loads it, so a later
// rename needs nothing here. A plugin renamed in the very release this rule arrives with has no record to go by - its user's last run was
// an earlier FoxSDR - so its old name is written down. Official catalogue only (the id key of a plugin site's module is not these).
struct KnownRename {
    const char* id;
    const char* from;
};
constexpr KnownRename kKnownRenames[] = {
    // Drone Tracking (ble-advertising 0.5.0); up to 0.4.1 it was "Bluetooth LE Advertising".
    {"ble-advertising", "Bluetooth LE Advertising"},
};

bool listed(const std::vector<std::string>& names, const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

bool someOtherIdUsed(const PluginNameHistory& history, const std::string& id, const std::string& name) {
    for (const auto& [other, names] : history) {
        if (other != id && listed(names, name)) { return true; }
    }
    return false;
}

void remember(PluginNameHistory& history, const std::string& id, const std::string& name) {
    if (history.find(id) == history.end() && history.size() >= kMaxPluginNameIds) { return; }
    std::vector<std::string>& names = history[id];
    if (!names.empty() && names.back() == name) { return; }
    // A name come back to moves to the end: the end of the list is where the settings are.
    names.erase(std::remove(names.begin(), names.end(), name), names.end());
    names.push_back(name);
    while (names.size() > kMaxPluginNameHistory) { names.erase(names.begin()); }
}

}  // namespace

std::string pluginIdentityKey(const std::string& source, const std::string& id) {
    if (source.empty() || id.empty()) { return id; }
    return source + " " + id;  // (an address has no space in it, so no pair of one site and id reads as another's)
}

SettingsFollowPlan followPluginSettings(const PluginSettingsMap& settings, PluginNameHistory& history,
                                        const std::vector<PluginIdentity>& loaded, const std::vector<std::string>& loadedNames) {
    SettingsFollowPlan plan;
    // WHO EVER USED A NAME, AS IT STOOD BEFORE THIS SCAN. A plugin that takes a name in the same scan its owner leaves it has written
    // nothing under it yet, so it must not make the owner's own settings look shared.
    const PluginNameHistory before = history;
    for (const PluginIdentity& p : loaded) {
        if (p.id.empty() || p.name.empty() || p.name.size() > kMaxPluginNameBytes) { continue; }
        // The same id under two names at once: which is the rename? Neither is judged.
        const bool twoNames = std::any_of(loaded.begin(), loaded.end(), [&p](const PluginIdentity& q) { return q.id == p.id && q.name != p.name; });
        if (twoNames) { continue; }
        std::string from;
        bool known = false;  // `from` is a rename written down above, not one this install has watched
        const auto had = before.find(p.id);
        if (had != before.end() && !had->second.empty()) {
            from = had->second.back();
        } else {
            for (const KnownRename& r : kKnownRenames) {
                if (p.id == r.id) {
                    from = r.from;
                    known = true;
                }
            }
        }
        remember(history, p.id, p.name);
        if (from.empty() || from == p.name) { continue; }
        if (settings.find(from) == settings.end()) { continue; }  // nothing to carry
        if (settings.find(p.name) != settings.end()) { continue; }  // never over what is there
        const SettingsCarry carry{p.id, from, p.name};
        // A KNOWN RENAME HAS NO WATCHED EVIDENCE that the old name's settings are this plugin's, so a loaded plugin that is using the
        // name now is taken to own them.
        if (someOtherIdUsed(before, p.id, from) || (known && listed(loadedNames, from))) {
            plan.refused.push_back(carry);
            continue;
        }
        plan.carries.push_back(carry);
    }
    return plan;
}

PluginNameHistory sanitisePluginNameHistory(const PluginNameHistory& in) {
    PluginNameHistory out;
    for (const auto& [id, names] : in) {
        if (out.size() >= kMaxPluginNameIds) { break; }
        if (id.empty() || id.size() > 4u * kMaxPluginNameBytes) { continue; }
        std::vector<std::string> clean;
        for (const std::string& n : names) {
            if (n.empty() || n.size() > kMaxPluginNameBytes || listed(clean, n)) { continue; }
            clean.push_back(n);
        }
        while (clean.size() > kMaxPluginNameHistory) { clean.erase(clean.begin()); }
        if (!clean.empty()) { out.emplace(id, std::move(clean)); }
    }
    return out;
}

}  // namespace cascade::core
