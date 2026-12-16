// street_maps.hpp - the street maps by name: one of the plugins FoxSDR puts in by itself (0.99.122; the owner, 15 Dec 2026: "make sure you install open maps plugin mandatory
// they dont have to seletet it"). The rules and the note file are core/own_plugins.hpp's; FINISHING the setup asks for this one, skipping or closing it does not.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/own_plugins.hpp"

namespace cascade::core {

inline constexpr const char* kStreetMapsId = kStreetMapsPlugin.id;
inline constexpr const char* kStreetMapsFile = kStreetMapsPlugin.note;

inline bool streetMapsWanted(const std::filesystem::path& settingsDir) { return ownPluginWanted(settingsDir, kStreetMapsPlugin); }
inline bool streetMapsSettled(const std::filesystem::path& settingsDir) { return ownPluginSettled(settingsDir, kStreetMapsPlugin); }
inline void markStreetMapsDone(const std::filesystem::path& settingsDir) { markOwnPluginDone(settingsDir, kStreetMapsPlugin); }
inline void requestStreetMaps(const std::filesystem::path& settingsDir, bool alreadyInstalled) { (void)requestOwnPlugin(settingsDir, kStreetMapsPlugin, alreadyInstalled); }

}  // namespace cascade::core
