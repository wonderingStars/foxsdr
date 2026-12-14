// One raw-I/Q rate conversion for the decoders that need a fixed rate, ON A THREAD OF ITS OWN (lane E21).
//
// WHICH THREAD CONVERTS, AND WHY THAT ONE. Raw I/Q reaches the decoders on the pipeline's DSP thread, and that thread is the only reader of the
// radio's ring: whatever it spends time on, it is not draining the ring, and a ring that fills drops RADIO samples - for the audio, the
// spectrum, the recorder and every other decoder at once. Converting 10 MS/s is real arithmetic (dsp/iq_resampler.hpp), so it does not run
// there. The DSP thread only copies its block into a lock-free ring (push) and copies finished samples out of another (pull), and hands them
// on: to the decoder's own thread (core/iq_decode_worker.hpp, 0.99.119), or, for a plugin that also takes audio or transmits, to its
// process() on the DSP thread itself. Either way one call at a time enters an instance, as the ABI says.
//
// WHAT HAPPENS WHEN THE CONVERTER CANNOT KEEP UP. Neither call ever waits for the converter thread: no mutex is shared with it, and both rings
// are single-producer single-consumer. A converter that falls behind (a PC with no processor time left) fills its OWN input ring, and what
// does not fit is dropped from THIS conversion only, and counted (droppedFrames). The radio's samples and everything else on the DSP thread
// are not touched.
//
// WHO MAY CALL WHAT. push, pull, flush, droppedFrames: one caller at a time (PluginRunner calls them with its own lock held). The decoder is
// handed converted samples one DSP block or so after the radio's, which no decoder can see: the stream is continuous either way.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include "dsp/iq_resampler.hpp"
#include "dsp/spsc_ring.hpp"

namespace cascade::core {

class IqRateFeed {
public:
    // Preconditions: outRateHz >= 1 and inRateHz > outRateHz. Designs the filter, sizes the rings (a quarter of a second in, as the
    // radio's own ring holds; a tenth out; never less than the largest DSP block) and starts the converter thread. Throws what
    // std::thread and the allocations throw.
    IqRateFeed(double inRateHz, double outRateHz);
    // Stops and joins the converter thread. It runs no plugin code, so this waits at most for one chunk of arithmetic.
    ~IqRateFeed();
    IqRateFeed(const IqRateFeed&) = delete;
    IqRateFeed& operator=(const IqRateFeed&) = delete;

    double inRateHz() const { return inRateHz_; }
    double outRateHz() const { return outRateHz_; }

    // Hands over `frames` complex samples (interleaved I,Q floats). NEVER WAITS: what the ring has no room for is dropped and counted.
    void push(const float* interleaved, std::size_t frames);
    // Copies up to `cap` converted samples into `dst` and returns how many. Never waits; 0 when none are ready. After a flush() it returns
    // nothing that was made from samples pushed before that flush.
    std::size_t pull(std::complex<float>* dst, std::size_t cap);
    // The receiver retuned: what is waiting on either side belongs to the old frequency and is thrown away, and the filter starts afresh.
    void flush();

    // Samples pushed that were NOT taken because the converter was behind, since construction.
    std::uint64_t droppedFrames() const { return dropped_; }

    // True when the converter has taken everything accepted so far (and every flush) and its output is in the output ring. Tests only wait
    // on it; the application never does.
    bool caughtUp() const;
    // TESTS ONLY: the converter thread stops taking input (as one starved of the processor would).
    void setStalledForTest(bool stalled);
    // How many converter threads exist in the process now. Tests use it to show that none is left behind.
    static int liveCount();

    // Which DSP block last pushed / delivered this feed: PluginRunner's own bookkeeping (several instances may share one feed).
    std::uint64_t pushStamp = 0;
    std::uint64_t pullStamp = 0;
    // What the runner's log digest has already said about droppedFrames().
    std::uint64_t droppedReported = 0;

private:
    void run();
    void wake();

    static constexpr std::size_t kChunk = cascade::dsp::IqResampler::kReservedBlock;

    const double inRateHz_;
    const double outRateHz_;
    cascade::dsp::IqResampler resampler_;               // converter thread only
    cascade::dsp::SpscRing<std::complex<float>> in_;    // caller -> converter
    cascade::dsp::SpscRing<std::complex<float>> out_;   // converter -> caller
    std::vector<std::complex<float>> chunkIn_;          // converter thread only
    std::vector<std::complex<float>> chunkOut_;         // converter thread only
    std::vector<std::complex<float>> bin_;              // caller only: where a flush's old output goes

    // Caller only.
    std::uint64_t accepted_ = 0;   // samples ever written to in_
    std::uint64_t pulled_ = 0;     // samples ever read from out_
    std::uint64_t dropped_ = 0;
    std::uint32_t flushSeq_ = 0;

    // Caller -> converter: a flush is "throw away input up to flushAt_", published before flushAsked_ moves.
    std::atomic<std::uint64_t> flushAt_{0};
    std::atomic<std::uint32_t> flushAsked_{0};
    // Converter -> caller: output before outBoundary_ is older than flush flushDone_; consumed_ counts input taken AND its output published.
    std::atomic<std::uint64_t> outBoundary_{0};
    std::atomic<std::uint32_t> flushDone_{0};
    std::atomic<std::uint64_t> consumed_{0};

    std::atomic<std::uint32_t> wake_{0};
    std::atomic<bool> quit_{false};
    std::atomic<bool> stalled_{false};
    std::thread thread_;   // last member: everything it touches exists before it starts
};

}  // namespace cascade::core
