// test_receiver_snapshot.cpp - the one receiver snapshot of engine stage 2
// (core/receiver_snapshot.hpp, net/status_compose.hpp, docs/engine-stage2.md).
//
//   1. TORN READS. A writer stores as fast as it can while readers read; every
//      value a reader gets must be ONE write. Raced on SeqlockBox itself (a
//      512-byte value whose words all carry the same number) and on the
//      snapshot (a PublishedState whose far-apart fields carry the same
//      number, and the whole block, whose lists must be the same publish's).
//      Goes red when SeqlockBox::load's sequence re-check is removed.
//   2. THE WRITER NEVER WAITS, AND NO BLOCK IS STRANDED (review M2, and the
//      stage-3 concurrency re-check's L-a: the hand-over is a lock-free slot).
//      With the swap lock held by a reader, publish() returns at once and
//      hands the block over through the slot: the next readFull() installs it
//      with no further publish or retry (a stopped frame loop). A second
//      publish while the lock is still held replaces the slot's block and
//      FREES the older one, on the writer; retryInstall() with the lock held
//      returns at once, and with it free lands the slot's block with no
//      readFull() at all. Goes red when publish() locks instead of trying,
//      when the writer drops its block instead of handing it over, when a
//      reader never takes the slot, and when the writer keeps what the slot
//      hands back.
//   3. THE COUNTERS. Each group moves on exactly its fields; the level-1 ABI's
//      counters keep their own groups; measurements move nothing.
//   4. THE COMPOSE MAPPING, field by field: every RadioStatus member a web or
//      CAT reader is given, from a state and lists in which every field is
//      distinct - and a scan of net/web_server.hpp that fails when RadioStatus
//      gains a member with no row here.
//   5. THE PLUGIN API READS THE SAME OBJECT.
//   6. THE COST: publish, read and readFull+compose, in ns (reported; a
//      generous ceiling is checked so a pathological regression fails).
//   7. WALKING ONE (review M1): each flag alone composes exactly its own
//      RadioStatus boolean (every bit, assigned or not; every extension
//      boolean; the list checked against the header), each flag SOURCE alone
//      sets exactly its own flag (core::receiverFlags), and each flag alone
//      gives exactly its level-1 plugin flag.
//   8. A busy try-locked sink name moves no counter (review L6); the bookmark
//      ids ride in the block with their rows (review L3).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_api.hpp"
#include "core/receiver_snapshot.hpp"
#include "core/seqlock_box.hpp"
#include "net/status_compose.hpp"
#include "net/web_server.hpp"
#include "test_check.hpp"

using cascade::core::PublishedState;
using cascade::core::ReceiverSnapshot;
using cascade::net::RadioStatus;

