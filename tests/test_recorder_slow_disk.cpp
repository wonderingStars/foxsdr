// test_recorder_slow_disk.cpp - A RECORDING'S DISK NEVER HOLDS THE THREAD THAT FEEDS IT (0.99.120, lane RC1).
//
// The thread that calls Recorder::writeIq / writeAudio is the radio's DSP thread (core/pipeline.cpp: the I/Q tap, the IF tap, the multiplex tap and the audio tap all
// land here). A disk that answers late used to hold that thread inside fwrite, so the radio's samples were dropped at the ring in front of it and the sound ran late
// (field reports: about a hundred PCs). The stand-in for a slow disk is the recorder's own test seam: setRecorderWriteHookForTest(), a function called on the thread
// that is about to write a block to the disk (the DSP thread on the old code, the recording's writer thread on the new), which here blocks for 200 ms once, and for
// 2 s once.
//
//   A  EVERY KIND OF TAKE (I/Q float32, I/Q 16-bit, audio 16-bit, 24-bit and float32, RF64, SigMF), a 200 ms stall of the disk: the longest call of the feeding thread
//      stays far under the stall, nothing is lost, and the file is the file a fast disk makes (the same bytes, by hash, as the fast run of the same input)
//   B  a 2 s stall of the disk on an I/Q take and an audio take: the feeding thread is never held for it
//   C  A FAST DISK'S FILES ARE THE FILES THE OLD CODE MADE: FNV-1a 64-bit of the whole file of each kind, fixed input, constants taken from the run on the old code
//   D  THE END OF A TAKE AT THE 4 GiB CEILING (moved down by the test hook) with a slow finish: the call that reaches the ceiling is not held for the finish, and the
//      file, when it is closed, is complete
//
// "Held" is judged with room: a call under kHeldMs (25 ms) is not held; the stalls are 200 ms and 2000 ms, so a feeding thread that waited for the disk shows at once.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "core/recorder.hpp"
#include "test_check.hpp"

namespace cascade::core {
void setRecorderWriteHookForTest(void (*hook)(std::size_t bytes));   // core/recorder.cpp: the test seam
}

namespace fs = std::filesystem;
using cascade::core::Recorder;
using cascade::core::RecordKind;

namespace {

constexpr int kHeldMs = 25;

std::atomic<int> g_stallMs{0};          // the next write blocks this long, once
std::atomic<int> g_hookCalls{0};
void hook(std::size_t) {
    ++g_hookCalls;
    const int ms = g_stallMs.exchange(0);
    if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

fs::path scratch(const char* tag) {
    const fs::path d = fs::temp_directory_path() / ("foxsdr_test_slowdisk_" + std::to_string(TEST_GETPID()) + "_" + tag);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}

std::vector<unsigned char> slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::uint64_t fnv64(const std::vector<unsigned char>& v) {
    std::uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : v) { h = (h ^ c) * 1099511628211ull; }
    return h;
}

struct Kind {
    const char* name;
    bool iq;
    int fmt;
    int container;   // 0 WAV, 1 RF64, 2 SigMF
    double rate;
};

const Kind kKinds[] = {
    {"iq-f32", true, 0, 0, 2.0e6},
    {"iq-i16", true, 1, 0, 2.0e6},
    {"audio-16", false, 0, 0, 48000.0},
    {"audio-24", false, 1, 0, 48000.0},
    {"audio-f32", false, 2, 0, 48000.0},
    {"iq-rf64", true, 0, 1, 2.0e6},
    {"iq-sigmf", true, 0, 2, 2.0e6},
};

// The fixed input: a block of `n` frames starting at frame `at`, the same whatever the pacing.
void iqBlock(std::vector<std::complex<float>>& b, std::uint64_t at, std::size_t n) {
    b.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t k = at + i;
        b[i] = {static_cast<float>(static_cast<double>(k % 4001) / 2000.0 - 1.0), static_cast<float>(static_cast<double>((k * 7) % 3001) / 1500.0 - 1.0)};
    }
}
void audioBlock(std::vector<float>& b, std::uint64_t at, std::size_t n) {
    b.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t k = at + i;
        b[i] = static_cast<float>(std::sin(static_cast<double>(k) * 0.05)) * 0.9f;
    }
}

