// patch_io.hpp - a patch written down, and read back.
//
// A patch is a document: the user arranges it, closes the page, and expects it
// to still be there. This turns a Graph into text and back.
//
// THE ONE RULE THAT MATTERS HERE. Loading does NOT reconstruct the wire list
// directly. Every wire is offered to Graph::connect(), exactly as the canvas
// offers one, and a refusal drops that wire and is counted. So a file that has
// been hand-edited, truncated, merged badly or written by an older build
// cannot produce a graph the rules forbid - no cycle, no type mismatch, no
// input with two sample sources. The alternative, trusting the file, means a
// corrupt patch loads into a state the canvas itself could never have made and
// the DSP could not honour; it would be discovered, if at all, as silence.
//
// THE FORMAT IS LINE-BASED rather than JSON because the whole thing is stored
// INSIDE the config file's JSON as one string, and nesting a hand-rolled JSON
// document inside another one is a quoting problem nobody needs. Lines with an
// unknown leading word are skipped rather than refused, so a patch written by
// a later build loses what this build cannot understand and keeps the rest.
//
//   foxsdr-patch 6
//   view <panX> <panY> <zoom>
//   node <id> <kind> <feed> <x> <y> <w> <h> <freqHz> <mode> <plugin> <device> <rateHz>
//        <squelch 0|1> <squelchDb> <on 0|1> <name to end of line>
//   wire <fromId> <fromPort> <toId> <toPort>
//
// THE NAME IS ALWAYS LAST, and that is why adding fields is a format CHANGE
// rather than an addition: the name is read to the end of the line so it may
// contain spaces, so anything appended after it would be swallowed into it.
// Older lines are still read, because a patch saved by a build from this
// morning should not be lost by a build from this afternoon:
//
//   format 1  node <id> <kind> <feed> <x> <y> <name>
//   format 2  ... <x> <y> <freqHz> <mode> <name>             (settings)
//   format 3  ... <x> <y> <w> <h> <freqHz> <mode> <plugin> <name>
//   format 4  ... <plugin> <device> <rateHz> <name>    (a radio's own device, 0.99.17)
//   format 5  ... <rateHz> <squelch> <squelchDb> <name>  (a demodulator's squelch, 0.99.18)
//   format 6  ... <squelchDb> <on> <name>                (a radio's own switch, 0.99.18)
//
// <device> is encoded exactly as <plugin> is. A format-3 radio has no device,
// so it loads as one still to be chosen rather than guessing which radio it
// meant.
//
// A node from format 1 or 2 opens at its kind's default size and runs no
// plugin. <plugin> is the module key percent-encoded to one token, or "-" for
// none, because a key is a file name and a file name may hold a space.
//
// Ids in the file are the file's own. They are remapped on load, because the
// graph hands out its own and reusing a file's would collide with whatever is
// already there.
//
// ...EXCEPT WHEN THE TEXT IS A COPY OF A LIVE GRAPH (Ids::Keep, engine/
// stage3b-pre OPEN 6): FOXAPP_OP_PATCH_SET_GRAPH carries the window's draft
// to the engine in this same format, and there the ids ARE the identity -
// the engine's running radios, the window's selection and every per-node map
// on either side are keyed by them. Kept ids are otherwise read exactly as
// above; a duplicate or zero id is a node that cannot be honoured, dropped
// and counted like any other.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_IO_HPP
#define CASCADE_CORE_PATCH_IO_HPP

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "core/patch_graph.hpp"

