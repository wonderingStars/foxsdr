// THE SHEDDING GATE SPARES A DECODER THE DSP THREAD CAN KEEP UP WITH (0.99.120 lane SG1; the DAB plugin was silent in 0.99.118 and 0.99.119).
//
// PluginRunner::processIq refuses a heavy I/Q decoder part of the stream when the radio's ring is backlogged. 0.99.118 did it from a ring HALF full;
// on an RTL-SDR at 2.048 MS/s (ring 0.256 s) a 130 ms stall of the DSP thread is half a ring, so a decoder costing two thirds of a block on a thread
// that kept up with a quarter of its time to spare was refused a fifth of the stream, and a DAB decoder with holes decodes nothing.
//
// This test runs the real PluginRunner against a MODEL of the radio's ring and the DSP thread on a VIRTUAL CLOCK (PluginRunner::setShedClockForTest):
// the stand-in decoder advances the clock by the time it "costs", the model adds the rest of the chain's time and the stalls, the source writes in
// 10 ms chunks as the real source thread does, and the ring has the depth Pipeline gives it. Nothing here reads the PC's own clock, so the result
// does not depend on how busy it is: a run is the same on a quiet PC and under ten builds, and 50 runs in a row give the same figures.
//
// What it proves:
//   1. a decoder costing 0.66 of a block (the rest of the chain 0.07), the DSP thread stalled from outside for 50 ms every second and 200 ms every ten,
//      120 s of stream: refused NOTHING, the radio loses nothing, the ring's peak stays under the gate's hard line;
//   2. the same decoder at 1.3 blocks (the thread cannot keep up): it IS shed, the radio still loses nothing;
//   3. a stall that fills the ring past the hard line sheds even a decoder that keeps up, and the radio still loses nothing;
//   4. five decoders of 800 us at 2.4 MS/s (the case the gate was built for) still lose nothing, with the decoders counted as short.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/plugin_api.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;

// ---- the virtual clock ----------------------------------------------------------------------------------------------------------------
std::uint64_t g_now = 1000000000ull;
std::uint64_t virtualClock() { return g_now; }

// ---- the stand-in decoders: each one costs `costNs` of the clock per process() call ------------------------------------------------------
struct Dec {
    std::uint64_t costNs = 0;
    std::uint64_t blocks = 0;
    std::uint64_t frames = 0;
};
Dec g_dec[16];
std::size_t g_next = 0;

void* decCreate(double, double) { return &g_dec[g_next++ % 16]; }
void decProcess(void* h, const float*, size_t frames) {
    Dec* d = static_cast<Dec*>(h);
    ++d->blocks;
    d->frames += frames;
    g_now += d->costNs;
}
int32_t decPoll(void*, char*, size_t) { return 0; }
void decDestroy(void*) {}

CascadeIqDecoderApi makeApi() {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.requiredRateHz = 0.0;
    a.create = &decCreate;
    a.process = &decProcess;
    a.retune = nullptr;
    a.poll_text = &decPoll;
    a.destroy = &decDestroy;
    return a;
}

std::vector<LoadedPlugin> makePlugins(const CascadeIqDecoderApi* api, int n) {
    std::vector<LoadedPlugin> v;
    for (int i = 0; i < n; ++i) {
        LoadedPlugin p;
        p.loaded = true;
        p.name = "Model " + std::to_string(i);
        p.version = "1.0.0";
        p.path = "C:/plugins/model-" + std::to_string(i) + ".dll";
        p.iqDecoder = api;
        v.push_back(p);
    }
    return v;
}

// ---- the radio's ring and the DSP thread ------------------------------------------------------------------------------------------------
constexpr std::size_t kBlock = 1024;
constexpr double kCentre = 100000000.0;
constexpr std::uint64_t kChunkNs = 10000000ull;   // the source writes 10 ms of stream at a time (sourceThreadBody)

// The ring Pipeline gives a source: a quarter of a second of it, rounded up to a power of two (ringCapacityFor).
std::size_t ringCapacity(double rateHz) {
    const double want = std::max(0.25 * rateHz, 8.0 * static_cast<double>(kBlock));
    std::size_t cap = 1;
    while (static_cast<double>(cap) < want) { cap <<= 1; }
    return cap;
}

struct Stall {
    double atS;
    double forMs;
};

