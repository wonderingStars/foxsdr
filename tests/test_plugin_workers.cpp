// THE I/Q DECODERS' OWN THREADS (0.99.119 fix lane J1B, core/iq_decode_worker.hpp): what the plugin interface promised on the DSP
// thread is still true on a worker.
//
//   order      blocks arrive in order, once each; a fast decoder gets every one and the same bytes as when it ran inline
//   retune     heard before the first block received after it, and no block received before it is handed over afterwards
//   serialised process, retune, poll_text, pull, active, poll_image, release_image and press of one plugin never overlap, and the
//              first five are made by one thread
//   audio      a decoder's own sound reaches the speakers' path without a break
//   unload     clear() returns with a full queue; with a process() that never returns it returns within the bound, does not destroy
//              that handle, keeps the module and switches the plugin off, and the call in flight names the plugin
//   inline     a plugin the transmit path also calls stays on the caller's thread
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_fault.hpp"
#include "core/plugin_runner.hpp"
#include "core/thread_beats.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::HostImage;
using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
namespace fault = cascade::core::fault;
namespace beats = cascade::core::beats;
using Clock = std::chrono::steady_clock;

constexpr double kRate = 2400000.0;
constexpr double kCentre = 100000000.0;
constexpr std::size_t kBlock = 1024;

struct Event {
    char what;      // 'P' process, 'R' retune
    double value;   // the block's serial number, or the centre
};

// One stand-in plugin. Every capability's create() returns this object, so `inside` counts calls into the PLUGIN, whichever handle.
struct Probe {
    std::atomic<int> inside{0};
    std::atomic<int> overlaps{0};
    std::mutex m;
    std::vector<Event> events;
    std::vector<std::thread::id> threads;   // the distinct threads of process / retune / poll_text / pull / active
    std::uint64_t hash = 1469598103934665603ull;
    std::atomic<std::uint64_t> blocks{0};
    std::atomic<std::uint64_t> frames{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> pulls{0};
    std::atomic<int> presses{0};
    std::atomic<int> images{0};
    std::atomic<int> releases{0};
    std::atomic<bool> active{true};
    int processUs = 0;          // sleep inside process()
    int lineEvery = 0;          // a decoded line every N blocks
    std::uint64_t linedAt = 0;
    int ramp = 0;
    // the gate: process() waits here while `shut`
    std::mutex gm;
    std::condition_variable gcv;
    bool shut = false;
    std::atomic<bool> waiting{false};

    void reset() {
        inside = 0; overlaps = 0; events.clear(); threads.clear(); hash = 1469598103934665603ull; blocks = 0; frames = 0;
        destroyed = 0; pulls = 0; presses = 0; images = 0; releases = 0; active = true; processUs = 0; lineEvery = 0; linedAt = 0;
        ramp = 0; shut = false; waiting = false;
    }
};
Probe g;

struct Inside {
    explicit Inside(bool decodeThread) {
        if (g.inside.fetch_add(1) != 0) { ++g.overlaps; }
        if (!decodeThread) { return; }
        std::lock_guard<std::mutex> lock(g.m);
        const std::thread::id me = std::this_thread::get_id();
        for (const std::thread::id& t : g.threads) {
            if (t == me) { return; }
        }
        g.threads.push_back(me);
    }
    ~Inside() { g.inside.fetch_sub(1); }
};

void* create(double, double) { return &g; }
void process(void*, const float* iq, size_t frames) {
    const Inside in(true);
    {
        std::lock_guard<std::mutex> lock(g.m);
        g.events.push_back({'P', static_cast<double>(iq[0])});
        for (std::size_t k = 0; k < frames * 2; ++k) {
            std::uint32_t bits;
            std::memcpy(&bits, &iq[k], sizeof(bits));
            g.hash = (g.hash ^ bits) * 1099511628211ull;
        }
    }
    g.frames += frames;
    ++g.blocks;
    if (g.processUs > 0) { std::this_thread::sleep_for(std::chrono::microseconds(g.processUs)); }
    std::unique_lock<std::mutex> gate(g.gm);
    while (g.shut) {
        g.waiting = true;
        g.gcv.wait(gate);
    }
}
void retune(void*, double hz) {
    const Inside in(true);
    std::lock_guard<std::mutex> lock(g.m);
    g.events.push_back({'R', hz});
}
int32_t pollText(void*, char* buf, size_t cap) {
    const Inside in(true);
    const std::uint64_t n = g.blocks.load();
    if (g.lineEvery == 0 || n < g.linedAt + static_cast<std::uint64_t>(g.lineEvery)) { return 0; }
    g.linedAt += static_cast<std::uint64_t>(g.lineEvery);
    const int len = std::snprintf(buf, cap, "line %llu\n", static_cast<unsigned long long>(g.linedAt));
    return len;
}
void destroy(void*) { ++g.destroyed; }

int32_t pull(void*, float* out, size_t frames) {
    const Inside in(true);
    ++g.pulls;
    for (std::size_t i = 0; i < frames; ++i) {
        out[i] = static_cast<float>(g.ramp) / 1024.0f;
        g.ramp = (g.ramp + 1) % 1000;
    }
    return static_cast<int32_t>(frames);
}
int32_t isActive(void*) {
    const Inside in(true);
    return g.active ? 1 : 0;
}

std::uint8_t g_pixels[16 * 16];
int32_t pollImage(void*, CascadeImage* out) {
    const Inside in(false);   // (the GUI thread's call: serialised, not the decode thread)
    out->width = 16;
    out->height = 16;
    out->stride = 16;
    out->format = CASCADE_IMAGE_GRAY8;
    out->pixels = g_pixels;
    out->complete = 1;
    out->sequence = static_cast<std::uint32_t>(++g.images);
    return 1;
}
void releaseImage(void*, const CascadeImage*) {
    const Inside in(false);
    ++g.releases;
}
void press(std::uint32_t, std::uint32_t) {
    const Inside in(false);
    ++g.presses;
}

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

const CascadeImageDecoderApi kImage = [] {
    CascadeImageDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeImageDecoderApi));
    a.inputKind = CASCADE_INPUT_IQ;
    a.create = &create;
    a.process = [](void*, const float*, size_t) {
        const Inside in(true);
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    };
    a.retune = &retune;
    a.poll_image = &pollImage;
    a.release_image = &releaseImage;
    a.poll_text = [](void*, char*, size_t) -> int32_t { const Inside in(true); return 0; };
    a.destroy = &destroy;
    return a;
}();

