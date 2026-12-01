// test_engine_api_patch_live.cpp - DOES THE PATCH KEEP RUNNING WHILE IT IS EDITED? (lane E8, BRIEF-EX row LIVE, 2026-11-30.)
//
// The real engine, a running patch of two radios on the signal generator, and every kind of edit the page can make, sent as the page sends it (the whole graph,
// PATCH_SET_GRAPH). For each edit and each radio it is MEASURED, not assumed, which of these happened:
//
//   kept       the same open radio, its reader still counting blocks, the same DSP set (nothing was rebuilt, so nothing was interrupted)
//   rebuilt    the same open radio, still counting blocks, but a NEW DSP set was published to it: every channel, demodulator and plugin decoder on that
//              radio starts again, and the audio held in its ring is dropped (patch_runner.hpp adoptImpl)
//   reopened   the radio was closed and opened again (its block count starts over)
//   closed     the radio is no longer open
//
// "A new set" is the Runner's own generation count, and "the same radio still reading" is the radio object and its block count.
//
// PART 2 pins what "rebuilt" costs a plugin decoder: the set is built by buildRadioSet, which asks the plugin for a NEW instance of every decoder on that radio,
// the ones the edit did not touch included.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <filesystem>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

#include "check.hpp"
#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_plan.hpp"
#include "core/patch_quickstart.hpp"
#include "core/patch_radio.hpp"
#include "core/patch_runner.hpp"
#include "wire_a_rig.hpp"

using namespace wire_a_rig;
namespace pc = cascade::core::patch;
namespace fs = std::filesystem;

namespace {

enum class Fate { Kept, Rebuilt, Reopened, Closed, Stalled };

const char* word(Fate f) {
    switch (f) {
        case Fate::Kept: return "kept";
        case Fate::Rebuilt: return "rebuilt";
        case Fate::Reopened: return "REOPENED";
        case Fate::Closed: return "closed";
        case Fate::Stalled: return "STALLED";
    }
    return "?";
}

struct Snap {
    const pc::PatchRadio* radio = nullptr;
    std::uint64_t blocks = 0, sets = 0;
};

Snap snap(Rig& r, pc::NodeId node) {
    Snap s;
    if (pc::PatchRadio* p = Access::patchRadio(r.eng, node)) {
        s.radio = p;
        s.blocks = p->blocksRead();
        s.sets = p->runner().generation();
    }
    return s;
}

pc::Graph engineGraph(Rig& r) {
    r.eng.controlPass();
    pc::Graph g;
    std::string why;
    CHECK(pc::graphFromCommandText(r.fact("patch.graph"), g, why));
    return g;
}

bool sendGraph(Rig& r, const pc::Graph& g) {
    const std::string text = pc::graphCommandText(g);
    const testing::Outcome o = r.send(testing::cmd(FOXAPP_OP_PATCH_SET_GRAPH, 0.0, 0), &text);
    return o.landed && o.result.status == FOXAPI_OK;
}

Fate fateOf(const Snap& before, const Snap& after) {
    if (after.radio == nullptr) { return Fate::Closed; }
    // A radio opened again counts its blocks from nothing: after a second of running, fewer blocks than before can only be a new one.
    if (before.radio == nullptr || after.radio != before.radio || after.blocks < before.blocks) { return Fate::Reopened; }
    if (after.blocks == before.blocks) { return Fate::Stalled; }
    return after.sets == before.sets ? Fate::Kept : Fate::Rebuilt;
}

// One edit of the running patch: send it, let the engine run, and say what happened to each of the two radios.
void edit(Rig& r, const char* what, pc::NodeId a, pc::NodeId b, Fate wantA, Fate wantB, const std::function<void(pc::Graph&)>& change) {
    r.settle(900);   // enough blocks behind both radios that a reopened one cannot look like a kept one
    pc::Graph g = engineGraph(r);
    const Snap a0 = snap(r, a), b0 = snap(r, b);
    change(g);
    CHECK(sendGraph(r, g));
    r.settle(350);
    // THEN WAIT FOR EACH SURVIVING RADIO TO READ A FEW MORE BLOCKS, so a new set has been taken up and a busy machine is not mistaken for a stall. A radio
    // that really stalled never gets there and is judged as it stands when the wait ends.
    const auto movedOn = [&r](pc::NodeId id, const Snap& before) {
        const Snap now = snap(r, id);
        return now.radio == nullptr || now.radio != before.radio || now.blocks < before.blocks || now.blocks >= before.blocks + 4;
    };
    // (30 s: on a machine paging under other builds, both readers have been seen to pause 8 to 15 s on an edit that publishes nothing, and then go on.)
    (void)r.until([&] { return movedOn(a, a0) && movedOn(b, b0); }, 30000);
    const Fate fa = fateOf(a0, snap(r, a));
    const Fate fb = fateOf(b0, snap(r, b));
    // A RADIO JUDGED STALLED SAYS WHAT IT WAS DOING: its fault, and how long until it read again (or that it never did), so a stall is told from a slow machine.
    for (const auto& [name, id, before, fate] : {std::tuple<const char*, pc::NodeId, Snap, Fate>{"A", a, a0, fa}, {"B", b, b0, fb}}) {
        if (fate != Fate::Stalled) { continue; }
        pc::PatchRadio* p = Access::patchRadio(r.eng, id);
        const auto from = std::chrono::steady_clock::now();
        const bool resumed = r.until([&] { return snap(r, id).blocks > before.blocks; }, 20000);
        std::printf("  STALL radio %s: %llu blocks at the edit, fault \"%s\", running %d, %s after %.1f more s\n", name, static_cast<unsigned long long>(before.blocks),
                    p != nullptr ? p->fault().c_str() : "(gone)", p != nullptr && p->running() ? 1 : 0, resumed ? "read again" : "STILL NOTHING",
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count());
    }
    std::printf("  | %-58s | radio A %-8s | radio B %-8s |\n", what, word(fa), word(fb));
    CHECK_EQ(std::string(word(fa)), std::string(word(wantA)));
    CHECK_EQ(std::string(word(fb)), std::string(word(wantB)));
}

std::size_t filesIn(const fs::path& dir) {
    std::error_code ec;
    std::size_t n = 0;
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file(ec)) { ++n; }
    }
    return n;
}

