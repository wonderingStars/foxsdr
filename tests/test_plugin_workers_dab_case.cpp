// THE DAB CASE (0.99.120 lane DT2; the owner's own PC, 9 Dec 2026): one I/Q decoder that costs about two thirds of real time at 2.048 MS/s, on a radio
// whose ring is 250 ms. Inline on the DSP thread it takes the thread's headroom, the ring backs up past kShedBacklogPercent, and the shedding gate refuses
// the decoder part of the stream - and a DAB decoder with holes decodes nothing. On its own thread it must be handed every sample.
//
// A MODEL OF THE RADIO AND THE DSP THREAD, in real time, without a radio: a producer thread makes a 1024-frame block every 500 us (2.048 MS/s) into a
// ring of 524288 frames (it drops a block that does not fit, as the radio's does); this thread is the DSP thread: it takes a block when one is there, spends
// the chain's own cost (otherUs, a timed busy loop of processor work), and calls PluginRunner::processIq with the ring's backlog, as the pipeline does.
// The decoder stand-in does 330 us of processor work per block (0.66 of real time). The numbers printed are the evidence in REPORT-DT2.md.
//
//   1  inline (the decoder on the DSP thread, as released in 0.99.119): the ring backs up and the decoder is refused part of the stream      [seconds: DT2_DAB_SECONDS, default 6]
//   2  its own thread, quiet PC: every sample handed over, nothing shed, the ring never near the line                                         [default 10]
//   3  its own thread, other processes loading about 90 % of the PC's processors: the same                                                   [default 10]
//   DT2_DAB_SECONDS=120 runs 2 and 3 for 120 s each (and 1 for 20).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "core/plugin_runner.hpp"
#include "core/thread_priority.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
using Clock = std::chrono::steady_clock;

constexpr double kRate = 2048000.0;
constexpr double kCentre = 225648000.0;   // DAB 12B
constexpr std::size_t kBlock = 1024;
constexpr std::uint64_t kRing = 524288;   // frames: 256 ms
constexpr double kBlockUs = 1.0e6 * 1024.0 / 2048000.0;   // 500
constexpr double kDecoderUs = 330.0;      // 0.66 of real time
// The inline case (the decoder on the DSP thread, as released) gets a heavier chain (300 us): on a fast core the decoder alone can cost as little as
// 233 us, which with 210 us of chain just fits in 500 us on a quiet PC, and a refusal that depends on which core the thread was given is not a test.
constexpr double kOtherInlineUs = 300.0;
constexpr double kOtherUs = 210.0;        // the rest of the chain's cost per block (the owner's log read cost 361 us in all with the decoder inline)

unsigned usableCpus() {
#if defined(_WIN32)
    DWORD_PTR proc = 0;
    DWORD_PTR sys = 0;
    if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc, &sys) != 0 && proc != 0) {
        unsigned n = 0;
        for (DWORD_PTR m = proc; m != 0; m >>= 1) { n += static_cast<unsigned>(m & 1u); }
        if (n != 0) { return n; }
    }
#endif
    const unsigned n = std::thread::hardware_concurrency();
    return n != 0 ? n : 4u;
}

class Burners {
public:
    explicit Burners(unsigned n) {
        for (unsigned i = 0; i < n; ++i) { threads_.emplace_back([this] { spin(); }); }
    }
    ~Burners() {
        stop_.store(true, std::memory_order_release);
        for (std::thread& t : threads_) { t.join(); }
    }
    Burners(const Burners&) = delete;
    Burners& operator=(const Burners&) = delete;

private:
    void spin() {
        double x = 1.0;
        while (!stop_.load(std::memory_order_relaxed)) {
            for (int i = 0; i < 20000; ++i) { x = x * 1.0000001 + 1e-9; }
            sink_.store(x, std::memory_order_relaxed);
        }
    }
    std::atomic<bool> stop_{false};
    std::atomic<double> sink_{0.0};
    std::vector<std::thread> threads_;
};