const CascadeImageInputApi kInput = [] {
    CascadeImageInputApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeImageInputApi));
    a.press = &press;
    return a;
}();

const CascadeAudioOutApi kAudio = [] {
    CascadeAudioOutApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeAudioOutApi));
    a.sampleRateHz = 48000;
    a.channels = 1;
    a.pull = &pull;
    a.active = &isActive;
    return a;
}();

const CascadeTxAudioApi kTx = [] {
    CascadeTxAudioApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeTxAudioApi));
    a.sampleRateHz = 48000;
    a.channels = 1;
    a.pull = &pull;
    a.active = &isActive;
    return a;
}();

const CascadeDecoderApi kAudioIn = [] {
    CascadeDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeDecoderApi));
    a.requiredRateHz = 48000;
    a.create = [](uint32_t) -> void* { return &g; };
    a.process = [](void*, const float*, size_t) {};
    a.poll_text = [](void*, char*, size_t) -> int32_t { return 0; };
    a.destroy = &destroy;
    return a;
}();

// A new file name for every case: a plugin switched off in one case stays off for the process.
LoadedPlugin plugin(const char* file) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = file;
    p.version = "1.0.0";
    p.path = std::string("C:/plugins/") + file + ".dll";
    p.iqDecoder = &kIq;
    return p;
}

std::vector<float> block(int serial) {
    std::vector<float> iq(kBlock * 2, 0.25f);
    iq[0] = static_cast<float>(serial);
    return iq;
}

void feed(PluginRunner& r, int from, int to) {
    for (int s = from; s <= to; ++s) {
        const std::vector<float> iq = block(s);
        r.processIq(iq.data(), kBlock);
    }
}

