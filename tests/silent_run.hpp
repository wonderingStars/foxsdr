// silent_run.hpp - what a harness does before it starts the real program, and what it looks for afterwards (lane E24).
//
// TWO LAYERS, NEITHER LEANING ON THE OTHER.
//   1. THE SWITCH (silent_audio.hpp): FOXSDR_CI_NULL_AUDIO=1, honoured by the program, which then opens no sound device.
//   2. THE SETTINGS FILE: volume 0, for the day the switch is lost, and for a build of the program that predates it.
//      The keys the program honours are the top-level "volume" and, for radios 2 to 8, "volume" inside each "radios"
//      entry (src/core/config.cpp). A MISSING volume is 0.5, not silence. A top-level "muted" is not read at all.
//      A file that does not parse is replaced by the defaults, volume 0.5: so it cannot be made silent and the run is
//      refused.
// A run's settings are REWRITTEN to volume 0 (a seed with 0.5 is changed, not refused); only a file that cannot be
// rewritten (missing, not JSON, not an object) is REFUSED, before the program starts.
// Afterwards realSoundOpens() reads the program's own log: any "audio: output opened - " line that is not the null
// output's means a real sound device was opened.
//
// Needs nlohmann/json (link cascade_json).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#include "silent_audio.hpp"

namespace silent_run {

namespace detail {

// A value the program reads as volume 0: a JSON number that is not above zero (the loader clamps below zero to zero;
// a value of another type is ignored, which leaves the default).
inline bool isZero(const nlohmann::json& object) {
    const auto it = object.find("volume");
    return it != object.end() && it->is_number() && it->get<double>() <= 0.0;
}

inline bool parseObject(const std::string& text, nlohmann::json& out, std::string& why) {
    out = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (out.is_discarded()) {
        why = "the settings text is not JSON: the program would run on its defaults, volume 0.5";
        return false;
    }
    if (!out.is_object()) {
        why = "the settings text is not a JSON object: the program would run on its defaults, volume 0.5";
        return false;
    }
    return true;
}

}  // namespace detail

inline bool settingsTextIsSilent(const std::string& text, std::string& why) {
    nlohmann::json j;
    if (!detail::parseObject(text, j, why)) { return false; }
    if (!detail::isZero(j)) {
        why = "\"volume\" is not 0 (a missing volume is the program's default, 0.5)";
        return false;
    }
    const auto radios = j.find("radios");
    if (radios != j.end() && radios->is_array()) {
        for (const auto& radio : *radios) {
            if (radio.is_object() && !detail::isZero(radio)) {
                why = "a \"radios\" entry's \"volume\" is not 0 (a missing one is 0.5)";
                return false;
            }
        }
    }
    why.clear();
    return true;
}

// Makes `text` silent. A text that already is stays byte for byte. False (with `why`) when it cannot be done.
inline bool silenceSettingsText(std::string& text, std::string& why) {
    if (settingsTextIsSilent(text, why)) { return true; }
    nlohmann::json j;
    if (!detail::parseObject(text, j, why)) { return false; }
    j["volume"] = 0.0;
    const auto radios = j.find("radios");
    if (radios != j.end() && radios->is_array()) {
        for (auto& radio : *radios) {
            if (radio.is_object()) { radio["volume"] = 0.0; }
        }
    }
    text = j.dump(2) + "\n";
    return settingsTextIsSilent(text, why);
}

// The same for the file a run is about to be started on. It is read back and checked after it is written.
inline bool silenceSettingsFile(const std::filesystem::path& path, std::string& why) {
    const auto read = [&path](std::string& out) {
        std::ifstream in(path, std::ios::binary);
        if (!in) { return false; }
        std::stringstream ss;
        ss << in.rdbuf();
        out = ss.str();
        return true;
    };
    std::string text;
    if (path.empty() || !read(text)) {
        why = "there is no settings file at \"" + path.string() + "\": the program would run on its defaults, volume 0.5";
        return false;
    }
    std::string silent = text;
    if (!silenceSettingsText(silent, why)) { return false; }
    if (silent != text) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << silent;
        out.close();
        if (!out) {
            why = "the silenced settings file could not be written";
            return false;
        }
    }
    std::string back;
    if (!read(back)) {
        why = "the silenced settings file could not be read back";
        return false;
    }
    return settingsTextIsSilent(back, why);
}

// The lines of `text` that say a REAL sound output was opened.
inline void addRealSoundOpens(const std::string& text, std::vector<std::string>& found) {
    const std::string opened = "audio: output opened - ";
    const std::string nullOutput = "null output";
    for (std::size_t at = text.find(opened); at != std::string::npos; at = text.find(opened, at + opened.size())) {
        if (text.compare(at + opened.size(), nullOutput.size(), nullOutput) == 0) { continue; }
        const std::size_t end = text.find_first_of("\r\n", at);
        found.push_back(text.substr(at, end == std::string::npos ? std::string::npos : end - at));
    }
}

// The same over a run's output and every file under its diagnostics folder.
inline std::vector<std::string> realSoundOpens(const std::string& output, const std::filesystem::path& diagDir = {}) {
    std::vector<std::string> found;
    addRealSoundOpens(output, found);
    std::error_code ec;
    if (!diagDir.empty()) {
        for (std::filesystem::recursive_directory_iterator it(diagDir, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
            if (!it->is_regular_file(ec)) { continue; }
            std::ifstream in(it->path(), std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            addRealSoundOpens(ss.str(), found);
        }
    }
    return found;
}

}  // namespace silent_run
