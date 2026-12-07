// deep_probe.cpp - DEEP-1 INSTRUMENTATION (branch deep/b200-overflow ONLY; never merged, never released). See the header.
//
// THE STAND-IN DRIVER ("deepfake") is a MODEL of what the desk work read in UHD 4.8.0.0's source and measured in the logs of 7 Dec, not a
// proof of anything about the radio: samples appear at the sample rate; with nobody reading, the chain holds `depth` samples (71,050) and
// then the radio stops; the read that drains what was held meets the overflow message, waits 1 ms (UHD's flush: a timed wait, here the
// same sleep_for the operating system rounds), starts the stream again and returns the samples; the NEXT read answers OVERFLOW at once.
// It exists so that the trace, the five switches and the experiment script can be shown to work with no radio on the bus.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/deep_probe.hpp"

#include <SoapySDR/Constants.h>
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.h>
#include <SoapySDR/Formats.h>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Version.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace cascade::source::deep {
namespace {

using i64 = std::int64_t;
using u64 = std::uint64_t;

struct Rec {
    u64 seq = 0;
    i64 startUs = 0;
    std::int32_t lockUs = 0, streamUs = 0, ret = 0, backoffUs = 0, stallUs = 0, attempt = 0;
};
constexpr std::size_t kRing = 256;
constexpr int kMaxDumps = 60;         // per process
constexpr u64 kCleanReadsForEvent = 100;   // about 1 s of 10 ms reads without an overflow
constexpr u64 kTailReads = 24;        // reads kept AFTER the event's overflow in its dump

struct Dump {
    std::atomic<int> state{0};   // 0 free, 1 being filled (reader), 2 ready (helper writes it, then 0)
    char kind = 'A';
    u64 event = 0;
    u64 atSeq = 0;
    std::size_t count = 0;
    Rec recs[kRing];
};

struct State {
    // reader thread only
    Rec ring[kRing];
    u64 seq = 0;
    std::thread::id reader;
    i64 firstSamplesNs = -1;
    i64 lastStartNs = -1;
    bool stalled = false;
    u64 cleanRun = 0;
    bool aPending = false;
    u64 aAtSeq = 0;
    i64 bDueNs = -1;
    u64 ovfAtEvent = 0;
    u64 eventNo = 0;
    int dumpsMade = 0;
    // read by the helper
    std::atomic<u64> reads{0}, withSamples{0}, samples{0}, overflows{0}, timeouts{0}, errors{0}, lockFails{0}, events{0}, retries{0}, backoffs{0}, dumpsDropped{0}, stalls{0};
    std::atomic<i64> backoffSumUs{0}, backoffMaxUs{0}, maxGapUs{0}, firstSamplesAtNs{-1};
    Dump dumps[4];
    std::mutex fileMutex;
    std::FILE* file = nullptr;
};

State& st() {
    static State* s = new State();   // leaked on purpose: the helper thread reads it until the process ends
    return *s;
}

bool envOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && std::strcmp(v, "0") != 0;
}
std::string envText(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

void writeSummary(const char* tag) {
    State& s = st();
    if (s.file == nullptr) { return; }
    const i64 first = s.firstSamplesAtNs.load(std::memory_order_relaxed);
    const double t = first < 0 ? -1.0 : static_cast<double>(nowNs() - first) / 1.0e9;
    const u64 nb = s.backoffs.load(std::memory_order_relaxed);
    const i64 sum = s.backoffSumUs.load(std::memory_order_relaxed);
    // one "1 ms" sleep of THIS process, measured now: what the operating system makes of it
    const i64 a = nowNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const i64 sl = (nowNs() - a) / 1000;
    std::lock_guard<std::mutex> lk(s.fileMutex);
    std::fprintf(s.file,
                 "%s t=%.1f reads=%llu with=%llu samp=%llu ovf=%llu to=%llu err=%llu lockfail=%llu events=%llu retries=%llu backoffs=%llu backoffAvgUs=%lld "
                 "backoffMaxUs=%lld maxGapUs=%lld stalls=%llu dumpsDropped=%llu sleep1msUs=%lld\n",
                 tag, t, static_cast<unsigned long long>(s.reads.load()), static_cast<unsigned long long>(s.withSamples.load()),
                 static_cast<unsigned long long>(s.samples.load()), static_cast<unsigned long long>(s.overflows.load()),
                 static_cast<unsigned long long>(s.timeouts.load()), static_cast<unsigned long long>(s.errors.load()),
                 static_cast<unsigned long long>(s.lockFails.load()), static_cast<unsigned long long>(s.events.load()),
                 static_cast<unsigned long long>(s.retries.load()), static_cast<unsigned long long>(nb), static_cast<long long>(nb > 0 ? sum / static_cast<i64>(nb) : 0),
                 static_cast<long long>(s.backoffMaxUs.exchange(0)), static_cast<long long>(s.maxGapUs.exchange(0)),
                 static_cast<unsigned long long>(s.stalls.load()), static_cast<unsigned long long>(s.dumpsDropped.load()), static_cast<long long>(sl));
    std::fflush(s.file);
}

void writeReadyDumps() {
    State& s = st();
    if (s.file == nullptr) { return; }
    static int n = 0;
    for (Dump& d : s.dumps) {
        if (d.state.load(std::memory_order_acquire) != 2) { continue; }
        {
            std::lock_guard<std::mutex> lk(s.fileMutex);
            ++n;
            std::fprintf(s.file, "D n=%d kind=%c event=%llu atSeq=%llu count=%zu firstUs=%lld\n", n, d.kind, static_cast<unsigned long long>(d.event),
                         static_cast<unsigned long long>(d.atSeq), d.count, static_cast<long long>(s.firstSamplesAtNs.load(std::memory_order_relaxed) / 1000));
            for (std::size_t i = 0; i < d.count; ++i) {
                const Rec& r = d.recs[i];
                std::fprintf(s.file, "R %llu %lld %d %d %d %d %d %d\n", static_cast<unsigned long long>(r.seq), static_cast<long long>(r.startUs), r.lockUs, r.streamUs,
                             r.ret, r.attempt, r.backoffUs, r.stallUs);
            }
            std::fprintf(s.file, "E n=%d\n", n);
            std::fflush(s.file);
        }
        d.state.store(0, std::memory_order_release);
    }
}

void helperMain() {
    int ticks = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        writeReadyDumps();
        if (++ticks >= 20) {
            ticks = 0;
            writeSummary("S");
        }
    }
}

