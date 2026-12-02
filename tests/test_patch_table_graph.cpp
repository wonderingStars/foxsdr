// Tests for the patch's TABLE PART in the patch itself (lane E32): core/patch_graph.hpp, patch_plan.hpp, patch_io.hpp, patch_quickstart.hpp, and which decoder lines a Table is given
// (core/patch_table_feed.hpp).
//
//   G1  a Table has one text input that takes many decoders, and no output; nothing else may be wired into it
//   G2  to the plan it is something to run, like a Text out: no "this build does not run it", and a decoder wired only to a Table is shown
//   G3  it is saved and loaded; a patch with a Table and nothing else new is still written as format 6; a patch without one is written as before
//   G4  an older program loses the Table and its wires and keeps the rest (the released reader's rule: a part kind past the last it knows is dropped and counted)
//   G5  workflows treat it as a view, as they treat a Map
//   G6  a Table is given the lines of the patch decoders wired into it, and the receiver's lines of the same plugins; never a blank line; each line once
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <sstream>
#include <string>
#include <vector>

#include "core/patch_graph.hpp"
#include "core/patch_io.hpp"
#include "core/patch_plan.hpp"
#include "core/patch_quickstart.hpp"
#include "core/patch_runner.hpp"
#include "core/patch_table_feed.hpp"
#include "test_check.hpp"

namespace pc = cascade::core::patch;
using pc::NodeId;
using pc::NodeKind;
using pc::PortType;

namespace {

struct Patch {
    pc::Graph g;
    NodeId radio = 0, channel = 0, demod = 0, pager = 0, aprs = 0, table = 0;
};

// Radio -> Channel -> Demod -> two audio decoders -> one Table.
Patch build() {
    Patch p;
    p.radio = p.g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 40, 40);
    pc::Node* r = p.g.mutableNode(p.radio);
    r->device = "siggen";
    r->freqHz = 153.0e6;
    r->rateHz = 2.0e6;
    p.channel = p.g.addNode(NodeKind::Channel, "Channel", PortType::Iq, 300, 40);
    p.g.mutableNode(p.channel)->freqHz = 153.35e6;
    p.demod = p.g.addNode(NodeKind::Demod, "Demod", PortType::Iq, 560, 40);
    p.pager = p.g.addNode(NodeKind::Decoder, "POCSAG", PortType::Audio, 820, 40);
    p.g.mutableNode(p.pager)->plugin = "pocsag.dll";
    p.aprs = p.g.addNode(NodeKind::Decoder, "APRS on two metres", PortType::Audio, 820, 220);
    p.g.mutableNode(p.aprs)->plugin = "aprs.dll";
    p.table = p.g.addNode(NodeKind::Table, "Table", PortType::Text, 1080, 40);
    CHECK(p.g.connect(p.radio, 0, p.channel, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.channel, 0, p.demod, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.demod, 0, p.pager, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.demod, 0, p.aprs, 0) == pc::Connect::Ok);
    return p;
}

std::vector<pc::DecoderInfo> catalogue() {
    pc::DecoderInfo a;
    a.key = "pocsag.dll";
    a.name = "POCSAG";
    a.feed = PortType::Audio;
    pc::DecoderInfo b;
    b.key = "aprs.dll";
    b.name = "APRS";
    b.feed = PortType::Audio;
    return {a, b};
}

void wireUp(Patch& p) {
    CHECK(p.g.connect(p.pager, 0, p.table, 0) == pc::Connect::Ok);
    CHECK(p.g.connect(p.aprs, 0, p.table, 0) == pc::Connect::Ok);
}