namespace {

using Clock = std::chrono::steady_clock;

// --- 1. torn reads ---------------------------------------------------------------

struct Words {
    std::uint64_t w[64];
};

void seqlockNeverTears() {
    std::printf("[1a] SeqlockBox: a writer and three readers, 1.5 s\n");
    cascade::core::SeqlockBox<Words> box;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> writes{0};
    std::thread writer([&] {
        Words v{};
        std::uint64_t n = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            for (std::uint64_t& x : v.w) { x = n; }
            box.store(v);
            ++n;
            // A GAP BETWEEN STORES. A writer that stores back to back leaves a reader no window at all in which the sequence is even: on the Arm64 runner
            // (weaker ordering, 4 cores for 4 busy threads) three readers completed 8 827 reads in the 1.5 s against 7.2 million stores and 773 664 busy
            // answers, below the 10 000 the test wants to call the race real (CI run 42715867661, 2026-11-09: "FAIL test_receiver_snapshot.cpp:127
            // reads.load() > 10000u"). The seqlock is exactly as exposed to a tear with a gap of a few hundred nanoseconds, and the readers have windows.
            for (volatile int gap = 0; gap < 300; gap = gap + 1) {}
        }
        writes.store(n);
    });
    std::atomic<std::uint64_t> reads{0}, torn{0}, busy{0}, moving{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 3; ++r) {
        readers.emplace_back([&] {
            std::uint64_t last = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                Words v;
                if (!box.load(v)) {
                    ++busy;
                    continue;
                }
                ++reads;
                bool same = true;
                for (const std::uint64_t x : v.w) { same = same && x == v.w[0]; }
                if (!same) { ++torn; }
                if (v.w[0] != last) { ++moving; }
                last = v.w[0];
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    stop.store(true);
    writer.join();
    for (std::thread& t : readers) { t.join(); }
    std::printf("      writes %llu, reads %llu, torn %llu, busy %llu, saw it move %llu times\n",
                static_cast<unsigned long long>(writes.load()),
                static_cast<unsigned long long>(reads.load()),
                static_cast<unsigned long long>(torn.load()),
                static_cast<unsigned long long>(busy.load()),
                static_cast<unsigned long long>(moving.load()));
    CHECK(torn.load() == 0u);
    // The race was real: the writer wrote throughout and the readers saw it.
    CHECK(writes.load() > 10000u);
    CHECK(reads.load() > 10000u);
    CHECK(moving.load() > 1000u);
}

void stamp(PublishedState& s, std::uint64_t n) {
    const double d = static_cast<double>(n);
    // Fields at the start, the middle and the end of the struct.
    s.rx.centreHz = d;
    s.rx.volume = d;
    s.rx.txPowerDb = d;
    s.rx.audioUnderruns = n;
    std::snprintf(s.rx.txUnkeyReason, sizeof(s.rx.txUnkeyReason), "%llu",
                  static_cast<unsigned long long>(n));
    s.app.gains[0].currentDb = d;
    s.app.gains[cascade::core::kMaxPublishedGains - 1].currentDb = d;
    s.app.rates[cascade::core::kMaxPublishedRates - 1] = d;
    s.app.basemapTileSize = static_cast<std::uint32_t>(n);
}

bool stampedWhole(const PublishedState& s) {
    const double d = s.rx.centreHz;
    const std::uint64_t n = static_cast<std::uint64_t>(d);
    char want[32];
    std::snprintf(want, sizeof(want), "%llu", static_cast<unsigned long long>(n));
    return s.rx.volume == d && s.rx.txPowerDb == d && s.rx.audioUnderruns == n &&
           std::strncmp(s.rx.txUnkeyReason, want, sizeof(want)) == 0 &&
           s.app.gains[0].currentDb == d &&
           s.app.gains[cascade::core::kMaxPublishedGains - 1].currentDb == d &&
           s.app.rates[cascade::core::kMaxPublishedRates - 1] == d &&
           s.app.basemapTileSize == static_cast<std::uint32_t>(n);
}

void snapshotNeverTears() {
    std::printf("[1b] ReceiverSnapshot: read() and readFull() against a publishing writer, 1.5 s\n");
    ReceiverSnapshot snap;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> publishes{0};
    std::thread writer([&] {
        std::uint64_t n = 1;
        PublishedState s{};
        while (!stop.load(std::memory_order_relaxed)) {
            stamp(s, n);
            auto lists = std::make_shared<RadioStatus>();
            lists->sourceName = std::to_string(n);
            snap.publish(s, std::move(lists));
            ++n;
        }
        publishes.store(n);
    });
    std::atomic<std::uint64_t> reads{0}, torn{0}, busy{0}, fulls{0}, mismatched{0};
    std::vector<std::thread> readers;
    for (int r = 0; r < 2; ++r) {
        readers.emplace_back([&] {
            while (!stop.load(std::memory_order_relaxed)) {
                PublishedState s;
                if (!snap.read(s)) {
                    ++busy;
                    continue;
                }
                ++reads;
                if (s.app.published && !stampedWhole(s)) { ++torn; }
            }
        });
    }
    readers.emplace_back([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const std::shared_ptr<const ReceiverSnapshot::Full> f = snap.readFull();
            ++fulls;
            if (!f->state.app.published) { continue; }
            // THE STATE AND THE LISTS OF ONE PUBLISH, never two.
            const bool same = f->lists != nullptr &&
                              f->lists->sourceName ==
                                  std::to_string(static_cast<std::uint64_t>(f->state.rx.centreHz));
            if (!stampedWhole(f->state) || !same) { ++mismatched; }
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    stop.store(true);
    writer.join();
    for (std::thread& t : readers) { t.join(); }
    std::printf("      publishes %llu, reads %llu (torn %llu, busy %llu), whole blocks %llu (mismatched %llu), "
                "deferred installs %llu\n",
                static_cast<unsigned long long>(publishes.load()),
                static_cast<unsigned long long>(reads.load()),
                static_cast<unsigned long long>(torn.load()),
                static_cast<unsigned long long>(busy.load()),
                static_cast<unsigned long long>(fulls.load()),
                static_cast<unsigned long long>(mismatched.load()),
                static_cast<unsigned long long>(snap.deferredInstalls()));
    CHECK(torn.load() == 0u);
    CHECK(mismatched.load() == 0u);
    CHECK(publishes.load() > 10000u);
    CHECK(reads.load() > 10000u);
    CHECK(fulls.load() > 10000u);
}

// --- 2. the writer never waits ---------------------------------------------------------

// Runs `f` on another thread; true when it returned within 2 s. A writer
// that waited for a held lock would not.
bool returnsWhileHeld(const std::function<void()>& f) {
    std::future<void> fut = std::async(std::launch::async, f);
    const bool returned = fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    return returned;  // (fut's destructor waits: if it blocked, it finishes once the caller unlocks)
}

void writerNeverWaits() {
    std::printf("[2] the writer never waits, and a block it could not install still lands\n");
    ReceiverSnapshot snap;
    PublishedState s{};
    stamp(s, 1);
    snap.publish(s, std::make_shared<RadioStatus>());
    CHECK(snap.readFull()->state.rx.centreHz == 1.0);

    // (a) A reader holds the swap lock: the block is HANDED OVER through the
    // slot, and the next readFull() installs it - with no further publish and
    // no retry, as when the frame loop stops (the Windows move/resize loop).
    {
        const std::uint64_t deferredBefore = snap.deferredInstalls();
        std::unique_lock<std::mutex> held = snap.holdSwapLockForTest();
        stamp(s, 2);
        bool returned = false;
        {
            std::future<void> fut = std::async(std::launch::async, [&] { snap.publish(s, std::make_shared<RadioStatus>()); });
            returned = fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
            if (!returned) { held.unlock(); }
        }
        std::printf("      (a) publish returned while the swap lock was held: %s\n", returned ? "yes" : "NO");
        CHECK(returned);
        if (held.owns_lock()) { held.unlock(); }
        CHECK(snap.deferredInstalls() == deferredBefore + 1u);
        CHECK(snap.installPending());  // in the slot, for the next reader
        PublishedState r;
        CHECK(snap.read(r));
        CHECK(r.rx.centreHz == 2.0);
        const double landed = snap.readFull()->state.rx.centreHz;
        std::printf("      (a) the next readFull, no publish, no retry: centre %.0f (published 2)\n", landed);
        CHECK(landed == 2.0);
        CHECK(!snap.installPending());  // the reader took it out
    }

    // (b) Two publishes while a reader holds the lock: the slot keeps only the
    // newer, and the older is FREED BY THE WRITER at the second exchange -
    // never left for anyone. retryInstall() with the lock held returns at
    // once; with it free it lands the slot's block with no readFull() at all.
    {
        std::weak_ptr<RadioStatus> older;
        std::unique_lock<std::mutex> held = snap.holdSwapLockForTest();
        {
            auto lists3 = std::make_shared<RadioStatus>();
            older = lists3;
            stamp(s, 3);
            snap.publish(s, std::move(lists3));
        }
        CHECK(!older.expired());  // the slot holds block 3
        stamp(s, 4);
        bool returned = false;
        {
            std::future<void> fut = std::async(std::launch::async, [&] { snap.publish(s, std::make_shared<RadioStatus>()); });
            returned = fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
            if (!returned) { held.unlock(); }
        }
        std::printf("      (b) a second publish returned with the lock still held: %s; the older block %s\n",
                    returned ? "yes" : "NO", older.expired() ? "freed by the writer" : "STILL ALIVE");
        CHECK(returned);
        CHECK(older.expired());
        CHECK(snap.installPending());
        bool retryResult = true;
        const bool retryReturned = returnsWhileHeld([&] { retryResult = snap.retryInstall(); });
        std::printf("      (b) retryInstall returned with the lock held: %s (landed: %s)\n",
                    retryReturned ? "yes" : "NO", retryResult ? "yes" : "no");
        CHECK(retryReturned);
        CHECK(!retryResult);
        if (held.owns_lock()) { held.unlock(); }
        // Released, and nobody reads: the writer's next pass lands it.
        CHECK(snap.retryInstall());
        CHECK(!snap.installPending());
        const double landed = snap.readFull()->state.rx.centreHz;
        std::printf("      (b) after retryInstall: centre %.0f (published 4)\n", landed);
        CHECK(landed == 4.0);
        CHECK(snap.retryInstall());  // nothing pending: a no-op
    }

    // (c) A publish with the lock free installs directly and clears an older
    // block from the slot (freeing it) - a slot block never outlives a newer
    // installed one.
    {
        std::weak_ptr<RadioStatus> older;
        {
            std::unique_lock<std::mutex> held = snap.holdSwapLockForTest();
            auto lists5 = std::make_shared<RadioStatus>();
            older = lists5;
            stamp(s, 5);
            snap.publish(s, std::move(lists5));  // lock held: into the slot
        }
        CHECK(snap.installPending());
        stamp(s, 6);
        snap.publish(s, std::make_shared<RadioStatus>());  // lock free: installed directly
        CHECK(!snap.installPending());
        CHECK(older.expired());
        CHECK(snap.readFull()->state.rx.centreHz == 6.0);
    }

    // (d) A block left in the slot when the snapshot goes is freed with it.
    {
        std::weak_ptr<RadioStatus> left;
        {
            ReceiverSnapshot other;
            std::unique_lock<std::mutex> held = other.holdSwapLockForTest();
            auto lists = std::make_shared<RadioStatus>();
            left = lists;
            stamp(s, 1);
            other.publish(s, std::move(lists));
            held.unlock();
            CHECK(other.installPending());
        }
        CHECK(left.expired());
    }
}

// --- 3. the counters -----------------------------------------------------------------

struct Seqs {
    std::uint64_t seq, tune, mode, device, audio, display, tx, list;
    std::uint64_t aSeq, aTune, aMode, aDevice, aAudio;
    std::uint64_t rds;  // API 0.3 8.4
    std::uint64_t scan;  // API 0.3 8.6
};

Seqs seqs(const ReceiverSnapshot& snap) {
    PublishedState s;
    const bool ok = snap.read(s);
    CHECK(ok);
    return {s.rx.seq,       s.rx.tuneSeq,      s.rx.modeSeq,      s.rx.deviceSeq,   s.rx.audioSeq,
            s.rx.displaySeq, s.rx.txSeq,       s.rx.listSeq,      s.app.abiSeq,     s.app.abiTuneSeq,
            s.app.abiModeSeq, s.app.abiDeviceSeq, s.app.abiAudioSeq, s.rx.rdsSeq, s.rx.scanSeq};
}

// Which counters moved from `a` to `b`, as a word per counter.
std::string moved(const Seqs& a, const Seqs& b) {
    std::string o;
    const auto add = [&o](bool m, const char* w) {
        if (m) { o += o.empty() ? w : std::string(" ") + w; }
    };
    add(b.seq != a.seq, "seq");
    add(b.tune != a.tune, "tune");
    add(b.mode != a.mode, "mode");
    add(b.device != a.device, "device");
    add(b.audio != a.audio, "audio");
    add(b.display != a.display, "display");
    add(b.tx != a.tx, "tx");
    add(b.list != a.list, "list");
    add(b.aSeq != a.aSeq, "abiSeq");
    add(b.aTune != a.aTune, "abiTune");
    add(b.aMode != a.aMode, "abiMode");
    add(b.aDevice != a.aDevice, "abiDevice");
    add(b.aAudio != a.aAudio, "abiAudio");
    add(b.rds != a.rds, "rds");
    add(b.scan != a.scan, "scan");
    return o;
}

void countersMoveByGroup() {
    std::printf("[3] counters\n");
    ReceiverSnapshot snap;
    {
        PublishedState s;
        CHECK(snap.read(s));
        CHECK(!s.app.published);
        CHECK(s.rx.seq == 0u && s.app.abiSeq == 0u);
        CHECK(s.rx.signalDb == -200.0);
        CHECK(s.rx.demodMode == FOXAPI_DEMOD_NFM);
        CHECK(snap.readFull()->lists == nullptr);
    }
    PublishedState s{};
    s.rx.demodMode = FOXAPI_DEMOD_WFM;
    snap.publish(s, nullptr);
    Seqs a = seqs(snap);
    CHECK(a.seq == 1u && a.tune == 1u && a.mode == 1u && a.device == 1u && a.audio == 1u &&
          a.display == 1u && a.tx == 1u && a.list == 1u);
    CHECK(a.aSeq == 1u && a.aTune == 1u && a.aMode == 1u && a.aDevice == 1u && a.aAudio == 1u);
    CHECK(a.rds == 1u);  // 0.3 8.4: the RDS group starts at 1 with the rest
    CHECK(a.scan == 1u);  // 0.3 8.6: so does the scanner's
    {
        PublishedState r;
        CHECK(snap.read(r));
        CHECK(r.app.published);
        CHECK(r.rx.structSize == sizeof(FoxReceiverState));
    }

    struct Step {
        const char* what;
        void (*change)(PublishedState&);
        const char* expect;
    };
    const Step steps[] = {
        {"nothing", [](PublishedState&) {}, ""},
        {"signal (a measurement)", [](PublishedState& p) { p.rx.signalDb = -40.0; p.rx.sMeter = 0.6; }, ""},
        {"underruns, hold timer, pilot, frames (measurements)",
         [](PublishedState& p) {
             p.rx.audioUnderruns = 9;
             p.rx.txHoldRemainingMs = 1500;
             p.rx.pilotLevel = 0.3;
             p.rx.audioLevelDb = -12.0;
             p.app.outputFrames = 480000;
         },
         ""},
        {"centre", [](PublishedState& p) { p.rx.centreHz = 145.0e6; }, "seq tune abiSeq abiTune"},
        {"vfo offset", [](PublishedState& p) { p.rx.vfoOffsetHz = 12.5e3; }, "seq tune abiSeq abiTune"},
        {"mode", [](PublishedState& p) { p.rx.demodMode = FOXAPI_DEMOD_NFM; }, "seq mode abiSeq abiMode"},
        {"bandwidth", [](PublishedState& p) { p.rx.bandwidthHz = 9000.0; }, "seq mode abiSeq abiMode"},
        {"squelch", [](PublishedState& p) { p.rx.squelchDb = -60.0; }, "seq mode abiSeq abiMode"},
        {"noise reduction (audio DSP: not the ABI's mode group)",
         [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_NR; }, "seq mode"},
        {"notch frequency", [](PublishedState& p) { p.rx.notchHz = 1000.0; }, "seq mode"},
        {"de-emphasis", [](PublishedState& p) { p.rx.deemphasis = 1; }, "seq mode"},
        {"volume", [](PublishedState& p) { p.rx.volume = 0.5; }, "seq audio abiSeq abiAudio"},
        {"mute", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_MUTED; }, "seq audio abiSeq abiAudio"},
        {"sink name", [](PublishedState& p) { std::snprintf(p.rx.sinkName, sizeof(p.rx.sinkName), "%s", "Speakers"); },
         "seq audio"},
        {"display range", [](PublishedState& p) { p.rx.dbMin = -120.0; }, "seq display"},
        {"running", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_RUNNING; }, "seq device abiSeq abiDevice"},
        {"rate", [](PublishedState& p) { p.rx.sampleRateHz = 2.048e6; }, "seq device abiSeq abiDevice"},
        {"channel rate (not in the ABI)", [](PublishedState& p) { p.rx.channelRateHz = 48.0e3; }, "seq device"},
        {"device name", [](PublishedState& p) { std::snprintf(p.rx.deviceName, sizeof(p.rx.deviceName), "%s", "RTL"); },
         "seq device abiSeq abiDevice"},
        {"a gain stage", [](PublishedState& p) { p.app.abiGainCount = 1; p.app.gains[0].currentDb = 20.0; },
         "seq device abiSeq abiDevice"},
        {"a rate in the list", [](PublishedState& p) { p.app.rateCount = 1; p.app.rates[0] = 2.4e6; },
         "seq device abiSeq abiDevice"},
        {"stereo lamp", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_STEREO_ACTIVE; }, "seq abiSeq"},
        {"recording", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_RECORDING_IQ; }, "seq"},
        {"decoders", [](PublishedState& p) { p.rx.decodersFitted = 3; }, "seq"},
        {"key", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_TX_KEYED; }, "seq tx"},
        {"tx power", [](PublishedState& p) { p.rx.txPowerDb = -10.0; }, "seq tx"},
        // master 0.99.4x: the position is what receiverLocator is computed from, so it moves the level-1 overall counter (abiSeq) and nothing else.
        {"an extension figure (position)", [](PublishedState& p) { p.app.rxLatDeg = 53.8; }, "abiSeq"},
        // API 0.3 8.2, the status column's members: the sink's words and the
        // two texts move the audio group; the counters are measurements.
        {"the sink's state words (ever opened)",
         [](PublishedState& p) { p.rx.audioFlags |= FOXAPI_AUDIO_EVER_OPENED; }, "seq audio"},
        {"the sink's state words (stream alive)",
         [](PublishedState& p) { p.rx.audioFlags |= FOXAPI_AUDIO_STREAM_ALIVE; }, "seq audio"},
        {"a plugin holding the speakers (flag and name)",
         [](PublishedState& p) {
             p.rx.audioFlags |= FOXAPI_AUDIO_PLUGIN_PLAYING;
             std::snprintf(p.rx.audioPlayingPlugin, sizeof(p.rx.audioPlayingPlugin), "%s", "DAB");
         },
         "seq audio"},
        {"the plugin's name alone", [](PublishedState& p) {
             std::snprintf(p.rx.audioPlayingPlugin, sizeof(p.rx.audioPlayingPlugin), "%s", "DAB+");
         },
         "seq audio"},
        {"who mutes the audio (a text)",
         [](PublishedState& p) { std::snprintf(p.rx.audioMutedBy, sizeof(p.rx.audioMutedBy), "%s", "ADS-B and AIS"); },
         "seq audio"},
        {"the finished audio's rate", [](PublishedState& p) { p.rx.audioRateHz = 44100.0; }, "seq audio"},
        {"ring fill and size, plugin gaps, gap frames, decoder lines (measurements)",
         [](PublishedState& p) {
             p.rx.audioRingFrames = 4800;
             p.rx.audioRingCapacityFrames = 96000;
             p.rx.audioPluginGaps = 3;
             p.rx.audioPluginGapFrames = 1440;
             p.rx.decoderLinesTotal = 99;
         },
         ""},
        {"decoders matched (ready)", [](PublishedState& p) { p.rx.decodersMatched = 2; }, "seq"},
        // API 0.3 8.3: a radio being opened is a device-group flag (the plugin
        // ABI's device counters do not name it: a plugin never sees it).
        {"a radio being opened", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_DEVICE_OPENING; },
         "seq device"},
        // API 0.3 8.4, the receiver rail: the RDS decoder is its own group
        // (rdsSeq, and seq with it); its two counters and the auto-notch's
        // frequency are measurements; the auto-notch's lamp is a mode-group flag
        // that the plugin ABI's mode counter does not name; the pilot lock moves
        // seq alone (the ST lamp, which the ABI does name, is a different flag).
        {"RDS synced", [](PublishedState& p) { p.rx.rdsFlags |= FOXAPI_RDS_SYNCED; }, "seq rds"},
        {"RDS programme identification (code and flag)",
         [](PublishedState& p) {
             p.rx.rdsFlags |= FOXAPI_RDS_PI_VALID;
             p.rx.rdsPi = 0x2C41;
         },
         "seq rds"},
        {"RDS programme identification code alone", [](PublishedState& p) { p.rx.rdsPi = 0x2C42; }, "seq rds"},
        {"RDS programme type", [](PublishedState& p) { p.rx.rdsPty = 10; }, "seq rds"},
        {"RDS programme service name",
         [](PublishedState& p) {
             p.rx.rdsFlags |= FOXAPI_RDS_PS_VALID;
             std::snprintf(p.rx.rdsPs, sizeof(p.rx.rdsPs), "%s", "CASCADE!");
         },
         "seq rds"},
        {"RDS service name text alone",
         [](PublishedState& p) { std::snprintf(p.rx.rdsPs, sizeof(p.rx.rdsPs), "%s", "CASCADE?"); }, "seq rds"},
        {"RDS traffic programme and announcement flags",
         [](PublishedState& p) { p.rx.rdsFlags |= FOXAPI_RDS_TP | FOXAPI_RDS_TA; }, "seq rds"},
        {"RDS RadioText (flag and text)",
         [](PublishedState& p) {
             p.rx.rdsFlags |= FOXAPI_RDS_RT_VALID;
             std::snprintf(p.rx.rdsRadioText, sizeof(p.rx.rdsRadioText), "%s", "STEREO RDS TEST ");
         },
         "seq rds"},
        {"RDS RadioText as it grows (the last byte of 64)",
         [](PublishedState& p) {
             std::memset(p.rx.rdsRadioText, 'x', sizeof(p.rx.rdsRadioText) - 1);
             p.rx.rdsRadioText[sizeof(p.rx.rdsRadioText) - 1] = '\0';
         },
         "seq rds"},
        {"RDS RadioText changing only its last byte",
         [](PublishedState& p) { p.rx.rdsRadioText[sizeof(p.rx.rdsRadioText) - 2] = 'y'; }, "seq rds"},
        {"RDS groups and block errors (measurements)",
         [](PublishedState& p) {
             p.rx.rdsGroups = 321;
             p.rx.rdsErrors = 12;
         },
         ""},
        {"the auto-notch engaging (the mode group, not the ABI's)",
         [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_AUTO_NOTCH_ENGAGED; }, "seq mode"},
        {"the auto-notch's frequency (a measurement)", [](PublishedState& p) { p.rx.autoNotchHz = 1000.0; }, ""},
        {"the pilot locking", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_PILOT_LOCKED; }, "seq"},
        // API 0.3 8.11, the radar scope's position: a flag and two coordinates, seq alone.
        {"the receiver's position becoming known (the flag)",
         [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_POSITION_SET; }, "seq"},
        {"the receiver's latitude", [](PublishedState& p) { p.rx.rxLatDeg = 51.5; }, "seq"},
        {"the receiver's longitude", [](PublishedState& p) { p.rx.rxLonDeg = -0.12; }, "seq"},
        // The audio AGC and the noise blanker (multi-radio lane C): the four settings are the audio DSP's, the mode group (not the ABI's, like noise
        // reduction); the gain in use, the blanked share and the stand-down are measurements and move nothing.
        {"the AGC mode", [](PublishedState& p) { p.rx.agcMode = FOXAPI_AGC_SLOW; }, "seq mode"},
        {"the AGC fixed gain", [](PublishedState& p) { p.rx.agcFixedGainDb = -12.0; }, "seq mode"},
        {"the AGC gain in use (a measurement)", [](PublishedState& p) { p.rx.agcGainDb = 17.5; }, ""},
        {"the noise blanker switched on", [](PublishedState& p) { p.rx.nbEnabled = 1; }, "seq mode"},
        {"the noise blanker threshold", [](PublishedState& p) { p.rx.nbThresholdDb = 22.0; }, "seq mode"},
        {"the noise blanker blanked share (a measurement)", [](PublishedState& p) { p.rx.nbBlankedPct = 3.5; }, ""},
        {"the noise blanker standing down (a measurement)", [](PublishedState& p) { p.rx.nbStandingDown = 1; }, ""},
        // The tone squelch (engine wiring lane 1, group B): the five settings are the mode group's; the detected tone, code, polarity and the two gates are measurements.
        {"the tone squelch kind", [](PublishedState& p) { p.rx.toneKind = FOXAPI_TONE_CTCSS; }, "seq mode"},
        {"the CTCSS tone chosen", [](PublishedState& p) { p.rx.toneHz = 123.0; }, "seq mode"},
        {"the DCS code chosen", [](PublishedState& p) { p.rx.toneCode = 754; }, "seq mode"},
        {"the DCS polarity chosen", [](PublishedState& p) { p.rx.tonePolarity = 2; }, "seq mode"},
        {"the tone remover", [](PublishedState& p) { p.rx.toneRemove = 1; }, "seq mode"},
        {"the CTCSS tone detected (a measurement)", [](PublishedState& p) { p.rx.toneDetectedHz = 100.0; }, ""},
        {"the DCS code detected (a measurement)", [](PublishedState& p) { p.rx.toneDetectedCode = 23; }, ""},
        {"the DCS polarity detected (a measurement)", [](PublishedState& p) { p.rx.toneDetectedPolarity = 1; }, ""},
        {"the tone gate (a measurement)", [](PublishedState& p) { p.rx.toneGate = 0; }, ""},
        {"the audio gate (a measurement)", [](PublishedState& p) { p.rx.audioGate = 1; }, ""},
        // S-meter units and calibration (engine wiring lane 1): the units are a setting; the dBm and S figures and the calibrated flag are measurements.
        {"the S-meter's display units", [](PublishedState& p) { p.rx.meterUnits = FOXAPI_METER_DBM; }, "seq mode"},
        {"the level in dBm (a measurement)", [](PublishedState& p) { p.rx.signalDbm = -73.0; }, ""},
        {"the level in S units (a measurement)", [](PublishedState& p) { p.rx.sUnits = 9.0; }, ""},
        {"calibrated (a measurement)", [](PublishedState& p) { p.rx.calibrated = 1; }, ""},
        {"the noise-reduction method", [](PublishedState& p) { p.rx.nrMethod = FOXAPI_NR_SPECTRAL; }, "seq mode"},
        {"the noise-reduction method in use (a measurement)", [](PublishedState& p) { p.rx.nrMethodActive = 1; }, ""},
        {"the CW pitch", [](PublishedState& p) { p.rx.cwPitchHz = 600.0; }, "seq mode"},
        {"an equaliser band", [](PublishedState& p) { p.rx.eqDb[4] = 5.0; }, "seq mode"},
        {"the audio high-pass", [](PublishedState& p) { p.rx.audioHighPassHz = 300; }, "seq mode"},
        {"the file position (a measurement)", [](PublishedState& p) { p.rx.filePositionSec = 12.5; }, ""},
        {"the file length (a measurement)", [](PublishedState& p) { p.rx.fileDurationSec = 60.0; p.rx.fileSource = 1; }, ""},
        {"the file loop (a measurement)", [](PublishedState& p) { p.rx.fileLoopStartSec = 1.0; p.rx.fileLoopEndSec = 2.0; }, ""},
        {"the file start (a measurement)", [](PublishedState& p) { p.rx.fileStartUnixMs = 1.7e12; p.rx.fileStartSource = 1; }, ""},
        {"the I/Q correction choice", [](PublishedState& p) { p.rx.iqCorrectMask = 3; }, "seq mode"},
        {"the I/Q image rejection (a measurement)", [](PublishedState& p) { p.rx.iqImageRejectionDb = 31.0; }, ""},
        {"the AFC switch", [](PublishedState& p) { p.rx.afcOn = 1; }, "seq mode"},
        {"the AFC pull-in range", [](PublishedState& p) { p.rx.afcPullInHz = 4000.0; }, "seq mode"},
        {"the AFC correction (a measurement)", [](PublishedState& p) { p.rx.afcCorrectionHz = 123.0; }, ""},
        {"the AFC lock (a measurement)", [](PublishedState& p) { p.rx.afcLocked = 1; }, ""},
        {"the CW peak filter switch", [](PublishedState& p) { p.rx.cwPeakOn = 1; }, "seq mode"},
        {"the CW peak filter width", [](PublishedState& p) { p.rx.cwPeakWidthHz = 60.0; }, "seq mode"},
        {"the CW peak filter boost", [](PublishedState& p) { p.rx.cwPeakBoostDb = 18.0; }, "seq mode"},
        {"the stereo placement mode", [](PublishedState& p) { p.rx.stereoPlaceMode = 1; }, "seq mode"},
        {"the stereo placement value", [](PublishedState& p) { p.rx.stereoPlaceValue = -0.4; }, "seq mode"},
        {"the active VFO letter", [](PublishedState& p) { p.rx.vfoActive = 1; }, "seq mode"},
        {"the other VFO's frequency", [](PublishedState& p) { p.rx.vfoOtherHz = 7100000.0; }, "seq mode"},
        {"the other VFO's mode", [](PublishedState& p) { p.rx.vfoOtherMode = 5; }, "seq mode"},
        {"the other VFO's bandwidth", [](PublishedState& p) { p.rx.vfoOtherBandwidthHz = 2400.0; }, "seq mode"},
        {"the I/Q recording format", [](PublishedState& p) { p.rx.recordIqFormat = 1; }, "seq mode"},
        {"the audio recording format", [](PublishedState& p) { p.rx.recordAudioFormat = 2; }, "seq mode"},
        {"centre tuning", [](PublishedState& p) { p.rx.ctun = 1; }, "seq mode"},
        {"the channel filter shape", [](PublishedState& p) { p.rx.filterShape = 2; }, "seq mode"},
        {"the channel filter shape in use (a measurement)", [](PublishedState& p) { p.rx.filterShapeActive = 1; }, ""},
        {"the audio low-pass", [](PublishedState& p) { p.rx.audioLowPassHz = 2400; }, "seq mode"},
        {"the spectrum FFT size", [](PublishedState& p) { p.rx.spectrumFftSize = 8192; }, "seq mode"},
        {"the spectrum window", [](PublishedState& p) { p.rx.spectrumWindow = 1; }, "seq mode"},
        {"the spectrum frame rate", [](PublishedState& p) { p.rx.spectrumFrameRateHz = 20.0; }, "seq mode"},
        {"the noise squelch switched on", [](PublishedState& p) { p.rx.noiseSquelchOn = 1; }, "seq mode"},
        {"the noise squelch threshold", [](PublishedState& p) { p.rx.noiseSquelchThresholdDb = -44.0; }, "seq mode"},
        {"the noise squelch tail", [](PublishedState& p) { p.rx.noiseSquelchTailMs = 300.0; }, "seq mode"},
        {"the noise squelch level (a measurement)", [](PublishedState& p) { p.rx.noiseSquelchLevelDb = -35.0; }, ""},
        {"the noise squelch gate (a measurement)", [](PublishedState& p) { p.rx.noiseSquelchOpen = 1; }, ""},
        {"a manual notch switched on", [](PublishedState& p) { p.rx.notchBankMask = 4; }, "seq mode"},
        {"a manual notch's frequency", [](PublishedState& p) { p.rx.notchBankHz[3] = 1234.0; }, "seq mode"},
        {"a manual notch's width", [](PublishedState& p) { p.rx.notchBankWidthHz[9] = 77.0; }, "seq mode"},
        // API 0.3 8.6, the scanner: its seven settings are a group of their own (scanSeq, and
        // seq with it); the scanner's state word and its frequency are live state that moves seq
        // alone (the scanner flag, which the state already had, is the same).
        {"the scan range: start", [](PublishedState& p) { p.rx.scanStartHz = 144.0e6; }, "seq scan"},
        {"the scan range: stop", [](PublishedState& p) { p.rx.scanStopHz = 146.0e6; }, "seq scan"},
        {"the scan range: step", [](PublishedState& p) { p.rx.scanStepHz = 12.5e3; }, "seq scan"},
        {"the scan timing: dwell", [](PublishedState& p) { p.rx.scanDwellMs = 40; }, "seq scan"},
        {"the scan timing: hold", [](PublishedState& p) { p.rx.scanHoldMs = 1500; }, "seq scan"},
        {"the scan timing: resume", [](PublishedState& p) { p.rx.scanResumeMs = 300; }, "seq scan"},
        {"the scan timing: listen", [](PublishedState& p) { p.rx.scanListenMs = 20000; }, "seq scan"},
        {"the scanner stepping (its frequency is live state)",
         [](PublishedState& p) { p.rx.scanCurrentHz = 144.0125e6; }, "seq"},
        {"the scanner finding a signal (its state word)",
         [](PublishedState& p) { p.rx.scannerState = FOXAPI_SCANNER_PAUSED; }, "seq"},
        {"the scanner's flag (the state already had it)",
         [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_SCANNER_ACTIVE; }, "seq"},
    };
    for (const Step& st : steps) {
        const Seqs before = seqs(snap);
        st.change(s);
        snap.publish(s, nullptr);
        const std::string m = moved(before, seqs(snap));
        const bool ok = m == st.expect;
        std::printf("      %-52s -> [%s]%s\n", st.what, m.c_str(), ok ? "" : "   EXPECTED DIFFERENT");
        CHECK(ok);
    }
    // No counter ever goes backwards, and each moves by one per publish.
    const Seqs end = seqs(snap);
    CHECK(end.list == 1u);
}

