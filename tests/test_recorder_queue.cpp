// test_recorder_queue.cpp - THE QUEUE BETWEEN A RECORDING'S FEEDING THREAD AND ITS WRITER (0.99.120, lane RC1).
//
// core/record_ring.hpp is the wait-free hand-over; core/recorder.cpp's RecorderWriter is the thread that drains it to the disk. The timing claim (the feeding thread
// is never held by a slow disk) is tests/test_recorder_slow_disk.cpp and tests/test_pipeline_recorders_slow_disk.cpp. This file holds the rest of the contract:
//
//   1  THE RING   reserve / commit / front / pop in order, the full ring refuses (and changes nothing), an item that cannot fit refuses, the wrap is invisible, and
//                 two threads (one producer, one consumer) move 300 000 items of mixed sizes in order and intact
//   2  DROPS ARE COUNTED   a disk that stands still (a gate in the write seam) and a small queue: accepted + dropped == offered, the file holds whole blocks in order,
//                 and what is in the file is what samplesWritten() says
//   3  SigMF SAYS WHERE   the same with a SigMF take: the metadata has a "gap" annotation, the data file is what was accepted
//   4  STOP DURING A BLOCKED WRITE   stopForFinish() returns at once, the finish waits for the queue and ends the file when the disk lets go; the file is whole
//   5  stop() IS SYNCHRONOUS   it returns with the queue written and the header patched
//   6  NO THREAD IS LEFT   the process's thread count after a run of takes of every kind is what it was before
//   7  THE PRE-ROLL LANDS WHOLE   60 s of audio from the control thread, more than the queue holds, is written entire (it waits for room, bounded, and is never dropped)
//   8  THE SIZE LIMIT'S END   a take that ends at the ceiling closes itself; nothing is left in the finisher
//   9  THE QUEUE'S SIZE   2 s of the take, 4 MiB at least, 64 MiB at most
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
#include <windows.h>
#include <tlhelp32.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "core/record_finish.hpp"
#include "core/record_ring.hpp"
#include "core/recorder.hpp"
#include "test_check.hpp"

namespace cascade::core {
void setRecorderWriteHookForTest(void (*hook)(std::size_t bytes));   // core/recorder.cpp: the test seam
}

namespace fs = std::filesystem;
using cascade::core::RecordRing;
using cascade::core::Recorder;
using cascade::core::RecordKind;

namespace {

fs::path scratch(const char* tag) {
    const fs::path d = fs::temp_directory_path() / ("foxsdr_test_recqueue_" + std::to_string(TEST_GETPID()) + "_" + tag);
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}

std::vector<unsigned char> slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::string findBySuffix(const fs::path& dir, const std::string& suffix) {
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string p = e.path().string();
        if (p.size() >= suffix.size() && p.compare(p.size() - suffix.size(), suffix.size(), suffix) == 0) { return p; }
    }
    return {};
}

double msSince(std::chrono::steady_clock::time_point t0) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); }

// The disk that stands still: the write seam holds the writer thread while the gate is shut; `stallOnce` is a single timed stall.
std::atomic<bool> g_gate{false};
std::atomic<int> g_stallOnceMs{0};
std::atomic<int> g_hookCalls{0};
void hook(std::size_t) {
    ++g_hookCalls;
    while (g_gate.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    const int ms = g_stallOnceMs.exchange(0);
    if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

std::uint32_t u32at(const std::vector<unsigned char>& b, std::size_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, b.data() + at, 4);
    return v;
}

// The number of threads of this process.
int threadCount() {
#ifdef _WIN32
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { return -1; }
    THREADENTRY32 te;
    te.dwSize = sizeof te;
    int n = 0;
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID == GetCurrentProcessId()) { ++n; }
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    return n;
#else
    int n = 0;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator("/proc/self/task", ec)) { (void)e; ++n; }
    return ec ? -1 : n;
#endif
}

