// THE PLUGIN MODULES A DRIVE SCRIPT NEEDS (lane E30; docs/slint-drive-tests.md). A window test goes red for a fault and for nothing else, so a script
// carries what it needs: its header declares every module with its version,
//
//     #! plugins=<id>@<x.y.z>[,<id>@<x.y.z>...]          (the line may be repeated)
//
// the runner fits EXACTLY those files from one named source - the folder the build made (pluginsdir=fixture), else FOXSDR_DRIVE_PLUGINS_DIR - and
// nothing else, whatever else the folder holds. A source that is not named, or does not hold a declared file, is NOT RUN with the reason: never a pass,
// never a failure. There is no fall-back to the modules installed on the machine, no "all", and no standing in of another version: what a script sees must
// not depend on what the machine happens to hold. (Before this, a version the folder did not hold was silently replaced by the newest one, "all" meant
// whatever the folder held, and a script naming an id without a module file ran - and failed - with nothing fitted.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <string>
#include <system_error>
#include <vector>

namespace drive_modules {

struct Module {
    std::string id;
    std::string version;
};

// The platform's module file tail. The scripts write the Windows names; elsewhere the runner reads them with this tail.
inline const char* platformTail() {
#if defined(_WIN32)
    return "-abi3-win-x64.dll";
#elif defined(__aarch64__)
    return "-abi3-linux-arm64.so";
#else
    return "-abi3-linux-x64.so";
#endif
}

inline std::string fileName(const Module& m) { return m.id + "-" + m.version + platformTail(); }

// One `plugins=` header value appended to `out`. "" = taken; else what is wrong with it.
inline std::string parseDeclaration(const std::string& value, std::vector<Module>& out) {
    static const std::regex entry("([A-Za-z0-9][A-Za-z0-9_-]*)@([0-9]+\\.[0-9]+\\.[0-9]+)");
    std::size_t at = 0;
    while (at <= value.size()) {
        const std::size_t comma = value.find(',', at);
        const std::string one = value.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (!one.empty()) {
            std::smatch m;
            if (!std::regex_match(one, m, entry)) { return "plugins entry \"" + one + "\" is not <id>@<x.y.z> (\"all\" and a bare id are not declarations)"; }
            for (const Module& had : out) {
                if (had.id == m[1].str()) { return "the module " + had.id + " is declared twice"; }
            }
            out.push_back({m[1].str(), m[2].str()});
        }
        if (comma == std::string::npos) { break; }
        at = comma + 1;
    }
    return std::string();
}

// A script without its comments, for the check of what it names: a '#' starts a comment unless it is inside a quoted string (or follows one, as in "<label>"#2).
// A "#!" header line is kept whole: its open=module:<file> is a module the script drives.
inline std::string withoutComments(const std::string& script) {
    std::string out;
    std::size_t at = 0;
    while (at < script.size()) {
        std::size_t end = script.find('\n', at);
        if (end == std::string::npos) { end = script.size(); }
        const std::string line = script.substr(at, end - at);
        std::size_t keep = line.size();
        if (line.rfind("#!", 0) != 0) {
            bool quoted = false;
            for (std::size_t i = 0; i < line.size(); ++i) {
                if (line[i] == '\\' && quoted) { ++i; continue; }
                if (line[i] == '"') { quoted = !quoted; }
                else if (line[i] == '#' && !quoted && !(i > 0 && line[i - 1] == '"')) { keep = i; break; }
            }
        }
        out += line.substr(0, keep) + "\n";
        at = end + 1;
    }
    return out;
}

// The module files `text` names that `declared` does not hold, as "<id> <version>". `text` carries the Windows names, as scripts write them.
inline std::vector<std::string> undeclared(const std::string& text, const std::vector<Module>& declared) {
    static const std::regex named("([A-Za-z0-9][A-Za-z0-9_-]*?)-([0-9]+\\.[0-9]+\\.[0-9]+)-abi3-win-x64\\.dll");
    std::vector<std::string> out;
    for (std::sregex_iterator it(text.begin(), text.end(), named), end; it != end; ++it) {
        const std::string id = (*it)[1].str(), version = (*it)[2].str();
        const bool had = std::any_of(declared.begin(), declared.end(), [&](const Module& m) { return m.id == id && m.version == version; });
        const std::string say = id + " " + version;
        if (!had && std::find(out.begin(), out.end(), say) == out.end()) { out.push_back(say); }
    }
    return out;
}

// The versions of `id` the folder holds for this platform, sorted as text.
inline std::vector<std::string> versionsHeld(const std::filesystem::path& folder, const std::string& id) {
    const std::string tail = platformTail(), head = id + "-";
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(folder, ec)) {
        const std::string n = e.path().filename().string();
        if (n.size() <= head.size() + tail.size() || n.compare(0, head.size(), head) != 0 || n.compare(n.size() - tail.size(), tail.size(), tail) != 0) { continue; }
        const std::string v = n.substr(head.size(), n.size() - head.size() - tail.size());
        if (!v.empty() && std::isdigit(static_cast<unsigned char>(v[0])) != 0 && v.find('-') == std::string::npos) { out.push_back(v); }
    }
    std::sort(out.begin(), out.end());
    return out;
}

// Why the declared modules cannot be provided from `folder`; "" = they can. An empty `folder` is "no source named".
inline std::string whyNotProvided(const std::vector<Module>& declared, const std::filesystem::path& folder) {
    if (declared.empty()) { return std::string(); }
    std::string wanted;
    for (const Module& m : declared) { wanted += (wanted.empty() ? "" : ", ") + m.id + " " + m.version; }
    if (folder.empty()) { return "it needs the plugin module(s) " + wanted + " and no module source is named (set FOXSDR_DRIVE_PLUGINS_DIR to a folder of this platform's published modules)"; }
    std::error_code ec;
    if (!std::filesystem::is_directory(folder, ec)) { return "it needs the plugin module(s) " + wanted + " and the named source " + folder.string() + " is not a folder"; }
    std::string missing;
    for (const Module& m : declared) {
        if (std::filesystem::is_regular_file(folder / fileName(m), ec)) { continue; }
        std::string held;
        for (const std::string& v : versionsHeld(folder, m.id)) { held += (held.empty() ? "" : ", ") + v; }
        missing += (missing.empty() ? "" : "; ") + m.id + " " + m.version + (held.empty() ? " (it holds no version of it)" : " (it holds " + held + ")");
    }
    return missing.empty() ? std::string() : "the source " + folder.string() + " does not hold " + missing;
}

}  // namespace drive_modules
