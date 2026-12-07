// deep_probe.hpp - DEEP-1 INSTRUMENTATION (branch deep/b200-overflow ONLY; never merged, never released).
//
// Deep check 1 of 7 Dec 2026 asks why the Ettus B200 overflows for the rest of a session at 8 MS/s. The desk work
// (prep/session-2026-12-07/deep/REPORT-DEEP-1.md) says: after an OVERFLOW answer the pipeline's reader sleeps "1 ms", Windows makes
// that one 15.6 ms timer tick, UHD has already restarted the stream, and the B200 chain holds only about 8.9 ms of samples at 8 MS/s.
// This file is what the experiments P1 to P7 of that report read and switch. EVERYTHING HERE IS OFF unless a FOXSDR_DEEP_* variable is set:
//
//   FOXSDR_DEEP_TRACE_FILE=<path>  a trace of the reader's reads (start, wait for the device lock, time inside readStream, answer, the back-off
//                                  really slept) is kept in memory (256 reads) and written to this file by a helper thread: a summary line every
//                                  2 s, and the 256 reads around each overflow EVENT (an overflow after at least 1 s without one), plus one more
//                                  dump 2 s later when the overflows went on (the state)
//   FOXSDR_DEEP_STALL_AT_S=<s>     the reader pauses ONCE, this many seconds after its first samples ...
//   FOXSDR_DEEP_STALL_MS=<ms>      ... for this long (a busy wait on the clock, outside the device lock)
//   FOXSDR_DEEP_RETRY=1            the proposed fix 1: an OVERFLOW answer is followed by another readStream at once (at most 3 in a row)
//   FOXSDR_DEEP_HIRES=1            the pipeline's 1 ms back-off is a real 1 ms (a high-resolution waitable timer)
//   FOXSDR_DEEP_UHD_ARGS=<k=v,..>  appended to the device arguments of a driver=uhd open (num_recv_frames=64)
//   FOXSDR_DEEP_WIRE=<fmt>         the stream's WIRE argument (sc12)
//   FOXSDR_DEEP_FAKE=1             registers the stand-in SoapySDR driver "deepfake": no hardware, a model of the B200's buffer (see the .cpp)
//   FOXSDR_DEEP_FAKE_DEPTH=<n>     the stand-in's buffer in samples (default 71050, the figure measured on 7 Dec)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <string>

namespace cascade::source::deep {

struct Config {
    bool active = false;      // any switch at all: the reader keeps its trace
    double stallAtS = -1.0;
    int stallMs = 0;
    bool retry = false;
    bool hires = false;
    std::string uhdArgs;
    std::string wire;
    std::string traceFile;
    bool fake = false;
    long long fakeDepth = 71050;
};

// Read once, at the first call (any thread).
const Config& config();

// Nanoseconds on the steady clock since the first call of this function.
std::int64_t nowNs();

// READER THREAD. The one pause of FOXSDR_DEEP_STALL_*: returns how long it paused (0 nearly always).
std::int64_t maybeStall();

// READER THREAD. One readStream attempt (or a read that never reached the driver: ret kLockTimeout).
constexpr int kLockTimeout = -100;
void noteRead(std::int64_t startNs, std::int64_t lockWaitNs, std::int64_t inStreamNs, int ret, int attempt, std::int64_t stalledNs);

// READER THREAD (the pipeline's source loop). The 1 ms back-off, real (FOXSDR_DEEP_HIRES) or the pipeline's own sleep_for; what was
// really slept is added to the trace's last read.
void backoff1ms();

// A wait that ends on time whatever the process's timer resolution (the stand-in's own waits).
void preciseSleepNs(std::int64_t ns);

// Registers the stand-in driver when FOXSDR_DEEP_FAKE=1 (idempotent; before any enumerate or make).
void registerFakeIfAsked();

}  // namespace cascade::source::deep
