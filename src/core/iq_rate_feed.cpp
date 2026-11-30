// One raw-I/Q rate conversion on its own thread (core/iq_rate_feed.hpp has the rules).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/iq_rate_feed.hpp"

#include <algorithm>

#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
#include <xmmintrin.h>
#endif

#include "core/thread_priority.hpp"

namespace cascade::core {
namespace {

std::atomic<int> g_live{0};

// THE INPUT RING HOLDS WHAT THE RADIO'S RING HOLDS, a quarter of a second (pipeline.cpp, kRingSeconds). After a stall that long the DSP
// thread loses no radio sample and hands the backlog over faster than real time; with less room here the decoders would lose what the
// radio had ridden through. The output ring only evens out the two threads (a full one makes the converter wait, which loses nothing by
// itself). Neither is less than the largest block the DSP thread can hand over (the FFT sizes stop at 2^19).
constexpr double kInputRingSeconds = 0.25;
constexpr double kOutputRingSeconds = 0.1;
constexpr std::size_t kMinInputRing = std::size_t{1} << 20;
constexpr std::size_t kMinOutputRing = std::size_t{1} << 18;

std::size_t ringSize(double rateHz, double seconds, std::size_t atLeast) {
    std::size_t size = atLeast;
    while (static_cast<double>(size) < rateHz * seconds) { size *= 2; }
    return size;
}

}  // namespace

IqRateFeed::IqRateFeed(double inRateHz, double outRateHz)
    : inRateHz_(inRateHz),
      outRateHz_(outRateHz),
      resampler_(inRateHz, outRateHz),
      in_(ringSize(inRateHz, kInputRingSeconds, kMinInputRing)),
      out_(ringSize(outRateHz, kOutputRingSeconds, kMinOutputRing)),
      chunkIn_(kChunk),
      chunkOut_(resampler_.maxOut(kChunk)),
      bin_(kChunk),
      thread_([this] { run(); }) {
    g_live.fetch_add(1, std::memory_order_relaxed);
}

IqRateFeed::~IqRateFeed() {
    quit_.store(true, std::memory_order_release);
    wake();
    thread_.join();
    g_live.fetch_sub(1, std::memory_order_relaxed);
}

int IqRateFeed::liveCount() { return g_live.load(std::memory_order_relaxed); }

void IqRateFeed::wake() {
    wake_.fetch_add(1, std::memory_order_release);
    wake_.notify_one();
}

void IqRateFeed::push(const float* interleaved, std::size_t frames) {
    if (interleaved == nullptr || frames == 0) { return; }
    // std::complex<float> is laid out as float[2] (guaranteed by the standard).
    const std::size_t taken = in_.write(reinterpret_cast<const std::complex<float>*>(interleaved), frames);
    accepted_ += taken;
    dropped_ += frames - taken;
    wake();
}

std::size_t IqRateFeed::pull(std::complex<float>* dst, std::size_t cap) {
    // Until the converter has reached the newest flush, whatever is in the ring may belong to the old frequency.
    if (flushDone_.load(std::memory_order_acquire) != flushSeq_) { return 0; }
    const std::uint64_t boundary = outBoundary_.load(std::memory_order_relaxed);
    bool freed = false;
    while (pulled_ < boundary) {
        const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(bin_.size(), boundary - pulled_));
        const std::size_t got = out_.read(bin_.data(), want);
        if (got == 0) { break; }
        pulled_ += got;
        freed = true;
    }
    const std::size_t got = out_.read(dst, cap);
    pulled_ += got;
    if (got != 0 || freed) { wake(); }   // the converter may be waiting for room
    return got;
}

void IqRateFeed::flush() {
    flushAt_.store(accepted_, std::memory_order_release);
    ++flushSeq_;
    flushAsked_.store(flushSeq_, std::memory_order_release);
    wake();
}

bool IqRateFeed::caughtUp() const {
    return flushDone_.load(std::memory_order_acquire) == flushSeq_ && consumed_.load(std::memory_order_acquire) == accepted_;
}

void IqRateFeed::setStalledForTest(bool stalled) {
    stalled_.store(stalled, std::memory_order_release);
    wake();
}

void IqRateFeed::run() {
    // Scheduled like the DSP thread whose samples it converts: late conversion is samples the decoder loses.
    const ThreadPriorityScope raised;
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
    // Flush-to-zero and denormals-are-zero, as on the DSP thread: a filter history decaying through denormals costs many times the time.
    _mm_setcsr(_mm_getcsr() | 0x8040u);
#endif
    std::uint64_t consumed = 0;
    std::uint64_t produced = 0;
    std::uint32_t done = 0;
    for (;;) {
        // Read BEFORE looking for work: a wake that arrives after this makes the wait below return at once, so none is lost.
        const std::uint32_t seen = wake_.load(std::memory_order_acquire);
        if (quit_.load(std::memory_order_acquire)) { break; }
        const std::uint32_t asked = flushAsked_.load(std::memory_order_acquire);
        if (asked != done) {
            const std::uint64_t at = flushAt_.load(std::memory_order_acquire);
            while (consumed < at) {
                const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(kChunk, at - consumed));
                const std::size_t got = in_.read(chunkIn_.data(), want);
                if (got == 0) { break; }
                consumed += got;
            }
            resampler_.reset();
            outBoundary_.store(produced, std::memory_order_relaxed);
            done = asked;
            flushDone_.store(done, std::memory_order_release);
            consumed_.store(consumed, std::memory_order_release);
            continue;
        }
        bool worked = false;
        if (!stalled_.load(std::memory_order_acquire)) {
            const std::size_t ready = std::min(kChunk, in_.size());
            if (ready != 0 && out_.freeSpace() >= resampler_.maxOut(ready)) {
                const std::size_t got = in_.read(chunkIn_.data(), ready);
                const std::size_t n = resampler_.process(chunkIn_.data(), got, chunkOut_.data(), chunkOut_.size());
                produced += out_.write(chunkOut_.data(), n);
                consumed += got;
                consumed_.store(consumed, std::memory_order_release);
                worked = true;
            }
        }
        if (!worked) { wake_.wait(seen, std::memory_order_acquire); }
    }
}

}  // namespace cascade::core
