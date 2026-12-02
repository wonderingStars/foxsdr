// patch_plugin_follow.hpp - A DECODER COMPONENT FOLLOWS ITS PLUGIN'S CATALOGUE ID, NOT ITS FILE NAME (0.99.118, lane E38).
//
// THE FAULT (the owner's own patch, 1 Dec 2026, FoxSDR 0.99.117). A Decoder node names its plugin by the module key, which is the module's FILE NAME, and the file name carries the
// version ("pocsag-decoder-1.2.0-abi3-win-x64.dll"). The store's update removes the old file, so the saved patch named a file that was gone: START opened the radio, started
// no decoder, and the only sign was a red outline and "This patch cannot run." until the component was given its plugin again by hand.
//
// THE RULE. A node also holds the plugin's catalogue id (Node::pluginId, the install record's id, with the site's address for a site's module) and its display name. Every pass
// that runs the patch step, before the plan is compiled, each Decoder node is settled against the modules that are LOADED, in this order:
//   1. its file name is loaded         -> that module is the plugin; the node's id and name are brought up to date from it (key wins: a person who picked another plugin
//                                         changed the file name, and the id is then the new plugin's);
//   2. else it holds an id and a module with that id is loaded -> the node moves to that module's file name (ById);
//   3. else it holds no id (a patch saved by 0.99.117 or earlier) and the file name is "<id>-<version>-..." for the id of exactly one loaded module -> the same (ByFileName);
//   4. else it is MISSING: the node says which plugin it needs, by name, and the rest of the patch is not touched.
// A picture decoder's key carries kImageKeySuffix; the suffix is kept across a move.
//
// Pure: no file, no log, no module. The engine applies it to its graph and says what it did, once per move.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_PLUGIN_FOLLOW_HPP
#define CASCADE_CORE_PATCH_PLUGIN_FOLLOW_HPP

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "core/patch_plan.hpp"

