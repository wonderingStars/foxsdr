// patch_table_feed.hpp - WHICH DECODER LINES GO INTO WHICH TABLE (lane E32). Plain code: no window and no engine. Both windows hand it the DECODER_LINES rows they have not yet routed and
// the patch as they hold it; tests/test_patch_table.cpp and tests/test_engine_api_patch_table.cpp hold the rules.
//
// A TABLE TAKES, AS THE MAP DOES (patch_publish.cpp tracksOf, patch_plan.hpp mapSources):
//   * what a PATCH DECODER wired into it says (the engine tags each such line with the decoder's node), shown under that part's name;
//   * what the RECEIVER'S OWN COPY of a plugin wired into it says (a line with no node, tagged with the plugin's name), shown as "<plugin> (receiver)" so the two are not mistaken.
// A line is routed once, by the wires as they are when it arrives: a Table starts empty, and cutting a wire does not take rows back (a Text out's rule).
//
// A LINE WITH NO TEXT IS NOT A ROW. The engine serves a private plugin's line to a REMOTE session with its text blank (CASCADE_FLAG_PRIVATE_DATA), so a Table drawn from a remote session
// shows none of a private decoder's rows.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_TABLE_FEED_HPP
#define CASCADE_CORE_PATCH_TABLE_FEED_HPP

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "core/patch_graph.hpp"
#include "core/patch_plan.hpp"
#include "core/patch_table.hpp"

namespace cascade::core::patch {

// One row of DECODER_LINES, as the engine serves it.
struct DecoderRowIn {
    std::uint64_t id = 0;       // the list item's id: the row's number
    NodeId node = kNoNode;      // value[0]: the patch decoder that said it, kNoNode the receiver's own
    std::uint32_t part = 0;     // value[2]: this row's place in its line, 0 the first
    int spaces = 0;             // value[3]: the spaces between the row before and this one
    std::string name;           // the part's name (a patch line) or the plugin's (a receiver line)
    std::string text;           // detail; empty for a private line served to a remote session
};

// One whole line.
struct DecoderLineIn {
    NodeId node = kNoNode;
    std::string name, text;
};

// The rows, OLDEST FIRST, put together into lines. A further row whose first row is not here (the engine's ring let it go) stands as a line of its own.
inline std::vector<DecoderLineIn> assembleDecoderLines(const std::vector<DecoderRowIn>& rows) {
    std::vector<DecoderLineIn> out;
    std::uint64_t lastId = 0;
    std::uint32_t lastPart = 0;
    for (const DecoderRowIn& r : rows) {
        const bool follows = r.part > 0 && !out.empty() && r.id == lastId + 1 && r.part == lastPart + 1 && out.back().node == r.node && out.back().name == r.name;
        if (follows) {
            appendTableContinuation(out.back().text, r.text, r.spaces);
        } else {
            std::string text = r.text;
            if (r.part > 0 && text.rfind("  ", 0) == 0) { text.erase(0, 2); }
            out.push_back({r.node, r.name, std::move(text)});
        }
        lastId = r.id;
        lastPart = r.part;
    }
    return out;
}

// The names of the plugins wired into one Table: what its receiver lines are matched by.
inline std::vector<std::string> tableSources(const Graph& g, NodeId table, const std::vector<DecoderInfo>& catalogue) {
    std::vector<std::string> out;
    for (const Wire& w : g.wires()) {
        if (w.to != table) { continue; }
        const Node* from = g.find(w.from);
        if (from == nullptr || from->kind != NodeKind::Decoder) { continue; }
        const std::size_t i = findDecoder(catalogue, from->plugin);
        if (i == kNoDecoder) { continue; }
        if (std::find(out.begin(), out.end(), catalogue[i].name) == out.end()) { out.push_back(catalogue[i].name); }
    }
    return out;
}

// EVERY TABLE'S ROWS, one TableData to a Table node.
class TableFeed {
public:
    // The highest row number routed: a caller hands take() only rows above it.
    std::uint64_t routedId() const { return routed_; }
    // Rows up to `id` are done with, unread: what a caller says while the patch has no Table, so that one added later starts empty.
    void skipTo(std::uint64_t id) { routed_ = std::max(routed_, id); }

    // `rows` are the unrouted ones, oldest first. `receiverName` is the (translated) form of a receiver line's From cell, with one %s for the plugin's name.
    void take(const std::vector<DecoderRowIn>& rows, const Graph& g, const std::vector<DecoderInfo>& catalogue, std::int64_t nowMs, const std::string& receiverName) {
        if (rows.empty()) { return; }
        std::vector<DecoderRowIn> fresh;
        for (const DecoderRowIn& r : rows) {
            if (r.id > routed_) {
                fresh.push_back(r);
                routed_ = r.id;
            }
        }
        std::vector<std::pair<NodeId, std::vector<std::string>>> tables;
        for (const Node& n : g.nodes()) {
            if (n.kind == NodeKind::Table) { tables.push_back({n.id, tableSources(g, n.id, catalogue)}); }
        }
        if (tables.empty()) { return; }
        for (const DecoderLineIn& line : assembleDecoderLines(fresh)) {
            if (line.text.empty()) { continue; }
            for (const auto& [table, sources] : tables) {
                std::string from;
                if (line.node != kNoNode) {
                    const bool wired = std::any_of(g.wires().begin(), g.wires().end(), [&line, table = table](const Wire& w) { return w.from == line.node && w.to == table; });
                    if (!wired) { continue; }
                    from = line.name;
                } else {
                    if (std::find(sources.begin(), sources.end(), line.name) == sources.end()) { continue; }
                    from = receiverName;
                    const std::size_t at = from.find("%s");
                    if (at != std::string::npos) { from.replace(at, 2, line.name); }
                }
                tables_[table].add(tableRowFrom(from, line.text, nowMs));
            }
        }
    }

    // The rows of a Table node; null while it has had none and nothing has been asked of it.
    const TableData* find(NodeId table) const {
        const auto it = tables_.find(table);
        return it == tables_.end() ? nullptr : &it->second;
    }
    // The same to change it (a heading pressed, FIND, PAUSE): made when it is not there.
    TableData& of(NodeId table) { return tables_[table]; }

    // A node that has gone, or is no longer a Table, takes its rows with it.
    void dropGone(const Graph& g) {
        for (auto it = tables_.begin(); it != tables_.end();) {
            const Node* n = g.find(it->first);
            it = n == nullptr || n->kind != NodeKind::Table ? tables_.erase(it) : std::next(it);
        }
    }
    // A new patch: its node numbers start again, so nothing kept by number may stay.
    void clear() { tables_.clear(); }

private:
    std::map<NodeId, TableData> tables_;
    std::uint64_t routed_ = 0;
};

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_TABLE_FEED_HPP