std::atomic<double> g_sink{0.0};
void spinWork(std::uint64_t iterations) {
    double x = 1.0;
    for (std::uint64_t i = 0; i < iterations; ++i) { x = x * 1.0000001 + 1e-9; }
    g_sink.store(x, std::memory_order_relaxed);
}
double g_itersPerUs = 0.0;
void calibrate() {
    spinWork(300000);
    double best = 1e18;
    for (int k = 0; k < 5; ++k) {
        const auto t0 = Clock::now();
        spinWork(2000000);
        best = std::min(best, std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    }
    g_itersPerUs = 2000000.0 / best;
}
std::uint64_t itersFor(double us) { return static_cast<std::uint64_t>(us * g_itersPerUs); }

// ---- the decoder stand-in ----
std::atomic<std::uint64_t> g_frames{0};
std::atomic<std::uint64_t> g_blocks{0};
std::uint64_t g_decoderIters = 0;
std::atomic<int> g_destroyed{0};
void* create(double, double) { return &g_blocks; }
std::atomic<std::uint64_t> g_decNs{0};      // wall time spent inside process(), all calls
std::atomic<std::uint64_t> g_decMaxNs{0};   // the longest single call

// ---- which kind of core a thread is on (hybrid PCs: i9-14900K has 8 fast cores of two threads and 16 slow ones) ------------------------------
// kindOfCpu[n]: 1 = the logical processor is of the highest EfficiencyClass (the fast cores), 0 = a lower one. `hybrid` is false when every
// processor has the same class (then everything counts as kind 1).
// Source: GetLogicalProcessorInformationEx(RelationProcessorCore), PROCESSOR_RELATIONSHIP::EfficiencyClass ("a higher value means intrinsically
// greater performance and less efficiency"; nonzero only on heterogeneous PCs: learn.microsoft.com/windows/win32/api/winnt/ns-winnt-processor_relationship).
std::vector<unsigned char> g_kindOfCpu;
bool g_hybrid = false;
void loadCoreKinds() {
#if defined(_WIN32)
    DWORD len = 0;
    (void)::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) { return; }
    std::vector<unsigned char> buf(len);
    if (::GetLogicalProcessorInformationEx(RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len) == 0) { return; }
    std::vector<std::pair<unsigned, unsigned char>> cpuClass;   // (logical processor in group 0, class)
    unsigned char lo = 255;
    unsigned char hi = 0;
    for (DWORD off = 0; off < len;) {
        const auto* e = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buf.data() + off);
        if (e->Relationship == RelationProcessorCore) {
            const unsigned char cls = e->Processor.EfficiencyClass;
            lo = std::min(lo, cls);
            hi = std::max(hi, cls);
            for (WORD g = 0; g < e->Processor.GroupCount; ++g) {
                if (e->Processor.GroupMask[g].Group != 0) { continue; }
                for (unsigned bit = 0; bit < 64; ++bit) {
                    if ((e->Processor.GroupMask[g].Mask & (static_cast<KAFFINITY>(1) << bit)) != 0) { cpuClass.emplace_back(bit, cls); }
                }
            }
        }
        off += e->Size;
    }
    g_hybrid = hi > lo;
    g_kindOfCpu.assign(64, 1);
    for (const auto& c : cpuClass) { g_kindOfCpu[c.first] = (!g_hybrid || c.second == hi) ? 1 : 0; }
#endif
}
unsigned currentKind() {
#if defined(_WIN32)
    const unsigned n = ::GetCurrentProcessorNumber();
    return n < g_kindOfCpu.size() ? g_kindOfCpu[n] : 1u;
#else
    return 1u;
#endif
}
// The stand-in's cost is stated for a FAST core (the owner's 0.66 of real time is what a decoder costs where the PC runs it at full speed): the
// calibration runs pinned to one on a hybrid PC (this test thread only, put back at once; the application never pins).
void calibrateOnFastCore() {
#if defined(_WIN32)
    if (g_hybrid) {
        DWORD_PTR proc = 0;
        DWORD_PTR sys = 0;
        if (::GetProcessAffinityMask(::GetCurrentProcess(), &proc, &sys) != 0) {
            for (unsigned bit = 0; bit < 64; ++bit) {
                if ((proc & (static_cast<DWORD_PTR>(1) << bit)) != 0 && bit < g_kindOfCpu.size() && g_kindOfCpu[bit] == 1) {
                    const DWORD_PTR old = ::SetThreadAffinityMask(::GetCurrentThread(), static_cast<DWORD_PTR>(1) << bit);
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    calibrate();
                    if (old != 0) { (void)::SetThreadAffinityMask(::GetCurrentThread(), old); }
                    return;
                }
            }
        }
    }
#endif
    calibrate();
}
// per kind: calls of the decoder's process() that began and ended on that kind, and their wall time; DSP-thread blocks begun on that kind
std::atomic<std::uint64_t> g_kindCalls[2]{{0}, {0}};
std::atomic<std::uint64_t> g_kindNs[2]{{0}, {0}};
std::atomic<std::uint64_t> g_cpuHist[64];         // decoder calls by the logical processor they began on
std::atomic<std::uint64_t> g_kindMixed{0};        // calls that moved between kinds while running
std::atomic<std::uint64_t> g_dspKindBlocks[2]{{0}, {0}};

