// null_output.hpp - THE SOUND DEVICE THAT IS NOT THERE (lane E24, 2026-12-01; sink/audio_silence.hpp).
//
// What AudioOut opens instead of a PortAudio stream while the switch is on. It takes the audio from the sink's callback
// at the stream's own rate, as a device would, so the receiver above it behaves as it does with sound (the sink primes,
// plays, runs dry and is steered by the drift matcher), and throws every sample away. It keeps the loudest sample a
// device would have been given, after volume, route and mute, so that a run with no speaker can still say whether it
// would have been heard.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace cascade::sink {

class NullOutput {
public:
    // The shape of AudioOut::pullBlock.
    using Pull = std::size_t (*)(void* self, float* dst, std::size_t frames);

    // `rateHz` and `channels` are an open request AudioOut has already checked.
    NullOutput(Pull pull, void* self, double rateHz, int channels)
        : pull_(pull),
          self_(self),
          rateHz_(rateHz),
          blockFrames_(static_cast<std::size_t>(std::clamp(rateHz / 100.0, 1.0, 16384.0))),   // 10 ms
          buffer_(blockFrames_ * static_cast<std::size_t>(channels), 0.0f) {
        thread_ = std::thread([this] { run(); });
    }

    ~NullOutput() { stop(); }

    NullOutput(const NullOutput&) = delete;
    NullOutput& operator=(const NullOutput&) = delete;

    // After this returns no further pull is made. Idempotent.
    void stop() {
        stop_.store(true, std::memory_order_relaxed);
        if (thread_.joinable()) { thread_.join(); }
    }

    std::uint64_t framesTaken() const { return framesTaken_.load(std::memory_order_relaxed); }

    // The largest magnitude handed over so far, in full-scale units (0 = nothing but silence).
    float peak() const { return peak_.load(std::memory_order_relaxed); }

private:
    void run() {
        const auto start = std::chrono::steady_clock::now();
        std::uint64_t taken = 0;   // frames the clock has been charged for
        // A device does not make up lost time all at once: after a stall (a busy or a sleeping computer) at most this
        // much is taken in one go, and the rest of the backlog is forgotten.
        const auto maxBacklog = static_cast<std::uint64_t>(rateHz_ / 5.0) + blockFrames_;   // 200 ms
        while (!stop_.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            const auto due = static_cast<std::uint64_t>(seconds * rateHz_);
            if (due > taken + maxBacklog) { taken = due - maxBacklog; }
            while (due >= taken + blockFrames_ && !stop_.load(std::memory_order_relaxed)) {
                pull_(self_, buffer_.data(), blockFrames_);
                float p = peak_.load(std::memory_order_relaxed);
                for (const float v : buffer_) { p = std::max(p, std::fabs(v)); }
                peak_.store(p, std::memory_order_relaxed);
                taken += blockFrames_;
                framesTaken_.fetch_add(blockFrames_, std::memory_order_relaxed);
            }
        }
    }

    Pull pull_;
    void* self_;
    double rateHz_;
    std::size_t blockFrames_;
    std::vector<float> buffer_;
    std::atomic<bool> stop_{false};
    std::atomic<std::uint64_t> framesTaken_{0};
    std::atomic<float> peak_{0.0f};
    std::thread thread_;   // last: everything it reads is built before it starts
};

}  // namespace cascade::sink