void rebuildWith(PluginRunner& r, const LoadedPlugin& p) { r.rebuild({p}, 48000.0, kRate, kCentre); }

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// ---- order, every block, identical output -------------------------------------------------------------------------------------------
void testSameAsInline() {
    std::uint64_t hash[2] = {0, 0};
    std::vector<std::string> lines[2];
    for (int workers = 0; workers < 2; ++workers) {
        g.reset();
        g.lineEvery = 50;
        PluginRunner::setIqWorkersEnabledForTest(workers != 0);
        PluginRunner r;
        rebuildWith(r, plugin("same"));
        // Paced in bursts of less than the queue holds, so a fast decoder has no reason to miss one.
        for (int b = 0; b < 10; ++b) {
            feed(r, b * 100 + 1, b * 100 + 100);
            CHECK(r.settleIqWorkersForTest(5000));
        }
        CHECK(g.blocks.load() == 1000u);
        CHECK(r.iqShedFrames() == 0u);
        CHECK(r.iqFramesFed() == 1000u * kBlock);
        bool ordered = g.events.size() == 1000u;
        for (std::size_t i = 0; ordered && i < g.events.size(); ++i) { ordered = g.events[i].value == static_cast<double>(i + 1); }
        CHECK(ordered);
        for (const auto& l : r.drainText()) { lines[workers].push_back(l.text); }
        hash[workers] = g.hash;
        const std::thread::id me = std::this_thread::get_id();
        CHECK(g.threads.size() == 1u);
        if (g.threads.size() == 1u) { CHECK((g.threads[0] == me) == (workers == 0)); }
        r.clear();
        CHECK(g.destroyed.load() == 1);
    }
    CHECK(hash[0] == hash[1]);
    CHECK(!lines[0].empty());
    CHECK(lines[0] == lines[1]);
    PluginRunner::setIqWorkersEnabledForTest(true);
}

// ---- a slow decoder: what it gets is in order, and what it does not get is counted ---------------------------------------------------
void testSlowDecoderOrder() {
    g.reset();
    g.processUs = 3000;
    PluginRunner r;
    rebuildWith(r, plugin("order"));
    const int n = 2000;   // 853 ms of stream, pushed at once: far more than the queue holds
    feed(r, 1, n);
    CHECK(r.settleIqWorkersForTest(20000));
    CHECK(r.iqShedFrames() > 0u);
    CHECK(g.frames.load() + r.iqShedFrames() == static_cast<std::uint64_t>(n) * kBlock);
    bool rising = true;
    for (std::size_t i = 1; i < g.events.size(); ++i) { rising = rising && g.events[i].value > g.events[i - 1].value; }
    CHECK(rising);
    r.clear();
}

// ---- retune ---------------------------------------------------------------------------------------------------------------------------
void testRetuneInPlace() {
    g.reset();
    g.processUs = 2000;
    PluginRunner r;
    rebuildWith(r, plugin("retune"));
    feed(r, 1, 20);              // queued: the decoder is 40 ms behind
    r.retune(kCentre + 25000.0);
    feed(r, 21, 40);
    CHECK(r.settleIqWorkersForTest(5000));
    // One retune; before it only blocks received before it (what it had not reached is thrown away), after it every block since, in order.
    std::size_t at = 0;
    while (at < g.events.size() && g.events[at].what != 'R') { ++at; }
    CHECK(at < g.events.size());
    if (at < g.events.size()) {
        CHECK(g.events[at].value == kCentre + 25000.0);
        CHECK(at < 20u);   // not worked through the whole backlog first
        for (std::size_t i = 0; i < at; ++i) { CHECK(g.events[i].value <= 20.0); }
        CHECK(g.events.size() == at + 1 + 20);
        for (std::size_t i = at + 1; i < g.events.size(); ++i) {
            CHECK(g.events[i].what == 'P' && g.events[i].value == static_cast<double>(20 + (i - at)));
        }
    }
    // With nothing queued it is delivered on its own, without waiting for a block.
    r.retune(kCentre - 25000.0);
    CHECK(r.settleIqWorkersForTest(5000));
    CHECK(!g.events.empty() && g.events.back().what == 'R' && g.events.back().value == kCentre - 25000.0);
    r.clear();
}