namespace cascade::core::patch {

inline constexpr const char* kPatchMagic = "foxsdr-patch";
inline constexpr int kPatchFormat = 6;
// wire-a second pass: format 7 adds a bypass flag and a settings token to every node line. A document is written as format 7 ONLY when a node needs it (a bypassed node, a node's own settings, one of the four
// node kinds added in the second pass); every other patch is written as format 6, byte for byte as before, so a patch made without the new features still opens in the previous version.
inline constexpr int kPatchFormatNodes = 7;
// A workflow's line:  flow <id> <on 0|1> <count> <node id>... <name to end of line>
inline constexpr const char* kFlowWord = "flow";
// A decoder's plugin by catalogue id (lane E38): `pid <node id> <id token> <name token>`, one line per Decoder node that has one, after everything else. A line of its
// own and not a field of the node line, because a field would shift every later one and an older FoxSDR would read the patch wrongly; an older FoxSDR skips a line it does
// not know, so it still has the node's file name (the hint) and every part and wire. Both tokens are encodePluginKey's.
inline constexpr const char* kPluginIdWord = "pid";
inline constexpr std::size_t kMaxPluginIdBytes = 512;
inline constexpr std::size_t kMaxPluginNameBytes = 256;

// The largest size a loaded node may claim. A hand-edited or corrupt file can
// say anything, and a node 10^9 units wide covers the whole canvas and every
// other node under it; clamped, it is merely a large node the user can shrink.
inline constexpr float kMaxLoadedNodeSize = 4000.0f;

struct LoadResult {
    Graph graph;
    float panX = 0.0f;
    float panY = 0.0f;
    float zoom = 1.0f;
    // Lines that named something real but could not be honoured: a node with
    // an unreadable number, or a wire connect() refused. Counted rather than
    // silently ignored so a caller can say "this patch was repaired" instead
    // of presenting a quietly different patch as the one that was saved.
    int dropped = 0;
    bool ok = false;  // false only when the header is missing or unreadable
};

// A name is written last on its line and read to the end of it, so spaces are
// fine. Newlines are not, and a tab would confuse nothing but reads badly, so
// both become a space on the way out.
inline std::string sanitiseName(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        out.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
    }
    return out;
}

// A plugin key as one whitespace-free token. Everything outside a small safe
// set is written %XX, so a space, a '%' or anything non-ASCII in a file name
// survives the round trip byte for byte. Empty is "-", and a key that is
// itself exactly "-" is written "%2D", so the sentinel can never be produced
// by a real key - whether or not anyone would ever name a module that.
inline std::string encodePluginKey(const std::string& key) {
    if (key.empty()) { return "-"; }
    if (key == "-") { return "%2D"; }
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for (const char ch : key) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool safe = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (safe) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

// The inverse. A malformed escape - '%' not followed by two hex digits - makes
// the whole key unreadable rather than half-decoded: a key that is nearly
// right names a DIFFERENT plugin, or none, and the node should say "no plugin"
// honestly instead of trying to load something the user never chose.
inline bool decodePluginKey(const std::string& token, std::string& key) {
    key.clear();
    if (token == "-") { return true; }
    auto hex = [](char c, int& v) {
        if (c >= '0' && c <= '9') { v = c - '0'; return true; }
        if (c >= 'A' && c <= 'F') { v = c - 'A' + 10; return true; }
        if (c >= 'a' && c <= 'f') { v = c - 'a' + 10; return true; }
        return false;
    };
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] != '%') {
            key.push_back(token[i]);
            continue;
        }
        int hi = 0, lo = 0;
        // Both digits must exist: "%4" at the end of the token is truncated.
        if (i + 2 >= token.size() || !hex(token[i + 1], hi) || !hex(token[i + 2], lo)) {
            key.clear();
            return false;
        }
        key.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
    }
    return true;
}

// How many documents serialise() has written in this process. Read by
// tests/test_patch_graph_draft_input, which holds an idle Patch page - and one
// not drawn at all - to none a frame (the review of the OPEN 6 graph round
// measured five on every idle frame, growing with the patch).
inline std::atomic<std::uint64_t>& serialiseCount() {
    static std::atomic<std::uint64_t> n{0};
    return n;
}

