// Tests for core/patch_plugin_follow.hpp and the `pid` line of core/patch_io.hpp (0.99.118, lane E38): a decoder component follows its plugin's catalogue id, not its
// file name, so a saved patch survives the plugin's update.
//
//   U1 the file name is loaded: the node learns the id and the name, and does not move;       U5 a picture decoder keeps its key suffix across a move;
//   U2 the file is gone, the id is loaded: the node moves to the file that is fitted;          U6 the key wins over a stale id (the person chose another plugin);
//   U3 a patch from 0.99.117 (no id): "<id>-<version>-..." names the plugin, exactly one;      U7 a module no install record names stays tied to its file name;
//   U4 nothing fitted: the node says what it needs, by name;                                    U8 the id is saved, read back, and a patch without ids is written as before.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/patch_plugin_follow.hpp"

#include <string>
#include <vector>

#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "test_check.hpp"

namespace pc = cascade::core::patch;

namespace {

pc::NodeId decoderNode(pc::Graph& g, const std::string& key, const std::string& id = std::string(), const std::string& name = std::string()) {
    const pc::NodeId radio = g.addNode(pc::NodeKind::Radio, "Radio");
    const pc::NodeId d = g.addNode(pc::NodeKind::Decoder, "Decoder", pc::PortType::Iq);
    pc::Node* n = g.mutableNode(d);
    n->plugin = key;
    n->pluginId = id;
    n->pluginName = name;
    CHECK(g.connect(radio, 0, d, 0) == pc::Connect::Ok);
    return d;
}

const std::vector<pc::FollowModule> kFitted = {
    {"pocsag-decoder-1.4.0-abi3-win-x64.dll", "pocsag-decoder", "POCSAG"},
    {"pocsag-1.0.0-abi3-win-x64.dll", "pocsag", "Pocsag Old"},
    {"ais-decoder-1.0.0-abi3-win-x64.dll", "ais-decoder", "AIS"},
    {"hand-copied.dll", "", "Hand Copied"},
};

}  // namespace