void ports() {
    // G1
    Patch p = build();
    const pc::Node* t = p.g.find(p.table);
    CHECK(t != nullptr);
    CHECK(t->inputs.size() == 1u && t->inputs[0] == PortType::Text);
    CHECK(t->outputs.empty());
    wireUp(p);   // two into the one input
    CHECK(p.g.connect(p.pager, 0, p.table, 0) == pc::Connect::AlreadyWired);
    CHECK(p.g.connect(p.demod, 0, p.table, 0) == pc::Connect::TypeMismatch);   // sound
    CHECK(p.g.connect(p.radio, 0, p.table, 0) == pc::Connect::TypeMismatch);   // I/Q
    CHECK(p.g.connect(p.pager, 1, p.table, 0) == pc::Connect::TypeMismatch);   // the decoder's map output
    CHECK(!pc::canBypass(*p.g.find(p.table)));
    // It opens large enough to hold rows and their headings.
    CHECK(t->w >= 480.0f && t->h >= 280.0f);
}

void plan() {
    // G2
    Patch p = build();
    const std::vector<pc::DecoderInfo> cat = catalogue();
    CHECK(!pc::decoderIsShown(p.g, p.pager));
    const pc::Plan before = pc::compile(p.g, 2.0e6, 153.0e6, &cat);
    CHECK(!before.runnable || before.sinks.empty());
    wireUp(p);
    CHECK(pc::decoderIsShown(p.g, p.pager));
    CHECK(pc::decoderIsShown(p.g, p.aprs));
    const pc::Plan plan = pc::compile(p.g, 2.0e6, 153.0e6, &cat);
    CHECK(plan.runnable);
    CHECK(plan.decoders.size() == 2u);
    CHECK(pc::problemsFor(plan, p.table).empty());
    CHECK(pc::problemsFor(plan, p.pager).empty());
    // A Table nothing feeds says so, as any part with an input does.
    Patch bare = build();
    const pc::Plan lone = pc::compile(bare.g, 2.0e6, 153.0e6, &cat);
    const std::vector<pc::Problem> of = pc::problemsFor(lone, bare.table);
    CHECK(of.size() == 1u && of[0] == pc::Problem::NothingFeedsIt);
    // The DSP does not read a Table: adding or wiring one leaves what a radio's set is built from as it was.
    Patch without = build();
    without.g.removeNode(without.table);
    CHECK(without.g.connect(without.pager, 0, without.g.addNode(NodeKind::Sink, "Text out", PortType::Text, 0, 0), 0) == pc::Connect::Ok);
    const pc::Plan a = pc::compile(without.g, 2.0e6, 153.0e6, &cat);
    CHECK(pc::dspSignature(a, without.g, 2.0e6, pc::kNoNode, 48000.0, &cat, nullptr) == pc::dspSignature(plan, p.g, 2.0e6, pc::kNoNode, 48000.0, &cat, nullptr));
}