void process(void*, const float*, size_t frames) {
    const auto t0 = Clock::now();
    const unsigned kindBefore = currentKind();
#if defined(_WIN32)
    ++g_cpuHist[::GetCurrentProcessorNumber() & 63u];
#endif
    spinWork(g_decoderIters);
    const unsigned kindAfter = currentKind();
    const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    if (kindBefore == kindAfter) {
        ++g_kindCalls[kindBefore];
        g_kindNs[kindBefore] += ns;
    } else {
        ++g_kindMixed;
    }
    g_decNs += ns;
    if (ns > g_decMaxNs.load(std::memory_order_relaxed)) { g_decMaxNs.store(ns, std::memory_order_relaxed); }
    g_frames += frames;
    ++g_blocks;
}
void retune(void*, double) {}
int32_t pollText(void*, char*, size_t) { return 0; }
void destroy(void*) { ++g_destroyed; }

const CascadeIqDecoderApi kIq = [] {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.create = &create;
    a.process = &process;
    a.retune = &retune;
    a.poll_text = &pollText;
    a.destroy = &destroy;
    return a;
}();

struct Result {
    std::uint64_t consumed = 0;      // frames the DSP thread took from the ring
    std::uint64_t produced = 0;
    std::uint64_t ringDropped = 0;   // frames the radio's ring could not take
    std::uint64_t decoderFrames = 0; // frames the decoder was handed
    std::uint64_t shed = 0;          // PluginRunner::iqShedFrames()
    double maxBacklogPct = 0.0;
    double secondsOverLine = 0.0;    // time the ring spent at or over kShedBacklogPercent
    double wallS = 0.0;
    double workerOnFastCores = 1.0;   // share of the decoder's calls made on fast cores (1 where the PC is not hybrid)
};

