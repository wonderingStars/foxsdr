// street_maps.hpp - THE ONE PLUGIN FOXSDR PUTS IN BY ITSELF (0.99.122; the owner, 15 Dec 2026: "make sure you install open maps plugin mandatory they dont have to seletet it").
//
// The street-map plugin is not a tick box in the setup. FINISHING the setup asks for it, by writing one small file in the settings folder; the engine then installs it through the
// plugin store's own path (the catalogue's row, its size and sha256), at once or at a later start, until it has been there once. After that the file says "done" and nothing brings
// it back: a person who switches it off or removes it keeps it that way. Skipping or closing the setup writes nothing.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <filesystem>
#include <fstream>
#include <string>

namespace cascade::core {

inline constexpr const char* kStreetMapsId = "openmaptiles-basemap";   // the catalogue's id; its address and hash are the catalogue's, never written here
inline constexpr const char* kStreetMapsFile = "street-maps";          // in the settings folder: "wanted", then "done"

namespace detail {
inline bool streetMapsNoteSays(const std::filesystem::path& settingsDir, const char* word) {
    if (settingsDir.empty()) { return false; }
    std::ifstream in(settingsDir / kStreetMapsFile, std::ios::binary);
    std::string said;
    return in && (in >> said) && said == word;
}
inline void writeStreetMapsNote(const std::filesystem::path& settingsDir, const char* word) {
    if (settingsDir.empty()) { return; }
    std::ofstream out(settingsDir / kStreetMapsFile, std::ios::binary | std::ios::trunc);
    out << word << '\n';
}
}  // namespace detail

inline bool streetMapsWanted(const std::filesystem::path& settingsDir) { return detail::streetMapsNoteSays(settingsDir, "wanted"); }
inline bool streetMapsSettled(const std::filesystem::path& settingsDir) { return detail::streetMapsNoteSays(settingsDir, "done"); }
inline void markStreetMapsDone(const std::filesystem::path& settingsDir) { detail::writeStreetMapsNote(settingsDir, "done"); }

// A setup was finished. `alreadyInstalled`: the person has it, so there is nothing to fetch and nothing may bring it back later.
inline void requestStreetMaps(const std::filesystem::path& settingsDir, bool alreadyInstalled) {
    if (alreadyInstalled) { markStreetMapsDone(settingsDir); }
    else if (!streetMapsSettled(settingsDir)) { detail::writeStreetMapsNote(settingsDir, "wanted"); }
}

}  // namespace cascade::core
