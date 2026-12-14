// test_rtlsdr_stop_live.cpp - THE REAL RTL-SDR: stop() COMES BACK WITHIN ITS BOUND, TWO HUNDRED TIMES (lane RS1, 0.99.120).
//
// WAITING FOR A HARDWARE SLOT. This opens the person's real dongle, so it does nothing unless FOXSDR_ALLOW_REAL_HARDWARE_TESTS=1 is set
// (tests/hardware_guard.hpp; without it the test prints one "SKIP real hardware" line and CTest reports it SKIPPED). The fake-wire proof is
// tests/test_rtlsdr_stop_bound.cpp; what only silicon can say is whether a real WinUSB stream's end, and the end of a thread that queued real bulk reads, come back inside
// the bound, and whether the radio is good for the next start after every stop.
//
// WHAT IT DOES (receive only; no transmit path exists in this driver; nothing is audible; no window):
//   200 cycles of: start, read samples for a moment, stop. Even cycles stop with nothing else going on; odd cycles stop while another thread is retuning in a loop (the
//   "stop while a retune is in flight" path). Every stop() is timed. It fails when
//     - any stop() takes 3300 ms or more (the bound is 2500 ms: 1000 for the reader's loop + 1500 for the stream's end and the thread's end);
//     - a start() after a stop is refused for more than 3 s ("still stopping") or at all for another reason;
//     - the radio faults, or no samples arrive after a start.
//   It prints the slowest ten stops, how many starts had to wait for a late tail, and the slowest wait. A run that finds no RTL-SDR bound to WinUSB says SKIPPED.
//
// HOW TO RUN IT (one hardware lane at a time; nothing else may use the dongle; scratch profile as every test):
//   set FOXSDR_ALLOW_REAL_HARDWARE_TESTS=1
//   <build>\tests\Release\test_rtlsdr_stop_live.exe          (about 200 x 1 s = 4 minutes)
// It is the script of the plan "start, stop, 200 times, with and without retune in flight". It has NOT been run: no RTL-SDR was opened by the lane that wrote it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "hardware_guard.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_device.hpp"

using cascade::source::NativeDeviceInfo;
using cascade::source::RtlSdrSource;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

namespace {

constexpr int kCycles = 200;
constexpr long long kBoundMs = 3300;

std::size_t drain(RtlSdrSource& src, std::size_t want, int waitMs) {
    std::vector<std::complex<float>> buf(8192);
    std::size_t got = 0;
    const auto until = Clock::now() + Ms(waitMs);
    while (got < want && Clock::now() < until) { got += src.read(buf.data(), buf.size()); }
    return got;
}

}  // namespace

int main() {
    if (cascade::testguard::skipUnlessRealHardwareAllowed("test_rtlsdr_stop_live", "opens the real RTL-SDR dongle and starts and stops it 200 times")) { return 0; }
    const std::vector<NativeDeviceInfo> found = cascade::source::enumerateRtlSdr();
    std::printf("stop live: %zu RTL-SDR(s) bound to WinUSB\n", found.size());
    if (found.empty()) {
        std::printf("SKIPPED: no RTL-SDR is bound to WinUSB on this machine, so nothing was measured.\n");
        return testSummary("test_rtlsdr_stop_live");
    }
    RtlSdrSource src;
    if (!src.open(found[0].args)) {
        std::printf("the dongle would not open (%s): contention or a fault, nothing was measured\n", src.lastError());
        CHECK(cascade::usb::errorSaysInUse(src.lastError()));
        return testSummary("test_rtlsdr_stop_live");
    }
    std::printf("opened %s, tuner %s\n", src.name(), src.tunerName().c_str());

    std::vector<long long> stopMs;
    long long worstWait = 0;
    int waited = 0;
    int noSamples = 0;
    for (int cycle = 0; cycle < kCycles; ++cycle) {
        // The start: refused for a moment only while a late tail of the last stop is still running.
        const auto s0 = Clock::now();
        bool started = src.start();
        while (!started && std::chrono::duration_cast<Ms>(Clock::now() - s0).count() < 3000) {
            std::this_thread::sleep_for(Ms(50));
            started = src.start();
        }
        const long long waitedMs = std::chrono::duration_cast<Ms>(Clock::now() - s0).count();
        if (waitedMs >= 100) {
            ++waited;
            worstWait = std::max(worstWait, waitedMs);
        }
        if (!started) {
            std::printf("  cycle %d: start() refused for %lld ms: %s\n", cycle, waitedMs, src.lastError());
            CHECK(false);
            break;
        }
        if (drain(src, 4096, 2000) < 4096) { ++noSamples; }

        std::atomic<bool> retuning{false};
        std::thread retuner;
        if (cycle % 2 == 1) {
            retuning = true;
            retuner = std::thread([&src, &retuning] {
                double f = 100.0e6;
                while (retuning.load()) {
                    (void)src.setCenterFrequencyHz(f);
                    f += 0.5e6;
                    if (f > 140.0e6) { f = 100.0e6; }
                }
            });
            std::this_thread::sleep_for(Ms(60));   // a retune is in flight when stop() lands
        }
        const auto t0 = Clock::now();
        src.stop();
        const long long ms = std::chrono::duration_cast<Ms>(Clock::now() - t0).count();
        retuning = false;
        if (retuner.joinable()) { retuner.join(); }
        stopMs.push_back(ms);
        if (ms >= kBoundMs) { std::printf("  cycle %d: stop() took %lld ms\n", cycle, ms); }
        CHECK(ms < kBoundMs);
        CHECK(!src.faulted());
        if (src.faulted()) {
            std::printf("  cycle %d: faulted: %s\n", cycle, src.lastError());
            break;
        }
    }
    std::vector<long long> sorted = stopMs;
    std::sort(sorted.rbegin(), sorted.rend());
    std::printf("stop live: %zu stops; slowest ten (ms):", stopMs.size());
    for (std::size_t i = 0; i < sorted.size() && i < 10; ++i) { std::printf(" %lld", sorted[i]); }
    std::printf("\nstop live: %d starts waited for a late tail (slowest %lld ms); %d starts with fewer than 4096 samples in 2 s\n", waited, worstWait, noSamples);
    CHECK(noSamples == 0);
    CHECK(stopMs.size() == static_cast<std::size_t>(kCycles));
    return testSummary("test_rtlsdr_stop_live");
}
