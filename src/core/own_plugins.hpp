// own_plugins.hpp - THE PLUGINS FOXSDR PUTS IN BY ITSELF (0.99.122): the street maps (the owner, 15 Dec 2026) and the aircraft decoder (the owner, 16 Dec 2026: "make sure that
// plugin is installed no matter what").
//
// Each has its own small note file in the settings folder, "wanted" and then "done", so one that fails or cannot be reached never holds the other back. While a note says
// "wanted" the engine installs that plugin through the plugin store's own path (the catalogue's row, its size and sha256), once a run, until it has been there once. After that
// the note says "done" and nothing brings it back: a person who switches it off or removes it keeps it that way. Only the id is written here; address, size and checksum are
// the catalogue's.
//
// WHO WRITES "wanted": the street maps, a setup that is FINISHED (core/setup_flow.cpp). The aircraft decoder, the program itself at a real start, once the setup (if any) is off
// the screen, whether it was finished, skipped or closed (the window programs' main; never a bounded run).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace cascade::core {

struct OwnPlugin {
    const char* id;     // the catalogue's id
    const char* note;   // the file in the settings folder
};
inline constexpr OwnPlugin kStreetMapsPlugin{"openmaptiles-basemap", "street-maps"};
inline constexpr OwnPlugin kAircraftPlugin{"adsb-decoder", "aircraft-decoder"};
inline constexpr OwnPlugin kOwnPlugins[] = {kStreetMapsPlugin, kAircraftPlugin};

namespace detail {
inline bool ownNoteSays(const std::filesystem::path& settingsDir, const OwnPlugin& p, const char* word) {
    if (settingsDir.empty()) { return false; }
    std::ifstream in(settingsDir / p.note, std::ios::binary);
    std::string said;
    return in && (in >> said) && said == word;
}
inline void writeOwnNote(const std::filesystem::path& settingsDir, const OwnPlugin& p, const char* word) {
    if (settingsDir.empty()) { return; }
    std::error_code ec;
    std::filesystem::create_directories(settingsDir, ec);
    std::ofstream out(settingsDir / p.note, std::ios::binary | std::ios::trunc);
    out << word << '\n';
}
}  // namespace detail

inline bool ownPluginWanted(const std::filesystem::path& settingsDir, const OwnPlugin& p) { return detail::ownNoteSays(settingsDir, p, "wanted"); }
inline bool ownPluginSettled(const std::filesystem::path& settingsDir, const OwnPlugin& p) { return detail::ownNoteSays(settingsDir, p, "done"); }
inline void markOwnPluginDone(const std::filesystem::path& settingsDir, const OwnPlugin& p) { detail::writeOwnNote(settingsDir, p, "done"); }

// Ask for it. `alreadyInstalled`: the person has it, so there is nothing to fetch and nothing may bring it back later. True when the note NEWLY says "wanted": a caller that
// asks a running engine to look again does so only then (a note left from an earlier start is looked at by the engine at its own start).
inline bool requestOwnPlugin(const std::filesystem::path& settingsDir, const OwnPlugin& p, bool alreadyInstalled) {
    if (alreadyInstalled) { markOwnPluginDone(settingsDir, p); return false; }
    if (settingsDir.empty() || ownPluginSettled(settingsDir, p) || ownPluginWanted(settingsDir, p)) { return false; }
    detail::writeOwnNote(settingsDir, p, "wanted");
    return true;
}

// Classic's main() asks here, before the restore arms the engine's look at the notes. A bounded run (--frames) asks for nothing, and so does one that keeps no settings.
inline void requestAircraftAtStart(bool boundedRun, bool persistent, const std::filesystem::path& configPath) {
    if (!boundedRun && persistent) { (void)requestOwnPlugin(configPath.parent_path(), kAircraftPlugin, false); }
}

}  // namespace cascade::core