// --- 3b. the RDS group (API 0.3 8.4) and the layout it appended ---------------------------

void rdsGroupAndLayout() {
    std::printf("[3b] the RDS group: rdsSeq follows its five members exactly, and the layout is appended\n");
    ReceiverSnapshot snap;
    PublishedState s{};
    s.rx.demodMode = FOXAPI_DEMOD_WFM;
    snap.publish(s, nullptr);
    const Seqs first = seqs(snap);
    CHECK(first.rds == 1u);
    // Republishing the same RDS words moves nothing, a text rewritten byte for
    // byte included.
    std::snprintf(s.rx.rdsPs, sizeof(s.rx.rdsPs), "%s", "CASCADE!");
    snap.publish(s, nullptr);
    CHECK(seqs(snap).rds == 2u);
    std::snprintf(s.rx.rdsPs, sizeof(s.rx.rdsPs), "%s", "CASCADE!");
    snap.publish(s, nullptr);
    CHECK(seqs(snap).rds == 2u);
    // Bytes after the terminator are not the text: a stale tail left behind by a
    // shorter string moves nothing.
    std::memset(s.rx.rdsRadioText, 'z', sizeof(s.rx.rdsRadioText));
    s.rx.rdsRadioText[0] = '\0';
    snap.publish(s, nullptr);  // "" -> "" with a dirty tail
    CHECK(seqs(snap).rds == 2u);
    // A flag that flaps is a change each way.
    s.rx.rdsFlags = FOXAPI_RDS_SYNCED;
    snap.publish(s, nullptr);
    s.rx.rdsFlags = 0;
    snap.publish(s, nullptr);
    CHECK(seqs(snap).rds == 4u);
    // The counters and the notch's frequency: any number of publishes, nothing moves.
    const Seqs before = seqs(snap);
    for (std::uint64_t i = 1; i <= 5; ++i) {
        s.rx.rdsGroups = i * 11;
        s.rx.rdsErrors = i * 3;
        s.rx.autoNotchHz = 440.0 * static_cast<double>(i);
        snap.publish(s, nullptr);
    }
    CHECK(moved(before, seqs(snap)).empty());

    // THE LAYOUT: appended after audioPlayingPlugin, so every earlier offset is
    // where 0.3's first two groups put it; the eight-byte members come first so
    // no padding is inserted; FOXAPI_MIN_RECEIVER_STATE ends at the last member.
    CHECK(offsetof(FoxReceiverState, rdsSeq) ==
          offsetof(FoxReceiverState, audioPlayingPlugin) + FOXAPI_MESSAGE_CHARS);
    CHECK(offsetof(FoxReceiverState, rdsSeq) % 8u == 0u);
    CHECK(offsetof(FoxReceiverState, rdsFlags) ==
          offsetof(FoxReceiverState, autoNotchHz) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, rdsPs) == offsetof(FoxReceiverState, rdsPty) + sizeof(std::uint32_t));
    CHECK(offsetof(FoxReceiverState, rdsRadioText) == offsetof(FoxReceiverState, rdsPs) + FOXAPI_RDS_PS_CHARS);
    // (0.3 8.6 appended after RadioText, 8.10 after that and 8.11 after that: the minimum accepted moved
    // to the end of scanListenMs, then of sourceFlags, then of rxLonDeg - checked in scanGroupAndLayout,
    // sourceFlagsGroup and positionGroup below.)
    CHECK(FOXAPI_MIN_RECEIVER_STATE == offsetof(FoxReceiverState, rxLonDeg) + sizeof(double));
    CHECK(FOXAPI_MIN_RECEIVER_STATE <= sizeof(FoxReceiverState));
    // The AGC and noise blanker members (lane C) are appended after rxLonDeg, in this order, which the old minimum does not include;
    // after them only the struct's own tail padding.
    CHECK(offsetof(FoxReceiverState, agcMode) == FOXAPI_MIN_RECEIVER_STATE);
    CHECK(offsetof(FoxReceiverState, agcGainDb) == offsetof(FoxReceiverState, agcFixedGainDb) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, nbBlankedPct) == offsetof(FoxReceiverState, nbThresholdDb) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, nbEnabled) > offsetof(FoxReceiverState, agcGainDb));
    CHECK(offsetof(FoxReceiverState, nbStandingDown) > offsetof(FoxReceiverState, nbBlankedPct));
    // The tone squelch members (engine wiring lane 1) follow nbStandingDown, in this order; after them only the struct's own tail padding.
    CHECK(offsetof(FoxReceiverState, toneKind) > offsetof(FoxReceiverState, nbStandingDown));
    CHECK(offsetof(FoxReceiverState, toneKind) < offsetof(FoxReceiverState, toneHz));
    CHECK(offsetof(FoxReceiverState, toneHz) < offsetof(FoxReceiverState, toneCode));
    CHECK(offsetof(FoxReceiverState, toneDetectedHz) > offsetof(FoxReceiverState, toneRemove));
    CHECK(offsetof(FoxReceiverState, audioGate) > offsetof(FoxReceiverState, toneGate));
    CHECK(sizeof(FoxReceiverState) - (offsetof(FoxReceiverState, filterShapeActive) + sizeof(std::uint32_t)) < 8u);
    CHECK(FOXAPI_RDS_PS_CHARS == 9 && FOXAPI_RDS_TEXT_CHARS == 65);
    // The six RDS bits are one word's low bits, each its own.
    const std::uint32_t bits[] = {FOXAPI_RDS_SYNCED, FOXAPI_RDS_PI_VALID, FOXAPI_RDS_PS_VALID,
                                  FOXAPI_RDS_TP,     FOXAPI_RDS_TA,       FOXAPI_RDS_RT_VALID};
    std::uint32_t all = 0;
    for (const std::uint32_t b : bits) {
        CHECK((all & b) == 0u && (b & (b - 1u)) == 0u);
        all |= b;
    }
    CHECK(all == 0x3Fu);
    std::printf("      FoxReceiverState %zu bytes (0.3 before this group: %zu), minimum accepted %zu\n",
                sizeof(FoxReceiverState), offsetof(FoxReceiverState, rdsSeq),
                static_cast<std::size_t>(FOXAPI_MIN_RECEIVER_STATE));
}

