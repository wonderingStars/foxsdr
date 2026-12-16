// A PLUG-IN MUST NOT HOLD THE SOUND THREAD (0.99.122, lane SF2, fault row 7: "sound breaks up").
//
// Audio-input decoders were called inline on the DSP thread, which also makes the sound: a decoder that took 200 ms in one call, or a second
// to start, left the speakers that long without samples (one 0.99.120 report: 1007 ms in "plugin-audio" as a decoder plug-in started).
// They are now called on the plug-in's own thread, as the I/Q decoders are since 0.99.119 (core/iq_decode_worker.hpp).
//
//   gap       the longest the stand-in sound thread is held in one block's calls, with a 1 s start and a 200 ms call now and then
//   order     every block, once, in order, while the decoder runs
//   rounds    200 rounds of start / stop / unload / crash while blocks are being fed: no lost or doubled block, nothing called after
//             destroy(), every handle destroyed once, no thread left, no hang
//   speakers  a decoder's own sound takes the speakers and gives them back as before
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/iq_decode_worker.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_runner.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::DecodeWorker;
using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
using Clock = std::chrono::steady_clock;

constexpr double kAudioRate = 48000.0;
constexpr std::size_t kBlock = 480;   // 10 ms

// What the stand-in decoders did. One handle per create(); it remembers what it was given, so order, loss and repeats are its own.
struct Handle {
    std::atomic<bool> destroyed{false};
    std::uint64_t firstBlock = 0;
    std::uint64_t lastBlock = 0;
    std::uint64_t blocks = 0;
    std::string said;
};

std::atomic<int> g_createMs{0};
std::atomic<int> g_slowMs{0};
std::atomic<int> g_slowEvery{0};
std::atomic<bool> g_throwNext{false};
std::atomic<int> g_made{0};
std::atomic<int> g_destroyed{0};
std::atomic<int> g_outOfOrder{0};
std::atomic<int> g_afterDestroy{0};
std::atomic<int> g_overlaps{0};
std::atomic<int> g_inside{0};
std::atomic<std::uint64_t> g_calls{0};
std::atomic<std::uint64_t> g_blocksSeen{0};
std::atomic<bool> g_speak{false};
std::atomic<bool> g_talk{false};   // one line of text per block, taken by poll_text
std::atomic<int> g_talkUs{500};     // what one talking block costs
std::atomic<std::uint64_t> g_spokenFrames{0};   // frames the speaking decoder handed over
std::vector<Handle*> g_handles;
std::mutex g_handlesMutex;

struct Inside {
    Inside() {
        if (g_inside.fetch_add(1) != 0) { ++g_overlaps; }
    }
    ~Inside() { g_inside.fetch_sub(1); }
};

void* create(uint32_t) {
    if (g_createMs.load() > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(g_createMs.load())); }
    auto* h = new Handle;   // (kept for the process's life, so a call after destroy() is seen rather than crashing)
    const std::lock_guard<std::mutex> lock(g_handlesMutex);
    g_handles.push_back(h);
    ++g_made;
    return h;
}

// Every sample of a block carries the block's number, so the number is read from the first one.
void process(void* p, const float* samples, size_t count) {
    const Inside in;
    auto* h = static_cast<Handle*>(p);
    if (h->destroyed.load()) { ++g_afterDestroy; }
    if (count == 0) { return; }
    const std::uint64_t n = static_cast<std::uint64_t>(samples[0]);
    if (h->blocks != 0 && n != h->lastBlock + 1) { ++g_outOfOrder; }
    if (h->blocks == 0) { h->firstBlock = n; }
    h->lastBlock = n;
    ++h->blocks;
    ++g_blocksSeen;
    if (g_talk.load()) {
        h->said += "b" + std::to_string(n) + "\n";
        for (const auto t0 = Clock::now(); Clock::now() - t0 < std::chrono::microseconds(g_talkUs.load());) {}   // (long enough for a queue to build)
    }
    const std::uint64_t call = ++g_calls;
    if (g_slowEvery.load() > 0 && call % static_cast<std::uint64_t>(g_slowEvery.load()) == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(g_slowMs.load()));
    }
    if (g_throwNext.exchange(false)) { throw 1; }
}

int32_t pollText(void* p, char* out, size_t cap) {
    const Inside in;
    auto* h = static_cast<Handle*>(p);
    if (h->destroyed.load()) { ++g_afterDestroy; }
    const std::size_t n = std::min(cap, h->said.size());
    std::copy_n(h->said.begin(), n, out);
    h->said.erase(0, n);
    return static_cast<int32_t>(n);
}