void saved() {
    // G3
    Patch p = build();
    wireUp(p);
    pc::Node* t = p.g.mutableNode(p.table);
    t->name = "Pager rows";
    t->w = 700.0f;
    t->h = 410.0f;
    const std::string text = pc::serialise(p.g, 1.0f, 2.0f, 1.0f);
    CHECK(text.rfind("foxsdr-patch 6\n", 0) == 0);   // nothing here needs format 7
    const pc::LoadResult r = pc::parse(text);
    CHECK(r.ok);
    CHECK(r.dropped == 0);
    CHECK(r.graph.count(NodeKind::Table) == 1u);
    const pc::Node* back = nullptr;
    for (const pc::Node& n : r.graph.nodes()) {
        if (n.kind == NodeKind::Table) { back = &n; }
    }
    CHECK(back != nullptr);
    if (back != nullptr) {
        CHECK(back->name == "Pager rows");
        CHECK(back->w == 700.0f && back->h == 410.0f);
        CHECK(back->inputs.size() == 1u && back->inputs[0] == PortType::Text);
        std::size_t into = 0;
        for (const pc::Wire& w : r.graph.wires()) { into += w.to == back->id ? 1u : 0u; }
        CHECK(into == 2u);
    }
    CHECK(pc::serialise(r.graph, 1.0f, 2.0f, 1.0f) == text);
    // Kept ids (the window's draft on its way to the engine).
    const pc::LoadResult kept = pc::parse(text, pc::Ids::Keep);
    CHECK(kept.ok && kept.dropped == 0 && kept.graph.find(p.table) != nullptr && kept.graph.find(p.table)->kind == NodeKind::Table);
    // With a part that does need format 7 the file is format 7, and the Table comes back from that too.
    Patch q = build();
    wireUp(q);
    q.g.addNode(NodeKind::Mixer, "Mixer", PortType::Audio, 0, 0);
    const std::string seven = pc::serialise(q.g, 0, 0, 1.0f);
    CHECK(seven.rfind("foxsdr-patch 7\n", 0) == 0);
    const pc::LoadResult r7 = pc::parse(seven);
    CHECK(r7.ok && r7.dropped == 0 && r7.graph.count(NodeKind::Table) == 1u && r7.graph.count(NodeKind::Mixer) == 1u);
    // A part kind this build does not know is still dropped and counted.
    const pc::LoadResult beyond = pc::parse("foxsdr-patch 6\nnode 1 99 2 0 0 10 10 0 0 - - 0 1 -50 1 Later\n");
    CHECK(beyond.ok && beyond.dropped == 1 && beyond.graph.nodes().empty());
}

// The number a Table is written as, and the last number v0.99.117 knows (NodeKind::Scope: its reader drops "kind > Scope").
void older() {
    // G4: the new number is past every older one, and the older ones have not moved.
    CHECK(static_cast<unsigned>(NodeKind::Radio) == 0u);
    CHECK(static_cast<unsigned>(NodeKind::Map) == 6u);
    CHECK(static_cast<unsigned>(NodeKind::Scope) == 10u);
    CHECK(static_cast<unsigned>(NodeKind::Table) == 11u);
}

void workflows() {
    // G5: a stopped workflow keeps a Table that something still running feeds.
    Patch p = build();
    wireUp(p);
    const pc::FlowId one = p.g.addFlow("One");
    const pc::FlowId two = p.g.addFlow("Two");
    CHECK(p.g.setFlow(p.table, one));
    CHECK(p.g.setFlow(p.pager, one));
    CHECK(p.g.setFlow(p.aprs, two));
    p.g.mutableFlow(one)->on = false;
    const pc::Graph run = p.g.effective();
    CHECK(run.find(p.pager) == nullptr);
    CHECK(run.find(p.table) != nullptr);
    // Removing that workflow hands the shared Table to the one still using it.
    p.g.mutableFlow(one)->on = true;
    CHECK(pc::removeWorkflow(p.g, one));
    CHECK(p.g.find(p.pager) == nullptr);
    CHECK(p.g.find(p.table) != nullptr);
    CHECK(p.g.find(p.table) != nullptr && p.g.find(p.table)->flow == two);
    // A Table of a stopped workflow that nothing feeds goes with it.
    Patch q = build();
    const pc::FlowId only = q.g.addFlow("Only");
    CHECK(q.g.setFlow(q.table, only));
    q.g.mutableFlow(only)->on = false;
    CHECK(q.g.effective().find(q.table) == nullptr);
}

pc::DecoderRowIn row(std::uint64_t id, NodeId node, const char* name, const std::string& text, std::uint32_t part = 0, int spaces = 0) {
    pc::DecoderRowIn r;
    r.id = id;
    r.node = node;
    r.name = name;
    r.text = text;
    r.part = part;
    r.spaces = spaces;
    return r;
}

std::string cells(const pc::TableFeed& f, NodeId table) {
    const pc::TableData* t = f.find(table);
    if (t == nullptr) { return "(none)"; }
    std::string s;
    for (const pc::TableRow* r : t->view()) { s += r->from + "/" + r->address + "/" + r->message + ";"; }
    return s;
}