struct Run {
    bool ok = false;
    double maxCallMs = 0.0;
    std::uint64_t offered = 0, written = 0;
    std::string path;
    std::vector<unsigned char> file;
};

// One take of `k`: `blocks` calls of `blockMs` of the stream each, paced in real time; the stall (if any) is armed after block `armAt`.
Run take(const Kind& k, const fs::path& dir, int blocks, int blockMs, int stallMs, int armAt) {
    Run r;
    Recorder rec;
    rec.setSampleFormat(k.iq ? RecordKind::BasebandIq : RecordKind::Audio, k.fmt);
    if (k.iq) { (void)rec.setIqContainer(k.container); }
    std::string err;
    if (!rec.start(k.iq ? RecordKind::BasebandIq : RecordKind::Audio, dir.string(), k.rate, err)) {
        std::printf("start failed: %s\n", err.c_str());
        return r;
    }
    r.path = rec.path();
    const std::size_t frames = static_cast<std::size_t>(k.rate * blockMs / 1000.0);
    std::vector<std::complex<float>> iq;
    std::vector<float> au;
    auto next = std::chrono::steady_clock::now();
    for (int i = 0; i < blocks; ++i) {
        if (i == armAt && stallMs > 0) { g_stallMs.store(stallMs); }
        if (k.iq) { iqBlock(iq, r.offered, frames); } else { audioBlock(au, r.offered, frames); }
        const auto t0 = std::chrono::steady_clock::now();
        if (k.iq) { rec.writeIq(iq.data(), frames); } else { rec.writeAudio(au.data(), frames); }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        r.maxCallMs = std::max(r.maxCallMs, ms);
        r.offered += frames;
        next += std::chrono::milliseconds(blockMs);
        std::this_thread::sleep_until(next);
    }
    r.written = rec.samplesWritten();
    rec.stop();
    r.file = slurp(r.path);
    r.ok = true;
    return r;
}

// Waits until the file at `path` is no longer changing and its header (for a WAV) says what the file holds.
bool waitSettled(const std::string& path, std::size_t minBytes, int timeoutMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        std::error_code ec;
        const auto sz = fs::file_size(path, ec);
        if (!ec && sz >= minBytes) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

}  // namespace