// --- 3c. the scanner group (API 0.3 8.6) and the layout it appended -------------------------

void scanGroupAndLayout() {
    std::printf("[3c] the scanner group: scanSeq follows its seven settings exactly, and the layout is appended\n");
    ReceiverSnapshot snap;
    PublishedState s{};
    snap.publish(s, nullptr);
    CHECK(seqs(snap).scan == 1u);
    // The same settings again move nothing, however many times they are published.
    for (int i = 0; i < 4; ++i) { snap.publish(s, nullptr); }
    CHECK(seqs(snap).scan == 1u);
    // All seven change in one publish: ONE move, not seven.
    s.rx.scanStartHz = 144.0e6;
    s.rx.scanStopHz = 146.0e6;
    s.rx.scanStepHz = 12.5e3;
    s.rx.scanDwellMs = 40;
    s.rx.scanHoldMs = 1500;
    s.rx.scanResumeMs = 300;
    s.rx.scanListenMs = 20000;
    snap.publish(s, nullptr);
    CHECK(seqs(snap).scan == 2u);
    // The scanner stepping across its range, and through its states: any number of publishes,
    // seq moves each time a value is new and scanSeq never.
    const Seqs before = seqs(snap);
    for (int i = 1; i <= 6; ++i) {
        s.rx.scanCurrentHz = 144.0e6 + 12.5e3 * i;
        s.rx.scannerState = static_cast<std::uint32_t>(i % 4);
        snap.publish(s, nullptr);
    }
    const Seqs after = seqs(snap);
    CHECK(after.scan == before.scan);
    CHECK(after.seq == before.seq + 6u);
    CHECK(after.tune == before.tune && after.mode == before.mode && after.device == before.device &&
          after.audio == before.audio && after.display == before.display && after.tx == before.tx &&
          after.rds == before.rds && after.list == before.list);

    // THE LAYOUT: appended after RadioText, the 8-byte members first (at most the
    // struct's padding ahead of the first), the doubles together, then the five words;
    // FOXAPI_MIN_RECEIVER_STATE ends at the last of them.
    const std::size_t afterText = offsetof(FoxReceiverState, rdsRadioText) + FOXAPI_RDS_TEXT_CHARS;
    CHECK(offsetof(FoxReceiverState, scanSeq) >= afterText && offsetof(FoxReceiverState, scanSeq) < afterText + 8u);
    CHECK(offsetof(FoxReceiverState, scanSeq) % 8u == 0u);
    CHECK(offsetof(FoxReceiverState, scanCurrentHz) == offsetof(FoxReceiverState, scanSeq) + sizeof(std::uint64_t));
    CHECK(offsetof(FoxReceiverState, scanStartHz) == offsetof(FoxReceiverState, scanCurrentHz) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, scanStopHz) == offsetof(FoxReceiverState, scanStartHz) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, scanStepHz) == offsetof(FoxReceiverState, scanStopHz) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, scannerState) == offsetof(FoxReceiverState, scanStepHz) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, scanDwellMs) == offsetof(FoxReceiverState, scannerState) + 4u);
    CHECK(offsetof(FoxReceiverState, scanHoldMs) == offsetof(FoxReceiverState, scanDwellMs) + 4u);
    CHECK(offsetof(FoxReceiverState, scanResumeMs) == offsetof(FoxReceiverState, scanHoldMs) + 4u);
    CHECK(offsetof(FoxReceiverState, scanListenMs) == offsetof(FoxReceiverState, scanResumeMs) + 4u);
    // 0.3 8.10 appended one word after the scanner's last (sourceFlags), and 8.11 the two coordinates
    // after that (positionGroup checks them): the minimum ends at the last of those.
    CHECK(offsetof(FoxReceiverState, sourceFlags) == offsetof(FoxReceiverState, scanListenMs) + 4u);
    CHECK(FOXAPI_MIN_RECEIVER_STATE == offsetof(FoxReceiverState, rxLonDeg) + sizeof(double));
    CHECK(FOXAPI_MIN_RECEIVER_STATE <= sizeof(FoxReceiverState));
    // The AGC and noise blanker members (lane C) are appended after rxLonDeg, in this order, which the old minimum does not include;
    // after them only the struct's own tail padding.
    CHECK(offsetof(FoxReceiverState, agcMode) == FOXAPI_MIN_RECEIVER_STATE);
    CHECK(offsetof(FoxReceiverState, agcGainDb) == offsetof(FoxReceiverState, agcFixedGainDb) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, nbBlankedPct) == offsetof(FoxReceiverState, nbThresholdDb) + sizeof(double));
    CHECK(offsetof(FoxReceiverState, nbEnabled) > offsetof(FoxReceiverState, agcGainDb));
    CHECK(offsetof(FoxReceiverState, nbStandingDown) > offsetof(FoxReceiverState, nbBlankedPct));
    // The tone squelch members (engine wiring lane 1) follow nbStandingDown, in this order; after them only the struct's own tail padding.
    CHECK(offsetof(FoxReceiverState, toneKind) > offsetof(FoxReceiverState, nbStandingDown));
    CHECK(offsetof(FoxReceiverState, toneKind) < offsetof(FoxReceiverState, toneHz));
    CHECK(offsetof(FoxReceiverState, toneHz) < offsetof(FoxReceiverState, toneCode));
    CHECK(offsetof(FoxReceiverState, toneDetectedHz) > offsetof(FoxReceiverState, toneRemove));
    CHECK(offsetof(FoxReceiverState, audioGate) > offsetof(FoxReceiverState, toneGate));
    CHECK(sizeof(FoxReceiverState) - (offsetof(FoxReceiverState, filterShapeActive) + sizeof(std::uint32_t)) < 8u);
    // The state words are 0..3, each its own.
    CHECK(FOXAPI_SCANNER_IDLE == 0u && FOXAPI_SCANNER_SCANNING == 1u && FOXAPI_SCANNER_PAUSED == 2u &&
          FOXAPI_SCANNER_HOLDING == 3u);
    CHECK(FOXAPI_SCANNER_IDLE == cascade::core::kScannerIdle && FOXAPI_SCANNER_SCANNING == cascade::core::kScannerScanning &&
          FOXAPI_SCANNER_PAUSED == cascade::core::kScannerPaused && FOXAPI_SCANNER_HOLDING == cascade::core::kScannerHolding);
    std::printf("      FoxReceiverState %zu bytes (before the scanner's members: %zu), minimum accepted %zu\n",
                sizeof(FoxReceiverState), afterText, static_cast<std::size_t>(FOXAPI_MIN_RECEIVER_STATE));
}