namespace cascade::core::patch {

// A loaded module as the follow rule needs it.
struct FollowModule {
    std::string key;   // core::pluginKey: the file name
    std::string id;    // core::pluginIdentityKey of its install record; empty for a module no record names
    std::string name;  // its declared display name
};

enum class FollowHow : std::uint8_t { ById, ByFileName };

struct FollowMove {
    NodeId node = kNoNode;
    std::string from;      // the key the node named (with any picture suffix)
    std::string to;        // the key it names now
    std::string id;        // the plugin's id
    std::string name;      // the plugin's name
    FollowHow how = FollowHow::ById;
};

// A decoder whose plugin is not loaded: what it needs, to say so.
struct FollowMissing {
    NodeId node = kNoNode;
    std::string key;       // the file name it names
    std::string id;        // the id it holds ("" when none was ever recorded)
    std::string name;      // the plugin's name as best known: its recorded name, else the file name up to its version
};

struct FollowResult {
    std::vector<FollowMove> moved;
    std::vector<FollowMissing> missing;
    bool tagged = false;   // an id or a name was filled in or refreshed on some node (a graph change with nothing to say)
};

namespace detail {

inline std::string stripImageSuffix(const std::string& key, std::string& suffix) {
    const std::string s = kImageKeySuffix;
    if (key.size() > s.size() && key.compare(key.size() - s.size(), s.size(), s) == 0) {
        suffix = s;
        return key.substr(0, key.size() - s.size());
    }
    suffix.clear();
    return key;
}

// The last word of an identity key: the plain catalogue id (a site's key is "<address> <id>").
inline std::string plainId(const std::string& identity) {
    const std::size_t sp = identity.find_last_of(' ');
    return sp == std::string::npos ? identity : identity.substr(sp + 1u);
}

// True when `file` is "<id>-<digit>...": the store names a module <id>-<version>-<abi>-<platform>.<ext>.
inline bool fileIsVersionOf(const std::string& file, const std::string& id) {
    if (id.empty() || file.size() <= id.size() + 1u || file.compare(0, id.size(), id) != 0 || file[id.size()] != '-') { return false; }
    return std::isdigit(static_cast<unsigned char>(file[id.size() + 1u])) != 0;
}

// A file name without its version and what follows: "pocsag-decoder-1.2.0-abi3-win-x64.dll" -> "pocsag-decoder".
inline std::string stemOfFile(const std::string& file) {
    for (std::size_t i = 0; i + 1u < file.size(); ++i) {
        if (file[i] == '-' && std::isdigit(static_cast<unsigned char>(file[i + 1u])) != 0) { return file.substr(0, i); }
    }
    const std::size_t dot = file.find_last_of('.');
    return dot == std::string::npos || dot == 0 ? file : file.substr(0, dot);
}

inline const FollowModule* byKey(const std::vector<FollowModule>& m, const std::string& key) {
    for (const FollowModule& x : m) {
        if (x.key == key) { return &x; }
    }
    return nullptr;
}

}  // namespace detail

// Settles every Decoder node of `g` against `modules` (the loaded ones). Changes only Node::plugin, Node::pluginId and Node::pluginName.
inline FollowResult followDecoderPlugins(Graph& g, const std::vector<FollowModule>& modules) {
    FollowResult out;
    for (const Node& cn : g.nodes()) {
        if (cn.kind != NodeKind::Decoder || cn.plugin.empty()) { continue; }
        Node* n = g.mutableNode(cn.id);
        if (n == nullptr) { continue; }
        std::string suffix;
        const std::string base = detail::stripImageSuffix(n->plugin, suffix);
        // 1. the file name is loaded: the key wins.
        if (const FollowModule* m = detail::byKey(modules, base)) {
            bool changed = false;
            // A MODULE NO INSTALL RECORD NAMES (copied in by hand) has no id, and the node must say so (review R3, engine 9): left alone, the node kept the id and name of the plugin it was
            // pointed at BEFORE, and the day this module was not loaded rule 2 below moved the node back to that plugin, silently, with only a log line.
            if (m->id.empty()) {
                if (!n->pluginId.empty()) { n->pluginId.clear(); changed = true; }
                if (!n->pluginName.empty()) { n->pluginName.clear(); changed = true; }
            }
            if (!m->id.empty() && m->id.size() <= kMaxPluginIdBytes && n->pluginId != m->id) { n->pluginId = m->id; changed = true; }
            if (!m->id.empty() && !m->name.empty() && m->name.size() <= kMaxPluginNameBytes && n->pluginName != m->name) { n->pluginName = m->name; changed = true; }
            out.tagged = out.tagged || changed;
            continue;
        }
        // 2. the id is loaded under another file name.
        const FollowModule* found = nullptr;
        FollowHow how = FollowHow::ById;
        if (!n->pluginId.empty()) {
            for (const FollowModule& m : modules) {
                if (m.id == n->pluginId) { found = &m; break; }
            }
        } else {
            // 3. a patch saved before the id was recorded: the file name is "<id>-<version>-..." of exactly one loaded module.
            const FollowModule* only = nullptr;
            std::size_t best = 0;
            bool tie = false;
            for (const FollowModule& m : modules) {
                const std::string plain = detail::plainId(m.id);
                if (!detail::fileIsVersionOf(base, plain)) { continue; }
                if (plain.size() > best) { best = plain.size(); only = &m; tie = false; }
                else if (plain.size() == best && only != nullptr && only->id != m.id) { tie = true; }
            }
            if (only != nullptr && !tie) { found = only; how = FollowHow::ByFileName; }
        }
        if (found != nullptr) {
            FollowMove mv;
            mv.node = n->id;
            mv.from = n->plugin;
            mv.to = found->key + suffix;
            mv.id = found->id;
            mv.name = found->name;
            mv.how = how;
            n->plugin = mv.to;
            n->pluginId = found->id;
            if (!found->name.empty() && found->name.size() <= kMaxPluginNameBytes) { n->pluginName = found->name; }
            out.moved.push_back(std::move(mv));
            continue;
        }
        // 4. missing.
        FollowMissing ms;
        ms.node = n->id;
        ms.key = n->plugin;
        ms.id = n->pluginId;
        ms.name = !n->pluginName.empty() ? n->pluginName : detail::stemOfFile(base);
        out.missing.push_back(std::move(ms));
    }
    return out;
}

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_PLUGIN_FOLLOW_HPP