void atExitFlush() {
    writeReadyDumps();
    writeSummary("F");
}

// The reader hands the ring to the helper: a copy into a free slot (about 10 KB), never a file write on the reader's thread.
void queueDump(State& s, char kind) {
    if (s.dumpsMade >= kMaxDumps) { s.dumpsDropped.fetch_add(1, std::memory_order_relaxed); return; }
    for (Dump& d : s.dumps) {
        int expected = 0;
        if (!d.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) { continue; }
        d.kind = kind;
        d.event = s.eventNo;
        d.atSeq = s.seq;
        const std::size_t have = static_cast<std::size_t>(std::min<u64>(s.seq, kRing));
        const u64 first = s.seq - have;
        for (std::size_t i = 0; i < have; ++i) { d.recs[i] = s.ring[(first + i) % kRing]; }
        d.count = have;
        d.state.store(2, std::memory_order_release);
        ++s.dumpsMade;
        return;
    }
    s.dumpsDropped.fetch_add(1, std::memory_order_relaxed);
}

Config readConfig() {
    Config c;
    c.traceFile = envText("FOXSDR_DEEP_TRACE_FILE");
    c.retry = envOn("FOXSDR_DEEP_RETRY");
    c.hires = envOn("FOXSDR_DEEP_HIRES");
    c.uhdArgs = envText("FOXSDR_DEEP_UHD_ARGS");
    c.wire = envText("FOXSDR_DEEP_WIRE");
    c.fake = envOn("FOXSDR_DEEP_FAKE");
    if (const std::string d = envText("FOXSDR_DEEP_FAKE_DEPTH"); !d.empty()) {
        const long long n = std::atoll(d.c_str());
        if (n >= 1000 && n <= 100000000LL) { c.fakeDepth = n; }
    }
    if (const std::string a = envText("FOXSDR_DEEP_STALL_AT_S"); !a.empty()) { c.stallAtS = std::atof(a.c_str()); }
    if (const std::string m = envText("FOXSDR_DEEP_STALL_MS"); !m.empty()) { c.stallMs = std::clamp(std::atoi(m.c_str()), 0, 2000); }
    if (!(c.stallAtS >= 0.0) || c.stallMs <= 0) { c.stallAtS = -1.0; c.stallMs = 0; }
    c.active = !c.traceFile.empty() || c.retry || c.hires || !c.uhdArgs.empty() || !c.wire.empty() || c.fake || c.stallMs > 0;
    return c;
}

}  // namespace