struct Parts {
    pc::NodeId radio = 0, channel = 0, demod = 0, speaker = 0, view = 0;
};

Parts chain(pc::Graph& g, const char* name, double centreHz, float y) {
    using pc::NodeKind;
    using pc::PortType;
    Parts p;
    p.radio = g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 40.0f, y);
    pc::Node* r = g.mutableNode(p.radio);
    r->device = "siggen";
    r->freqHz = centreHz;
    r->centreChosen = true;
    r->rateHz = 2.0e6;
    p.view = g.addNode(NodeKind::Display, "Spectrum", PortType::Iq, 40.0f, y + 200.0f);
    p.channel = g.addNode(NodeKind::Channel, name, PortType::Iq, 340.0f, y);
    g.mutableNode(p.channel)->freqHz = centreHz + 300000.0;
    p.demod = g.addNode(NodeKind::Demod, "Demod", PortType::Iq, 640.0f, y);
    g.mutableNode(p.demod)->squelch = false;
    p.speaker = g.addNode(NodeKind::Sink, name, PortType::Audio, 940.0f, y);
    g.mutableNode(p.speaker)->device = "wav";
    CHECK(g.connect(p.radio, 0, p.view, 0) == pc::Connect::Ok);
    CHECK(g.connect(p.radio, 0, p.channel, 0) == pc::Connect::Ok);
    CHECK(g.connect(p.channel, 0, p.demod, 0) == pc::Connect::Ok);
    CHECK(g.connect(p.demod, 0, p.speaker, 0) == pc::Connect::Ok);
    return p;
}