int main() {
    // U1
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "pocsag-decoder-1.4.0-abi3-win-x64.dll");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(r.moved.empty() && r.missing.empty());
        CHECK(r.tagged);
        CHECK(g.find(d)->pluginId == "pocsag-decoder");
        CHECK(g.find(d)->pluginName == "POCSAG");
        CHECK(g.find(d)->plugin == "pocsag-decoder-1.4.0-abi3-win-x64.dll");
        const pc::FollowResult again = pc::followDecoderPlugins(g, kFitted);
        CHECK(!again.tagged);   // settled: a second look changes nothing, so no graph version is spent
    }
    // U2: the id is held, the file is gone.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "pocsag-decoder-1.2.0-abi3-win-x64.dll", "pocsag-decoder", "POCSAG");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(r.moved.size() == 1u && r.missing.empty());
        if (!r.moved.empty()) {
            CHECK(r.moved[0].node == d);
            CHECK(r.moved[0].from == "pocsag-decoder-1.2.0-abi3-win-x64.dll");
            CHECK(r.moved[0].to == "pocsag-decoder-1.4.0-abi3-win-x64.dll");
            CHECK(r.moved[0].how == pc::FollowHow::ById);
        }
        CHECK(g.find(d)->plugin == "pocsag-decoder-1.4.0-abi3-win-x64.dll");
    }
    // U2b: the file name means nothing (the plugin was renamed in the catalogue's files), the id still finds it.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "something-else.dll", "ais-decoder", "AIS");
        (void)pc::followDecoderPlugins(g, kFitted);
        CHECK(g.find(d)->plugin == "ais-decoder-1.0.0-abi3-win-x64.dll");
    }
    // U3: a patch from 0.99.117 holds only the file name.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "pocsag-decoder-1.2.0-abi3-win-x64.dll");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(r.moved.size() == 1u);
        if (!r.moved.empty()) { CHECK(r.moved[0].how == pc::FollowHow::ByFileName); }
        CHECK(g.find(d)->plugin == "pocsag-decoder-1.4.0-abi3-win-x64.dll");
        CHECK(g.find(d)->pluginId == "pocsag-decoder");   // and it is saved from now on
    }
    // U3b: "pocsag-decoder-..." is not "pocsag-" followed by a version, so the older, shorter id does not claim it; the longest id that fits does.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "pocsag-9.9.9-abi3-win-x64.dll");
        (void)pc::followDecoderPlugins(g, kFitted);
        CHECK(g.find(d)->pluginId == "pocsag");
        pc::Graph h;
        const pc::NodeId e = decoderNode(h, "pocsag-decoder-0.1.0-x.dll");
        (void)pc::followDecoderPlugins(h, kFitted);
        CHECK(h.find(e)->pluginId == "pocsag-decoder");
    }
    // U3c: two ids of one length that both fit are not guessed between.
    {
        const std::vector<pc::FollowModule> two = {{"ab-1.dll", "ab", "A"}, {"ab-2.dll", "site.example ab", "A2"}};
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "ab-0.5.dll");
        const pc::FollowResult r = pc::followDecoderPlugins(g, two);
        CHECK(r.moved.empty() && r.missing.size() == 1u);
        CHECK(g.find(d)->plugin == "ab-0.5.dll");
    }
    // U4: nothing of that id is fitted: what it needs, by name.
    {
        pc::Graph g;
        const pc::NodeId named = decoderNode(g, "tetra-decoder-1.0.0-abi3-win-x64.dll", "tetra-decoder", "TETRA");
        const pc::NodeId bare = decoderNode(g, "dmr-decoder-0.9.1-abi3-win-x64.dll");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(r.moved.empty() && r.missing.size() == 2u);
        if (r.missing.size() == 2u) {
            CHECK(r.missing[0].node == named && r.missing[0].name == "TETRA" && r.missing[0].id == "tetra-decoder");
            CHECK(r.missing[1].node == bare && r.missing[1].name == "dmr-decoder" && r.missing[1].id.empty());   // (the name is the file's, up to its version)
        }
        CHECK(g.find(named)->plugin == "tetra-decoder-1.0.0-abi3-win-x64.dll");   // nothing is rewritten for a plugin that is not there
    }
    // U5
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, std::string("pocsag-decoder-1.2.0-abi3-win-x64.dll") + pc::kImageKeySuffix, "pocsag-decoder", "POCSAG");
        (void)pc::followDecoderPlugins(g, kFitted);
        CHECK(g.find(d)->plugin == std::string("pocsag-decoder-1.4.0-abi3-win-x64.dll") + pc::kImageKeySuffix);
    }
    // U6: the person chose another plugin: the file name resolves, so the id follows it.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "ais-decoder-1.0.0-abi3-win-x64.dll", "pocsag-decoder", "POCSAG");
        (void)pc::followDecoderPlugins(g, kFitted);
        CHECK(g.find(d)->plugin == "ais-decoder-1.0.0-abi3-win-x64.dll");
        CHECK(g.find(d)->pluginId == "ais-decoder");
        CHECK(g.find(d)->pluginName == "AIS");
    }
    // U7: a module no install record names is tied to its file name, as before.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "hand-copied.dll");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(!r.tagged && r.moved.empty() && r.missing.empty());
        CHECK(g.find(d)->pluginId.empty());
        pc::Graph h;
        decoderNode(h, "hand-copied-2.dll");
        CHECK(pc::followDecoderPlugins(h, kFitted).missing.size() == 1u);
    }
    // U9 (review R3, engine 9): a decoder node pointed at a module no install record names (copied in by hand) must not keep the PREVIOUS plugin's id and name, or
    // the day that module is not loaded rule 2 silently moves the node back to the previous plugin.
    {
        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "hand-copied.dll", "pocsag-decoder", "POCSAG");
        const pc::FollowResult r = pc::followDecoderPlugins(g, kFitted);
        CHECK(r.moved.empty() && r.missing.empty());
        CHECK(r.tagged);                                     // a change to say nothing about
        CHECK(g.find(d)->pluginId.empty());                  // RED today: still "pocsag-decoder"
        CHECK(g.find(d)->pluginName.empty());
        CHECK(g.find(d)->plugin == "hand-copied.dll");
        CHECK(!pc::followDecoderPlugins(g, kFitted).tagged);   // settled
        // the sideloaded module is removed: the node does NOT go to POCSAG, it is missing, and says what it needs by its file's name
        const std::vector<pc::FollowModule> withoutIt = {kFitted[0], kFitted[1], kFitted[2]};
        const pc::FollowResult gone = pc::followDecoderPlugins(g, withoutIt);
        CHECK(gone.moved.empty());
        CHECK(gone.missing.size() == 1u);
        CHECK(g.find(d)->plugin == "hand-copied.dll");
    }
    // U8: saved, read back; a patch with no ids is written as it always was.
    {
        pc::Graph plain;
        decoderNode(plain, "x-1.0.0.dll");
        CHECK(pc::serialise(plain, 0.0f, 0.0f, 1.0f).find("pid ") == std::string::npos);

        pc::Graph g;
        const pc::NodeId d = decoderNode(g, "pocsag-decoder-1.4.0-abi3-win-x64.dll", "pocsag-decoder", "POCSAG decoder (pager)");
        const std::string text = pc::graphCommandText(g);
        CHECK(text.find("\npid ") != std::string::npos);
        pc::Graph back;
        std::string why;
        CHECK(pc::graphFromCommandText(text, back, why));   // the canonical form: nothing repaired, nothing skipped
        CHECK(back.find(d)->pluginId == "pocsag-decoder");
        CHECK(back.find(d)->pluginName == "POCSAG decoder (pager)");
        CHECK(pc::graphsEqual(g, back));
        const pc::LoadResult doc = pc::parse(pc::serialise(g, 0.0f, 0.0f, 1.0f));   // a document load remaps ids; the line follows its node
        CHECK(doc.ok && doc.dropped == 0);
        bool seen = false;
        for (const pc::Node& n : doc.graph.nodes()) { seen = seen || (n.kind == pc::NodeKind::Decoder && n.pluginId == "pocsag-decoder"); }
        CHECK(seen);
        // a line that names no decoder is a dropped line, counted
        const pc::LoadResult bad = pc::parse(pc::serialise(g, 0.0f, 0.0f, 1.0f) + "pid 99 abc def\n");
        CHECK(bad.dropped == 1);
        // a name or id with spaces and non-ASCII survives
        pc::Graph odd;
        const pc::NodeId o = decoderNode(odd, "k.dll", "site.example id", std::string("Caf\xC3\xA9 \"pager\" 100%"));
        pc::Graph oddBack;
        CHECK(pc::graphFromCommandText(pc::graphCommandText(odd), oddBack, why));
        CHECK(oddBack.find(o)->pluginId == "site.example id");
        CHECK(oddBack.find(o)->pluginName == std::string("Caf\xC3\xA9 \"pager\" 100%"));
    }
    return testSummary("test_patch_plugin_follow");
}