std::int64_t nowNs() {
    static const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

const Config& config() {
    static const Config c = [] {
        (void)nowNs();
        return readConfig();
    }();
    return c;
}

namespace {
// THE TRACE FILE IS OPENED BY THE PROCESS THAT READS, at its first read, and by no other: the enumeration children of the same run inherit the
// variable and must not write into the same file.
void startTraceOnce() {
    static bool started = false;
    if (started) { return; }
    started = true;
    const Config& c = config();
    if (c.traceFile.empty()) { return; }
    State& s = st();
    s.file = std::fopen(c.traceFile.c_str(), "a");
    if (s.file == nullptr) { return; }
#ifdef _WIN32
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    std::fprintf(s.file, "C pid=%lu stallAtS=%.3f stallMs=%d retry=%d hires=%d uhdArgs='%s' wire='%s' fake=%d fakeDepth=%lld\n", pid, c.stallAtS, c.stallMs, c.retry ? 1 : 0,
                 c.hires ? 1 : 0, c.uhdArgs.c_str(), c.wire.c_str(), c.fake ? 1 : 0, c.fakeDepth);
    std::fflush(s.file);
    std::thread(helperMain).detach();
    std::atexit(atExitFlush);
}
}  // namespace

void preciseSleepNs(std::int64_t ns) {
    if (ns <= 0) { return; }
#ifdef _WIN32
    thread_local HANDLE timer = ::CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (timer != nullptr) {
        LARGE_INTEGER due;
        due.QuadPart = -std::max<i64>(1, ns / 100);
        if (::SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE) != 0) {
            (void)::WaitForSingleObject(timer, INFINITE);
            return;
        }
    }
#endif
    std::this_thread::sleep_for(std::chrono::nanoseconds(ns));
}

std::int64_t maybeStall() {
    const Config& c = config();
    if (c.stallMs <= 0) { return 0; }
    State& s = st();
    if (s.stalled || s.firstSamplesNs < 0) { return 0; }
    const i64 began = nowNs();
    if (static_cast<double>(began - s.firstSamplesNs) / 1.0e9 < c.stallAtS) { return 0; }
    s.stalled = true;
    const i64 until = began + static_cast<i64>(c.stallMs) * 1000000;
    while (nowNs() < until) { /* a busy wait on the clock: exactly this long, whatever the timer resolution */ }
    s.stalls.fetch_add(1, std::memory_order_relaxed);
    return nowNs() - began;
}