void theRunningPatch(const fs::path& recDir) {
    std::printf("1: a running patch of two radios, edited\n");
    Rig r(fs::path(), recDir);
    r.settle(200);
    CHECK(r.send(testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0.0, 1)).landed);
    pc::Graph g;
    const Parts a = chain(g, "Alpha", 100.0e6, 60.0f);
    const Parts b = chain(g, "Bravo", 145.0e6, 460.0f);
    CHECK(sendGraph(r, g));
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 1)).landed);
    CHECK(r.until([&] { return snap(r, a.radio).blocks > 20 && snap(r, b.radio).blocks > 20; }, 20000));
    if (snap(r, a.radio).radio == nullptr || snap(r, b.radio).radio == nullptr) { return; }
    r.settle(600);
    const std::size_t files = filesIn(recDir);
    CHECK_EQ(files, std::size_t{2});   // one file per speaker

    const pc::NodeId A = a.radio, B = b.radio;
    // --- what interrupts nothing ---------------------------------------------------------------------------------------------------------
    edit(r, "move and resize a node", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) {
        n.mutableNode(a.channel)->x += 120.0f;
        n.mutableNode(a.channel)->w += 40.0f;
    });
    edit(r, "rename a channel", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) { n.mutableNode(a.channel)->name = "Alpha 2"; });
    edit(r, "squelch on, and its level", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) {
        n.mutableNode(a.demod)->squelch = true;
        n.mutableNode(a.demod)->squelchDb = -80.0f;
    });
    edit(r, "add a part with no wire yet", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) { (void)n.addNode(pc::NodeKind::Channel, "Loose", pc::PortType::Iq, 340.0f, 800.0f); });
    edit(r, "add a spectrum on a radio", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) {
        const pc::NodeId v = n.addNode(pc::NodeKind::Display, "Spectrum 2", pc::PortType::Iq, 340.0f, 260.0f);
        (void)n.connect(A, 0, v, 0);
    });
    // --- what rebuilds ONE radio's set, and leaves the other alone ------------------------------------------------------------------------
    edit(r, "change a demodulator's mode", A, B, Fate::Rebuilt, Fate::Kept, [&](pc::Graph& n) { n.mutableNode(a.demod)->mode = 2; });
    edit(r, "retune a channel", A, B, Fate::Rebuilt, Fate::Kept, [&](pc::Graph& n) { n.mutableNode(a.channel)->freqHz += 25000.0; });
    edit(r, "retune the radio's centre (the radio stays open)", A, B, Fate::Rebuilt, Fate::Kept, [&](pc::Graph& n) { n.mutableNode(A)->freqHz += 50000.0; });
    pc::NodeId added = pc::kNoNode;
    edit(r, "wire a new channel to a radio", A, B, Fate::Kept, Fate::Rebuilt, [&](pc::Graph& n) {
        added = n.addNode(pc::NodeKind::Channel, "Charlie", pc::PortType::Iq, 340.0f, 640.0f);
        n.mutableNode(added)->freqHz = n.find(B)->freqHz - 200000.0;
        CHECK(n.connect(B, 0, added, 0) == pc::Connect::Ok);
    });
    edit(r, "delete that channel", A, B, Fate::Kept, Fate::Rebuilt, [&](pc::Graph& n) { n.removeNode(added); });
    edit(r, "cut a speaker's wire", A, B, Fate::Kept, Fate::Rebuilt, [&](pc::Graph& n) { CHECK(n.disconnect({b.demod, 0, b.speaker, 0})); });
    edit(r, "wire it back", A, B, Fate::Kept, Fate::Rebuilt, [&](pc::Graph& n) { CHECK(n.connect(b.demod, 0, b.speaker, 0) == pc::Connect::Ok); });
    // --- what opens or closes ONE radio -------------------------------------------------------------------------------------------------------
    edit(r, "change a radio's sample rate", A, B, Fate::Reopened, Fate::Kept, [&](pc::Graph& n) { n.mutableNode(A)->rateHz = 2.4e6; });
    edit(r, "switch a radio off", A, B, Fate::Kept, Fate::Closed, [&](pc::Graph& n) { n.mutableNode(B)->on = false; });
    edit(r, "switch it on again", A, B, Fate::Kept, Fate::Reopened, [&](pc::Graph& n) { n.mutableNode(B)->on = true; });
    Parts third;
    edit(r, "add a third radio with its own chain", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) { third = chain(n, "Delta", 433.0e6, 900.0f); });
    CHECK(r.until([&] { return snap(r, third.radio).blocks > 5; }, 10000));
    edit(r, "remove the third radio and its chain", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) {
        for (const pc::NodeId id : {third.radio, third.view, third.channel, third.demod, third.speaker}) { CHECK(n.removeNode(id)); }
    });

    // --- a workflow's own switch (Quick Start): the radio it shares keeps running -----------------------------------------------------------------
    edit(r, "put two channels of radio A in a workflow each", A, B, Fate::Kept, Fate::Kept, [&](pc::Graph& n) {
        const pc::FlowId one = n.addFlow("One");
        for (const pc::NodeId id : {a.channel, a.demod, a.speaker}) { CHECK(n.setFlow(id, one)); }
    });
    pc::NodeId second = pc::kNoNode;
    edit(r, "add the second one, running", A, B, Fate::Rebuilt, Fate::Kept, [&](pc::Graph& n) {
        second = n.addNode(pc::NodeKind::Channel, "Echo", pc::PortType::Iq, 340.0f, 700.0f);
        n.mutableNode(second)->freqHz = n.find(A)->freqHz - 400000.0;
        CHECK(n.connect(A, 0, second, 0) == pc::Connect::Ok);
        const pc::FlowId two = n.addFlow("Two");
        CHECK(n.setFlow(second, two));
    });
    edit(r, "STOP one workflow of two on a radio", A, B, Fate::Rebuilt, Fate::Kept, [&](pc::Graph& n) { pc::setWorkflowRunning(n, n.flows().back().id, false); });
    CHECK(snap(r, A).radio != nullptr);
    edit(r, "STOP the only workflow of a radio: that radio closes", A, B, Fate::Kept, Fate::Closed, [&](pc::Graph& n) {
        const pc::FlowId lone = n.addFlow("Lone");
        for (const pc::NodeId id : {b.channel, b.demod, b.speaker}) { CHECK(n.setFlow(id, lone)); }
        pc::setWorkflowRunning(n, lone, false);
    });
    // A STOPPED WORKFLOW'S PARTS ARE NO PROBLEM: with the unwired part of the earlier edit gone, the plan with two stopped workflows can run.
    edit(r, "delete the unwired part", A, B, Fate::Kept, Fate::Closed, [&](pc::Graph& n) {
        std::vector<pc::NodeId> loose;
        for (const pc::Node& x : n.nodes()) {
            if (x.name == "Loose") { loose.push_back(x.id); }
        }
        for (const pc::NodeId id : loose) { n.removeNode(id); }
    });
    CHECK_EQ(r.fact("patch.runnable"), std::string("1"));
    CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 0)).landed);
    r.settle(300);
    CHECK(snap(r, A).radio == nullptr);
}