void feed() {
    // G6
    Patch p = build();
    const std::vector<pc::DecoderInfo> cat = catalogue();
    CHECK(p.g.connect(p.pager, 0, p.table, 0) == pc::Connect::Ok);
    pc::TableFeed f;
    f.take({row(1, p.pager, "POCSAG", "POCSAG 1200 addr=1234567 func=3 alpha: HELLO"),
            row(2, p.aprs, "APRS on two metres", "not wired yet"),
            row(3, pc::kNoNode, "POCSAG", "from the receiver"),
            row(4, pc::kNoNode, "APRS", "receiver, not wired"),
            row(5, pc::kNoNode, "Aircraft info", "cannot reach the registry"),
            row(6, p.pager, "POCSAG", "")},   // a private line as a remote session reads it
           p.g, cat, 1000, "%s (receiver)");
    CHECK(f.routedId() == 6u);
    CHECK(cells(f, p.table) == "POCSAG (receiver)//from the receiver;POCSAG/1234567/HELLO;");
    if (cells(f, p.table) != "POCSAG (receiver)//from the receiver;POCSAG/1234567/HELLO;") { std::printf("  got: %s\n", cells(f, p.table).c_str()); }
    // Each row once; wiring a second decoder in brings its later lines, not its earlier ones.
    CHECK(p.g.connect(p.aprs, 0, p.table, 0) == pc::Connect::Ok);
    f.take({row(2, p.aprs, "APRS on two metres", "not wired yet"), row(7, p.aprs, "APRS on two metres", "now wired")}, p.g, cat, 2000, "%s (receiver)");
    CHECK(cells(f, p.table) == "APRS on two metres//now wired;POCSAG (receiver)//from the receiver;POCSAG/1234567/HELLO;");
    // A long line that crossed as several rows is one row; one whose first row is gone stands on its own.
    pc::TableFeed g;
    g.take({row(8, p.pager, "POCSAG", "  tail of a line whose head is gone", 2, 1), row(9, p.pager, "POCSAG", "POCSAG 1200 addr=1234567 func=3 alpha: one two"), row(10, p.pager, "POCSAG", "  three", 1, 1),
            row(11, p.pager, "POCSAG", "  four", 2, 0), row(12, p.aprs, "APRS on two metres", "its own")},
           p.g, cat, 3000, "%s (receiver)");
    CHECK(cells(g, p.table) == "APRS on two metres//its own;POCSAG/1234567/one two threefour;POCSAG//tail of a line whose head is gone;");
    // Two Tables are two sets of rows, each by its own wires. With no Table at all, rows are passed over, so one added later starts empty.
    const NodeId second = p.g.addNode(NodeKind::Table, "Table", PortType::Text, 0, 600);
    CHECK(p.g.connect(p.aprs, 0, second, 0) == pc::Connect::Ok);
    f.take({row(13, p.pager, "POCSAG", "pager only"), row(14, p.aprs, "APRS on two metres", "both")}, p.g, cat, 4000, "%s (receiver)");
    CHECK(cells(f, second) == "APRS on two metres//both;");
    CHECK(f.find(p.table) != nullptr && f.find(p.table)->size() == 5u);
    pc::TableFeed late;
    late.skipTo(20);
    late.take({row(19, p.pager, "POCSAG", "before"), row(21, p.pager, "POCSAG", "after")}, p.g, cat, 1, "%s (receiver)");
    CHECK(cells(late, p.table) == "POCSAG//after;");
    // A removed Table takes its rows with it, and its settings.
    f.of(second).setFind("x");
    p.g.removeNode(second);
    f.dropGone(p.g);
    CHECK(f.find(second) == nullptr);
    CHECK(f.find(p.table) != nullptr);
    f.clear();
    CHECK(f.find(p.table) == nullptr);
}

}  // namespace

int main() {
    ports();
    plan();
    saved();
    older();
    workflows();
    feed();
    return testSummary("test_patch_table_graph");
}