void noteRead(std::int64_t startNs, std::int64_t lockWaitNs, std::int64_t inStreamNs, int ret, int attempt, std::int64_t stalledNs) {
    startTraceOnce();
    State& s = st();
    s.reader = std::this_thread::get_id();
    Rec& r = s.ring[s.seq % kRing];
    r.seq = s.seq;
    r.startUs = startNs / 1000;
    r.lockUs = static_cast<std::int32_t>(lockWaitNs / 1000);
    r.streamUs = static_cast<std::int32_t>(inStreamNs / 1000);
    r.ret = ret;
    r.attempt = attempt;
    r.backoffUs = 0;
    r.stallUs = static_cast<std::int32_t>(stalledNs / 1000);
    ++s.seq;
    s.reads.fetch_add(1, std::memory_order_relaxed);
    if (s.lastStartNs >= 0) {
        const i64 gapUs = (startNs - s.lastStartNs) / 1000;
        if (gapUs > s.maxGapUs.load(std::memory_order_relaxed)) { s.maxGapUs.store(gapUs, std::memory_order_relaxed); }
    }
    s.lastStartNs = startNs;
    if (attempt > 0) { s.retries.fetch_add(1, std::memory_order_relaxed); }

    if (ret > 0) {
        s.withSamples.fetch_add(1, std::memory_order_relaxed);
        s.samples.fetch_add(static_cast<u64>(ret), std::memory_order_relaxed);
        ++s.cleanRun;
        if (s.firstSamplesNs < 0) {
            s.firstSamplesNs = startNs;
            s.firstSamplesAtNs.store(startNs, std::memory_order_relaxed);
        }
    } else if (ret == SOAPY_SDR_OVERFLOW) {
        s.overflows.fetch_add(1, std::memory_order_relaxed);
        if (s.cleanRun >= kCleanReadsForEvent || s.eventNo == 0) {
            // AN EVENT: the first overflow after at least a second without one, and the very first overflow of the process whenever it comes.
            ++s.eventNo;
            s.events.fetch_add(1, std::memory_order_relaxed);
            s.aPending = true;
            s.aAtSeq = s.seq + kTailReads;
            s.bDueNs = startNs + 2000000000LL;
            s.ovfAtEvent = s.overflows.load(std::memory_order_relaxed);
        }
        s.cleanRun = 0;
    } else if (ret == SOAPY_SDR_TIMEOUT || ret == 0) {
        s.timeouts.fetch_add(1, std::memory_order_relaxed);
    } else if (ret == kLockTimeout) {
        s.lockFails.fetch_add(1, std::memory_order_relaxed);
    } else {
        s.errors.fetch_add(1, std::memory_order_relaxed);
    }

    if (s.aPending && s.seq >= s.aAtSeq) {
        s.aPending = false;
        queueDump(s, 'A');
    }
    if (s.bDueNs >= 0 && startNs >= s.bDueNs) {
        s.bDueNs = -1;
        // the overflows went on for 2 s after the event: the state. Its cycle is in this dump.
        if (s.overflows.load(std::memory_order_relaxed) - s.ovfAtEvent >= 8) { queueDump(s, 'B'); }
    }
}

void backoff1ms() {
    const i64 began = nowNs();
    if (config().hires) {
        preciseSleepNs(1000000);
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));   // the pipeline's own back-off, unchanged
    }
    const i64 sleptUs = (nowNs() - began) / 1000;
    State& s = st();
    if (s.seq == 0 || s.reader != std::this_thread::get_id()) { return; }
    s.ring[(s.seq - 1) % kRing].backoffUs = static_cast<std::int32_t>(sleptUs);
    s.backoffs.fetch_add(1, std::memory_order_relaxed);
    s.backoffSumUs.fetch_add(sleptUs, std::memory_order_relaxed);
    if (sleptUs > s.backoffMaxUs.load(std::memory_order_relaxed)) { s.backoffMaxUs.store(sleptUs, std::memory_order_relaxed); }
}