Result runCase(const char* name, bool workers, bool loaded, double seconds, double otherUs = kOtherUs) {
    g_frames = 0;
    g_blocks = 0;
    g_decNs = 0;
    g_decMaxNs = 0;
    for (int k = 0; k < 2; ++k) { g_kindCalls[k] = 0; g_kindNs[k] = 0; g_dspKindBlocks[k] = 0; }
    g_kindMixed = 0;
    for (auto& h : g_cpuHist) { h = 0; }
    g_destroyed = 0;
    PluginRunner::setIqWorkersEnabledForTest(workers);
    LoadedPlugin p;
    p.loaded = true;
    p.name = "DAB / DAB+ Radio";
    p.version = "0.7.3";
    p.path = std::string("C:/plugins/dab_case_") + name + ".dll";
    p.iqDecoder = &kIq;
    PluginRunner r;
    r.rebuild({p}, 48000.0, kRate, kCentre);
    CHECK(r.activeCount() == 1u);

    std::atomic<std::uint64_t> produced{0};
    std::atomic<std::uint64_t> consumed{0};
    std::atomic<std::uint64_t> ringDropped{0};
    std::atomic<bool> stop{false};
    const unsigned cpus = usableCpus();
    std::unique_ptr<Burners> burners;
    if (loaded) {
        // about 90 % of the usable processors in all: this test's own three busy threads (radio, DSP, decoder) plus the burners
        const unsigned want = (cpus * 9u + 5u) / 10u;
        const unsigned nb = want > 3u ? want - 3u : 1u;
        burners = std::make_unique<Burners>(nb);
        std::printf("  loading: %u burner threads on %u usable processors, plus this test's own three busy threads = about %u %%\n", nb, cpus, 100u * (nb + 3u) / cpus);
    }
    const auto t0 = Clock::now();
    std::thread radio([&] {
        const cascade::core::ThreadPriorityScope raisedRadio;   // as the source thread of the application (iq_rate_feed.cpp)
        const auto start = Clock::now();
        std::uint64_t n = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            const auto due = start + std::chrono::nanoseconds(static_cast<std::int64_t>(static_cast<double>(n) * kBlockUs * 1000.0));
            while (Clock::now() < due) {
                if (stop.load(std::memory_order_relaxed)) { return; }
                std::this_thread::yield();
            }
            ++n;
            if (produced.load(std::memory_order_relaxed) - consumed.load(std::memory_order_acquire) + kBlock > kRing) {
                ringDropped.fetch_add(kBlock, std::memory_order_relaxed);
            } else {
                produced.fetch_add(kBlock, std::memory_order_release);
            }
        }
    });

    const std::vector<float> iq(kBlock * 2, 0.25f);
    const cascade::core::ThreadPriorityScope raisedDsp;   // as the DSP thread of the application (pipeline.cpp)
    Result res;
    auto lastLook = Clock::now();
    const std::uint64_t otherIters = itersFor(otherUs);
    while (std::chrono::duration<double>(Clock::now() - t0).count() < seconds) {
        const std::uint64_t backlog = produced.load(std::memory_order_acquire) - consumed.load(std::memory_order_relaxed);
        const auto now = Clock::now();
        const double pct = 100.0 * static_cast<double>(backlog) / static_cast<double>(kRing);
        res.maxBacklogPct = std::max(res.maxBacklogPct, pct);
        if (pct >= static_cast<double>(PluginRunner::kShedBacklogPercent)) {
            res.secondsOverLine += std::chrono::duration<double>(now - lastLook).count();
        }
        lastLook = now;
        if (backlog < kBlock) {
            std::this_thread::yield();
            continue;
        }
        ++g_dspKindBlocks[currentKind()];
        spinWork(otherIters);   // the rest of the chain
        r.processIq(iq.data(), kBlock, static_cast<std::size_t>(backlog), static_cast<std::size_t>(kRing));
        consumed.fetch_add(kBlock, std::memory_order_release);
    }
    stop.store(true);
    radio.join();
    burners.reset();
    res.wallS = std::chrono::duration<double>(Clock::now() - t0).count();
    (void)r.settleIqWorkersForTest(20000);
    res.consumed = consumed.load();
    res.produced = produced.load();
    res.ringDropped = ringDropped.load();
    res.decoderFrames = g_frames.load();
    res.shed = r.iqShedFrames();
    r.clear();
    CHECK(g_destroyed.load() == 1);
    std::printf("DAB case [%s] %.0f s: radio made %llu frames, DSP took %llu, ring dropped %llu, decoder handed %llu (%.3f%% of taken), shed %llu, "
                "ring backlog max %.1f%% (line %zu%%), time at/over the line %.2f s\n",
                name, res.wallS, static_cast<unsigned long long>(res.produced), static_cast<unsigned long long>(res.consumed),
                static_cast<unsigned long long>(res.ringDropped), static_cast<unsigned long long>(res.decoderFrames),
                res.consumed != 0 ? 100.0 * static_cast<double>(res.decoderFrames) / static_cast<double>(res.consumed) : 0.0,
                static_cast<unsigned long long>(res.shed), res.maxBacklogPct, PluginRunner::kShedBacklogPercent, res.secondsOverLine);
    const std::uint64_t calls = g_blocks.load();
    std::printf("    decoder call: mean %.0f us wall (%.0f us of work), longest %.1f ms, calls %llu\n",
                calls != 0 ? static_cast<double>(g_decNs.load()) / 1000.0 / static_cast<double>(calls) : 0.0, kDecoderUs,
                static_cast<double>(g_decMaxNs.load()) / 1.0e6, static_cast<unsigned long long>(calls));
    if (g_hybrid) {
        for (int k = 1; k >= 0; --k) {
            const std::uint64_t c = g_kindCalls[k].load();
            std::printf("    %s cores: decoder worker %llu calls, mean %.0f us wall per block; DSP thread began %llu blocks there\n", k == 1 ? "fast" : "slow",
                        static_cast<unsigned long long>(c), c != 0 ? static_cast<double>(g_kindNs[k].load()) / 1000.0 / static_cast<double>(c) : 0.0,
                        static_cast<unsigned long long>(g_dspKindBlocks[k].load()));
        }
        std::printf("    decoder calls by processor:");
        for (unsigned i = 0; i < 64; ++i) {
            if (g_cpuHist[i].load() != 0) { std::printf(" %u:%llu", i, static_cast<unsigned long long>(g_cpuHist[i].load())); }
        }
        std::printf("\n");
        std::printf("    (calls that moved between a fast and a slow core while running: %llu)\n", static_cast<unsigned long long>(g_kindMixed.load()));
    }
    res.workerOnFastCores = g_hybrid && calls != 0 ? static_cast<double>(g_kindCalls[1].load()) / static_cast<double>(calls) : 1.0;
    return res;
}

}  // namespace

