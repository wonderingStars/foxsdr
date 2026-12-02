// Test for the MERGE of two lanes' work on one file (lane O3A, integration of 0.99.118): core/patch_io.hpp holds the Table part (lane E32: node kind 11, written as
// a format 6 line) AND the `pid` line (lane E38: a decoder's plugin by catalogue id and name, written after every node and wire). A clean text merge of the two is
// not a working merge, so this test saves ONE patch that has both and proves what each lane promised still holds beside the other.
//
//   M1 a patch with a Table (two decoders wired into it) and decoders that carry a plugin id: saved, loaded, saved again - the two texts are equal;
//   M2 the loaded patch has the Table with its two wires, and each decoder has ITS OWN id and name (the ids are remapped on a document load; the `pid` line follows its node);
//   M3 the canonical command text (the window to engine form) is read back whole and graphsEqual says so;
//   M4 the Table does not force format 7, and a `pid` line does not either: the file is still "foxsdr-patch 6";
//   M5 after a plugin update the decoder moves to the new file (E38's follow), and the patch with the Table still saves and loads equal;
//   M6 a patch with a Table and NO ids is byte for byte what E32 wrote (no `pid` line), and one with ids and no Table is what E38 wrote.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>
#include <vector>

#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "core/patch_plugin_follow.hpp"
#include "test_check.hpp"

namespace pc = cascade::core::patch;
using pc::NodeId;
using pc::NodeKind;
using pc::PortType;

namespace {

struct Patch {
    pc::Graph g;
    NodeId radio = 0, demod = 0, pager = 0, aprs = 0, table = 0;
};

// Radio -> Demod -> two audio decoders (the pager one holds its plugin's id and name; the APRS one is a 0.99.117-style node with a file name only) -> one Table.
Patch build(bool withTable, bool withIds) {
    Patch p;
    p.radio = p.g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 40, 40);
    pc::Node* r = p.g.mutableNode(p.radio);
    r->device = "siggen";
    r->freqHz = 153.0e6;
    r->rateHz = 2.0e6;
    p.demod = p.g.addNode(NodeKind::Demod, "Demod", PortType::Iq, 300, 40);
    p.pager = p.g.addNode(NodeKind::Decoder, "POCSAG", PortType::Audio, 560, 40);
    pc::Node* pg = p.g.mutableNode(p.pager);
    pg->plugin = "pocsag-decoder-1.4.0-abi3-win-x64.dll";
    if (withIds) {
        pg->pluginId = "pocsag-decoder";
        pg->pluginName = "POCSAG decoder (pager)";
    }
    p.aprs = p.g.addNode(NodeKind::Decoder, "APRS", PortType::Audio, 560, 220);
    p.g.mutableNode(p.aprs)->plugin = "aprs-decoder-1.0.0-abi3-win-x64.dll";
    CHECK(p.g.connect(p.radio, 0, p.demod, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.demod, 0, p.pager, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.demod, 0, p.aprs, 0) == pc::Connect::Ok);
    if (withTable) {
        p.table = p.g.addNode(NodeKind::Table, "Pager rows", PortType::Text, 820, 40);
        pc::Node* t = p.g.mutableNode(p.table);
        t->w = 700.0f;
        t->h = 410.0f;
        CHECK(p.g.connect(p.pager, 0, p.table, 0) == pc::Connect::Ok);
        CHECK(p.g.connect(p.aprs, 0, p.table, 0) == pc::Connect::Ok);
    }
    return p;
}

const pc::Node* firstOf(const pc::Graph& g, NodeKind k, const std::string& name) {
    for (const pc::Node& n : g.nodes()) {
        if (n.kind == k && n.name == name) { return &n; }
    }
    return nullptr;
}

}  // namespace