// --- 3d. the Source section's flag word (API 0.3 8.10) -------------------------------------

void sourceFlagsGroup() {
    std::printf("[3d] sourceFlags: each of the ten bits moves deviceSeq and seq, and nothing else, and no repeat moves anything\n");
    const std::uint32_t bits[] = {FOXAPI_SRC_SCAN_PENDING,  FOXAPI_SRC_SCANNED,      FOXAPI_SRC_SCAN_PARTIAL,
                                  FOXAPI_SRC_SCAN_GATED,    FOXAPI_SRC_NETWORK_USRPS, FOXAPI_SRC_UHD_LEFT_OUT,
                                  FOXAPI_SRC_SDRPLAY_ROWS,  FOXAPI_SRC_CARD_LISTED,  FOXAPI_SRC_CARD_SCANNING,
                                  FOXAPI_SRC_CARD_OPENING};
    std::uint32_t all = 0;
    for (const std::uint32_t b : bits) {
        CHECK(b != 0u && (b & (b - 1u)) == 0u);  // one bit each
        CHECK((all & b) == 0u);                  // none twice
        all |= b;
    }
    CHECK(all == 0x3FFu);
    ReceiverSnapshot snap;
    PublishedState s{};
    snap.publish(s, nullptr);
    for (const std::uint32_t b : bits) {
        const Seqs before = seqs(snap);
        s.rx.sourceFlags |= b;
        snap.publish(s, nullptr);
        const Seqs on = seqs(snap);
        CHECK(on.device == before.device + 1u);
        CHECK(on.seq == before.seq + 1u);
        // Not the plugin ABI's device group, and no other engine group.
        CHECK(on.aDevice == before.aDevice && on.aSeq == before.aSeq);
        CHECK(on.tune == before.tune && on.mode == before.mode && on.audio == before.audio &&
              on.display == before.display && on.tx == before.tx && on.rds == before.rds && on.scan == before.scan &&
              on.list == before.list);
        // The same word again is no change; the bit clearing is one.
        snap.publish(s, nullptr);
        CHECK(seqs(snap).device == on.device && seqs(snap).seq == on.seq);
        s.rx.sourceFlags &= ~b;
        snap.publish(s, nullptr);
        CHECK(seqs(snap).device == on.device + 1u && seqs(snap).seq == on.seq + 1u);
    }
}

// --- 3e. the radar scope's position (API 0.3 8.11) ----------------------------------------

void positionGroup() {
    std::printf("[3e] the receiver's position: the flag and the two coordinates move seq and nothing else\n");
    // The layout: two eight-byte members appended right after sourceFlags (its four bytes of tail
    // padding go before them, so rxLatDeg is 8-aligned), the minimum ends at the second.
    CHECK(offsetof(FoxReceiverState, rxLatDeg) % 8u == 0u);
    CHECK(offsetof(FoxReceiverState, rxLatDeg) >= offsetof(FoxReceiverState, sourceFlags) + 4u);
    CHECK(offsetof(FoxReceiverState, rxLatDeg) < offsetof(FoxReceiverState, sourceFlags) + 8u);
    CHECK(offsetof(FoxReceiverState, rxLonDeg) == offsetof(FoxReceiverState, rxLatDeg) + sizeof(double));
    CHECK(FOXAPI_MIN_RECEIVER_STATE == offsetof(FoxReceiverState, rxLonDeg) + sizeof(double));
    CHECK(sizeof(FoxReceiverState) >= FOXAPI_MIN_RECEIVER_STATE);
    CHECK(offsetof(FoxReceiverState, agcMode) == FOXAPI_MIN_RECEIVER_STATE);  // lane C appended the AGC and blanker members after it
    // The flag is the next free bit of the word: one bit, and no other condition's.
    CHECK(FOXAPI_RX_POSITION_SET == 0x40000000u);
    CHECK((FOXAPI_RX_POSITION_SET & (FOXAPI_RX_POSITION_SET - 1u)) == 0u);
    CHECK((FOXAPI_RX_POSITION_SET & FOXAPI_RX_PILOT_LOCKED) == 0u);
    // Each of the three moves seq and no group; the same value again moves nothing.
    ReceiverSnapshot snap;
    PublishedState s{};
    snap.publish(s, nullptr);
    const auto one = [&](const char* what, auto change, auto undo) {
        const Seqs before = seqs(snap);
        change(s);
        snap.publish(s, nullptr);
        const Seqs on = seqs(snap);
        const std::string m = moved(before, on);
        if (m != "seq") { std::printf("      %s: moved [%s], wanted [seq]\n", what, m.c_str()); }
        CHECK(m == "seq");
        CHECK(on.seq == before.seq + 1u);
        snap.publish(s, nullptr);
        CHECK(moved(on, seqs(snap)).empty());
        undo(s);
        snap.publish(s, nullptr);
        CHECK(moved(on, seqs(snap)) == "seq");
    };
    one("flag", [](PublishedState& p) { p.rx.flags |= FOXAPI_RX_POSITION_SET; },
        [](PublishedState& p) { p.rx.flags &= ~FOXAPI_RX_POSITION_SET; });
    one("latitude", [](PublishedState& p) { p.rx.rxLatDeg = 51.5; }, [](PublishedState& p) { p.rx.rxLatDeg = 0.0; });
    one("longitude", [](PublishedState& p) { p.rx.rxLonDeg = -0.12; }, [](PublishedState& p) { p.rx.rxLonDeg = 0.0; });
}

// --- 4. the compose mapping --------------------------------------------------------

PublishedState everyFieldDistinct() {
    PublishedState s{};
    FoxReceiverState& r = s.rx;
    cascade::core::AppStateExt& e = s.app;
    e.published = true;
    r.flags = FOXAPI_RX_RUNNING | FOXAPI_RX_FAULTED | FOXAPI_RX_STEREO_ACTIVE | FOXAPI_RX_TX_KEYED |
              FOXAPI_RX_TX_REMOTE_ARMED | FOXAPI_RX_NR | FOXAPI_RX_NOTCH | FOXAPI_RX_AUTO_NOTCH |
              FOXAPI_RX_STEREO_ENABLED | FOXAPI_RX_AGC_SUPPORTED | FOXAPI_RX_DEVICE_AGC |
              FOXAPI_RX_RECORDING_IQ | FOXAPI_RX_RECORDING_AUDIO | FOXAPI_RX_SCANNER_ACTIVE | FOXAPI_RX_MUTED;
    r.centreHz = 101.1e6;
    r.sampleRateHz = 2.4e6;
    r.vfoOffsetHz = -12.5e3;
    r.bandwidthHz = 11.0e3;
    r.demodMode = FOXAPI_DEMOD_USB;
    r.signalDb = -37.25;
    r.txHoldRemainingMs = 1234;
    r.squelchDb = -61.5;
    r.volume = 0.375;
    r.dbMin = -117.0;
    r.dbMax = -7.5;
    r.deemphasis = 2;
    r.nrStrength = 0.625;
    r.notchHz = 1111.0;
    r.notchQ = 22.0;
    r.audioUnderruns = 77;
    e.autoNotchEngaged = true;
    e.autoNotchFreqHz = 987.0;
    e.pilotLocked = true;
    e.rdsSynced = true;
    e.rdsPiValid = true;
    e.rdsPi = 0xC201;
    e.rdsPsValid = true;
    e.rdsPty = 10;
    e.rdsTp = true;
    e.rdsTa = true;
    e.rdsGroups = 4321;
    e.rdsErrors = 12;
    e.sourceBusy = true;
    e.audioPrimingCallbacks = 88;
    e.audioRingMs = 45.5;
    e.audioRingCapacityMs = 250.0;
    e.audioLeadMs = 240;
    e.audioPluginGaps = 3;
    e.audioPluginGapFrames = 960;
    e.iqBytes = 123456789;
    e.audioBytes = 98765;
    e.scannerState = cascade::core::kScannerHolding;
    e.scanStartHz = 144.0e6;
    e.scanStopHz = 146.0e6;
    e.scanStepHz = 12.5e3;
    e.rxPositionSet = true;
    e.rxLatDeg = 53.8;
    e.rxLonDeg = -1.55;
    e.catalogueBusy = true;
    e.basemapActive = true;
    e.basemapMinZoom = 2;
    e.basemapMaxZoom = 17;
    e.basemapTileSize = 512;
    return s;
}

RadioStatus everyListDistinct() {
    RadioStatus l;
    // Scalars set to values compose must OVERWRITE: a scalar compose forgets
    // keeps one of these and fails its row below.
    l.running = false;
    l.centerHz = -1.0;
    l.mode = "WRONG";
    l.signalDb = 99.0f;
    l.scannerState = "WRONG";
    l.basemap.maxZoom = 1;
    l.transmitAvailable = false;
    l.rdsPi = 1;
    // The text and the lists.
    l.faultMessage = "fault";
    l.sourceName = "Source";
    l.tunerDisplayStyle = "plain";
    l.rdsPs = "BBC R2";
    l.rdsRadioText = "radio text";
    l.sourceKind = "rtlsdr";
    l.soapyArgs = "serial=1";
    l.antenna = "RX";
    l.antennas = {"RX", "TX/RX"};
    l.devices = {{"Dev", "serial=1", "rtlsdr"}};
    l.gains = {{"LNA", 20.0, "dB"}};
    l.sourceError = "source error";
    l.audioMutedBy = "Decoder";
    l.audioMutedOwnSound = {"Programme decoder"};   // (lane MU2)
    l.audioMutedDataOnly = {"Data decoder", "Other data decoder"};
    l.audioSource = "DAB";
    l.recordDir = "/rec";
    l.recordError = "record error";
    l.recordNotice = "record notice";
    l.bookmarks = {{"Mark", 145.5e6, "NFM", 12.5e3}};
    l.decoded = {{"P", "line"}};
    l.tracks.resize(1);
    l.tracks[0].id = "ABC";
    l.plugins.resize(1);
    l.plugins[0].name = "Plug";
    l.catalogue.resize(1);
    l.catalogue[0].id = "cat";
    l.catalogueStatus = "catalogue status";
    l.catalogueError = "catalogue error";
    l.installReport = "install report";
    l.installError = "install error";
    l.basemap.attribution = "(c) OSM";
    l.images = {{"Img", 10, 20, true, 5}};
    return l;
}