// --- part 3: QUICK START END TO END through the real engine: two templates on two radios, the mock hardware radio and the signal generator ------------------------

void twoTemplatesOnTwoRadios(const fs::path& recDir) {
    std::printf("3: two Quick Start templates on two radios (the mock radio and the signal generator)\n");
    Access::installFakeRadio(true);
    {
        Rig r(fs::path(), recDir);
        r.settle(200);
        CHECK(r.send(testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0.0, 1)).landed);
        CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_NATIVE_ONLY, 0.0, 0)).landed);
        r.settle(300);
        // the picker's radios, read from the engine's own PATCH_DEVICES list as the page reads them
        pc::QuickContext ctx;
        const int32_t n = r.api()->read_list(r.local->raw(), FOXAPI_LIST_PATCH_DEVICES, 0, nullptr);
        for (int32_t i = 0; i < n; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            r.api()->read_list(r.local->raw(), FOXAPI_LIST_PATCH_DEVICES, static_cast<uint32_t>(i), &it);
            if (!pc::isGeneratorKey(it.detail) && !pc::isIqFileKey(it.detail)) { ctx.radios.push_back({it.detail, it.name, 0, {}}); }
        }
        CHECK(!ctx.radios.empty());
        if (ctx.radios.empty()) { return; }
        const std::string mock = ctx.radios.front().key;
        std::printf("  picker radio: %s\n", ctx.radios.front().label.c_str());

        // two "listen" templates (no plugin needed), their speakers sent to files so the test is silent
        const auto listen = [](const char* title, double a, double b) {
            pc::Blueprint bp;
            bp.title = title;
            bp.listen = {{a, "A"}, {b, "B"}};
            pc::Graph f = pc::fragmentFor(bp, 2.0e6);
            std::vector<pc::NodeId> sinks;
            for (const pc::Node& x : f.nodes()) {
                if (x.kind == pc::NodeKind::Sink) { sinks.push_back(x.id); }
            }
            for (const pc::NodeId id : sinks) { f.mutableNode(id)->device = "wav"; }
            return f;
        };
        std::vector<pc::QuickPick> picks(2);
        picks[0] = {"Tower one", listen("Tower one", 118.1e6, 118.5e6), {}};
        picks[1] = {"Tower two", listen("Tower two", 124.0e6, 124.3e6), {}};
        picks[0].target = pc::defaultTarget(engineGraph(r), picks[0].fragment, ctx);
        CHECK(picks[0].target.kind == pc::RadioTarget::Kind::Device && picks[0].target.key == mock);
        picks[1].target = {pc::RadioTarget::Kind::Generator, ""};
        const pc::QuickResult placed = pc::placeQuickStart(engineGraph(r), picks, ctx);
        CHECK(placed.refusal == pc::QuickRefusal::None);
        if (placed.refusal != pc::QuickRefusal::None || placed.placed.size() != 2u) { return; }
        CHECK(sendGraph(r, placed.graph));
        const pc::NodeId one = placed.placed[0].radio, two = placed.placed[1].radio;
        CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 1)).landed);
        CHECK(r.until([&] { return snap(r, one).blocks > 20 && snap(r, two).blocks > 20; }, 20000));
        std::printf("  radio %u (%s): %llu blocks; radio %u (generator): %llu blocks\n", static_cast<unsigned>(one), "mock radio",
                    static_cast<unsigned long long>(snap(r, one).blocks), static_cast<unsigned>(two), static_cast<unsigned long long>(snap(r, two).blocks));
        CHECK(r.fact("patch.runnable") == "1");
        // each radio's spectrum frame arrives
        for (const pc::NodeId id : {one, two}) {
            std::vector<float> db;
            std::uint64_t seq = 0;
            pc::PatchRadio* radio = Access::patchRadio(r.eng, id);
            CHECK(radio != nullptr && radio->spectrum(db, seq) && db.size() > 100u);
        }
        const pc::Graph live = engineGraph(r);
        CHECK(live.flows().size() == 2u);
        CHECK(live.find(one) != nullptr && live.find(one)->device == mock);
        CHECK(live.find(two) != nullptr && live.find(two)->device == "siggen");
        const std::uint64_t oneAt = snap(r, one).blocks, twoAt = snap(r, two).blocks;
        CHECK(r.until([&] { return snap(r, one).blocks >= oneAt + 60 && snap(r, two).blocks >= twoAt + 60; }, 30000));
        CHECK(r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, 0)).landed);
        r.settle(500);
        // four speakers, four files, each with audio in it (the files are written by their own workers: waited for, not read once)
        const auto filesWithAudio = [&recDir] {
            std::size_t n = 0;
            std::error_code ec;
            for (auto it = fs::recursive_directory_iterator(recDir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
                if (it->is_regular_file(ec) && it->file_size(ec) > 10000u) { ++n; }
            }
            return n;
        };
        (void)r.until([&] { return filesWithAudio() >= 4u; }, 15000);
        const std::size_t withAudio = filesWithAudio();
        std::printf("  speaker files with audio: %zu\n", withAudio);
        CHECK(withAudio >= 4u);
    }
    Access::installFakeRadio(false);
}