inline std::string serialise(const Graph& g, float panX, float panY, float zoom) {
    serialiseCount().fetch_add(1, std::memory_order_relaxed);
    // ROUND-TRIP PRECISION, for every number. A stream's default is six
    // significant digits, which wrote 446.00625 MHz as 4.46006e+08 - a
    // channel 250 Hz off after a save and a load, and one that decodes
    // nothing. max_digits10 is the count that guarantees a value reads back
    // as the SAME value: 17 for a double (frequencies), 9 for a float
    // (positions, sizes, the view), which is set per field below.
    constexpr int kF = std::numeric_limits<float>::max_digits10;
    constexpr int kD = std::numeric_limits<double>::max_digits10;
    std::ostringstream o;
    o << std::setprecision(kF);
    bool v7 = false;
    // (A Table does NOT need format 7: its line is a format 6 line. A build older than format 7 reads a format 7 line's two extra words into the NAME, so a patch is only
    // written as 7 when something in it cannot be said otherwise.)
    for (const Node& n : g.nodes()) { v7 = v7 || n.bypass || !n.settings.empty() || (n.kind > NodeKind::Map && n.kind != NodeKind::Table); }
    o << kPatchMagic << ' ' << (v7 ? kPatchFormatNodes : kPatchFormat) << '\n';
    o << "view " << panX << ' ' << panY << ' ' << zoom << '\n';
    for (const Node& n : g.nodes()) {
        // The feed is what the node's FIRST port carries - the value
        // portsFor() was given. A node with no ports at all cannot exist
        // through addNode, but writing Iq for one is harmless and keeps the
        // field always present.
        PortType feed = PortType::Iq;
        if (!n.inputs.empty()) {
            feed = n.inputs[0];
        } else if (!n.outputs.empty()) {
            feed = n.outputs[0];
        }
        o << "node " << n.id << ' ' << static_cast<unsigned>(n.kind) << ' '
          << static_cast<unsigned>(feed) << ' ' << n.x << ' ' << n.y << ' ' << n.w << ' '
          << n.h << ' ' << std::setprecision(kD) << n.freqHz << std::setprecision(kF) << ' '
          << n.mode << ' ' << encodePluginKey(n.plugin) << ' ' << encodePluginKey(n.device)
          << ' ' << std::setprecision(kD) << n.rateHz << std::setprecision(kF) << ' '
          << (n.squelch ? 1 : 0) << ' ' << n.squelchDb << ' ' << (n.on ? 1 : 0) << ' ';
        if (v7) { o << (n.bypass ? 1 : 0) << ' ' << encodePluginKey(n.settings) << ' '; }
        o << sanitiseName(n.name) << '\n';
    }
    for (const Wire& w : g.wires()) {
        o << "wire " << w.from << ' ' << w.fromPort << ' ' << w.to << ' ' << w.toPort << '\n';
    }
    // THE WORKFLOWS, as lines of their own after the wires: an older build skips a line it does not know (see parse), so it loses the grouping and
    // keeps every part and wire - which is why this is not a new format number. A patch with no workflow is written byte for byte as before.
    for (const Workflow& f : g.flows()) {
        std::size_t members = 0;
        for (const Node& n : g.nodes()) { members += n.flow == f.id ? 1u : 0u; }
        if (members == 0) { continue; }
        o << kFlowWord << ' ' << f.id << ' ' << (f.on ? 1 : 0) << ' ' << members;
        for (const Node& n : g.nodes()) {
            if (n.flow == f.id) { o << ' ' << n.id; }
        }
        o << ' ' << sanitiseName(f.name) << '\n';
    }
    for (const Node& n : g.nodes()) {
        if (n.kind != NodeKind::Decoder || n.pluginId.empty()) { continue; }
        o << kPluginIdWord << ' ' << n.id << ' ' << encodePluginKey(n.pluginId) << ' ' << encodePluginKey(n.pluginName) << '\n';
    }
    return o.str();
}

// How parse() treats the ids in the text: a document's own (Remap, the
// default - config load, a patch file) or a live graph's (Keep).
enum class Ids : std::uint8_t { Remap, Keep };