struct Scenario {
    const char* name;
    double rateHz = 2048000.0;
    int decoders = 1;
    double decoderBlocks = 0.66;   // what each decoder costs per block, in blocks
    double restBlocks = 0.07;      // the rest of the DSP chain per block, in blocks
    double seconds = 120.0;
    std::vector<Stall> stalls;
};

struct Outcome {
    std::uint64_t blocks = 0;
    std::uint64_t handed = 0;       // frames the first decoder was handed
    std::uint64_t shed = 0;         // frames the runner counted as not handed (all decoders)
    std::uint64_t lost = 0;         // frames the radio's ring dropped
    std::uint64_t total = 0;        // frames the source produced
    double peakPct = 0.0;           // the fullest the ring was when a block was handed over (what processIq is told)
};

// The stalls the brief asks for: 50 ms at every whole second, 200 ms at 5.5 s and every ten seconds after (half a second from any 50 ms one).
std::vector<Stall> briefStalls(double seconds) {
    std::vector<Stall> s;
    for (double t = 1.0; t < seconds; t += 1.0) { s.push_back({t, 50.0}); }
    for (double t = 5.5; t < seconds; t += 10.0) { s.push_back({t, 200.0}); }
    std::sort(s.begin(), s.end(), [](const Stall& a, const Stall& b) { return a.atS < b.atS; });
    return s;
}

Outcome run(const Scenario& sc) {
    const CascadeIqDecoderApi api = makeApi();
    const double blockNs = 1.0e9 * static_cast<double>(kBlock) / sc.rateHz;
    g_next = 0;
    for (Dec& d : g_dec) { d = Dec{}; d.costNs = static_cast<std::uint64_t>(sc.decoderBlocks * blockNs); }
    g_now = 1000000000ull;
    PluginRunner::setShedClockForTest(&virtualClock);
    Outcome out;
    {
        PluginRunner r;
        r.rebuild(makePlugins(&api, sc.decoders), 48000.0, sc.rateHz, kCentre);
        const std::size_t cap = ringCapacity(sc.rateHz);
        const std::uint64_t chunkFrames = static_cast<std::uint64_t>(sc.rateHz * 0.010);
        const std::uint64_t t0 = g_now;
        const std::uint64_t end = t0 + static_cast<std::uint64_t>(sc.seconds * 1e9);
        const std::uint64_t restNs = static_cast<std::uint64_t>(sc.restBlocks * blockNs);
        std::vector<float> iq(kBlock * 2, 0.1f);
        std::uint64_t consumed = 0, lost = 0;
        std::size_t nextStall = 0;
        while (g_now < end) {
            if (nextStall < sc.stalls.size() && g_now >= t0 + static_cast<std::uint64_t>(sc.stalls[nextStall].atS * 1e9)) {
                g_now += static_cast<std::uint64_t>(sc.stalls[nextStall].forMs * 1e6);   // the DSP thread is held up from outside
                ++nextStall;
            }
            const std::uint64_t produced = chunkFrames * ((g_now - t0) / kChunkNs);
            std::uint64_t avail = produced - consumed - lost;
            if (avail > cap) {
                lost += avail - cap;   // the ring was full: what did not fit is gone
                avail = cap;
            }
            if (avail < kBlock) {
                g_now = t0 + ((g_now - t0) / kChunkNs + 1) * kChunkNs;   // the ring ran dry: the thread waits for the next chunk
                continue;
            }
            consumed += kBlock;
            avail -= kBlock;
            out.peakPct = std::max(out.peakPct, 100.0 * static_cast<double>(avail) / static_cast<double>(cap));
            r.processIq(iq.data(), kBlock, static_cast<std::size_t>(avail), cap);
            g_now += restNs;
            ++out.blocks;
        }
        out.handed = g_dec[0].frames;
        out.shed = r.iqShedFrames();
        out.lost = lost;
        out.total = chunkFrames * ((g_now - t0) / kChunkNs);
        r.clear();
    }
    PluginRunner::setShedClockForTest(nullptr);
    return out;
}

void print(const char* name, double rate, const Outcome& o, int decoders = 1) {
    // (refused = the share of ONE decoder's stream not handed to it, averaged over the decoders)
    const double shedPct = o.blocks == 0 ? 0.0 : 100.0 * static_cast<double>(o.shed) / static_cast<double>(o.blocks * kBlock * static_cast<std::uint64_t>(decoders));
    std::printf("%-44s %5.3f MS/s blocks=%8llu refused=%7.3f%% radio-lost=%llu peak-ring=%5.1f%%\n", name, rate / 1e6,
                static_cast<unsigned long long>(o.blocks), shedPct, static_cast<unsigned long long>(o.lost), o.peakPct);
}

}  // namespace