// ---------------------------------------------------------------------------------------------------------------------------------------------
// THE STAND-IN DRIVER
namespace {

class FakeB200 : public SoapySDR::Device {
public:
    FakeB200() : depth_(config().fakeDepth) {
        // a carrier 100 kHz above centre at about -20 dBFS and a little noise: not silence
        table_.resize(1u << 16);
        unsigned x = 12345u;
        for (std::size_t i = 0; i < table_.size(); ++i) {
            x = x * 1664525u + 1013904223u;
            const float n1 = (static_cast<float>((x >> 8) & 0xFFFF) / 65536.0f - 0.5f) * 0.002f;
            x = x * 1664525u + 1013904223u;
            const float n2 = (static_cast<float>((x >> 8) & 0xFFFF) / 65536.0f - 0.5f) * 0.002f;
            const double ph = 2.0 * 3.14159265358979323846 * static_cast<double>(i % 80) / 80.0;
            table_[i] = std::complex<float>(0.1f * static_cast<float>(std::cos(ph)) + n1, 0.1f * static_cast<float>(std::sin(ph)) + n2);
        }
    }
    std::string getDriverKey() const override { return "deepfake"; }
    std::string getHardwareKey() const override { return "deep stand-in"; }
    size_t getNumChannels(const int direction) const override { return direction == SOAPY_SDR_RX ? 1u : 0u; }
    std::vector<std::string> listAntennas(const int, const size_t) const override { return {"TX/RX", "RX2"}; }
    void setAntenna(const int, const size_t, const std::string& name) override { antenna_ = name; }
    std::string getAntenna(const int, const size_t) const override { return antenna_; }
    std::vector<std::string> listGains(const int, const size_t) const override { return {"PGA"}; }
    void setGain(const int, const size_t, const double value) override { gain_ = value; }
    void setGain(const int, const size_t, const std::string&, const double value) override { gain_ = value; }
    double getGain(const int, const size_t) const override { return gain_; }
    double getGain(const int, const size_t, const std::string&) const override { return gain_; }
    SoapySDR::Range getGainRange(const int, const size_t) const override { return SoapySDR::Range(0.0, 76.0, 1.0); }
    SoapySDR::Range getGainRange(const int, const size_t, const std::string&) const override { return SoapySDR::Range(0.0, 76.0, 1.0); }
    void setFrequency(const int, const size_t, const double frequency, const SoapySDR::Kwargs&) override { freq_ = frequency; }
    void setFrequency(const int, const size_t, const std::string&, const double frequency, const SoapySDR::Kwargs&) override { freq_ = frequency; }
    double getFrequency(const int, const size_t) const override { return freq_; }
    double getFrequency(const int, const size_t, const std::string&) const override { return freq_; }
    std::vector<std::string> listFrequencies(const int, const size_t) const override { return {"RF"}; }
    SoapySDR::RangeList getFrequencyRange(const int, const size_t) const override { return {SoapySDR::Range(70.0e6, 6.0e9)}; }
    SoapySDR::RangeList getFrequencyRange(const int, const size_t, const std::string&) const override { return {SoapySDR::Range(70.0e6, 6.0e9)}; }
    void setSampleRate(const int, const size_t, const double rate) override {
        if (rate >= 1.0e5 && rate <= 8.0e6) { rate_ = rate; clockRunning_ = false; }
    }
    double getSampleRate(const int, const size_t) const override { return rate_; }
    std::vector<double> listSampleRates(const int, const size_t) const override { return {1.0e6, 2.0e6, 4.0e6, 6.0e6, 8.0e6}; }
    SoapySDR::RangeList getSampleRateRange(const int, const size_t) const override { return {SoapySDR::Range(1.0e6, 8.0e6)}; }
    std::vector<std::string> getStreamFormats(const int, const size_t) const override { return {SOAPY_SDR_CF32}; }
    std::string getNativeStreamFormat(const int, const size_t, double& fullScale) const override { fullScale = 1.0; return SOAPY_SDR_CF32; }
    SoapySDR::Stream* setupStream(const int, const std::string&, const std::vector<size_t>&, const SoapySDR::Kwargs&) override { return reinterpret_cast<SoapySDR::Stream*>(this); }
    void closeStream(SoapySDR::Stream*) override { active_ = false; }
    size_t getStreamMTU(SoapySDR::Stream*) const override { return 2040; }
    // The stand-in's sample clock starts at the FIRST READ after a start, not at the start itself: the released reader evidently reaches the real
    // radio in time (six clean first minutes on 7 Dec), and what is modelled here is what happens AFTER a pause, not the start.
    int activateStream(SoapySDR::Stream*, const int, const long long, const size_t) override { active_ = true; clockRunning_ = false; overflowQueued_ = false; return 0; }
    int deactivateStream(SoapySDR::Stream*, const int, const long long) override { active_ = false; return 0; }

