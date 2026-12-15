// A TRANSIENT OVERFLOW IS READ AGAIN AT ONCE, NOT SLEPT ON (0.99.121 round 4; docs/engine-stage4.md 6.69).
//
// THE FIELD FAULT. The owner's B200 on a USB 2 port carried 6 MS/s for five minutes, then fell to 38 % of its samples and never
// recovered: 32 overflows a second, whatever the rate. The pipeline's source thread answered every empty read that did not itself
// wait with sleep_for(1 ms), which on a Windows process that has not asked for a finer timer is one whole 15.6 ms tick, and UHD
// buffers only 5.45 ms at 6 MS/s, so the sleep made the next read overflow too. The radio proved it: with the sleep skipped the
// same radio delivered 100 % for three minutes.
//
// THE RULE UNDER TEST (Pipeline::sourceThreadBody, self-paced branch). After a read that returned no samples, did not wait, and
// whose cause was a transient OVERFLOW (IqSource::lastReadWasOverflow), the loop reads again at once - at most
// Pipeline::kMaxOverflowRetries times in a row, then the old 1 ms sleep once and the count starts again. EVERY other empty read
// keeps today's sleep: a dead handle, a hard error, a source that is not the Soapy one (the flag defaults to false).
//
// THE SEAM. Pipeline::sourceBackoffSleeps() counts the times the loop took that sleep, so no assertion here is about wall-clock
// time: they count reads (the stand-in's own counter) against sleeps (the pipeline's), which is the same on a machine whose timer
// tick is 1 ms and on one whose tick is 15.6 ms.
//
//   (a) one instant "no samples + overflow", then samples: the sleep is not taken before the next read.
//   (b) the hot-spin guard: instant overflow for ever, never any samples: at most kMaxOverflowRetries + 1 reads per sleep.
//   (c) an instant empty read that is NOT an overflow sleeps every time (today's behaviour pinned); so does one whose read waited
//       (a device's own bounded block), by not sleeping at all.
//
// Every wait is deadline-bounded; no randomness; nothing touches a radio or the sound output.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>

#include "core/pipeline.hpp"
#include "source/iq_source.hpp"
#include "test_check.hpp"

using cascade::core::Pipeline;
using cascade::source::IqSource;

namespace {

enum class Mode {
    OverflowOnceThenSamples,   // (a) read 1: 0 + overflow, instantly; every later read: samples
    OverflowForever,           // (b) every read: 0 + overflow, instantly, never any samples
    EmptyNotOverflow,          // (c) every read: 0, instantly, flag false (a dead handle or a hard error looks like this)
    EmptyAfterWaiting,         // (c2) every read: waits 2 ms, then 0, flag false (a device's own bounded block expiring)
};

class ScriptedSource final : public IqSource {
public:
    explicit ScriptedSource(Mode mode) : mode_(mode) {}
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return true; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2.0e6; }
    bool setSampleRateHz(double) override { return false; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    const char* name() const override { return "Scripted overflow test source"; }
    const char* lastError() const override { return ""; }
    bool lastReadWasOverflow() const override { return flag_.load(std::memory_order_relaxed); }

    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        const std::uint64_t call = reads_.fetch_add(1, std::memory_order_relaxed) + 1;
        flag_.store(false, std::memory_order_relaxed);
        switch (mode_) {
            case Mode::OverflowOnceThenSamples:
                if (call == 1) {
                    flag_.store(true, std::memory_order_relaxed);
                    return 0;
                }
                break;
            case Mode::OverflowForever:
                flag_.store(true, std::memory_order_relaxed);
                return 0;
            case Mode::EmptyNotOverflow:
                return 0;
            case Mode::EmptyAfterWaiting:
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                return 0;
        }
        // Samples: paced by a short wait of its own so the loop is not a flood, and so the read that waited is not an empty one.
        const std::size_t want = n < 2000 ? n : 2000;
        for (std::size_t i = 0; i < want; ++i) { dst[i] = std::complex<float>(0.25f, 0.0f); }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return want;
    }

    std::uint64_t reads() const { return reads_.load(std::memory_order_relaxed); }

private:
    const Mode mode_;
    std::atomic<std::uint64_t> reads_{0};
    std::atomic<bool> flag_{false};
};

Pipeline::Config config() {
    Pipeline::Config cfg;
    cfg.sampleRateHz = 2.0e6;
    cfg.fftSize = 1024;
    cfg.averagingAlpha = 0.5f;
    cfg.audioEnabled = false;
    return cfg;
}