int main() {
    // M1, M2, M4
    {
        Patch p = build(true, true);
        const std::string text = pc::serialise(p.g, 1.0f, 2.0f, 1.0f);
        CHECK(text.rfind("foxsdr-patch 6\n", 0) == 0);                 // M4: neither the Table nor the id line asks for format 7
        CHECK(text.find("\npid ") != std::string::npos);               // the id is written
        const pc::LoadResult r = pc::parse(text);
        CHECK(r.ok);
        CHECK(r.dropped == 0);
        CHECK(r.graph.count(NodeKind::Table) == 1u);
        const pc::Node* table = firstOf(r.graph, NodeKind::Table, "Pager rows");
        const pc::Node* pager = firstOf(r.graph, NodeKind::Decoder, "POCSAG");
        const pc::Node* aprs = firstOf(r.graph, NodeKind::Decoder, "APRS");
        CHECK(table != nullptr && pager != nullptr && aprs != nullptr);
        if (table != nullptr && pager != nullptr && aprs != nullptr) {
            CHECK(table->w == 700.0f && table->h == 410.0f);
            std::size_t into = 0;
            for (const pc::Wire& w : r.graph.wires()) { into += w.to == table->id ? 1u : 0u; }
            CHECK(into == 2u);                                          // M2: both wires into the Table
            CHECK(pager->pluginId == "pocsag-decoder");                 // M2: the id follows ITS node through the id remap
            CHECK(pager->pluginName == "POCSAG decoder (pager)");
            CHECK(pager->plugin == "pocsag-decoder-1.4.0-abi3-win-x64.dll");
            CHECK(aprs->pluginId.empty() && aprs->pluginName.empty());   // and not the other decoder's
            CHECK(aprs->plugin == "aprs-decoder-1.0.0-abi3-win-x64.dll");
        }
        CHECK(pc::serialise(r.graph, 1.0f, 2.0f, 1.0f) == text);        // M1: saved, loaded, saved: equal
        const pc::LoadResult again = pc::parse(pc::serialise(r.graph, 1.0f, 2.0f, 1.0f));
        CHECK(again.ok && again.dropped == 0);
        CHECK(pc::serialise(again.graph, 1.0f, 2.0f, 1.0f) == text);    // and once more
        // kept ids (the window's draft on its way to the engine)
        const pc::LoadResult kept = pc::parse(text, pc::Ids::Keep);
        CHECK(kept.ok && kept.dropped == 0);
        CHECK(kept.graph.find(p.pager) != nullptr && kept.graph.find(p.pager)->pluginId == "pocsag-decoder");
        CHECK(kept.graph.find(p.table) != nullptr && kept.graph.find(p.table)->kind == NodeKind::Table);
    }
    // M3: the canonical command text
    {
        Patch p = build(true, true);
        const std::string text = pc::graphCommandText(p.g);
        pc::Graph back;
        std::string why;
        CHECK(pc::graphFromCommandText(text, back, why));
        CHECK(why.empty());
        CHECK(pc::graphsEqual(p.g, back));
        CHECK(back.find(p.table) != nullptr && back.find(p.table)->kind == NodeKind::Table);
        CHECK(back.find(p.pager) != nullptr && back.find(p.pager)->pluginId == "pocsag-decoder");
        CHECK(back.find(p.pager)->pluginName == "POCSAG decoder (pager)");
        CHECK(pc::graphCommandText(back) == text);
    }
    // M5: the plugin is updated; the decoder follows it; the patch with the Table still saves and loads equal
    {
        const pc::LoadResult loaded = pc::parse(pc::serialise(build(true, true).g, 0.0f, 0.0f, 1.0f));
        CHECK(loaded.ok);
        pc::Graph g = loaded.graph;
        const std::vector<pc::FollowModule> fitted = {
            {"pocsag-decoder-1.4.1-abi3-win-x64.dll", "pocsag-decoder", "POCSAG decoder (pager)"},
            {"aprs-decoder-1.0.0-abi3-win-x64.dll", "aprs-decoder", "APRS"},
        };
        const pc::FollowResult r = pc::followDecoderPlugins(g, fitted);
        CHECK(r.moved.size() == 1u);
        CHECK(r.missing.empty());
        const pc::Node* pager = firstOf(g, NodeKind::Decoder, "POCSAG");
        CHECK(pager != nullptr && pager->plugin == "pocsag-decoder-1.4.1-abi3-win-x64.dll");
        CHECK(g.count(NodeKind::Table) == 1u);
        const std::string saved = pc::serialise(g, 0.0f, 0.0f, 1.0f);
        const pc::LoadResult again = pc::parse(saved);
        CHECK(again.ok && again.dropped == 0);
        CHECK(again.graph.count(NodeKind::Table) == 1u);
        CHECK(pc::serialise(again.graph, 0.0f, 0.0f, 1.0f) == saved);
        const pc::Node* pagerAgain = firstOf(again.graph, NodeKind::Decoder, "POCSAG");
        CHECK(pagerAgain != nullptr && pagerAgain->plugin == "pocsag-decoder-1.4.1-abi3-win-x64.dll" && pagerAgain->pluginId == "pocsag-decoder");
    }
    // M6: each lane's own output is unchanged by the other
    {
        const std::string tableOnly = pc::serialise(build(true, false).g, 0.0f, 0.0f, 1.0f);
        CHECK(tableOnly.rfind("foxsdr-patch 6\n", 0) == 0);
        CHECK(tableOnly.find("pid ") == std::string::npos);
        const std::string idsOnly = pc::serialise(build(false, true).g, 0.0f, 0.0f, 1.0f);
        CHECK(idsOnly.rfind("foxsdr-patch 6\n", 0) == 0);
        CHECK(idsOnly.find("\npid ") != std::string::npos);
        const pc::LoadResult t = pc::parse(tableOnly);
        CHECK(t.ok && t.dropped == 0 && t.graph.count(NodeKind::Table) == 1u);
        const pc::LoadResult i = pc::parse(idsOnly);
        CHECK(i.ok && i.dropped == 0 && i.graph.count(NodeKind::Table) == 0u);
    }
    return testSummary("test_patch_table_with_pid");
}