// -------------------------------------------------------------------------------------------------------------- 1 the ring
void ringTests() {
    {
        RecordRing r(4096);
        CHECK(r.capacity() == 4096u);
        CHECK(r.empty());
        std::uint32_t tag = 0;
        const unsigned char* p = nullptr;
        std::size_t len = 0;
        CHECK(!r.front(tag, p, len));
        unsigned char* w = r.reserve(7, 100);
        CHECK(w != nullptr);
        for (int i = 0; i < 100; ++i) { w[i] = static_cast<unsigned char>(i * 3); }
        CHECK(!r.front(tag, p, len));   // not visible before commit
        r.commit();
        CHECK(r.front(tag, p, len));
        CHECK(tag == 7u && len == 100u);
        bool same = true;
        for (int i = 0; i < 100; ++i) { same = same && p[i] == static_cast<unsigned char>(i * 3); }
        CHECK(same);
        r.pop();
        CHECK(r.empty());
        CHECK(r.reserve(1, 5000) == nullptr);   // an item larger than the ring never fits
        CHECK(r.empty());
    }
    {
        // FULL: eight items of 8 + 504 = 512 bytes fill 4096 exactly; the ninth is refused and nothing changes; one pop makes room again
        RecordRing r(4096);
        for (int i = 0; i < 8; ++i) {
            unsigned char* w = r.reserve(1, 504);
            CHECK(w != nullptr);
            if (w != nullptr) { std::memset(w, i, 504); r.commit(); }
        }
        CHECK(r.usedBytes() == 4096u);
        CHECK(r.reserve(1, 504) == nullptr);
        CHECK(r.usedBytes() == 4096u);
        std::uint32_t tag = 0;
        const unsigned char* p = nullptr;
        std::size_t len = 0;
        CHECK(r.front(tag, p, len) && p[0] == 0 && len == 504u);
        r.pop();
        unsigned char* w = r.reserve(1, 504);
        CHECK(w != nullptr);
        if (w != nullptr) { std::memset(w, 99, 504); r.commit(); }
        // and they come out in the order they went in: 1..7, then 99
        int want[8] = {1, 2, 3, 4, 5, 6, 7, 99};
        for (int i = 0; i < 8; ++i) {
            CHECK(r.front(tag, p, len));
            CHECK(p[0] == want[i] && p[503] == want[i]);
            r.pop();
        }
        CHECK(r.empty());
    }
    {
        // THE WRAP: items of 1000 bytes in a 4096 ring cannot all sit end to end, so the end of the storage is skipped; the order and the bytes survive it
        RecordRing r(4096);
        std::uint32_t tag = 0;
        const unsigned char* p = nullptr;
        std::size_t len = 0;
        int next = 0, expect = 0;
        bool ok = true;
        for (int round = 0; round < 200; ++round) {
            while (true) {
                unsigned char* w = r.reserve(2, 1000);
                if (w == nullptr) { break; }
                std::memset(w, next & 0xFF, 1000);
                std::memcpy(w, &next, 4);
                r.commit();
                ++next;
            }
            for (int k = 0; k < 2 && r.front(tag, p, len); ++k) {
                int v = 0;
                std::memcpy(&v, p, 4);
                ok = ok && v == expect && len == 1000u && p[999] == static_cast<unsigned char>(expect & 0xFF);
                ++expect;
                r.pop();
            }
        }
        while (r.front(tag, p, len)) {
            int v = 0;
            std::memcpy(&v, p, 4);
            ok = ok && v == expect;
            ++expect;
            r.pop();
        }
        CHECK(ok);
        CHECK(next == expect && next > 400);
    }
    {
        // TWO THREADS: 300 000 items of 8..1000 bytes, each carrying its number and a checksum of its bytes
        RecordRing r(64 * 1024);
        constexpr int kItems = 300000;
        std::atomic<bool> bad{false};
        std::thread producer([&] {
            for (int i = 0; i < kItems; ++i) {
                const std::size_t len = 8 + static_cast<std::size_t>((static_cast<std::uint32_t>(i) * 2654435761u >> 7) % 993u);
                unsigned char* w = nullptr;
                while ((w = r.reserve(3, len)) == nullptr) { std::this_thread::yield(); }
                std::memcpy(w, &i, 4);
                std::uint32_t sum = 0;
                for (std::size_t k = 8; k < len; ++k) {
                    w[k] = static_cast<unsigned char>((i + static_cast<int>(k)) & 0xFF);
                    sum += w[k];
                }
                std::memcpy(w + 4, &sum, 4);
                r.commit();
            }
        });
        std::thread consumer([&] {
            for (int i = 0; i < kItems; ++i) {
                std::uint32_t tag = 0;
                const unsigned char* p = nullptr;
                std::size_t len = 0;
                while (!r.front(tag, p, len)) { std::this_thread::yield(); }
                int n = 0;
                std::uint32_t sum = 0, got = 0;
                std::memcpy(&n, p, 4);
                std::memcpy(&sum, p + 4, 4);
                for (std::size_t k = 8; k < len; ++k) { got += p[k]; }
                const std::size_t want = 8 + static_cast<std::size_t>((static_cast<std::uint32_t>(i) * 2654435761u >> 7) % 993u);
                if (tag != 3u || n != i || sum != got || len != want) { bad = true; }
                r.pop();
            }
        });
        producer.join();
        consumer.join();
        CHECK(!bad.load());
        CHECK(r.empty());
    }
}