void destroy(void* p) {
    const Inside in;
    auto* h = static_cast<Handle*>(p);
    if (h->destroyed.exchange(true)) { ++g_afterDestroy; }
    ++g_destroyed;
}

int32_t speakActive(void*) { return g_speak.load() ? 1 : 0; }
int32_t speakPull(void*, float* out, size_t frames) {
    for (std::size_t i = 0; i < frames; ++i) { out[i] = 0.25f; }
    g_spokenFrames += frames;
    return static_cast<int32_t>(frames);
}

const CascadeDecoderApi kDecoder{sizeof(CascadeDecoderApi), 0, create, process, pollText, destroy};

LoadedPlugin plugin(const std::string& name, bool speaks = false) {
    static CascadeAudioOutApi audio{};
    audio.structSize = sizeof(CascadeAudioOutApi);
    audio.sampleRateHz = static_cast<uint32_t>(kAudioRate);
    audio.channels = 1;
    audio.active = speakActive;
    audio.pull = speakPull;
    LoadedPlugin p;
    p.name = name;
    p.path = name + ".dll";
    p.decoder = &kDecoder;
    p.loaded = true;
    if (speaks) { p.audioOut = &audio; }
    return p;
}

double msSince(Clock::time_point t0) { return std::chrono::duration<double, std::milli>(Clock::now() - t0).count(); }

// The stand-in sound thread: a block every 10 ms through everything the DSP thread asks of the runner, and the longest one block was held.
struct SoundThread {
    PluginRunner& r;
    std::atomic<bool> stop{false};
    std::atomic<double> worstMs{0.0};
    std::atomic<std::uint64_t> sent{0};
    std::atomic<int> spoke{0};
    std::atomic<std::uint64_t> heard{0};   // frames of the decoder's own sound that reached the output
    std::atomic<int> escaped{0};   // a plug-in's exception that reached the sound thread (inline, it stops the receiver)
    std::thread t;
    explicit SoundThread(PluginRunner& runner) : r(runner), t([this] { run(); }) {}
    ~SoundThread() { finish(); }
    void finish() {
        stop = true;
        if (t.joinable()) { t.join(); }
    }
    void run() {
        std::vector<float> mono(kBlock), left(kBlock), right(kBlock);
        auto next = Clock::now();
        while (!stop.load()) {
            const std::uint64_t n = sent.load() + 1;
            std::fill(mono.begin(), mono.end(), static_cast<float>(n));
            const auto t0 = Clock::now();
            try {
                r.processAudio(mono.data(), kBlock);
            } catch (...) {
                ++escaped;
            }
            if (r.pullPluginAudio(left.data(), right.data(), kBlock)) {
                ++spoke;
                for (const float v : left) {
                    if (v != 0.0f) { ++heard; }
                }
            }
            r.processAudioChain(left.data(), right.data(), kBlock);
            const double took = msSince(t0);
            if (took > worstMs.load()) { worstMs = took; }
            sent = n;
            next += std::chrono::milliseconds(10);
            std::this_thread::sleep_until(next);
            if (Clock::now() > next + std::chrono::milliseconds(100)) { next = Clock::now(); }   // (held up: no burst to catch up)
        }
    }
};

