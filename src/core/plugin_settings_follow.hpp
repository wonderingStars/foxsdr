// A PLUGIN'S SETTINGS FOLLOW ITS CATALOGUE ID, NOT ITS NAME (0.99.118).
//
// THE FAULT. The settings store files a plugin's settings under the plugin's display NAME (CascadeHostApi::settings_get, plugin_abi.h:
// "keyed on the plugin's NAME (so they survive an upgrade, which changes the file name)"). A plugin that was renamed in an upgrade
// therefore found nothing: every saved choice of every user of it went back to its default. The catalogue id does not change in a rename.
//
// THE RULE, AND WHY THE STORE IS STILL KEYED BY NAME. The file keeps "pluginSettings" exactly as it always was - by name - so every
// earlier FoxSDR reads it unchanged (a roll-back loses nothing). Beside it, "pluginSettingsNames" records, for each catalogue id this
// FoxSDR has loaded, the names its settings have been filed under, oldest first, the newest last. When a plugin with a known id is loaded
// under a name that is not the newest on its list, its settings are COPIED from the newest to the new name:
//   * only when the new name has no settings of its own (nothing is ever overwritten);
//   * the old entry is KEPT (an earlier FoxSDR, or the old build of the plugin, still reads it);
//   * once: the list's newest name is then the new one, so what the user later clears stays cleared;
//   * never from a name that another catalogue id has also been filed under: which of the two wrote what cannot be told, so neither
//     takes it (said in the log).
//
// Only a plugin the install record names has an id: a module copied into the folder by hand keeps the old, name-only behaviour.
//
// Pure: no file, no log, no lock. The engine applies the plan to the live store (PluginApiCore::adoptSettings) and says what it did.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <vector>

#include "core/plugin_api.hpp"

namespace cascade::core {

// id key -> the names its settings have been filed under, oldest first.
using PluginNameHistory = std::map<std::string, std::vector<std::string>>;

// A list is bounded (the newest names are kept), and so is the number of ids a settings file may carry.
inline constexpr std::size_t kMaxPluginNameHistory = 8;
inline constexpr std::size_t kMaxPluginNameIds = 512;
inline constexpr std::size_t kMaxPluginNameBytes = 256;  // the settings store's own bound on a plugin's name

// The key an id is filed under: the catalogue id alone for the official catalogue (an empty `source`), and the id with the plugin
// site's address for a site's module - two sites may use one id, and neither is the official plugin of that id.
std::string pluginIdentityKey(const std::string& source, const std::string& id);

// A loaded module the install record knows.
struct PluginIdentity {
    std::string id;    // pluginIdentityKey()
    std::string name;  // the name its settings are filed under now (the descriptor's)
};

struct SettingsCarry {
    std::string id;
    std::string from;
    std::string to;
};

struct SettingsFollowPlan {
    std::vector<SettingsCarry> carries;  // copy these, in this order
    std::vector<SettingsCarry> refused;  // renames left alone because the old name was another id's too
};

// What to do for the modules of one scan, and `history` brought up to date. `loadedNames` is the declared name of EVERY loaded module,
// with an id or without.
SettingsFollowPlan followPluginSettings(const PluginSettingsMap& settings, PluginNameHistory& history,
                                        const std::vector<PluginIdentity>& loaded, const std::vector<std::string>& loadedNames);

// The bounds above applied to a record read from a settings file, which may have been hand-edited.
PluginNameHistory sanitisePluginNameHistory(const PluginNameHistory& in);

}  // namespace cascade::core