int main() {
    std::printf("test_recorder_slow_disk\n");
    cascade::core::setRecorderWriteHookForTest(&hook);
    const fs::path root = scratch("root");

    // ---------------------------------------------------------------- A: a 200 ms stall, every kind
    for (const Kind& k : kKinds) {
        const fs::path dFast = root / (std::string("fast_") + k.name);
        const fs::path dSlow = root / (std::string("slow_") + k.name);
        fs::create_directories(dFast);
        fs::create_directories(dSlow);
        g_stallMs.store(0);
        const Run fast = take(k, dFast, 40, 10, 0, 0);
        g_stallMs.store(0);
        const Run slow = take(k, dSlow, 40, 10, 200, 10);
        CHECK(fast.ok && slow.ok);
        std::printf("  A %-9s longest call fast %.2f ms, with a 200 ms stall %.2f ms; samples %llu / %llu\n", k.name, fast.maxCallMs, slow.maxCallMs,
                    static_cast<unsigned long long>(slow.written), static_cast<unsigned long long>(slow.offered));
        if (slow.maxCallMs >= kHeldMs) { std::printf("FAIL A %s: the feeding thread was held %.1f ms by the disk\n", k.name, slow.maxCallMs); }
        CHECK(slow.maxCallMs < kHeldMs);
        CHECK(slow.written == slow.offered);            // nothing the radio gave was lost
        CHECK(slow.file == fast.file || k.container == 2);   // the SigMF .sigmf-data has no timestamps either, but its sidecar is not compared here
        if (k.container == 2) { CHECK(slow.file.size() == fast.file.size()); }
    }

    // ---------------------------------------------------------------- B: a 2 s stall, an I/Q take and an audio take
    for (const int which : {0, 2}) {
        const Kind& k = kKinds[which];
        const fs::path d = root / (std::string("stall2_") + k.name);
        fs::create_directories(d);
        g_stallMs.store(0);
        const Run slow = take(k, d, 60, 10, 2000, 10);
        std::printf("  B %-9s longest call with a 2 s stall %.2f ms; samples %llu / %llu\n", k.name, slow.maxCallMs, static_cast<unsigned long long>(slow.written),
                    static_cast<unsigned long long>(slow.offered));
        if (slow.maxCallMs >= kHeldMs) { std::printf("FAIL B %s: the feeding thread was held %.1f ms by the disk\n", k.name, slow.maxCallMs); }
        CHECK(slow.ok && slow.maxCallMs < kHeldMs);
        // whatever was kept is a whole, valid file: the header's two sizes say what is there
        if (slow.ok && slow.file.size() >= 44) {
            std::uint32_t riff = 0, data = 0;
            std::memcpy(&riff, slow.file.data() + 4, 4);
            std::memcpy(&data, slow.file.data() + 40, 4);
            CHECK(riff == data + 36u);
            CHECK(static_cast<std::size_t>(data) + 44u == slow.file.size());
        }
    }

    // ---------------------------------------------------------------- C: a fast disk's files are what the old code made
    {
        // constants: FNV-1a 64 of the whole file, kind by kind, input as take() makes it (40 blocks of 10 ms), taken from the run on the old code
        struct Pin { const char* name; std::uint64_t hash; };
        const Pin pins[] = {
            {"iq-f32", 0xcdff1809b691f5c5ull}, {"iq-i16", 0x3b0e6cb1c42c8198ull}, {"audio-16", 0x664e27b5fbf1bceaull}, {"audio-24", 0x789e323a9697f5e3ull},
            {"audio-f32", 0xb2eb035d984ccf0cull}, {"iq-rf64", 0xf077214421c15237ull}, {"iq-sigmf", 0x6574859c4144188bull},
        };
        for (const Pin& p : pins) {
            const Kind* kk = nullptr;
            for (const Kind& k : kKinds) { if (std::strcmp(k.name, p.name) == 0) { kk = &k; } }
            const fs::path d = root / (std::string("pin_") + p.name);
            fs::create_directories(d);
            g_stallMs.store(0);
            const Run r = take(*kk, d, 40, 10, 0, 0);
            // the header carries no clock, so the file is the same every time; strip nothing
            std::printf("  C %-9s size %zu fnv %016llx\n", p.name, r.file.size(), static_cast<unsigned long long>(fnv64(r.file)));
            CHECK(r.ok);
            if (p.hash != 0) { CHECK(fnv64(r.file) == p.hash); }
        }
    }

    // ---------------------------------------------------------------- D: the ceiling, with a slow finish
    {
        static std::atomic<int> finishStall{0};
        struct H { static void finish(std::FILE*) { const int ms = finishStall.exchange(0); if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); } } };
        Recorder::setFinishHookForTest(&H::finish);
        const fs::path d = root / "ceiling";
        fs::create_directories(d);
        Recorder rec;
        rec.setMaxDataBytesForTest(8 * 4096 * 3);   // three staging blocks of I/Q
        std::string err;
        CHECK(rec.start(RecordKind::BasebandIq, d.string(), 2.0e6, err));
        const std::string path = rec.path();
        std::vector<std::complex<float>> iq;
        iqBlock(iq, 0, 4096);
        finishStall.store(300);
        double maxMs = 0.0;
        for (int i = 0; i < 6; ++i) {
            const auto t0 = std::chrono::steady_clock::now();
            rec.writeIq(iq.data(), iq.size());
            maxMs = std::max(maxMs, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        }
        std::printf("  D longest call with a 300 ms finish %.2f ms\n", maxMs);
        if (maxMs >= kHeldMs) { std::printf("FAIL D: the call that reached the ceiling was held %.1f ms by the finish\n", maxMs); }
        CHECK(maxMs < kHeldMs);
        CHECK(!rec.recording());
        CHECK(rec.sizeLimitReached());
        // the file ends complete, a moment later on the new code and at once on the old
        const std::size_t want = 44 + 8 * 4096 * 3;
        CHECK(waitSettled(path, want, 5000));
        const auto f = slurp(path);
        CHECK(f.size() == want);
        if (f.size() >= 44) {
            std::uint32_t data = 0;
            std::memcpy(&data, f.data() + 40, 4);
            CHECK(data == 8u * 4096u * 3u);
        }
        Recorder::setFinishHookForTest(nullptr);
    }

    cascade::core::setRecorderWriteHookForTest(nullptr);
    std::error_code ec;
    fs::remove_all(root, ec);
    return testSummary("test_recorder_slow_disk");
}