// Every top-level member of RadioStatus, as net/web_server.hpp declares it,
// with the row below that checks it. A member missing here fails the scan.
const char* const kRows[] = {
    "running", "faulted", "faultMessage", "centerHz", "sampleRateHz", "vfoOffsetHz", "bandwidthHz",
    "mode", "sourceName", "signalDb", "stereoActive", "transmitting", "transmitAvailable",
    "transmitRemoteHoldMs", "squelchDb", "volume", "muted", "dbMin", "dbMax", "tunerDisplayStyle",
    "deemphasisIndex", "nrEnabled", "nrStrength", "notchEnabled", "notchFreqHz", "notchQ", "autoNotch",
    "autoNotchEngaged", "autoNotchFreqHz", "stereoEnabled", "pilotLocked", "rdsSynced", "rdsPiValid",
    "rdsPi", "rdsPsValid", "rdsPs", "rdsRadioText", "rdsPty", "rdsTp", "rdsTa", "rdsGroups",
    "rdsErrors", "sourceKind", "soapyArgs", "antenna", "antennas", "devices", "gains", "agcSupported",
    "agc", "sourceBusy", "sourceError", "iqRecording", "audioMutedBy", "audioMutedOwnSound", "audioMutedDataOnly", "audioUnderruns",
    "audioPrimingCallbacks", "audioRingMs", "audioRingCapacityMs", "audioLeadMs", "audioSource", "audioPluginGaps",
    "audioPluginGapFrames", "audioRecording", "iqBytes", "audioBytes", "recordDir", "recordError",
    "recordNotice", "bookmarks", "scannerActive", "scannerState", "scanStartHz", "scanStopHz",
    "scanStepHz", "decoded", "tracks", "rxPositionSet", "rxLatDeg", "rxLonDeg", "plugins",
    "catalogue", "catalogueStatus", "catalogueError", "catalogueBusy", "installReport",
    "installError", "basemap", "images",
};

std::set<std::string> radioStatusMembers() {
    const std::filesystem::path p = std::filesystem::path(CASCADE_SOURCE_DIR) / "src" / "net" / "web_server.hpp";
    std::ifstream f(p);
    std::set<std::string> names;
    std::string line;
    bool in = false;
    int depth = 0;
    const std::regex member(R"(^\s*[A-Za-z_][\w:<>, ]*[\s&*]+([A-Za-z_]\w*)\s*(=[^;]*)?;)");
    while (std::getline(f, line)) {
        if (!in) {
            if (line.rfind("struct RadioStatus {", 0) == 0) {
                in = true;
                depth = 1;
            }
            continue;
        }
        const std::string code = line.substr(0, line.find("//"));
        if (depth == 1) {
            std::smatch m;
            if (std::regex_search(code, m, member)) { names.insert(m[1].str()); }
        }
        for (const char c : code) {
            if (c == '{') { ++depth; }
            if (c == '}') { --depth; }
        }
        if (depth == 0) { break; }
    }
    return names;
}

void composeMapsEveryField() {
    std::printf("[4] compose: every RadioStatus member, from distinct fields\n");
    const PublishedState s = everyFieldDistinct();
    const RadioStatus l = everyListDistinct();
    const RadioStatus o = cascade::net::composeRadioStatus(s, &l);
    int rows = 0;
#define ROW(cond)          \
    do {                   \
        ++rows;            \
        CHECK(cond);       \
    } while (0)
    ROW(o.running);
    ROW(o.faulted);
    ROW(o.faultMessage == "fault");
    ROW(o.centerHz == 101.1e6);
    ROW(o.sampleRateHz == 2.4e6);
    ROW(o.vfoOffsetHz == -12.5e3);
    ROW(o.bandwidthHz == 11.0e3);
    ROW(o.mode == "USB");
    ROW(o.sourceName == "Source");
    ROW(o.signalDb == -37.25f);
    ROW(o.stereoActive);
    ROW(o.transmitting);
    ROW(o.transmitAvailable);
    ROW(o.transmitRemoteHoldMs == 1234);
    ROW(o.squelchDb == -61.5f);
    ROW(o.volume == 0.375f);
    ROW(o.muted);  // FOXAPI_RX_MUTED: the user's mute (feat/web-bookmarks)
    ROW(o.dbMin == -117.0f);
    ROW(o.dbMax == -7.5f);
    ROW(o.tunerDisplayStyle == "plain");
    ROW(o.deemphasisIndex == 2);
    ROW(o.nrEnabled);
    ROW(o.nrStrength == 0.625f);
    ROW(o.notchEnabled);
    ROW(o.notchFreqHz == 1111.0);
    ROW(o.notchQ == 22.0);
    ROW(o.autoNotch);
    ROW(o.autoNotchEngaged);
    ROW(o.autoNotchFreqHz == 987.0);
    ROW(o.stereoEnabled);
    ROW(o.pilotLocked);
    ROW(o.rdsSynced);
    ROW(o.rdsPiValid);
    ROW(o.rdsPi == 0xC201u);
    ROW(o.rdsPsValid);
    ROW(o.rdsPs == "BBC R2");
    ROW(o.rdsRadioText == "radio text");
    ROW(o.rdsPty == 10u);
    ROW(o.rdsTp);
    ROW(o.rdsTa);
    ROW(o.rdsGroups == 4321u);
    ROW(o.rdsErrors == 12u);
    ROW(o.sourceKind == "rtlsdr");
    ROW(o.soapyArgs == "serial=1");
    ROW(o.antenna == "RX");
    ROW(o.antennas.size() == 2u && o.antennas[1] == "TX/RX");
    ROW(o.devices.size() == 1u && o.devices[0].kind == "rtlsdr");
    ROW(o.gains.size() == 1u && o.gains[0].db == 20.0);
    ROW(o.agcSupported);
    ROW(o.agc);
    ROW(o.sourceBusy);
    ROW(o.sourceError == "source error");
    ROW(o.iqRecording);
    ROW(o.audioMutedBy == "Decoder");
    ROW(o.audioMutedOwnSound.size() == 1u && o.audioMutedOwnSound[0] == "Programme decoder");   // (lists' own, like audioMutedBy: compose carries the whole list)
    ROW(o.audioMutedDataOnly.size() == 2u && o.audioMutedDataOnly[1] == "Other data decoder");
    ROW(o.audioUnderruns == 77u);
    ROW(o.audioPrimingCallbacks == 88u);
    ROW(o.audioRingMs == 45.5);
    ROW(o.audioRingCapacityMs == 250.0);
    ROW(o.audioLeadMs == 240);
    ROW(o.audioSource == "DAB");
    ROW(o.audioPluginGaps == 3u);
    ROW(o.audioPluginGapFrames == 960u);
    ROW(o.audioRecording);
    ROW(o.iqBytes == 123456789u);
    ROW(o.audioBytes == 98765u);
    ROW(o.recordDir == "/rec");
    ROW(o.recordError == "record error");
    ROW(o.recordNotice == "record notice");
    ROW(o.bookmarks.size() == 1u && o.bookmarks[0].name == "Mark");
    ROW(o.scannerActive);
    ROW(o.scannerState == "holding");
    ROW(o.scanStartHz == 144.0e6);
    ROW(o.scanStopHz == 146.0e6);
    ROW(o.scanStepHz == 12.5e3);
    ROW(o.decoded.size() == 1u && o.decoded[0].text == "line");
    ROW(o.tracks.size() == 1u && o.tracks[0].id == "ABC");
    ROW(o.rxPositionSet);
    ROW(o.rxLatDeg == 53.8);
    ROW(o.rxLonDeg == -1.55);
    ROW(o.plugins.size() == 1u && o.plugins[0].name == "Plug");
    ROW(o.catalogue.size() == 1u && o.catalogue[0].id == "cat");
    ROW(o.catalogueStatus == "catalogue status");
    ROW(o.catalogueError == "catalogue error");
    ROW(o.catalogueBusy);
    ROW(o.installReport == "install report");
    ROW(o.installError == "install error");
    ROW(o.basemap.active && o.basemap.attribution == "(c) OSM" && o.basemap.minZoom == 2u &&
        o.basemap.maxZoom == 17u && o.basemap.tileSize == 512u);
    ROW(o.images.size() == 1u && o.images[0].revision == 5u);
#undef ROW

    // The same state with every flag OFF: each boolean follows its own bit.
    PublishedState off = s;
    off.rx.flags = 0;
    const RadioStatus z = cascade::net::composeRadioStatus(off, &l);
    CHECK(!z.running && !z.faulted && !z.stereoActive && !z.transmitting && !z.transmitAvailable &&
          !z.nrEnabled && !z.notchEnabled && !z.autoNotch && !z.stereoEnabled && !z.agcSupported &&
          !z.agc && !z.iqRecording && !z.audioRecording && !z.scannerActive && !z.muted);

    // The table above is every member: the header decides, not this file.
    const std::set<std::string> declared = radioStatusMembers();
    std::set<std::string> tabled(std::begin(kRows), std::end(kRows));
    std::printf("      %d rows; RadioStatus declares %zu members; the table names %zu\n", rows,
                declared.size(), tabled.size());
    CHECK(!declared.empty());
    for (const std::string& n : declared) {
        if (tabled.count(n) == 0u) {
            std::printf("      FAIL: RadioStatus::%s has no row here (and maybe no mapping in compose)\n",
                        n.c_str());
            CHECK(false);
        }
    }
    for (const std::string& n : tabled) {
        if (declared.count(n) == 0u) {
            std::printf("      FAIL: the table names %s, which RadioStatus does not declare\n", n.c_str());
            CHECK(false);
        }
    }
    CHECK(static_cast<std::size_t>(rows) == tabled.size());

    // Before the first publish: exactly what a reader got then.
    const RadioStatus never = cascade::net::composeRadioStatus(cascade::core::initialPublishedState(), &l);
    const RadioStatus def;
    CHECK(never.sourceName.empty() && never.mode == def.mode && never.dbMin == def.dbMin &&
          never.tunerDisplayStyle == def.tunerDisplayStyle && never.sourceKind == def.sourceKind &&
          never.basemap.maxZoom == def.basemap.maxZoom && never.stereoEnabled == def.stereoEnabled);
    // CAT's form: no lists, the figures all there.
    const RadioStatus cat = cascade::net::composeRadioStatus(s, nullptr);
    CHECK(cat.centerHz == 101.1e6 && cat.mode == "USB" && cat.running && cat.sourceName.empty() &&
          cat.devices.empty());

    // The mode and scanner words.
    const char* const want[] = {"", "NFM", "WFM", "AM", "DSB", "USB", "CW", "LSB", "RAW", ""};
    for (std::uint32_t m = 0; m <= 9; ++m) { CHECK(std::string(cascade::net::demodName(m)) == want[m]); }
    CHECK(std::string(cascade::net::scannerStateName(cascade::core::kScannerIdle)) == "idle");
    CHECK(std::string(cascade::net::scannerStateName(cascade::core::kScannerScanning)) == "scanning");
    CHECK(std::string(cascade::net::scannerStateName(cascade::core::kScannerPaused)) == "paused");
    CHECK(std::string(cascade::net::scannerStateName(99)).empty());
}

// --- 7. walking one: every flag, every boolean, exactly its own -------------------------
//
// [4] sets every flag on, then every flag off - which a mapping that reads
// the WRONG flag passes, as long as both flags are in the set (the review's
// `transmitAvailable = flag(TX_KEYED)`). Here each source, flag or boolean is
// set ALONE, and exactly one thing may answer.

// Every RadioStatus boolean compose writes, by name, and how to read it.
struct BoolOut {
    const char* name;
    bool (*get)(const RadioStatus&);
};
const BoolOut kBools[] = {
    {"running", [](const RadioStatus& o) { return o.running; }},
    {"faulted", [](const RadioStatus& o) { return o.faulted; }},
    {"stereoActive", [](const RadioStatus& o) { return o.stereoActive; }},
    {"transmitting", [](const RadioStatus& o) { return o.transmitting; }},
    {"muted", [](const RadioStatus& o) { return o.muted; }},
    {"transmitAvailable", [](const RadioStatus& o) { return o.transmitAvailable; }},
    {"nrEnabled", [](const RadioStatus& o) { return o.nrEnabled; }},
    {"notchEnabled", [](const RadioStatus& o) { return o.notchEnabled; }},
    {"autoNotch", [](const RadioStatus& o) { return o.autoNotch; }},
    {"autoNotchEngaged", [](const RadioStatus& o) { return o.autoNotchEngaged; }},
    {"stereoEnabled", [](const RadioStatus& o) { return o.stereoEnabled; }},
    {"pilotLocked", [](const RadioStatus& o) { return o.pilotLocked; }},
    {"rdsSynced", [](const RadioStatus& o) { return o.rdsSynced; }},
    {"rdsPiValid", [](const RadioStatus& o) { return o.rdsPiValid; }},
    {"rdsPsValid", [](const RadioStatus& o) { return o.rdsPsValid; }},
    {"rdsTp", [](const RadioStatus& o) { return o.rdsTp; }},
    {"rdsTa", [](const RadioStatus& o) { return o.rdsTa; }},
    {"agcSupported", [](const RadioStatus& o) { return o.agcSupported; }},
    {"agc", [](const RadioStatus& o) { return o.agc; }},
    {"sourceBusy", [](const RadioStatus& o) { return o.sourceBusy; }},
    {"iqRecording", [](const RadioStatus& o) { return o.iqRecording; }},
    {"audioRecording", [](const RadioStatus& o) { return o.audioRecording; }},
    {"scannerActive", [](const RadioStatus& o) { return o.scannerActive; }},
    {"rxPositionSet", [](const RadioStatus& o) { return o.rxPositionSet; }},
    {"catalogueBusy", [](const RadioStatus& o) { return o.catalogueBusy; }},
    {"basemap.active", [](const RadioStatus& o) { return o.basemap.active; }},
};

