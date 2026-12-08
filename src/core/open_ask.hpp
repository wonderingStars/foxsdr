// open_ask.hpp - a plugin's request to open a web page or its folder, as both windows read it from the engine's facts and answer it.
//
// The facts (engine/engine_wire_c.cpp):
//   plugin.open.<n>           "<module file> US <plugin name> US url|folder US <address, or the folder's path>"
//   plugin.open.refused.<n>   "<module file> US <plugin name>"       an address the host does not accept; the address itself is never kept
// The answers: FOXAPP_OP_PLUGIN_OPEN_CONFIRM and FOXAPP_OP_PLUGIN_OPEN_DISMISS, text "<module file> US url|folder|refused". Nothing opens without a confirm.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_OPEN_ASK_HPP
#define CASCADE_CORE_OPEN_ASK_HPP

#include <string>
#include <vector>

namespace cascade::core::openask {

struct Request {
    std::string moduleFile;
    std::string pluginName;
    std::string kind;     // "url", "folder" or "refused"
    std::string target;   // the address or the folder's path; "" for a refusal
};

// A plugin.open.<n> fact. False when it is not one.
inline bool parseRequest(const std::string& fact, Request& out) {
    std::vector<std::string> parts;
    std::string cur;
    for (const char c : fact) {
        if (c == '\x1F' && parts.size() < 3u) {
            parts.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    parts.push_back(cur);
    if (parts.size() != 4u) { return false; }
    if (parts[0].empty() || (parts[2] != "url" && parts[2] != "folder") || parts[3].empty()) { return false; }
    out.moduleFile = parts[0];
    out.pluginName = parts[1];
    out.kind = parts[2];
    out.target = parts[3];
    return true;
}

// A plugin.open.refused.<n> fact.
inline bool parseRefusal(const std::string& fact, Request& out) {
    const std::size_t us = fact.find('\x1F');
    if (us == std::string::npos || us == 0u) { return false; }
    out.moduleFile = fact.substr(0, us);
    out.pluginName = fact.substr(us + 1u);
    out.kind = "refused";
    out.target.clear();
    return true;
}

// The text of the confirm and dismiss operations.
inline std::string answerText(const Request& r) { return r.moduleFile + '\x1F' + r.kind; }

// A translated sentence with its one "{}" filled.
inline std::string fill(std::string sentence, const std::string& value) {
    const std::size_t at = sentence.find("{}");
    if (at != std::string::npos) { sentence.replace(at, 2u, value); }
    return sentence;
}

}  // namespace cascade::core::openask

#endif  // CASCADE_CORE_OPEN_ASK_HPP