// A block of `samples` audio samples, every one the value that quantises to `idx * 16` (idx = the block's number, 1 up).
std::vector<float> blockOf(int idx, std::size_t samples) {
    return std::vector<float>(samples, static_cast<float>(idx * 16) / 32768.0f);
}

}  // namespace

int main() {
    std::printf("test_recorder_queue\n");
    const fs::path root = scratch("root");
    ringTests();

    cascade::core::setRecorderWriteHookForTest(&hook);

    // ---------------------------------------------------------------- 2 drops are counted (audio)
    {
        const fs::path d = root / "drops";
        fs::create_directories(d);
        Recorder::setQueueBytesForTest(8192);
        g_gate.store(true);
        Recorder rec;
        std::string err;
        CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
        const std::string path = rec.path();
        constexpr int kBlocks = 1000;
        constexpr std::size_t kSamples = 64;
        double maxMs = 0.0;
        for (int i = 1; i <= kBlocks; ++i) {
            const std::vector<float> b = blockOf(i, kSamples);
            const auto t0 = std::chrono::steady_clock::now();
            rec.writeAudio(b.data(), b.size());
            maxMs = std::max(maxMs, msSince(t0));
        }
        CHECK(maxMs < 25.0);
        const std::uint64_t accepted = rec.samplesWritten();
        const std::uint64_t dropped = rec.droppedFrames();
        std::printf("  2 offered %llu, accepted %llu, dropped %llu in %llu blocks, longest call %.3f ms\n", static_cast<unsigned long long>(kBlocks * kSamples),
                    static_cast<unsigned long long>(accepted), static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(rec.droppedBlocks()), maxMs);
        CHECK(accepted + dropped == static_cast<std::uint64_t>(kBlocks) * kSamples);
        CHECK(dropped > 0u);
        CHECK(accepted > 0u);
        CHECK(rec.droppedBlocks() * kSamples == dropped);
        CHECK(rec.queueBytes() == 8192u);
        g_gate.store(false);
        rec.stop();
        CHECK(rec.samplesWritten() == accepted);   // the writer wrote every frame it was given
        const std::vector<unsigned char> f = slurp(path);
        CHECK(f.size() == 44u + accepted * 2u);
        if (f.size() == 44u + accepted * 2u) {
            // whole blocks, in order, each a block that was offered
            bool ok = true;
            int last = 0;
            for (std::uint64_t i = 0; i < accepted; i += kSamples) {
                std::int16_t first = 0;
                std::memcpy(&first, f.data() + 44 + i * 2, 2);
                const int idx = first / 16;
                ok = ok && idx > last && idx <= kBlocks;
                for (std::uint64_t k = 0; k < kSamples && i + k < accepted; ++k) {
                    std::int16_t s = 0;
                    std::memcpy(&s, f.data() + 44 + (i + k) * 2, 2);
                    ok = ok && s == static_cast<std::int16_t>(idx * 16);
                }
                last = idx;
            }
            CHECK(ok);
            CHECK(u32at(f, 40) == accepted * 2u);
        }
        Recorder::setQueueBytesForTest(0);
    }

    // ---------------------------------------------------------------- 3 a SigMF take says where
    {
        const fs::path d = root / "sigmf";
        fs::create_directories(d);
        Recorder::setQueueBytesForTest(8192);
        g_gate.store(true);
        Recorder rec;
        (void)rec.setIqContainer(2);
        std::string err;
        CHECK(rec.start(RecordKind::BasebandIq, d.string(), 1.0e6, err));
        std::vector<std::complex<float>> iq(256, std::complex<float>(0.25f, -0.25f));
        for (int i = 0; i < 400; ++i) { rec.writeIq(iq.data(), iq.size()); }
        const std::uint64_t accepted = rec.samplesWritten();
        const std::uint64_t dropped = rec.droppedFrames();
        CHECK(accepted + dropped == 400u * 256u);
        CHECK(dropped > 0u);
        // one more block after the gate opens, so the gap is marked where the data goes on
        g_gate.store(false);
        for (int tries = 0; tries < 400 && rec.samplesWritten() == accepted; ++tries) {
            rec.writeIq(iq.data(), iq.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        rec.stop();
        const std::string data = findBySuffix(d, ".sigmf-data");
        const std::string meta = findBySuffix(d, ".sigmf-meta");
        CHECK(!data.empty() && !meta.empty());
        const std::vector<unsigned char> m = slurp(meta);
        const std::string text(m.begin(), m.end());
        CHECK(text.find("\"gap\"") != std::string::npos);
        CHECK(text.find("could not keep up") != std::string::npos);
        std::error_code ec;
        CHECK(fs::file_size(data, ec) == rec.samplesWritten() * 8u);   // every accepted frame is in the data file, cf32le
        Recorder::setQueueBytesForTest(0);
    }

    // ---------------------------------------------------------------- 4 stop during a blocked write
    {
        const fs::path d = root / "stopblocked";
        fs::create_directories(d);
        g_gate.store(true);
        Recorder rec;
        std::string err;
        CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
        const std::string path = rec.path();
        for (int i = 1; i <= 10; ++i) {
            const std::vector<float> b = blockOf(i, 64);
            rec.writeAudio(b.data(), b.size());
        }
        for (int tries = 0; tries < 200 && g_hookCalls.load() == 0; ++tries) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        Recorder::FinishRequest req;
        const auto t0 = std::chrono::steady_clock::now();
        const bool had = rec.stopForFinish(req);
        const double stopMs = msSince(t0);
        std::printf("  4 stopForFinish with the disk held: %.3f ms\n", stopMs);
        CHECK(had);
        CHECK(req.valid());
        CHECK(stopMs < 25.0);
        CHECK(!rec.recording());
        std::atomic<bool> finished{false};
        std::atomic<bool> okFinish{false};
        std::thread finisher([&] {
            okFinish = Recorder::finishFile(std::move(req));
            finished = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        CHECK(!finished.load());   // the queue is not written yet: the finish waits for it, it does not cut it
        g_gate.store(false);
        finisher.join();
        CHECK(finished.load());
        CHECK(okFinish.load());
        const std::vector<unsigned char> f = slurp(path);
        CHECK(f.size() == 44u + 10u * 64u * 2u);
        CHECK(u32at(f, 40) == 10u * 64u * 2u);
        CHECK(u32at(f, 4) == 36u + 10u * 64u * 2u);
    }

    // ---------------------------------------------------------------- 5 stop() is synchronous
    {
        const fs::path d = root / "syncstop";
        fs::create_directories(d);
        g_stallOnceMs.store(200);
        Recorder rec;
        std::string err;
        CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
        const std::string path = rec.path();
        for (int i = 1; i <= 20; ++i) {
            const std::vector<float> b = blockOf(i, 64);
            rec.writeAudio(b.data(), b.size());
        }
        const auto t0 = std::chrono::steady_clock::now();
        rec.stop();
        const double ms = msSince(t0);
        std::printf("  5 stop() with a 200 ms stall under it: %.1f ms\n", ms);
        CHECK(ms >= 100.0);   // it waited for the writer, it did not return over a queue still unwritten
        const std::vector<unsigned char> f = slurp(path);
        CHECK(f.size() == 44u + 20u * 64u * 2u);
        CHECK(u32at(f, 40) == 20u * 64u * 2u);
    }
    cascade::core::setRecorderWriteHookForTest(nullptr);

    // ---------------------------------------------------------------- 6 no thread is left
    {
        for (int warm = 0; warm < 2; ++warm) {   // the first takes may start process-wide helpers (the finisher's workers); count after they exist
            const fs::path d = root / ("threads_warm" + std::to_string(warm));
            fs::create_directories(d);
            Recorder rec;
            std::string err;
            CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
            const std::vector<float> b = blockOf(1, 64);
            rec.writeAudio(b.data(), b.size());
            rec.stop();
        }
        const int base = threadCount();
        struct K { bool iq; int container; };
        const K ks[] = {{false, 0}, {true, 0}, {true, 1}, {true, 2}};
        int n = 0;
        for (const K& k : ks) {
            for (int rep = 0; rep < 3; ++rep) {
                const fs::path d = root / ("threads_" + std::to_string(n++));
                fs::create_directories(d);
                Recorder rec;
                if (k.iq) { (void)rec.setIqContainer(k.container); }
                std::string err;
                CHECK(rec.start(k.iq ? RecordKind::BasebandIq : RecordKind::Audio, d.string(), 48000.0, err));
                std::vector<std::complex<float>> iq(512, std::complex<float>(0.5f, 0.5f));
                const std::vector<float> b = blockOf(2, 512);
                if (k.iq) { rec.writeIq(iq.data(), iq.size()); } else { rec.writeAudio(b.data(), b.size()); }
                if (rep == 0) { rec.stop(); }
                else if (rep == 1) {   // the GUI's way: stopForFinish + the finisher's own worker
                    Recorder::FinishRequest req;
                    (void)rec.stopForFinish(req);
                    (void)Recorder::finishFile(std::move(req));
                }
                // rep == 2: the destructor ends it
            }
        }
        // a take that ends at the size limit closes itself
        {
            const fs::path d = root / "threads_cap";
            fs::create_directories(d);
            Recorder rec;
            rec.setMaxDataBytesForTest(1024);
            std::string err;
            CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
            const std::vector<float> b = blockOf(3, 2048);
            rec.writeAudio(b.data(), b.size());
            CHECK(rec.waitFinished(5000));
        }
        int now = threadCount();
        for (int tries = 0; tries < 100 && now > base; ++tries) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            now = threadCount();
        }
        std::printf("  6 threads before %d, after %d\n", base, now);
        CHECK(base > 0);
        CHECK(now <= base);
    }

    // ---------------------------------------------------------------- 7 the pre-roll lands whole
    {
        const fs::path d = root / "preroll";
        fs::create_directories(d);
        Recorder rec;
        std::string err;
        CHECK(rec.start(RecordKind::Audio, d.string(), 48000.0, err));
        const std::string path = rec.path();
        constexpr std::size_t kN = 48000u * 60u;   // 60 s: about 5.8 MB of 16-bit samples, more than the 4 MiB queue of an audio take
        CHECK(rec.queueBytes() < kN * 2u);
        std::vector<float> pre(kN);
        for (std::size_t i = 0; i < kN; ++i) { pre[i] = static_cast<float>(static_cast<int>(i % 2001) - 1000) / 4096.0f; }
        rec.writeAudioPreRoll(pre.data(), pre.size());
        rec.stop();
        CHECK(rec.samplesWritten() == kN);
        CHECK(rec.droppedFrames() == 0u);
        const std::vector<unsigned char> f = slurp(path);
        CHECK(f.size() == 44u + kN * 2u);
        if (f.size() == 44u + kN * 2u) {
            bool ok = true;
            for (std::size_t i = 0; i < kN && ok; i += 997) {
                std::int16_t s = 0;
                std::memcpy(&s, f.data() + 44 + i * 2, 2);
                ok = s == static_cast<std::int16_t>((static_cast<int>(i % 2001) - 1000) * 8);
            }
            CHECK(ok);
        }
    }

    // ---------------------------------------------------------------- 8 the size limit's end
    {
        const fs::path d = root / "cap";
        fs::create_directories(d);
        Recorder rec;
        rec.setMaxDataBytesForTest(8 * 4096 * 3);
        std::string err;
        CHECK(rec.start(RecordKind::BasebandIq, d.string(), 2.0e6, err));
        const std::string path = rec.path();
        std::vector<std::complex<float>> iq(4096, std::complex<float>(0.125f, -0.125f));
        for (int i = 0; i < 6; ++i) { rec.writeIq(iq.data(), iq.size()); }
        CHECK(!rec.recording());
        CHECK(rec.sizeLimitReached());
        CHECK(rec.waitFinished(5000));
        CHECK(cascade::core::RecordFinisher::inFlight() == 0u);
        const std::vector<unsigned char> f = slurp(path);
        CHECK(f.size() == 44u + 8u * 4096u * 3u);
        CHECK(u32at(f, 40) == 8u * 4096u * 3u);
        rec.stop();   // after the self-finish: nothing to do, and the file is untouched
        CHECK(slurp(path) == f);
    }

    // ---------------------------------------------------------------- 9 the queue's size
    {
        const std::size_t kMiB = 1u << 20;
        CHECK(Recorder::queueBytesFor(48000.0, 2) == 4u * kMiB);             // 2 s = 192 kB: the floor
        CHECK(Recorder::queueBytesFor(250000.0, 8) == 4u * kMiB);            // 2 s of 250 kS/s float32 I/Q is 4 MB: under the floor
        CHECK(Recorder::queueBytesFor(1.0e6, 8) == 16000000u);               // 2 s of 1 MS/s
        CHECK(Recorder::queueBytesFor(2.0e6, 8) == 32000000u);               // 2 s of 2 MS/s
        CHECK(Recorder::queueBytesFor(8.0e6, 8) == 64u * kMiB);              // 128 MB wanted: the ceiling
        CHECK(Recorder::queueBytesFor(20.0e6, 8) == 64u * kMiB);
        CHECK(Recorder::queueBytesFor(0.0, 8) == 8u * kMiB);                 // a rate not given
    }

    std::error_code ec;
    fs::remove_all(root, ec);
    return testSummary("test_recorder_queue");
}