// Which booleans a composed status has on, as "a b c".
std::string bools(const RadioStatus& o) {
    std::string s;
    for (const BoolOut& b : kBools) {
        if (b.get(o)) { s += s.empty() ? b.name : std::string(" ") + b.name; }
    }
    return s;
}

// A state that is published and otherwise all zero/false - and whose
// defaults compose would otherwise answer true (stereoEnabled's RadioStatus
// default is true) are overwritten by compose, not kept.
PublishedState bare() {
    PublishedState s{};
    s.app.published = true;
    return s;
}

// The depth-1 `bool` members of RadioStatus, from the header.
std::set<std::string> radioStatusBools() {
    const std::filesystem::path p = std::filesystem::path(CASCADE_SOURCE_DIR) / "src" / "net" / "web_server.hpp";
    std::ifstream f(p);
    std::set<std::string> names;
    std::string line;
    bool in = false;
    int depth = 0;
    const std::regex member(R"(^\s*bool\s+([A-Za-z_]\w*)\s*(=[^;]*)?;)");
    while (std::getline(f, line)) {
        if (!in) {
            if (line.rfind("struct RadioStatus {", 0) == 0) {
                in = true;
                depth = 1;
            }
            continue;
        }
        const std::string code = line.substr(0, line.find("//"));
        std::smatch m;
        if (depth == 1 && std::regex_search(code, m, member)) { names.insert(m[1].str()); }
        // The one nested boolean that is not a list item's.
        if (depth == 2 && code.find("bool active") != std::string::npos) { names.insert("basemap.active"); }
        for (const char c : code) {
            if (c == '{') { ++depth; }
            if (c == '}') { --depth; }
        }
        if (depth == 0) { break; }
    }
    return names;
}

void walkingOneCompose() {
    std::printf("[7a] compose: each flag alone -> exactly its own boolean\n");
    struct FlagWant {
        std::uint32_t bit;
        const char* name;
        const char* want;  // the booleans that must be on, and no others
    };
    const FlagWant flags[] = {
        {FOXAPI_RX_RUNNING, "RUNNING", "running"},
        {FOXAPI_RX_DEVICE_OPEN, "DEVICE_OPEN", ""},
        {FOXAPI_RX_FAULTED, "FAULTED", "faulted"},
        {FOXAPI_RX_MUTED, "MUTED", "muted"},
        {FOXAPI_RX_SQUELCH_OPEN, "SQUELCH_OPEN", ""},
        {FOXAPI_RX_STEREO_ENABLED, "STEREO_ENABLED", "stereoEnabled"},
        {FOXAPI_RX_STEREO_ACTIVE, "STEREO_ACTIVE", "stereoActive"},
        {FOXAPI_RX_NR, "NR", "nrEnabled"},
        {FOXAPI_RX_NOTCH, "NOTCH", "notchEnabled"},
        {FOXAPI_RX_AUTO_NOTCH, "AUTO_NOTCH", "autoNotch"},
        {FOXAPI_RX_DEVICE_AGC, "DEVICE_AGC", "agc"},
        {FOXAPI_RX_AGC_SUPPORTED, "AGC_SUPPORTED", "agcSupported"},
        {FOXAPI_RX_RECORDING_IQ, "RECORDING_IQ", "iqRecording"},
        {FOXAPI_RX_RECORDING_AUDIO, "RECORDING_AUDIO", "audioRecording"},
        {FOXAPI_RX_SCANNER_ACTIVE, "SCANNER_ACTIVE", "scannerActive"},
        {FOXAPI_RX_DECODER_ACTIVE, "DECODER_ACTIVE", ""},
        {FOXAPI_RX_TX_AVAILABLE, "TX_AVAILABLE", ""},
        {FOXAPI_RX_TX_KEYED, "TX_KEYED", "transmitting"},
        {FOXAPI_RX_TX_LATCHED, "TX_LATCHED", ""},
        {FOXAPI_RX_TX_KEY_MINE, "TX_KEY_MINE", ""},
        {FOXAPI_RX_SINK_OPEN, "SINK_OPEN", ""},
        {FOXAPI_RX_WEB_LISTENING, "WEB_LISTENING", ""},
        {FOXAPI_RX_TX_REMOTE_ARMED, "TX_REMOTE_ARMED", "transmitAvailable"},
        {FOXAPI_RX_TX_LATCH_RELEASE_FIRST, "TX_LATCH_RELEASE_FIRST", ""},
        // API 0.3: the web page's own booleans for these come from the extension
        // (autoNotchEngaged, pilotLocked), not from the flag word.
        {FOXAPI_RX_AUTO_NOTCH_ENGAGED, "AUTO_NOTCH_ENGAGED", ""},
        {FOXAPI_RX_PILOT_LOCKED, "PILOT_LOCKED", ""},
        // 0.3 8.11: the web page's rxPositionSet comes from the extension too.
        {FOXAPI_RX_POSITION_SET, "POSITION_SET", ""},
    };
    std::uint32_t named = 0;
    for (const FlagWant& fw : flags) { named |= fw.bit; }
    // Every bit, including the ones API 0.2 has not assigned: an unnamed bit
    // must turn nothing on.
    CHECK(bools(cascade::net::composeRadioStatus(bare(), nullptr)).empty());
    for (int b = 0; b < 32; ++b) {
        const std::uint32_t bit = 1u << b;
        const char* name = "(unassigned)";
        const char* want = "";
        for (const FlagWant& fw : flags) {
            if (fw.bit == bit) {
                name = fw.name;
                want = fw.want;
            }
        }
        PublishedState s = bare();
        s.rx.flags = bit;
        const std::string got = bools(cascade::net::composeRadioStatus(s, nullptr));
        const bool okay = got == want;
        if (!okay || (named & bit) != 0u) {
            std::printf("      %-22s -> [%s]%s\n", name, got.c_str(), okay ? "" : "   EXPECTED DIFFERENT");
        }
        if (!okay) { std::printf("        wanted [%s]\n", want); }
        CHECK(okay);
    }

    std::printf("[7b] compose: each extension boolean alone -> exactly its own\n");
    struct ExtWant {
        const char* name;
        void (*set)(cascade::core::AppStateExt&);
        const char* want;
    };
    const ExtWant exts[] = {
        {"autoNotchEngaged", [](cascade::core::AppStateExt& e) { e.autoNotchEngaged = true; }, "autoNotchEngaged"},
        {"pilotLocked", [](cascade::core::AppStateExt& e) { e.pilotLocked = true; }, "pilotLocked"},
        {"rdsSynced", [](cascade::core::AppStateExt& e) { e.rdsSynced = true; }, "rdsSynced"},
        {"rdsPiValid", [](cascade::core::AppStateExt& e) { e.rdsPiValid = true; }, "rdsPiValid"},
        {"rdsPsValid", [](cascade::core::AppStateExt& e) { e.rdsPsValid = true; }, "rdsPsValid"},
        {"rdsTp", [](cascade::core::AppStateExt& e) { e.rdsTp = true; }, "rdsTp"},
        {"rdsTa", [](cascade::core::AppStateExt& e) { e.rdsTa = true; }, "rdsTa"},
        {"sourceBusy", [](cascade::core::AppStateExt& e) { e.sourceBusy = true; }, "sourceBusy"},
        {"rxPositionSet", [](cascade::core::AppStateExt& e) { e.rxPositionSet = true; }, "rxPositionSet"},
        {"catalogueBusy", [](cascade::core::AppStateExt& e) { e.catalogueBusy = true; }, "catalogueBusy"},
        {"basemapActive", [](cascade::core::AppStateExt& e) { e.basemapActive = true; }, "basemap.active"},
    };
    for (const ExtWant& ew : exts) {
        PublishedState s = bare();
        ew.set(s.app);
        const std::string got = bools(cascade::net::composeRadioStatus(s, nullptr));
        const bool okay = got == ew.want;
        std::printf("      %-22s -> [%s]%s\n", ew.name, got.c_str(), okay ? "" : "   EXPECTED DIFFERENT");
        CHECK(okay);
    }

    // The list of booleans is every boolean RadioStatus declares.
    const std::set<std::string> declared = radioStatusBools();
    std::set<std::string> listed;
    for (const BoolOut& b : kBools) { listed.insert(b.name); }
    std::printf("      RadioStatus declares %zu booleans; this test reads %zu\n", declared.size(), listed.size());
    CHECK(declared == listed);
    for (const std::string& n : declared) {
        if (listed.count(n) == 0u) { std::printf("      FAIL: RadioStatus::%s is not walked here\n", n.c_str()); }
    }
}

void walkingOneSources() {
    std::printf("[7c] receiverFlags: each source condition alone -> exactly its own flag\n");
    using S = cascade::core::RxFlagSources;
    struct SrcWant {
        const char* name;
        bool S::*member;
        std::uint32_t want;
    };
    const SrcWant srcs[] = {
        {"running", &S::running, FOXAPI_RX_RUNNING},
        {"deviceOpen", &S::deviceOpen, FOXAPI_RX_DEVICE_OPEN},
        {"faulted", &S::faulted, FOXAPI_RX_FAULTED},
        {"muted", &S::muted, FOXAPI_RX_MUTED},
        {"squelchOpen", &S::squelchOpen, FOXAPI_RX_SQUELCH_OPEN},
        {"stereoEnabled", &S::stereoEnabled, FOXAPI_RX_STEREO_ENABLED},
        {"stereoActive", &S::stereoActive, FOXAPI_RX_STEREO_ACTIVE},
        {"nr", &S::nr, FOXAPI_RX_NR},
        {"notch", &S::notch, FOXAPI_RX_NOTCH},
        {"autoNotch", &S::autoNotch, FOXAPI_RX_AUTO_NOTCH},
        {"deviceAgc", &S::deviceAgc, FOXAPI_RX_DEVICE_AGC},
        {"agcSupported", &S::agcSupported, FOXAPI_RX_AGC_SUPPORTED},
        {"recordingIq", &S::recordingIq, FOXAPI_RX_RECORDING_IQ},
        {"recordingAudio", &S::recordingAudio, FOXAPI_RX_RECORDING_AUDIO},
        {"scannerActive", &S::scannerActive, FOXAPI_RX_SCANNER_ACTIVE},
        {"decoderActive", &S::decoderActive, FOXAPI_RX_DECODER_ACTIVE},
        {"txAvailable", &S::txAvailable, FOXAPI_RX_TX_AVAILABLE},
        {"txKeyed", &S::txKeyed, FOXAPI_RX_TX_KEYED},
        {"txLatched", &S::txLatched, FOXAPI_RX_TX_LATCHED},
        {"txRemoteArmed", &S::txRemoteArmed, FOXAPI_RX_TX_REMOTE_ARMED},
        {"sinkOpen", &S::sinkOpen, FOXAPI_RX_SINK_OPEN},
        {"webListening", &S::webListening, FOXAPI_RX_WEB_LISTENING},
        // API 0.3
        {"biasTeePresent", &S::biasTeePresent, FOXAPI_RX_BIAS_TEE_PRESENT},
        {"biasTeeOn", &S::biasTeeOn, FOXAPI_RX_BIAS_TEE_ON},
        {"patchRunning", &S::patchRunning, FOXAPI_RX_PATCH_RUNNING},
        {"deviceOpening", &S::deviceOpening, FOXAPI_RX_DEVICE_OPENING},  // 8.3
        {"autoNotchEngaged", &S::autoNotchEngaged, FOXAPI_RX_AUTO_NOTCH_ENGAGED},  // 8.4
        {"pilotLocked", &S::pilotLocked, FOXAPI_RX_PILOT_LOCKED},                  // 8.4
        {"positionSet", &S::positionSet, FOXAPI_RX_POSITION_SET},                  // 8.11
    };
    // Every member of RxFlagSources is a bool and is walked here: the struct
    // holds nothing else, so its size counts them.
    CHECK(sizeof(S) == sizeof(srcs) / sizeof(srcs[0]) * sizeof(bool));
    CHECK(cascade::core::receiverFlags(S{}) == 0u);
    std::uint32_t seen = 0;
    for (const SrcWant& w : srcs) {
        S s{};
        s.*(w.member) = true;
        const std::uint32_t got = cascade::core::receiverFlags(s);
        const bool okay = got == w.want;
        if (!okay) { std::printf("      %-16s -> %08x, wanted %08x\n", w.name, got, w.want); }
        CHECK(okay);
        CHECK((seen & w.want) == 0u);  // no two sources share a flag
        seen |= w.want;
    }
    // Every flag but the two per-session ones has a source.
    CHECK(seen == (0x7FFFFFFFu & ~(FOXAPI_RX_TX_KEY_MINE | FOXAPI_RX_TX_LATCH_RELEASE_FIRST)));  // 0.3: seven more
    std::printf("      %zu sources, each to its own flag; flags covered %08x\n",
                sizeof(srcs) / sizeof(srcs[0]), seen);
}