template <class Pred>
bool waitFor(Pred pred, int deadlineMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(deadlineMs);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

struct Counts {
    std::uint64_t reads = 0;
    std::uint64_t sleeps = 0;
    std::uint64_t samples = 0;
};

// Runs a pipeline on the scripted source until `ready(source, pipeline)` or the deadline, stops it (the source thread is then
// joined, so the counters no longer move), and returns the counters.
template <class Ready>
Counts run(Mode mode, Ready ready, int deadlineMs, bool* reachedReady) {
    Pipeline p(config());
    CHECK(p.setInputRateHz(2.0e6));
    auto owned = std::make_unique<ScriptedSource>(mode);
    ScriptedSource* src = owned.get();
    p.setSource(std::move(owned));
    p.start();
    *reachedReady = waitFor([&] { return ready(*src, p); }, deadlineMs);
    p.stop();
    Counts c;
    c.reads = src->reads();
    c.sleeps = p.sourceBackoffSleeps();
    c.samples = p.sourceSamplesRead();
    return c;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    constexpr std::uint64_t kBound = Pipeline::kMaxOverflowRetries + 1;   // the first read plus the retries

    // (a) ONE INSTANT OVERFLOW, THEN SAMPLES: the loop reads again without taking the sleep.
    {
        bool reached = false;
        const Counts c = run(
            Mode::OverflowOnceThenSamples,
            [](ScriptedSource& s, Pipeline&) { return s.reads() >= 6; }, 8000, &reached);
        std::printf("(a) reads %llu, sleeps %llu, samples %llu\n", static_cast<unsigned long long>(c.reads),
                    static_cast<unsigned long long>(c.sleeps), static_cast<unsigned long long>(c.samples));
        CHECK(reached);                 // the loop did read again after the overflow
        CHECK(c.samples > 0);           // and the samples that followed were taken
        CHECK(c.sleeps == 0);           // the overflow was NOT slept on
    }

    // (b) THE HOT-SPIN GUARD: an overflow answered instantly for ever, never any samples, costs at most kMaxOverflowRetries + 1
    // reads per sleep. Run until the loop has slept 20 times (a bounded number of iterations: about 9 reads each).
    {
        bool reached = false;
        const Counts c = run(
            Mode::OverflowForever,
            [](ScriptedSource&, Pipeline& p) { return p.sourceBackoffSleeps() >= 20; }, 8000, &reached);
        std::printf("(b) reads %llu, sleeps %llu\n", static_cast<unsigned long long>(c.reads),
                    static_cast<unsigned long long>(c.sleeps));
        CHECK(reached);                                   // the bound ends every run of retries with a sleep
        CHECK(c.sleeps >= 20);
        CHECK(c.reads <= (c.sleeps + 1) * kBound);        // never more than 9 reads per sleep (plus the run in flight)
        CHECK(c.reads >= c.sleeps * kBound);              // and the retries really are taken: 9 reads between sleeps, not 1
    }

    // (c) AN INSTANT EMPTY READ THAT IS NOT AN OVERFLOW STILL SLEEPS EVERY TIME (today's behaviour pinned): reads and sleeps
    // stay one for one (the one read in flight when the pipeline is stopped may have no sleep yet).
    {
        bool reached = false;
        const Counts c = run(
            Mode::EmptyNotOverflow,
            [](ScriptedSource&, Pipeline& p) { return p.sourceBackoffSleeps() >= 20; }, 8000, &reached);
        std::printf("(c) reads %llu, sleeps %llu\n", static_cast<unsigned long long>(c.reads),
                    static_cast<unsigned long long>(c.sleeps));
        CHECK(reached);
        CHECK(c.reads >= c.sleeps);
        CHECK(c.reads <= c.sleeps + 1);
    }

    // (c2) A READ THAT WAITED (a device's own bounded block expiring with nothing) takes no back-off at all, as before.
    {
        bool reached = false;
        const Counts c = run(
            Mode::EmptyAfterWaiting,
            [](ScriptedSource& s, Pipeline&) { return s.reads() >= 10; }, 8000, &reached);
        std::printf("(c2) reads %llu, sleeps %llu\n", static_cast<unsigned long long>(c.reads),
                    static_cast<unsigned long long>(c.sleeps));
        CHECK(reached);
        CHECK(c.sleeps == 0);
    }

    return testSummary("test_pipeline_overflow_retry");
}