int main() {
    constexpr double kHardPct = static_cast<double>(PluginRunner::kShedHardPercent);

    // ===== 1. A decoder the thread keeps up with, a thread that is stalled from outside =========================================================
    for (const double rate : {2048000.0, 2400000.0, 8000000.0}) {
        Scenario sc{"keeps up"};
        sc.rateHz = rate;
        sc.stalls = briefStalls(sc.seconds);
        const Outcome o = run(sc);
        char label[64];
        std::snprintf(label, sizeof(label), "1 decoder 0.66 block, stalls 50/200 ms");
        print(label, rate, o);
        CHECK(o.blocks > 100000u);
        CHECK(o.shed == 0u);                         // refused NOTHING
        CHECK(o.handed == o.blocks * kBlock);        // every block reached the decoder, whole
        CHECK(o.lost == 0u);                         // the radio lost nothing
        CHECK(o.peakPct < kHardPct);                 // and the ring never came near the line
        CHECK(o.peakPct > 40.0);                     // (the stalls did fill it well past the old half-full line: this is the case that used to be refused)
    }

    // ===== 2. A decoder the thread CANNOT keep up with ==========================================================================================
    for (const double rate : {2048000.0, 2400000.0}) {
        Scenario sc{"cannot keep up"};
        sc.rateHz = rate;
        sc.decoderBlocks = 1.3;
        for (const Stall& st : briefStalls(sc.seconds)) { if (st.forMs < 100.0) { sc.stalls.push_back(st); } }   // (a 200 ms stall on top of a ring the decoder
        // is filling would lose samples under ANY gate that lets the decoder run at all: the figure for it is printed below, not asserted)
        const Outcome o = run(sc);
        print("1 decoder 1.3 blocks, stalls 50 ms", rate, o);
        CHECK(o.shed > 0u);                          // it IS shed...
        CHECK(o.handed > 0u);                        // ...but still runs when the budget allows
        CHECK(o.handed + o.shed == o.blocks * kBlock);   // (nothing is lost silently: every block is handed or counted)
        CHECK(o.lost == 0u);                         // ...and the radio loses nothing
        CHECK(o.peakPct < 100.0);
    }

    {   // (information only: what a decoder that cannot keep up costs the radio when a 200 ms stall also comes; the base gate loses samples here too)
        Scenario sc{"cannot keep up, with the 200 ms stalls"};
        sc.decoderBlocks = 1.3;
        sc.stalls = briefStalls(sc.seconds);
        print("INFO 1 decoder 1.3 blocks, stalls 50/200 ms", sc.rateHz, run(sc));
    }

    // ===== 3. THE RING NEARLY FULL: a keeping-up decoder is shed too ===========================================================================
    {
        Scenario sc{"ring nearly full"};
        sc.seconds = 20.0;
        sc.stalls = {{5.0, 235.0}};                  // 235 ms of a 256 ms ring, then the source's next chunk
        const Outcome o = run(sc);
        print("1 decoder 0.66 block, one 235 ms stall", sc.rateHz, o);
        CHECK(o.peakPct >= kHardPct);
        CHECK(o.shed > 0u);
        CHECK(o.lost == 0u);
        CHECK(o.handed + o.shed == o.blocks * kBlock);
    }

    // ===== 4. MANY HEAVY DECODERS (the case the gate was built for): five of 800 us at 2.4 MS/s ===========================================
    {
        Scenario sc{"five heavy"};
        sc.rateHz = 2400000.0;
        sc.decoders = 5;
        sc.decoderBlocks = 800.0 / (1.0e6 * static_cast<double>(kBlock) / 2400000.0);   // 800 us against a 426.7 us block
        sc.restBlocks = 0.07;
        sc.seconds = 20.0;
        const Outcome o = run(sc);
        print("5 decoders 800 us each", sc.rateHz, o, 5);
        CHECK(o.shed > 0u);
        CHECK(o.lost == 0u);
        CHECK(o.peakPct < 100.0);
        std::uint64_t starved = 0;
        for (int i = 0; i < 5; ++i) { if (g_dec[i].blocks == 0) { ++starved; } }
        CHECK(starved == 0u);                        // the rotation still serves every decoder
    }

    return testSummary("test_plugin_iq_shed_keepup");
}