void walkingOnePluginFlags() {
    std::printf("[7d] get_state: each flag alone -> exactly its level-1 flag\n");
    auto snap = std::make_shared<ReceiverSnapshot>();
    cascade::core::PluginApiCore api(snap);
    cascade::core::PluginApiClient& c = api.client("walker.dll", "Walker");
    api.setLiveSet({"walker.dll"});
    struct Want {
        std::uint32_t bit;
        std::uint32_t want;
    };
    const Want map[] = {
        {FOXAPI_RX_RUNNING, CASCADE_STATE_RUNNING},       {FOXAPI_RX_DEVICE_OPEN, CASCADE_STATE_DEVICE_OPEN},
        {FOXAPI_RX_MUTED, CASCADE_STATE_MUTED},           {FOXAPI_RX_DEVICE_AGC, CASCADE_STATE_DEVICE_AGC},
        {FOXAPI_RX_AGC_SUPPORTED, CASCADE_STATE_AGC_SUPPORTED},
        {FOXAPI_RX_STEREO_ACTIVE, CASCADE_STATE_STEREO},
    };
    for (int b = 0; b < 32; ++b) {
        const std::uint32_t bit = 1u << b;
        // The flags this host sets in EVERY state for every client, with no capability or grant behind them (master 0.99.75-0.99.81).
        // (0.99.118, lane E22: CASCADE_STATE_SELECTED_ROWS is the same kind of bit - "this host draws a CASCADE_ROW_FLAG_SELECTED row in the selected look" is a
        // capability of the program, not of a state, as docs/PLUGIN-API.md says; plugin_api.cpp sets it beside ROW_KEYS and IMAGE_INPUT.)
        std::uint32_t want = CASCADE_STATE_LISTS_UNPLACED_TRACKS | CASCADE_STATE_HOLDS_ESTIMATED_TRACKS | CASCADE_STATE_ROW_KEYS |
                             CASCADE_STATE_IMAGE_INPUT | CASCADE_STATE_SELECTED_ROWS;
        for (const Want& w : map) {
            if (w.bit == bit) { want |= w.want; }
        }
        PublishedState s{};
        s.rx.flags = bit;
        s.rx.signalDb = -200.0;  // below the squelch: SQUELCH_OPEN stays off
        snap->publish(s, nullptr);
        CascadeReceiverState st{};
        st.structSize = sizeof(st);
        CHECK(api.getState(c, &st) == CASCADE_API_OK);
        if (st.flags != want) { std::printf("      bit %08x -> %08x, wanted %08x\n", bit, st.flags, want); }
        CHECK(st.flags == want);
    }
    std::printf("      32 bits walked\n");
}

// --- 8. a busy try-locked name moves nothing; the ids travel with their rows --------

void stickyNamesAndIds() {
    std::printf("[8] a busy sink-name read keeps the last good name; bookmark ids ride in the block\n");
    std::string last;
    CHECK(cascade::core::keepLastGoodName(last, "") == "");
    CHECK(cascade::core::keepLastGoodName(last, "Speakers") == "Speakers");
    CHECK(cascade::core::keepLastGoodName(last, "") == "Speakers");  // the lock was busy
    CHECK(cascade::core::keepLastGoodName(last, "Headphones") == "Headphones");

    ReceiverSnapshot snap;
    PublishedState s{};
    std::string lastGood;
    std::snprintf(s.rx.sinkName, sizeof(s.rx.sinkName), "%s",
                  cascade::core::keepLastGoodName(lastGood, "Speakers").c_str());
    snap.publish(s, nullptr);
    const Seqs a = seqs(snap);
    // The next frame's try-lock is busy: "" comes back.
    std::snprintf(s.rx.sinkName, sizeof(s.rx.sinkName), "%s",
                  cascade::core::keepLastGoodName(lastGood, "").c_str());
    snap.publish(s, nullptr);
    const std::string m = moved(a, seqs(snap));
    std::printf("      a busy read -> counters moved: [%s]\n", m.c_str());
    CHECK(m.empty());

    auto lists = std::make_shared<RadioStatus>();
    lists->bookmarks = {{"One", 1.0e8, "NFM", 1.0e4}, {"Two", 2.0e8, "AM", 1.0e4}};
    snap.publish(s, lists, {41u, 42u});
    const auto full = snap.readFull();
    CHECK(full->lists != nullptr && full->lists->bookmarks.size() == 2u);
    CHECK(full->bookmarkIds.size() == 2u && full->bookmarkIds[0] == 41u && full->bookmarkIds[1] == 42u);
}

// --- 5. the plugin API reads the same object ------------------------------------------

void pluginApiReadsTheSharedSnapshot() {
    std::printf("[5] PluginApiCore answers from the snapshot it was given\n");
    auto snap = std::make_shared<ReceiverSnapshot>();
    cascade::core::PluginApiCore api(snap);
    CHECK(&api.snapshot() == snap.get());
    cascade::core::PluginApiClient& c = api.client("reader.dll", "Reader");
    api.setLiveSet({"reader.dll"});
    CascadeReceiverState st{};
    st.structSize = sizeof(st);
    CHECK(api.getState(c, &st) == CASCADE_API_OK);
    CHECK(st.seq == 0u && st.signalDb == -200.0 && st.demodMode == CASCADE_DEMOD_NFM);

    PublishedState s{};
    s.rx.flags = FOXAPI_RX_RUNNING | FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_STEREO_ACTIVE;
    s.rx.centreHz = 145.0e6;
    s.rx.vfoOffsetHz = 25.0e3;
    s.rx.signalDb = -30.0;
    s.rx.squelchDb = -60.0;
    s.rx.demodMode = FOXAPI_DEMOD_AM;
    std::snprintf(s.rx.deviceName, sizeof(s.rx.deviceName), "%s", "Radio");
    s.app.abiGainCount = 1;
    std::snprintf(s.app.gains[0].name, sizeof(s.app.gains[0].name), "%s", "LNA");
    s.app.gains[0].maxDb = 40.0;
    s.app.rateCount = 2;
    s.app.rates[0] = 1.0e6;
    s.app.rates[1] = 2.0e6;
    snap->publish(s, nullptr);
    st = CascadeReceiverState{};
    st.structSize = sizeof(st);
    CHECK(api.getState(c, &st) == CASCADE_API_OK);
    CHECK(st.seq == 1u && st.tuneSeq == 1u);
    CHECK(st.centreHz == 145.0e6 && st.tunedHz == 145.025e6 && st.demodMode == CASCADE_DEMOD_AM);
    CHECK((st.flags & CASCADE_STATE_RUNNING) != 0u && (st.flags & CASCADE_STATE_DEVICE_OPEN) != 0u);
    CHECK((st.flags & CASCADE_STATE_STEREO) != 0u && (st.flags & CASCADE_STATE_SQUELCH_OPEN) != 0u);
    CHECK((st.flags & CASCADE_STATE_MUTED) == 0u);
    CHECK(std::string(st.deviceName) == "Radio" && st.gainCount == 1u);
    CascadeGainInfo gi{};
    gi.structSize = sizeof(gi);
    CHECK(api.getGain(c, 0, &gi) == CASCADE_API_OK && std::string(gi.name) == "LNA" && gi.maxDb == 40.0);
    CHECK(api.getGain(c, 1, &gi) == CASCADE_API_NOT_FOUND);
    double rates[4] = {};
    CHECK(api.getSampleRates(c, rates, 4) == 2 && rates[1] == 2.0e6);
}

// --- 6. the cost ------------------------------------------------------------------------

RadioStatus typicalLists() {
    RadioStatus l = everyListDistinct();
    for (int i = 0; i < 300; ++i) { l.bookmarks.push_back({"Bookmark " + std::to_string(i), 1.0e8 + i, "NFM", 12.5e3}); }
    for (int i = 0; i < 20; ++i) {
        RadioStatus::Plugin p;
        p.name = "Plugin " + std::to_string(i);
        p.version = "1.0.0";
        l.plugins.push_back(p);
    }
    l.tracks.resize(50);
    return l;
}

void cost() {
    std::printf("[6] cost (Release is what counts; a Debug build is slower)\n");
    ReceiverSnapshot snap;
    PublishedState s = everyFieldDistinct();
    s.app.abiGainCount = 3;
    s.app.rateCount = 12;
    const std::shared_ptr<const RadioStatus> lists = std::make_shared<RadioStatus>(typicalLists());
    constexpr int kN = 100000;

    // The publish itself: counters, the seqlock store, the block and its swap.
    // The lists are built by the caller (AppWindow::fillStatusLists) and only
    // handed over here, so the same pointer is reused: what is timed is the
    // publishing, not the building.
    auto t0 = Clock::now();
    for (int i = 0; i < kN; ++i) {
        s.rx.centreHz = 1.0e8 + (i & 1);  // a real change every publish: the counters move
        snap.publish(s, lists);
    }
    const double publishNs = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kN;

    t0 = Clock::now();
    std::uint64_t sink = 0;
    for (int i = 0; i < kN; ++i) {
        PublishedState r;
        sink += snap.read(r) ? r.rx.seq : 0u;
    }
    const double readNs = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kN;

    constexpr int kF = 2000;
    t0 = Clock::now();
    for (int i = 0; i < kF; ++i) {
        const std::shared_ptr<const ReceiverSnapshot::Full> f = snap.readFull();
        const RadioStatus o = cascade::net::composeRadioStatus(f->state, f->lists.get());
        sink += o.bookmarks.size();
    }
    const double fullNs = std::chrono::duration<double, std::nano>(Clock::now() - t0).count() / kF;

    std::printf("      sizeof(PublishedState) = %zu bytes (FoxReceiverState %zu + extension %zu)\n",
                sizeof(PublishedState), sizeof(FoxReceiverState), sizeof(cascade::core::AppStateExt));
    std::printf("      publish: %.0f ns   read (lock-free, plugins/CAT): %.0f ns   "
                "readFull + compose (web, %zu bookmarks): %.0f ns   [%llu]\n",
                publishNs, readNs, lists->bookmarks.size(), fullNs, static_cast<unsigned long long>(sink % 7));
    // Ceilings far above any healthy figure: they fail a pathological change
    // (a lock the writer waits on, a copy per field), not a slow machine.
    CHECK(publishNs < 50000.0);
    CHECK(readNs < 50000.0);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_receiver_snapshot\n");
    seqlockNeverTears();
    snapshotNeverTears();
    writerNeverWaits();
    countersMoveByGroup();
    rdsGroupAndLayout();
    scanGroupAndLayout();
    sourceFlagsGroup();
    positionGroup();
    composeMapsEveryField();
    pluginApiReadsTheSharedSnapshot();
    walkingOneCompose();
    walkingOneSources();
    walkingOnePluginFlags();
    stickyNamesAndIds();
    cost();
    return testSummary("test_receiver_snapshot");
}