int main() {
    double secs = 0.0;
    if (const char* e = std::getenv("DT2_DAB_SECONDS")) { secs = std::atof(e); }
    const bool long_ = secs >= 60.0;
    const double inlineS = long_ ? 20.0 : 6.0;
    const double ownS = long_ ? secs : 10.0;
    // The lane CPU cap (fix119/cpu_cap.ps1) narrows a lane process's affinity a few seconds after it starts; read the mask only after that.
    std::this_thread::sleep_for(std::chrono::seconds(8));
    loadCoreKinds();
    // DT2_DAB_FASTCORES=0: the request for the fast cores of a hybrid PC (thread_priority.hpp) is not made, to compare placement and cost with and without it
    if (const char* q = std::getenv("DT2_DAB_FASTCORES")) { cascade::core::FastCoresScope::setDisabledForTest(std::atoi(q) == 0); }
    std::printf("core kinds: %s\n", g_hybrid ? "hybrid PC (fast and slow cores, by EfficiencyClass)" : "all processors alike");
    calibrateOnFastCore();
    g_decoderIters = itersFor(kDecoderUs);
    std::printf("calibration: %.1f iterations/us; decoder %.0f us/block (%.2f of real time), rest of the chain %.0f us, cpus %u\n", g_itersPerUs, kDecoderUs,
                kDecoderUs / kBlockUs, kOtherUs, usableCpus());

    // 1. as released: the decoder takes the DSP thread's headroom, the ring backs up past the line, the decoder is refused part of the stream
    {
        const Result r = runCase("inline-quiet", false, false, inlineS, kOtherInlineUs);
        CHECK(r.maxBacklogPct >= static_cast<double>(PluginRunner::kShedBacklogPercent));
        CHECK(r.shed > 0u);
        CHECK(r.decoderFrames < r.consumed);
    }
    // 2. its own thread, quiet PC: every sample, nothing shed, the ring never near the line
    {
        const Result r = runCase("own-thread-quiet", true, false, ownS);
        CHECK(r.shed == 0u);
        CHECK(r.decoderFrames == r.consumed);
        CHECK(r.maxBacklogPct < static_cast<double>(PluginRunner::kShedBacklogPercent));
        CHECK(r.ringDropped == 0u);
        CHECK(r.workerOnFastCores >= 0.5);   // on a hybrid PC the worker is mostly run on the fast cores (95 to 100 percent measured with the request, 0 without it) (thread_priority.hpp, FastCoresScope)
    }
    // 3. its own thread, other processes loading about 90 % of the processors
    {
        const Result r = runCase("own-thread-loaded-90", true, true, ownS);
        CHECK(r.shed == 0u);
        CHECK(r.decoderFrames == r.consumed);
        CHECK(r.maxBacklogPct < static_cast<double>(PluginRunner::kShedBacklogPercent));
        CHECK(r.ringDropped == 0u);
        // (loaded: the fast cores are full of the other programs and the request is only a preference; where the worker ran is printed, not checked)
    }
    PluginRunner::setIqWorkersEnabledForTest(true);
    return testSummary("test_plugin_workers_dab_case");
}