void waitFor(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// ---- the fault itself -----------------------------------------------------------------------------------------------------------------
void testSlowPluginDoesNotHoldTheSoundThread() {
    PluginRunner r;
    r.rebuild({}, kAudioRate, 2400000.0, 100000000.0);
    g_createMs = 1000;
    g_slowMs = 200;
    g_slowEvery = 60;
    SoundThread sound(r);
    waitFor(100);
    const LoadedPlugin p = plugin("slow");
    const auto t0 = Clock::now();
    r.startPlugin(p);
    CHECK(msSince(t0) >= 900.0);   // (the start really was slow)
    waitFor(2500);                 // (at least three 200 ms calls)
    const auto t1 = Clock::now();
    const std::size_t active = r.activeCount();
    (void)r.status();
    (void)r.drainText();
    const double askMs = msSince(t1);
    r.stopPlugin(cascade::core::pluginKey(p));
    waitFor(100);
    sound.finish();
    std::printf("plugin audio thread: longest the sound thread was held %.0f ms (start 1000 ms, call 200 ms); control asks %.0f ms\n",
                sound.worstMs.load(), askMs);
    CHECK(active == 1u);
    CHECK(g_calls.load() >= 180u);
    // (before the repair this read 215 ms; the bar leaves room for a busy PC and still tells the two apart)
    CHECK(sound.worstMs.load() < 100.0);
    CHECK(askMs < 100.0);
    CHECK(g_outOfOrder.load() == 0);
    CHECK(g_afterDestroy.load() == 0);
    CHECK(g_made.load() == g_destroyed.load());
    g_createMs = 0;
    g_slowEvery = 0;
}

// ---- every block, once, in order, through a slow patch ------------------------------------------------------------------------------
void testEveryBlockInOrder() {
    PluginRunner r;
    g_slowMs = 200;
    g_slowEvery = 50;
    g_calls = 0;
    r.rebuild({plugin("order")}, kAudioRate, 2400000.0, 100000000.0);
    CHECK(!g_handles.empty());
    if (g_handles.empty()) { return; }
    Handle* h = g_handles.back();
    std::vector<float> mono(kBlock);
    for (std::uint64_t n = 1; n <= 200; ++n) {
        std::fill(mono.begin(), mono.end(), static_cast<float>(n));
        r.processAudio(mono.data(), kBlock);
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }
    CHECK(r.settleIqWorkersForTest(10000));
    CHECK(h->blocks == 200u);
    CHECK(h->firstBlock == 1u);
    CHECK(h->lastBlock == 200u);
    CHECK(g_outOfOrder.load() == 0);
    CHECK(r.audioFramesFed() == 200u * kBlock);
    r.clear();
    CHECK(h->destroyed.load());
    g_slowEvery = 0;
}

// ---- 200 rounds of start, stop, unload and crash while sound runs -------------------------------------------------------------------
void testRounds() {
    PluginRunner r;
    r.rebuild({}, kAudioRate, 2400000.0, 100000000.0);
    g_calls = 0;
    g_slowMs = 20;
    g_slowEvery = 7;
    const std::size_t threadsBefore = DecodeWorker::threadsRunning();
    SoundThread sound(r);
    int started = 0, crashed = 0;
    const auto t0 = Clock::now();
    for (int round = 0; round < 200; ++round) {
        // A crash switches that plug-in off for the session, so a crashing round has a plug-in of its own.
        const bool crash = round % 4 == 3;
        const LoadedPlugin p = plugin(crash ? "crash" + std::to_string(round) : "round", round % 2 == 0);
        g_speak = round % 2 == 0;
        const int before = g_made.load();
        r.startPlugin(p);
        if (g_made.load() == before + 1) { ++started; }
        waitFor(5 + round % 4 * 8);
        if (crash) {
            g_throwNext = true;
            for (int k = 0; k < 200 && g_throwNext.load(); ++k) { waitFor(2); }
            if (!g_throwNext.load()) { ++crashed; }
            g_throwNext = false;
            waitFor(15);
            (void)r.drainText();
            r.stopPlugin(cascade::core::pluginKey(p));
        } else if (round % 4 == 2) {
            r.clear();   // unload everything
            r.rebuild({}, kAudioRate, 2400000.0, 100000000.0);
        } else {
            r.stopPlugin(cascade::core::pluginKey(p));
        }
        if (msSince(t0) > 120000.0) { break; }
    }
    waitFor(50);
    sound.finish();
    r.clear();
    std::printf("plugin audio thread: 200 rounds in %.1f s, %d crashed, %llu blocks reached a decoder, longest hold %.0f ms\n",
                msSince(t0) / 1000.0, crashed, static_cast<unsigned long long>(g_blocksSeen.load()), sound.worstMs.load());
    CHECK(started == 200);
    CHECK(crashed == 50);
    CHECK(sound.escaped.load() == 0);   // no plug-in's exception reaches the sound thread
    CHECK(g_outOfOrder.load() == 0);    // no block lost or doubled while a decoder ran
    CHECK(g_overlaps.load() == 0);      // never two calls into the plug-ins at once from two threads... (one thread per plug-in)
    CHECK(g_afterDestroy.load() == 0);
    // (a plug-in that crashed is switched off and its handle is deliberately never handed back to it: core/plugin_fault.hpp)
    CHECK(g_made.load() == g_destroyed.load() + crashed);
    CHECK(DecodeWorker::threadsRunning() == threadsBefore);
    CHECK(sound.worstMs.load() < 200.0);
    g_slowEvery = 0;
    g_speak = false;
}

// ---- nothing decoded is lost at a stop --------------------------------------------------------------------------------------------------
// The blocks still queued when a plug-in is stopped, rebuilt (a new rate) or unloaded are decoded, and every line it said reaches the list, in
// order: what a decoder called inline did.
void testLastLinesSurviveAStop() {
    g_talk = true;
    g_slowEvery = 0;
    for (int way = 0; way < 3; ++way) {
        PluginRunner r;
        const LoadedPlugin p = plugin("talker");
        r.rebuild({p}, kAudioRate, 2400000.0, 100000000.0);
        std::vector<float> mono(kBlock);
        for (int n = 1; n <= 100; ++n) {
            std::fill(mono.begin(), mono.end(), static_cast<float>(n));
            r.processAudio(mono.data(), kBlock);
        }
        if (way == 0) {
            r.stopPlugin(cascade::core::pluginKey(p));
        } else if (way == 1) {
            r.rebuild({p}, 44100.0, 2400000.0, 100000000.0);
        } else {
            r.clear();
        }
        const auto lines = r.drainText();
        int inOrder = 0;
        for (const auto& l : lines) {
            if (l.text == "b" + std::to_string(inOrder + 1)) { ++inOrder; }
        }
        std::printf("plugin audio thread: %s: %zu lines of 100, %d in order\n", way == 0 ? "stop" : way == 1 ? "new rate" : "unload", lines.size(), inOrder);
        CHECK(lines.size() == 100u);
        CHECK(inOrder == 100);
        r.clear();
    }
    g_talk = false;
}

// ---- the speakers ---------------------------------------------------------------------------------------------------------------------
// A QUEUE OF SECONDS (0.99.122): a decoder the PC holds off for a few seconds loses nothing, and what is still queued at a stop is decoded.
// 400 blocks are four seconds of sound and 800 ms of work: more than the queue of 1.4 s held, and more than a 500 ms drain got through.
void testSecondsOfBacklogAreKept() {
    g_talk = true;
    g_talkUs = 2000;
    g_slowEvery = 0;
    PluginRunner r;
    const LoadedPlugin p = plugin("talker");
    r.rebuild({p}, kAudioRate, 2400000.0, 100000000.0);
    std::vector<float> mono(kBlock);
    for (int n = 1; n <= 400; ++n) {
        std::fill(mono.begin(), mono.end(), static_cast<float>(n));
        r.processAudio(mono.data(), kBlock);
    }
    r.stopPlugin(cascade::core::pluginKey(p));
    const auto lines = r.drainText();
    int inOrder = 0;
    for (const auto& l : lines) {
        if (l.text == "b" + std::to_string(inOrder + 1)) { ++inOrder; }
    }
    std::printf("plugin audio thread: four seconds queued, then a stop: %zu lines of 400, %d in order\n", lines.size(), inOrder);
    CHECK(lines.size() == 400u);
    CHECK(inOrder == 400);
    r.clear();
    g_talk = false;
    g_talkUs = 500;
}

void testSpeakers() {
    PluginRunner r;
    r.rebuild({plugin("speaker", true)}, kAudioRate, 2400000.0, 100000000.0);
    SoundThread sound(r);
    g_speak = false;
    waitFor(150);
    CHECK(sound.spoke.load() == 0);
    g_speak = true;
    waitFor(300);
    const int while_ = sound.spoke.load();
    CHECK(while_ >= 10);
    g_speak = false;
    waitFor(300);   // (what was made ahead, 100 ms, is played out first)
    const int after = sound.spoke.load();
    waitFor(150);
    CHECK(sound.spoke.load() == after);
    // The end of what it said is not cut off: everything it handed over was played, to within one block.
    std::printf("plugin audio thread: the decoder said %llu frames, %llu were played\n", static_cast<unsigned long long>(g_spokenFrames.load()),
                static_cast<unsigned long long>(sound.heard.load()));
    CHECK(g_spokenFrames.load() > 0u);
    CHECK(sound.heard.load() + kBlock >= g_spokenFrames.load());
    CHECK(r.audioGaps() <= 2u);
    sound.finish();
    r.clear();
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // (what was found is kept if a plug-in call ends the program)
    testSlowPluginDoesNotHoldTheSoundThread();
    testEveryBlockInOrder();
    testSpeakers();
    testLastLinesSurviveAStop();
    testSecondsOfBacklogAreKept();
    testRounds();
    return testSummary("test_plugin_audio_thread");
}