    int readStream(SoapySDR::Stream*, void* const* buffs, const size_t numElems, int& flags, long long& timeNs, const long timeoutUs) override {
        flags = 0;
        timeNs = 0;
        if (!active_ || numElems == 0) {
            preciseSleepNs(static_cast<i64>(timeoutUs) * 1000);
            return SOAPY_SDR_TIMEOUT;
        }
        if (overflowQueued_) {
            // the message that followed the samples of the read before: answered at once
            overflowQueued_ = false;
            return SOAPY_SDR_OVERFLOW;
        }
        auto* out = static_cast<std::complex<float>*>(buffs[0]);
        if (!clockRunning_) { restart(); clockRunning_ = true; }
        if (draining_ > 0) { return drain(out, numElems); }
        i64 backlog = produced() - consumed_;
        if (backlog > depth_) {
            // nobody read for longer than the chain holds: the radio stopped when it was full
            draining_ = depth_;
            return drain(out, numElems);
        }
        if (backlog < static_cast<i64>(numElems)) {
            const i64 needNs = static_cast<i64>(static_cast<double>(static_cast<i64>(numElems) - backlog) * 1.0e9 / rate_) + 1000;
            const i64 boundNs = static_cast<i64>(timeoutUs) * 1000;
            preciseSleepNs(std::min(needNs, boundNs));
            // (no overflow test after this wait: a reader that is INSIDE the read takes the samples as they arrive, so nothing piles up;
            // the chain only fills while nobody is reading, which is judged at the entry above)
            backlog = produced() - consumed_;
            if (backlog <= 0) { return SOAPY_SDR_TIMEOUT; }
        }
        const std::size_t give = static_cast<std::size_t>(std::min<i64>(backlog, static_cast<i64>(numElems)));
        fill(out, give);
        consumed_ += static_cast<i64>(give);
        return static_cast<int>(give);
    }

private:
    i64 produced() const { return static_cast<i64>(static_cast<double>(nowNs() - startNs_) * rate_ / 1.0e9); }
    void restart() {
        startNs_ = nowNs();
        consumed_ = 0;
        draining_ = 0;
    }
    int drain(std::complex<float>* out, std::size_t numElems) {
        const std::size_t give = static_cast<std::size_t>(std::min<i64>(draining_, static_cast<i64>(numElems)));
        fill(out, give);
        draining_ -= static_cast<i64>(give);
        if (draining_ == 0) {
            // UHD's handler, inside the read that met the message: the flush's last 1 ms timed wait, then the stream starts again
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            restart();
            overflowQueued_ = true;
        }
        return static_cast<int>(give);
    }
    void fill(std::complex<float>* out, std::size_t n) {
        std::size_t done = 0;
        while (done < n) {
            const std::size_t at = pos_ % table_.size();
            const std::size_t take = std::min(n - done, table_.size() - at);
            std::memcpy(out + done, table_.data() + at, take * sizeof(std::complex<float>));
            done += take;
            pos_ += take;
        }
    }

    std::vector<std::complex<float>> table_;
    std::size_t pos_ = 0;
    std::string antenna_ = "TX/RX";
    double gain_ = 50.0;
    double freq_ = 95.5e6;
    double rate_ = 8.0e6;
    bool active_ = false;
    bool clockRunning_ = false;
    bool overflowQueued_ = false;
    i64 startNs_ = 0;
    i64 consumed_ = 0;
    i64 draining_ = 0;
    const i64 depth_;
};

SoapySDR::KwargsList findFake(const SoapySDR::Kwargs& args) {
    if (const auto d = args.find("driver"); d != args.end() && d->second != "deepfake") { return {}; }
    SoapySDR::Kwargs row;
    row["driver"] = "deepfake";
    row["label"] = "deep stand-in radio";
    return {row};
}
SoapySDR::Device* makeFake(const SoapySDR::Kwargs&) { return new FakeB200(); }

}  // namespace

void registerFakeIfAsked() {
    if (!config().fake) { return; }
    static SoapySDR::Registry reg("deepfake", &findFake, &makeFake, SOAPY_SDR_ABI_VERSION);
    (void)reg;
}

}  // namespace cascade::source::deep