// ---- never two calls at once ------------------------------------------------------------------------------------------------------------
void testNeverConcurrent() {
    g.reset();
    g.processUs = 200;
    g.lineEvery = 3;
    LoadedPlugin p = plugin("serial");
    p.imageDecoder = &kImage;
    p.imageInput = &kInput;
    p.audioOut = &kAudio;
    PluginRunner r;
    rebuildWith(r, p);
    std::atomic<bool> stop{false};
    std::thread dsp([&] {
        std::vector<float> left(256), right(256);
        int s = 0;
        while (!stop) {
            const std::vector<float> iq = block(++s);
            r.processIq(iq.data(), kBlock);
            (void)r.pullPluginAudio(left.data(), right.data(), left.size());
            std::this_thread::sleep_for(std::chrono::microseconds(400));
        }
    });
    std::thread control([&] {
        int k = 0;
        std::vector<HostImage> pictures;
        while (!stop) {
            r.retune(kCentre + 1000.0 * static_cast<double>(++k % 7));
            r.pollImages(pictures);
            (void)r.imagePress("serial", 1, 1);
            (void)r.drainText();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    stop = true;
    dsp.join();
    control.join();
    CHECK(r.settleIqWorkersForTest(5000));
    CHECK(g.overlaps.load() == 0);
    CHECK(g.threads.size() == 1u);   // process, retune, poll_text, pull and active: one thread, both handles
    CHECK(g.blocks.load() > 0u);
    CHECK(g.pulls.load() > 0);
    CHECK(g.images.load() > 0);      // the pictures are still collected from a busy decoder
    CHECK(g.releases.load() == g.images.load());
    CHECK(g.presses.load() > 0);
    r.clear();
    CHECK(g.destroyed.load() == 2);  // the I/Q handle and the picture handle
}

// ---- the decoder's own sound ------------------------------------------------------------------------------------------------------------
void testPluginAudio() {
    g.reset();
    LoadedPlugin p = plugin("audio");
    p.audioOut = &kAudio;
    PluginRunner r;
    rebuildWith(r, p);
    std::vector<float> left(256), right(256);
    int expect = -1;
    int wrong = 0;
    // The plugin says it wants the speakers; they stay where they are until its thread has asked it for sound.
    feed(r, 1, 1);
    CHECK(r.settleIqWorkersForTest(5000));
    CHECK(g.pulls.load() == 0);          // not pulled before it holds them
    CHECK(!r.pullPluginAudio(left.data(), right.data(), left.size()));
    CHECK(r.settleIqWorkersForTest(5000));
    CHECK(g.pulls.load() > 0);
    for (int b = 0; b < 200; ++b) {
        const std::vector<float> iq = block(b + 1);
        r.processIq(iq.data(), kBlock);
        CHECK(r.settleIqWorkersForTest(5000));
        const bool playing = r.pullPluginAudio(left.data(), right.data(), left.size());
        CHECK(playing);
        if (!playing) { break; }
        for (std::size_t i = 0; i < left.size(); ++i) {
            const int v = static_cast<int>(left[i] * 1024.0f + 0.5f);
            if (expect >= 0 && v != expect) { ++wrong; }
            expect = (v + 1) % 1000;
            if (right[i] != left[i]) { ++wrong; }
        }
    }
    CHECK(wrong == 0);                 // no sample lost, repeated or replaced by silence
    CHECK(r.audioGaps() == 0u);
    // active() going to zero gives the speakers back.
    g.active = false;
    const std::vector<float> iq = block(1);
    r.processIq(iq.data(), kBlock);
    CHECK(r.settleIqWorkersForTest(5000));
    CHECK(!r.pullPluginAudio(left.data(), right.data(), left.size()));
    r.clear();
}

// ---- unload -------------------------------------------------------------------------------------------------------------------------------
// ---- the read-only state of each worker (for the lane that decides which decoders may stay awake) ---------------------------------------------
void testWorkerStates() {
    g.reset();
    g.processUs = 5000;
    PluginRunner r;
    rebuildWith(r, plugin("states_one"));
    std::vector<PluginRunner::IqWorkerState> st;
    CHECK(r.iqWorkerStates(st));
    CHECK(st.size() == 1u);
    if (st.size() == 1u) {
        CHECK(st[0].ownThread);
        CHECK(st[0].queueFill == 0.0);
        CHECK(st[0].shedFrames == 0u);
    }
    feed(r, 1, 3000);   // far more than the queue holds, at 5 ms a block
    CHECK(r.iqWorkerStates(st));
    CHECK(st.size() == 1u);
    if (st.size() == 1u) {
        CHECK(st[0].queueFill > 0.5);        // behind
        CHECK(st[0].shedFrames > 0u);        // and dropping
        CHECK(st[0].shedFrames == r.iqShedFrames());
        const std::uint64_t cost0 = st[0].costNs;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        std::vector<PluginRunner::IqWorkerState> later;
        CHECK(r.iqWorkerStates(later));
        CHECK(later.size() == 1u && later[0].costNs > cost0);   // the cost total only grows, and is not taken by reading
        (void)r.takeIqCostText(8);                              // the log digest takes ITS copy; the total is not disturbed
        CHECK(r.iqWorkerStates(later));
        CHECK(later.size() == 1u && later[0].costNs >= cost0);
    }
    r.clear();
    CHECK(r.iqWorkerStates(st));
    CHECK(st.empty());
}

void testUnloadFullQueue() {
    g.reset();
    g.processUs = 5000;
    PluginRunner r;
    rebuildWith(r, plugin("fullqueue"));
    feed(r, 1, 3000);               // (more than the queue holds: 0.99.120 made it 500 ms, up to 1 Mi frames)
    CHECK(r.iqShedFrames() > 0u);   // the queue is full
    const auto t0 = Clock::now();
    r.clear();
    CHECK(msSince(t0) < 1500.0);    // the queued blocks are thrown away, not worked through
    CHECK(g.destroyed.load() == 1);
}

void testUnloadHungProcess() {
    g.reset();
    g.shut = true;
    PluginRunner::setIqStopWaitMsForTest(300);
    PluginRunner::setIqStopStarvedExtraMsForTest(0);   // (a wait that is not lengthened because the PC running this test is busy)
    const LoadedPlugin p = plugin("hung");
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    PluginRunner r;
    rebuildWith(r, p);
    feed(r, 1, 3);
    for (int i = 0; i < 500 && !g.waiting; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    CHECK(g.waiting.load());
    // The call in flight is declared, so a freeze or crash report can name the plugin.
    const void* owners[64];
    const std::size_t n = beats::liveCallOwners(owners, 64);
    bool named = false;
    for (std::size_t i = 0; i < n; ++i) { named = named || owners[i] == static_cast<const void*>(slot); }
    CHECK(named);
    // The DSP thread is not held by it.
    auto t0 = Clock::now();
    feed(r, 4, 1000);
    CHECK(msSince(t0) < 500.0);
    t0 = Clock::now();
    r.clear();
    const double took = msSince(t0);
    std::printf("clear() with a process() that does not return: %.0f ms\n", took);
    CHECK(took >= 250.0);
    CHECK(took < 2000.0);
    CHECK(g.destroyed.load() == 0);                  // a handle still in a call is never destroyed
    CHECK(fault::isQuarantined(slot));               // switched off, and so its module is kept mapped
    // Let the thread go before the test ends.
    {
        std::lock_guard<std::mutex> lock(g.gm);
        g.shut = false;
    }
    g.gcv.notify_all();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(g.destroyed.load() == 0);
    PluginRunner::setIqStopWaitMsForTest(static_cast<unsigned>(PluginRunner::kIqStopWait.count()));
    PluginRunner::setIqStopStarvedExtraMsForTest(static_cast<unsigned>(PluginRunner::kIqStopStarvedExtra.count()));
}

// ---- a decoder that throws ----------------------------------------------------------------------------------------------------------------
void testThrowingProcess() {
    g.reset();
    static CascadeIqDecoderApi api = kIq;
    api.process = [](void*, const float*, size_t) { throw 1; };
    LoadedPlugin p = plugin("throws");
    p.iqDecoder = &api;
    fault::Slot* const slot = fault::slotFor(cascade::core::pluginKey(p));
    PluginRunner r;
    rebuildWith(r, p);
    feed(r, 1, 3);
    CHECK(r.settleIqWorkersForTest(5000));
    feed(r, 4, 4);                       // (the runner hears of it)
    CHECK(fault::isQuarantined(slot));   // switched off; the program carries on
    CHECK(r.activeCount() == 0u);
    r.clear();
}

// Only a plugin the transmit path also calls stays on the caller's thread. Until 0.99.122 one that also decodes the tuned audio stayed with it
// (its audio calls were on the DSP thread); those are on the plugin's thread now (lane SF2: a slow call there was a gap in the sound), so both
// of its decoders are on one thread that is not the caller's.
void testStaysInline() {
    const std::thread::id me = std::this_thread::get_id();
    for (int which = 0; which < 2; ++which) {
        g.reset();
        LoadedPlugin p = plugin(which == 0 ? "bothinputs" : "transmits");
        if (which == 0) { p.decoder = &kAudioIn; } else { p.txAudio = &kTx; }
        PluginRunner r;
        rebuildWith(r, p);
        feed(r, 1, 5);
        if (which == 0) {
            CHECK(r.settleIqWorkersForTest(5000));
            CHECK(g.blocks.load() == 5u);
            CHECK(g.threads.size() == 1u && g.threads[0] != me);
        } else {
            CHECK(g.blocks.load() == 5u);   // handed over before processIq returned
            CHECK(g.threads.size() == 1u && g.threads[0] == me);
        }
        CHECK(g.overlaps.load() == 0);
        r.clear();
    }
}

}  // namespace

int main() {
    testSameAsInline();
    testSlowDecoderOrder();
    testRetuneInPlace();
    testNeverConcurrent();
    testPluginAudio();
    testWorkerStates();
    testUnloadFullQueue();
    testUnloadHungProcess();
    testThrowingProcess();
    testStaysInline();
    return testSummary("test_plugin_workers");
}