// --- part 2: what "rebuilt" costs a plugin decoder -----------------------------------------------------------------------------------------------
int g_creates = 0, g_destroys = 0;
void* liveCreate(double, double) {
    ++g_creates;
    return new int(0);
}
void liveProcess(void*, const float*, std::size_t) {}
std::int32_t livePoll(void*, char*, std::size_t) { return 0; }
void liveDestroy(void* h) {
    ++g_destroys;
    delete static_cast<int*>(h);
}

void aRebuildRestartsEveryDecoderOnThatRadio() {
    std::printf("2: what a rebuilt set costs the decoders on that radio\n");
    CascadeIqDecoderApi api{};
    api.structSize = sizeof(CascadeIqDecoderApi);
    api.create = liveCreate;
    api.process = liveProcess;
    api.poll_text = livePoll;
    api.destroy = liveDestroy;
    const std::vector<pc::DecoderInfo> cat = {{"live.dll", "Live", pc::PortType::Iq, 0.0}};
    std::vector<pc::PluginApis> apis(1);
    apis[0].iq = &api;

    pc::Graph g;
    const pc::NodeId r1 = g.addNode(pc::NodeKind::Radio, "Radio");
    const pc::NodeId r2 = g.addNode(pc::NodeKind::Radio, "Radio");
    const auto decoderOn = [&g](pc::NodeId radio, const char* name) {
        const pc::NodeId d = g.addNode(pc::NodeKind::Decoder, name, pc::PortType::Iq);
        g.mutableNode(d)->plugin = "live.dll";
        CHECK(g.connect(radio, 0, d, 0) == pc::Connect::Ok);
        return d;
    };
    decoderOn(r1, "first");
    decoderOn(r2, "other radio's");
    const std::vector<pc::RadioInfo> radios = {{r1, 2.0e6, 100.0e6}, {r2, 2.0e6, 145.0e6}};
    const auto signature = [&](pc::NodeId radio) { return pc::radioSignature(pc::compile(g, radios, &cat, false), g, radio, 2.0e6, &cat, &apis, {}); };
    const auto build = [&](pc::NodeId radio) { return pc::buildRadioSet(pc::compile(g, radios, &cat, false), g, radio, 2.0e6, &cat, &apis, {}); };

    auto running1 = build(r1);
    auto running2 = build(r2);
    CHECK_EQ(g_creates, 2);
    const std::string s1 = signature(r1), s2 = signature(r2);
    // moving a node changes neither signature: the engine publishes nothing and the instances live on
    g.mutableNode(r1)->x += 50.0f;
    CHECK(signature(r1) == s1);
    CHECK(signature(r2) == s2);
    // a second decoder on radio 1: radio 1's signature moves, radio 2's does not
    decoderOn(r1, "second");
    CHECK(signature(r1) != s1);
    CHECK(signature(r2) == s2);
    g_creates = 0;
    auto next1 = build(r1);
    // THE FINDING: the engine rebuilds radio 1's whole set, which creates TWO instances - the new decoder's AND a fresh one for the first, which the edit never touched.
    CHECK_EQ(g_creates, 2);
    running1 = next1;
    CHECK_EQ(g_destroys, 1);   // ...and the first one's old instance is destroyed with the old set: whatever it was half-way through is lost
    std::printf("  | adding a decoder on a radio                                | %d instance(s) created, %d destroyed (1 new part) |\n", g_creates, g_destroys);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_patch_live\n");
    engine_api_test::hermetic("patch_live");
    std::error_code ec;
    const fs::path recDir = fs::temp_directory_path() / "fox_patch_live_rec";
    fs::remove_all(recDir, ec);
    fs::create_directories(recDir, ec);
    theRunningPatch(recDir);
    aRebuildRestartsEveryDecoderOnThatRadio();
    const fs::path e2eDir = fs::temp_directory_path() / "fox_quickstart_e2e_rec";
    fs::remove_all(e2eDir, ec);
    fs::create_directories(e2eDir, ec);
    twoTemplatesOnTwoRadios(e2eDir);
    fs::remove_all(e2eDir, ec);
    fs::remove_all(recDir, ec);
    return check::finish("test_engine_api_patch_live");
}