inline LoadResult parse(const std::string& text, Ids ids = Ids::Remap) {
    LoadResult r;
    std::istringstream in(text);
    std::string line;

    if (!std::getline(in, line)) { return r; }
    int version = 0;
    {
        std::istringstream h(line);
        std::string magic;
        if (!(h >> magic >> version) || magic != kPatchMagic || version < 1) { return r; }
        // A LATER format is read, not refused: every line this build does not
        // understand is skipped, so the worst case is losing what was added
        // after this build was made rather than losing the whole patch.
    }
    r.ok = true;

    // File id -> the id the graph actually handed out.
    std::map<NodeId, NodeId> remap;
    std::vector<std::string> flowLines;
    std::vector<std::string> idLines;

    while (std::getline(in, line)) {
        std::istringstream s(line);
        std::string what;
        if (!(s >> what)) { continue; }

        if (what == "view") {
            float px = 0.0f, py = 0.0f, z = 1.0f;
            if (s >> px >> py >> z) {
                r.panX = px;
                r.panY = py;
                // A zoom of zero or a negative one would divide by zero in
                // screenToWorld and put every node at infinity.
                r.zoom = (z > 0.0f) ? z : 1.0f;
            }
            continue;
        }

        if (what == "node") {
            unsigned long fileId = 0, kind = 0, feed = 0;
            float x = 0.0f, y = 0.0f;
            if (!(s >> fileId >> kind >> feed >> x >> y)) {
                ++r.dropped;
                continue;
            }
            if (kind > static_cast<unsigned>(NodeKind::Table) ||   // the last kind this build knows
                feed > static_cast<unsigned>(PortType::Track) ||
                (ids == Ids::Keep && fileId > std::numeric_limits<NodeId>::max())) {
                ++r.dropped;
                continue;
            }
            // Format 3 puts the size straight after the position.
            float w = 0.0f, h = 0.0f;
            if (version >= 3 && !(s >> w >> h)) {
                ++r.dropped;
                continue;
            }
            // Format 1 has no settings on the line; its nodes take the
            // defaults rather than reading the name as a number.
            double freqHz = 0.0;
            int mode = 0;
            if (version >= 2 && !(s >> freqHz >> mode)) {
                ++r.dropped;
                continue;
            }
            // Format 3's plugin token. An undecodable one keeps the node -
            // its place, its wires and its name are still the user's - but
            // with no plugin, which it then reports as a node that cannot
            // run. Counted, so the load can say it repaired something.
            std::string plugin;
            if (version >= 3) {
                std::string token;
                if (!(s >> token)) {
                    ++r.dropped;
                    continue;
                }
                if (!decodePluginKey(token, plugin)) { ++r.dropped; }
            }
            // Format 4's device and rate, the same repair rule as the plugin:
            // an undecodable device keeps the node with none chosen.
            std::string device;
            double rateHz = 0.0;
            if (version >= 4) {
                std::string token;
                if (!(s >> token >> rateHz)) {
                    ++r.dropped;
                    continue;
                }
                if (!decodePluginKey(token, device)) { ++r.dropped; }
                if (!(rateHz >= 0.0) || rateHz > 1e10) { rateHz = 0.0; }
            }
            // Format 5's squelch. Older documents take the default (on, at
            // -50 dB) - a patch saved before there was a squelch is exactly
            // the patch that was recording noise.
            int squelchOn = 1;
            float squelchDb = Node{}.squelchDb;
            if (version >= 5) {
                if (!(s >> squelchOn >> squelchDb)) {
                    ++r.dropped;
                    continue;
                }
                if (!(squelchDb >= kSquelchMinDb) || squelchDb > kSquelchMaxDb) {
                    squelchDb = Node{}.squelchDb;
                }
            }
            // Format 6's radio switch; older documents have every radio on.
            int onFlag = 1;
            if (version >= 6 && !(s >> onFlag)) {
                ++r.dropped;
                continue;
            }

            // Format 7's bypass flag and settings token (wire-a second pass); older documents have neither.
            int bypassFlag = 0;
            std::string settings;
            if (version == 7) {   // (exactly 7: a later format's lines are read as format 6 is, as the "future format" test pins)
                std::string token;
                if (!(s >> bypassFlag >> token)) {
                    ++r.dropped;
                    continue;
                }
                if (!decodePluginKey(token, settings)) { ++r.dropped; }
            }

            std::string name;
            std::getline(s, name);
            if (!name.empty() && name.front() == ' ') { name.erase(0, 1); }

            const NodeId made =
                ids == Ids::Keep
                    ? r.graph.addNodeAs(static_cast<NodeId>(fileId), static_cast<NodeKind>(kind),
                                        name, static_cast<PortType>(feed), x, y)
                    : r.graph.addNode(static_cast<NodeKind>(kind), name,
                                      static_cast<PortType>(feed), x, y);
            // A radio past the fifth is refused by the graph itself; the file
            // loses that node and anything wired to it, and says so.
            if (made == kNoNode) {
                ++r.dropped;
                continue;
            }
            if (Node* n = r.graph.mutableNode(made); n != nullptr) {
                n->freqHz = freqHz;
                n->mode = mode;
                n->plugin = plugin;
                n->device = device;
                n->rateHz = rateHz;
                n->squelch = squelchOn != 0;
                n->squelchDb = squelchDb;
                n->on = onFlag != 0;
                n->bypass = bypassFlag != 0 && canBypass(*n);   // wire-a second pass: a flag the node cannot honour is not kept
                n->settings = settings;
                // A size is taken only when it is a real one. Zero, negative
                // or NaN (every comparison false) keeps the default addNode
                // gave the kind; anything absurdly large is clamped.
                if (w > 0.0f && h > 0.0f) {
                    n->w = std::min(w, kMaxLoadedNodeSize);
                    n->h = std::min(h, kMaxLoadedNodeSize);
                }
            }
            remap[static_cast<NodeId>(fileId)] = made;
            continue;
        }

        if (what == "wire") {
            unsigned long a = 0, ap = 0, b = 0, bp = 0;
            if (!(s >> a >> ap >> b >> bp)) {
                ++r.dropped;
                continue;
            }
            const auto ia = remap.find(static_cast<NodeId>(a));
            const auto ib = remap.find(static_cast<NodeId>(b));
            if (ia == remap.end() || ib == remap.end()) {
                ++r.dropped;
                continue;
            }
            // THROUGH connect(), never straight into the wire list.
            if (r.graph.connect(ia->second, static_cast<PortIndex>(ap), ib->second,
                                static_cast<PortIndex>(bp)) != Connect::Ok) {
                ++r.dropped;
            }
            continue;
        }

        if (what == kFlowWord) {
            flowLines.push_back(line);   // applied once every node is in: a member may be named before its line is read
            continue;
        }

        if (what == kPluginIdWord) {
            idLines.push_back(line);     // applied once every node is in
            continue;
        }

        // Anything else belongs to a format this build does not know. Skipped,
        // not counted: it is not a dropped item, it is a line from the future.
    }
    for (const std::string& idLine : idLines) {
        std::istringstream s(idLine);
        std::string what, idToken, nameToken, id, name;
        unsigned long node = 0;
        if (!(s >> what >> node >> idToken >> nameToken) || !decodePluginKey(idToken, id) || !decodePluginKey(nameToken, name) || id.empty() ||
            id.size() > kMaxPluginIdBytes || name.size() > kMaxPluginNameBytes) {
            ++r.dropped;
            continue;
        }
        const auto at = remap.find(static_cast<NodeId>(node));
        Node* n = at == remap.end() ? nullptr : r.graph.mutableNode(at->second);
        if (n == nullptr || n->kind != NodeKind::Decoder) {
            ++r.dropped;
            continue;
        }
        n->pluginId = id;
        n->pluginName = name;
    }
    for (const std::string& flowLine : flowLines) {
        std::istringstream s(flowLine);
        std::string what;
        unsigned long id = 0, count = 0;
        int on = 1;
        if (!(s >> what >> id >> on >> count) || id == 0 || id > std::numeric_limits<FlowId>::max() || count == 0 ||
            count > r.graph.nodes().size()) {
            ++r.dropped;
            continue;
        }
        std::vector<NodeId> members;
        bool readable = true;
        for (unsigned long k = 0; k < count && readable; ++k) {
            unsigned long member = 0;
            if (!(s >> member)) {
                readable = false;
                break;
            }
            const auto at = remap.find(static_cast<NodeId>(member));
            const Node* n = at == remap.end() ? nullptr : r.graph.find(at->second);
            if (n != nullptr && n->kind != NodeKind::Radio && n->flow == kNoFlow) { members.push_back(n->id); }
        }
        std::string name;
        if (readable) {
            std::getline(s, name);
            if (!name.empty() && name.front() == ' ') { name.erase(0, 1); }
        }
        if (!readable || members.size() != count) { ++r.dropped; }
        if (!readable || members.empty() || !r.graph.addFlowAs(static_cast<FlowId>(id), name, on != 0)) { continue; }
        for (const NodeId member : members) { r.graph.setFlow(member, static_cast<FlowId>(id)); }
    }
    return r;
}

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_IO_HPP
