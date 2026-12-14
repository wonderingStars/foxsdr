// test_session_core.cpp - SESSIONS: the writer, the buffer and the player (0.99.121, lane RB1; src/core/session_*.{hpp,cpp}).
//
// Everything runs on a fake clock the test moves (so a minute of recording takes a moment) and on a scratch folder of its own; nothing is audible and no radio is opened.
// The sound is a RAMP OF TIME: the sample that was heard at host time t (ms) carries the value (t mod 30000) / 30000 * 2 - 1, so any sample in any file says WHEN it was heard.
// The map object is an aircraft whose latitude is 10 + t / 1e6: any record says when it was heard too. "In step" is then a comparison of two times read from the data.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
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

#include "core/plugin_abi.h"
#include "core/session_format.hpp"
#include "core/session_player.hpp"
#include "core/session_writer.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using namespace cascade::core;
using namespace cascade::core::session;

namespace {

std::atomic<std::int64_t> g_now{1'800'000'000'000ll};   // UTC ms
std::int64_t fakeNow() { return g_now.load(); }
std::atomic<std::uint64_t> g_free{100ull << 30};
std::uint64_t fakeFree(const std::string&) { return g_free.load(); }

std::string scratch(const char* name) {
    static int n = 0;
    const fs::path p = fs::temp_directory_path() / ("rb1_" + std::to_string(TEST_GETPID()) + "_" + std::to_string(++n) + "_" + name);
    std::error_code ec;
    fs::remove_all(p, ec);   // the folder this test made itself, by its exact path
    fs::create_directories(p, ec);
    return p.string();
}
void cleanup(const std::string& p) { std::error_code ec; fs::remove_all(fs::path(p), ec); }

WriterConfig cfgFor(const std::string& folder, bool buffer, std::uint64_t chunkFrames, std::int64_t mapMs, std::int64_t minGapMs = 0) {
    WriterConfig c;
    c.mapMinGapMs = minGapMs;
    c.folder = folder;
    c.buffer = buffer;
    c.nowMs = &fakeNow;
    c.freeBytes = &fakeFree;
    c.chunkFrames = chunkFrames;
    c.mapChunkMs = mapMs;
    c.ownThread = false;
    return c;
}

// the sound that was heard at absolute ms t: 0.. in steps of the ramp
float rampAt(std::int64_t absMs48) {   // argument: time in 1/48 ms (a frame count since 1970)
    const double ms = static_cast<double>(absMs48) / 48.0;
    const double m = std::fmod(ms, 30000.0);
    return static_cast<float>(m / 30000.0 * 2.0 - 1.0);
}
double timeFromRamp(float v) { return (static_cast<double>(v) + 1.0) / 2.0 * 30000.0; }   // ms mod 30000
double circDiff(double a, double b) {   // difference of two times mod 30000
    double d = std::fmod(a - b, 30000.0);
    if (d > 15000.0) { d -= 30000.0; }
    if (d < -15000.0) { d += 30000.0; }
    return d;
}

// Feeds `seconds` of sound in 480-frame blocks (10 ms), the clock at each block's END; every `mapEvery` blocks the aircraft is published too. The writer's service() runs after each block.
// `radio` 0 = none. Returns the clock afterwards.
void feed(SessionWriter& w, std::shared_ptr<SoundTap> tap, double seconds, int mapEveryBlocks, const char* plugin = "adsb-decoder", std::int64_t* framesDone = nullptr) {
    static std::int64_t frame48 = 0;   // not used: derived from the clock
    (void)frame48;
    const int blocks = static_cast<int>(std::llround(seconds * 100.0));
    std::vector<float> buf(480);
    for (int b = 0; b < blocks; ++b) {
        const std::int64_t endMs = g_now.load() + 10;
        const std::int64_t first48 = g_now.load() * 48;
        for (int i = 0; i < 480; ++i) { buf[static_cast<std::size_t>(i)] = rampAt(first48 + i); }
        g_now.store(endMs);
        if (tap) { tap->write(buf.data(), buf.size()); if (framesDone) { *framesDone += 480; } }
        if (mapEveryBlocks > 0 && b % mapEveryBlocks == 0) {
            HostTrack h;
            std::memset(&h.t, 0, sizeof h.t);
            std::snprintf(h.t.id, sizeof h.t.id, "4CA1B2");
            std::snprintf(h.t.label, sizeof h.t.label, "TEST1");
            h.t.latDeg = 10.0 + static_cast<double>(endMs) / 1e6;
            h.t.lonDeg = -1.0;
            h.t.altM = 3000.0;
            h.t.courseDeg = 90.0;
            h.t.speedMps = 200.0;
            h.t.kind = CASCADE_TRACK_AIRCRAFT;
            h.plugin = plugin;
            w.pushTracks({h});
        }
        w.service();
    }
}

std::vector<std::string> filesIn(const std::string& folder) {
    std::vector<std::string> v;
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) { v.push_back(it->path().filename().string()); }
    std::sort(v.begin(), v.end());
    return v;
}
std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
std::vector<std::int16_t> readWav(const fs::path& p) {
    const std::string s = slurp(p);
    std::vector<std::int16_t> v;
    if (s.size() > 44) { v.resize((s.size() - 44) / 2); std::memcpy(v.data(), s.data() + 44, v.size() * 2); }
    return v;
}
std::uint32_t le32(const std::string& s, std::size_t at) { std::uint32_t v = 0; std::memcpy(&v, s.data() + at, 4); return v; }

// ---------------------------------------------------------------------------------------------------------------------------
void testFormat() {
    // the record line holds EVERY value, and NaN comes back as NaN
    HostTrack h;
    std::memset(&h.t, 0, sizeof h.t);
    std::snprintf(h.t.id, sizeof h.t.id, "ABC123");
    std::snprintf(h.t.label, sizeof h.t.label, "BAW9");
    h.plugin = "adsb-decoder";
    h.t.latDeg = 51.5; h.t.lonDeg = -0.25; h.t.altM = 11000.5;
    h.t.courseDeg = std::numeric_limits<double>::quiet_NaN();
    h.t.speedMps = 230.25;
    h.t.ageMs = 1234; h.t.kind = CASCADE_TRACK_AIRCRAFT; h.t.flags = CASCADE_TRACK_FLAG_ESTIMATED;
    const std::string line = trackToLine(1234567890123ll, h);
    CHECK(line.find('\n') == std::string::npos);
    TrackRec r;
    CHECK(trackFromLine(line, r));
    CHECK(r.tMs == 1234567890123ll && r.track.plugin == "adsb-decoder");
    CHECK(std::string(r.track.t.id) == "ABC123" && std::string(r.track.t.label) == "BAW9");
    CHECK(r.track.t.latDeg == 51.5 && r.track.t.lonDeg == -0.25 && r.track.t.altM == 11000.5 && r.track.t.speedMps == 230.25);
    CHECK(std::isnan(r.track.t.courseDeg));
    CHECK(r.track.t.ageMs == 1234 && r.track.t.kind == CASCADE_TRACK_AIRCRAFT && r.track.t.flags == CASCADE_TRACK_FLAG_ESTIMATED);
    CHECK(!trackFromLine("{\"t\":5,\"id\":\"A\"", r));   // a half-written line is not a record

    // the manifest: the format number, unknown keys ignored, a newer format refused, a file name that is a path never accepted
    Manifest m;
    m.kind = "buffer"; m.startMs = 42; m.radios = {1, 2}; m.plugins = {"adsb-decoder"};
    ChunkInfo c; c.sound = true; c.radio = 2; c.file = "radio2_42.wav"; c.startMs = 42; c.endMs = 60042; c.frames = 2880000; c.closed = true;
    m.chunks.push_back(c);
    m.gaps.push_back({2, 1000, 480});
    const std::string text = manifestToJson(m);
    Manifest back; std::string err;
    CHECK(manifestFromJson(text, back, err));
    CHECK(back.format == kFormatVersion && back.kind == "buffer" && back.chunks.size() == 1 && back.chunks[0].frames == 2880000 && back.gaps.size() == 1 && back.plugins.size() == 1);
    std::string newer = text;
    newer.replace(newer.find("\"format\": 1"), 11, "\"format\": 2");
    CHECK(!manifestFromJson(newer, back, err));
    std::string extra = text;
    extra.insert(extra.find('{') + 1, "\"future\": {\"a\": 1},");
    CHECK(manifestFromJson(extra, back, err));
    CHECK(back.chunks.size() == 1);
    std::string evil = text;
    evil.replace(evil.find("radio2_42.wav"), 13, "../../evil.wav");
    CHECK(manifestFromJson(evil, back, err) && back.chunks.empty());
    CHECK(folderNameFor(1'800'000'000'000ll) == "20270115_080000");
}

// A session: sound of radio 1, map of the plugin, one clock. Every chunk's start time is a time the sound was heard; the map record and the sample with the same time agree.
void testOneClock() {
    const std::string dir = scratch("clock");
    g_now.store(1'800'000'000'000ll);
    g_free.store(100ull << 30);
    SessionWriter w(cfgFor(dir + "/s1", false, 48000, 1000));
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    feed(w, tap, 5.0, 20);
    w.stop();
    const Manifest m = w.manifest();
    CHECK(m.kind == "session" && m.radios == std::vector<int>({1}) && m.plugins == std::vector<std::string>({"adsb-decoder"}));
    std::size_t sound = 0, map = 0;
    std::uint64_t frames = 0, records = 0;
    for (const ChunkInfo& c : m.chunks) {
        CHECK(c.closed);
        if (c.sound) {
            ++sound;
            frames += c.frames;
            const std::vector<std::int16_t> s = readWav(fs::path(dir) / "s1" / c.file);
            CHECK(s.size() == c.frames);
            CHECK(!s.empty());
            // THE SAMPLE'S OWN TIME AGAINST THE CHUNK'S STAMP: the first sample of the chunk was heard at c.startMs
            if (!s.empty()) { CHECK(std::fabs(circDiff(timeFromRamp(static_cast<float>(s[0]) / 32768.0f), static_cast<double>(c.startMs % 30000))) < 3.0); }
        } else {
            ++map;
            records += c.records;
            std::ifstream in(fs::path(dir) / "s1" / c.file);
            std::string line;
            while (std::getline(in, line)) {
                TrackRec r;
                CHECK(trackFromLine(line, r));
                // the record is stamped with the host's time of the poll, and the aircraft says the same time
                CHECK(std::fabs((r.track.t.latDeg - 10.0) * 1e6 - static_cast<double>(r.tMs)) < 1.0);
            }
        }
    }
    CHECK(sound == 5);                    // five one-second chunks of sound
    CHECK(frames == 5u * 48000u);          // not a sample lost at a chunk boundary
    CHECK(map >= 4 && records == 25);      // one record every 200 ms for 5 s
    // consecutive chunks of the sound are contiguous in time (no gap, no overlap beyond the tap's stamp rounding)
    std::vector<ChunkInfo> sc;
    for (const ChunkInfo& c : m.chunks) { if (c.sound) { sc.push_back(c); } }
    for (std::size_t i = 1; i < sc.size(); ++i) { CHECK(std::llabs(sc[i].startMs - sc[i - 1].endMs) <= 2); }
    cleanup(dir);
}

// A rollover loses no sample and no record: the ramp is continuous across every chunk boundary.
void testRolloverLosesNothing() {
    const std::string dir = scratch("roll");
    g_now.store(1'800'000'100'000ll);
    SessionWriter w(cfgFor(dir + "/s", false, 7000, 700));   // a chunk of 7000 frames does not divide a 480-frame block
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    std::int64_t offered = 0;
    feed(w, tap, 3.0, 1, "adsb-decoder", &offered);
    w.stop();
    const Manifest m = w.manifest();
    std::vector<std::int16_t> all;
    std::vector<ChunkInfo> sc;
    std::uint64_t recs = 0;
    for (const ChunkInfo& c : m.chunks) { if (c.sound) { sc.push_back(c); } else { recs += c.records; } }
    std::sort(sc.begin(), sc.end(), [](const ChunkInfo& a, const ChunkInfo& b) { return a.firstSample < b.firstSample; });
    for (const ChunkInfo& c : sc) {
        const auto s = readWav(fs::path(dir) / "s" / c.file);
        CHECK(s.size() == c.frames);
        CHECK(c.frames <= 7000u);
        all.insert(all.end(), s.begin(), s.end());
    }
    CHECK(static_cast<std::int64_t>(all.size()) == offered);
    CHECK(sc.size() >= 20);
    std::size_t jumps = 0;
    for (std::size_t i = 1; i < all.size(); ++i) {
        // the ramp climbs one step (1/30000 of 2 in 1/48 ms = 0.0000014 of full scale: under one int16 step) or wraps once in 30 s; a lost frame shows as a jump of a few units
        const int d = static_cast<int>(all[i]) - static_cast<int>(all[i - 1]);
        if (d < -1000 || d > 4) { ++jumps; }
    }
    CHECK(jumps <= 0 + 1);   // at most the one wrap of the ramp
    CHECK(recs == 300);      // one record every 10 ms for 3 s, none lost where the map chunks turn over
    for (std::size_t i = 0; i < sc.size(); ++i) { CHECK(sc[i].firstSample == (i == 0 ? 0u : sc[i - 1].firstSample + sc[i - 1].frames)); }
    cleanup(dir);
}

// THE BUFFER: never more than its length plus one chunk; deletes only what its manifest names; a foreign file survives.
void testBufferLengthAndForeignFiles() {
    const std::string dir = scratch("buf");
    g_now.store(1'800'001'000'000ll);
    const std::string folder = dir + "/.buffer";
    fs::create_directories(folder);
    {
        std::ofstream(folder + "/foreign.txt") << "not ours";
        std::ofstream(folder + "/radio1_1.wav") << "named like a chunk, in no manifest";
        std::ofstream(folder + "/map_1.jsonl") << "also not in a manifest";
    }
    WriterConfig c = cfgFor(folder, true, 48000, 1000);
    c.bufferMsForTest = 5000;
    SessionWriter w(c);
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    std::int64_t maxHeld = 0;
    std::set<std::string> everNamed;
    for (int s = 0; s < 30; ++s) {
        feed(w, tap, 1.0, 20);
        const WriterStats st = w.stats();
        maxHeld = std::max(maxHeld, st.heldMs);
        for (const ChunkInfo& ci : w.manifest().chunks) { everNamed.insert(ci.file); }
    }
    CHECK(maxHeld <= 5000 + 1000 + 20);        // the length and one chunk (a chunk is one second here) and a block's rounding
    CHECK(maxHeld >= 5000 - 20);               // and it does keep its length
    // what is on disk: foreign files untouched, every chunk file the manifest holds, nothing the manifest does not hold except the foreign files
    const std::vector<std::string> files = filesIn(folder);
    CHECK(std::find(files.begin(), files.end(), "foreign.txt") != files.end());
    CHECK(std::find(files.begin(), files.end(), "radio1_1.wav") != files.end());
    CHECK(std::find(files.begin(), files.end(), "map_1.jsonl") != files.end());
    CHECK(slurp(folder + "/foreign.txt") == "not ours");
    CHECK(slurp(folder + "/radio1_1.wav") == "named like a chunk, in no manifest");
    std::set<std::string> held;
    for (const ChunkInfo& ci : w.manifest().chunks) { held.insert(ci.file); }
    std::size_t strangers = 0;
    for (const std::string& f : files) { if (f != "foreign.txt" && f != "radio1_1.wav" && f != "map_1.jsonl" && f != "session.json" && held.find(f) == held.end()) { ++strangers; } }
    CHECK(strangers == 0);
    for (const std::string& f : held) { CHECK(fs::exists(fs::path(folder) / f)); }
    // old chunks WERE deleted (a 30 s run into a 5 s buffer)
    std::size_t gone = 0;
    for (const std::string& f : everNamed) { if (!fs::exists(fs::path(folder) / f)) { ++gone; } }
    CHECK(gone >= 20);
    w.stop();
    const std::vector<std::string> after = filesIn(folder);
    CHECK(std::find(after.begin(), after.end(), "foreign.txt") != after.end());
    cleanup(dir);
}

// SAVE keeps exactly what the buffer held, and the buffer goes on from empty.
void testSave() {
    const std::string dir = scratch("save");
    g_now.store(1'800'002'000'000ll);
    const std::string folder = dir + "/sessions/.buffer";
    WriterConfig c = cfgFor(folder, true, 48000, 1000);
    c.bufferMsForTest = 8000;
    SessionWriter w(c);
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    feed(w, tap, 20.0, 20);
    // what the buffer holds just before the save: closed chunks + the open ones, which the save closes
    const std::int64_t beforeEnd = g_now.load();
    w.requestSave(dir + "/sessions/" + folderNameFor(beforeEnd));
    CHECK(w.saveState() == SessionWriter::SaveState::Working);
    w.service();
    CHECK(w.saveState() == SessionWriter::SaveState::Done);
    const std::string saved = w.savedFolder();
    CHECK(saved == dir + "/sessions/" + folderNameFor(beforeEnd) || fs::exists(saved));
    Manifest sm;
    std::string e2;
    CHECK(manifestFromJson(slurp(fs::path(saved) / kManifestName), sm, e2));
    CHECK(sm.kind == "session");
    // every chunk file the saved manifest names is in the saved folder, whole and closed; the saved sound covers the buffer's length
    std::uint64_t sframes = 0;
    for (const ChunkInfo& ci : sm.chunks) {
        CHECK(ci.closed);
        CHECK(fs::exists(fs::path(saved) / ci.file));
        if (ci.sound) { sframes += ci.frames; CHECK(readWav(fs::path(saved) / ci.file).size() == ci.frames); }
    }
    CHECK(sframes >= 8u * 48000u - 2u * 48000u);
    CHECK(sframes <= 9u * 48000u + 480u);
    // the saved folder holds the manifest's files and nothing else; the buffer is empty again
    CHECK(filesIn(saved).size() == sm.chunks.size() + 1);
    CHECK(w.manifest().chunks.empty());
    CHECK(filesIn(folder) == std::vector<std::string>({"session.json"}));
    // the buffer carries on, from empty
    feed(w, tap, 3.0, 20);
    CHECK(!w.manifest().chunks.empty());
    const Manifest after = w.manifest();
    for (const ChunkInfo& ci : after.chunks) { CHECK(ci.startMs >= beforeEnd - 20); }   // nothing of the saved stretch is in it
    w.stop();
    // and the saved session opens and plays
    SessionPlayer p(SessionPlayer::Options{false});
    CHECK(p.open(saved, err));
    CHECK(p.lengthMs() > 5000);
    p.close();
    cleanup(dir);
}

// DISK: below the named floor the writer stops cleanly, says why, and keeps what it has.
void testLowDisk() {
    const std::string dir = scratch("low");
    g_now.store(1'800'003'000'000ll);
    g_free.store(100ull << 30);
    SessionWriter w(cfgFor(dir + "/s", false, 48000, 1000));
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    feed(w, tap, 2.5, 20);
    CHECK(w.running());
    CHECK(w.stopReason() == StopReason::None);
    g_free.store(kMinFreeBytes - 1);     // the drive fills
    feed(w, tap, 1.0, 20);                // the next chunk to open finds it
    CHECK(!w.running());
    CHECK(w.stopReason() == StopReason::LowDisk);
    CHECK(tap->closed());                 // the radio's feed is shut: it costs nothing more
    const Manifest m = w.manifest();
    CHECK(m.stopReason == "low_disk");
    CHECK(m.endMs != 0);
    for (const ChunkInfo& ci : m.chunks) { CHECK(ci.closed); CHECK(fs::exists(fs::path(dir) / "s" / ci.file)); }
    std::uint64_t frames = 0;
    for (const ChunkInfo& ci : m.chunks) { if (ci.sound) { frames += ci.frames; } }
    CHECK(frames >= 2u * 48000u);          // what was recorded before the stop is kept
    // exactly at the floor is enough, one byte under is not
    g_free.store(kMinFreeBytes);
    SessionWriter w2(cfgFor(dir + "/s2", false, 48000, 1000));
    CHECK(w2.start(err));
    w2.stop();
    g_free.store(kMinFreeBytes - 1);
    SessionWriter w3(cfgFor(dir + "/s3", false, 48000, 1000));
    CHECK(!w3.start(err));
    CHECK(w3.stopReason() == StopReason::LowDisk);
    g_free.store(100ull << 30);
    cleanup(dir);
}

// A SLOW DISK drops and marks, and never blocks the thread that feeds it.
std::atomic<int> g_stallMs{0};
void stallHook(std::size_t) {
    const int ms = g_stallMs.exchange(0);
    if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}
void testSlowDisk() {
    const std::string dir = scratch("slow");
    g_now.store(1'800'004'000'000ll);
    WriterConfig c = cfgFor(dir + "/s", false, 2880000, 60000);
    c.ownThread = true;               // the real thread: this is the case the radio's thread meets
    SessionWriter w(c);
    std::string err;
    CHECK(w.start(err));
    auto tap = w.attachRadio(1);
    std::vector<float> blk(480, 0.25f);
    // let it open its first chunk, then stall the disk for 3 s at the next write
    tap->write(blk.data(), blk.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    setSessionWriteHookForTest(&stallHook);
    g_stallMs.store(3000);
    double worstUs = 0.0;
    std::int64_t offered = 0;
    const auto t0 = std::chrono::steady_clock::now();
    // 12 s of sound pushed as fast as the "radio" can: more than the ring (4 s) holds while the disk stands still
    for (int i = 0; i < 1200; ++i) {
        const auto a = std::chrono::steady_clock::now();
        tap->write(blk.data(), blk.size());
        const auto b = std::chrono::steady_clock::now();
        worstUs = std::max(worstUs, std::chrono::duration<double, std::micro>(b - a).count());
        offered += 480;
        if (i % 100 == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    }
    const double pushMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(pushMs < 1500.0);          // the 3 s stall did not hold the feeding thread for even a part of itself
    CHECK(worstUs < 250000.0);       // no single block waited for the disk (250 ms is loose for a loaded machine; the stall is 3000 ms)
    CHECK(tap->droppedFrames() > 0);   // what the ring could not hold is dropped and counted
    std::this_thread::sleep_for(std::chrono::milliseconds(3500));
    w.stop();
    setSessionWriteHookForTest(nullptr);
    const Manifest m = w.manifest();
    CHECK(!m.gaps.empty());           // the dropped stretch is marked in the manifest
    std::uint64_t dropped = 0, frames = 0;
    for (const GapInfo& g : m.gaps) { dropped += g.frames; }
    for (const ChunkInfo& ci : m.chunks) { if (ci.sound) { frames += ci.frames; } }
    CHECK(dropped == tap->droppedFrames());
    CHECK(frames + dropped == static_cast<std::uint64_t>(offered) + 480u);   // every frame is in a file or in a marked gap
    cleanup(dir);
}

// A BUFFER FOLDER A CRASH LEFT is adopted through its manifest; a file the manifest does not name is never touched.
void testCrashRecovery() {
    const std::string dir = scratch("crash");
    g_now.store(1'800'005'000'000ll);
    const std::string folder = dir + "/.buffer";
    {
        WriterConfig c = cfgFor(folder, true, 48000, 1000);
        c.bufferMsForTest = 600000;
        SessionWriter w(c);
        std::string err;
        CHECK(w.start(err));
        auto tap = w.attachRadio(1);
        feed(w, tap, 4.0, 20);
        w.stop();
    }
    // make it look like a crash: the last chunk open, its header unpatched; a chunk file gone; a half-written manifest left beside; a foreign file; a half line in a map file
    Manifest m;
    std::string err;
    CHECK(manifestFromJson(slurp(folder + "/session.json"), m, err));
    std::vector<ChunkInfo> sound;
    for (const ChunkInfo& ci : m.chunks) { if (ci.sound) { sound.push_back(ci); } }
    CHECK(sound.size() >= 3);
    const ChunkInfo lastS = sound.back();
    const ChunkInfo lostS = sound.front();
    fs::remove(fs::path(folder) / lostS.file);
    for (ChunkInfo& ci : m.chunks) { if (ci.file == lastS.file) { ci.closed = false; ci.frames = 0; ci.endMs = ci.startMs; } }
    {
        std::fstream f(folder + "/" + lastS.file, std::ios::in | std::ios::out | std::ios::binary);
        const char zero[4] = {0, 0, 0, 0};
        f.seekp(4); f.write(zero, 4);
        f.seekp(40); f.write(zero, 4);
    }
    std::ofstream(folder + "/session.json") << manifestToJson(m);
    std::ofstream(folder + "/session.json.tmp") << "half";
    std::ofstream(folder + "/foreign.dat") << "not ours";
    const std::uint64_t realFrames = readWav(fs::path(folder) / lastS.file).size();
    CHECK(realFrames > 0);
    // the next start adopts it
    WriterConfig c2 = cfgFor(folder, true, 48000, 1000);
    c2.bufferMsForTest = 600000;
    SessionWriter w2(c2);
    CHECK(w2.start(err));
    const Manifest m2 = w2.manifest();
    bool foundLost = false, foundLast = false;
    for (const ChunkInfo& ci : m2.chunks) {
        if (ci.file == lostS.file) { foundLost = true; }
        if (ci.file == lastS.file) { foundLast = true; CHECK(ci.closed && ci.frames == realFrames); }   // closed from the file's own size
    }
    CHECK(!foundLost);       // the disk lost it: forgotten
    CHECK(foundLast);
    CHECK(fs::exists(folder + "/foreign.dat"));
    CHECK(slurp(folder + "/foreign.dat") == "not ours");
    CHECK(!fs::exists(folder + "/session.json.tmp"));   // the writer's own half-written manifest, by its exact name
    // a short buffer evicts what the adopted manifest names, by exact path, once the clock has moved past it
    w2.stop();
    WriterConfig c3 = cfgFor(folder, true, 48000, 1000);
    c3.bufferMsForTest = 2000;
    g_now.store(g_now.load() + 600000);
    SessionWriter w3(c3);
    CHECK(w3.start(err));
    auto tap = w3.attachRadio(1);
    feed(w3, tap, 3.0, 20);
    CHECK(!fs::exists(fs::path(folder) / lastS.file));   // old, named by the manifest: gone
    CHECK(fs::exists(folder + "/foreign.dat"));           // not named: stays
    w3.stop();
    // an unreadable manifest is kept aside, nothing of the folder is deleted
    cleanup(dir);
    const std::string f2 = dir + "/.buffer";
    fs::create_directories(f2);
    std::ofstream(f2 + "/session.json") << "{ not json";
    std::ofstream(f2 + "/radio1_9.wav") << "orphan";
    SessionWriter w4(cfgFor(f2, true, 48000, 1000));
    CHECK(w4.start(err));
    CHECK(fs::exists(f2 + "/session.json.unreadable"));
    CHECK(fs::exists(f2 + "/radio1_9.wav"));
    w4.stop();
    cleanup(dir);
}

// THE PLAYER: sound and map are in step within 100 ms at the start, after a seek, and across a chunk boundary; measured from the data.
struct Measured { double soundMs = 0.0, mapMs = 0.0, posMs = 0.0; bool haveMap = false; };
Measured measure(SessionPlayer& p, std::size_t frames, std::int64_t& steady) {
    std::vector<float> out(frames);
    steady += 10;
    p.service(steady);
    p.pull(out.data(), frames);
    Measured m;
    m.soundMs = timeFromRamp(out[frames - 1]);       // the time of the last sample taken
    m.posMs = static_cast<double>(p.positionMs());
    steady += 10;
    p.service(steady);
    const auto tr = p.tracks();
    if (tr && !tr->empty()) {
        m.haveMap = true;
        m.mapMs = ((*tr)[0].track.t.latDeg - 10.0) * 1e6;   // the aircraft's own time, interpolated to the position
    }
    return m;
}
void testPlayerInStep() {
    const std::string dir = scratch("play");
    g_now.store(1'800'006'000'000ll);
    const std::int64_t t0 = g_now.load();
    {
        SessionWriter w(cfgFor(dir + "/s", false, 48000, 1000));
        std::string err;
        CHECK(w.start(err));
        auto tap = w.attachRadio(1);
        feed(w, tap, 20.0, 100);       // one record a second: the player must put the aircraft between its records
        w.stop();
    }
    SessionPlayer p(SessionPlayer::Options{false});
    std::string err;
    CHECK(p.open(dir + "/s", err));
    CHECK(p.radios() == std::vector<int>({1}));
    CHECK(std::llabs(p.startMs() - t0) <= 10);
    CHECK(p.lengthMs() >= 19900 && p.lengthMs() <= 20100);
    std::int64_t steady = 1000;
    // AT THE START
    p.play();
    Measured m = measure(p, 4800, steady);
    CHECK(m.haveMap);
    CHECK(std::fabs(circDiff(m.soundMs, m.mapMs)) < 100.0);
    CHECK(std::fabs(circDiff(m.soundMs, m.posMs)) < 100.0);
    CHECK(std::fabs(circDiff(m.soundMs, static_cast<double>((t0 + 100) % 30000))) < 100.0);   // and it is the start of the session that played
    // PLAYING ON, ACROSS CHUNK BOUNDARIES (a chunk is one second): ten seconds in blocks of 480
    double worst = 0.0;
    for (int i = 0; i < 1000; ++i) {
        m = measure(p, 480, steady);
        if (m.haveMap) { worst = std::max(worst, std::fabs(circDiff(m.soundMs, m.mapMs))); }
        worst = std::max(worst, std::fabs(circDiff(m.soundMs, m.posMs)));
    }
    CHECK(worst < 100.0);
    CHECK(std::fabs(static_cast<double>(p.positionMs() - t0) - 10100.0) < 60.0);   // ten seconds of sound moved the position ten seconds
    // AFTER A SEEK, forward, backward, to the middle of a chunk
    const std::int64_t targets[] = {t0 + 15234, t0 + 3777, t0 + 999, t0 + 1001, t0 + 12500};
    for (const std::int64_t tgt : targets) {
        p.seek(tgt);
        m = measure(p, 480, steady);
        CHECK(m.haveMap);
        CHECK(std::fabs(circDiff(m.soundMs, m.mapMs)) < 100.0);
        CHECK(std::fabs(circDiff(m.soundMs, static_cast<double>(tgt % 30000))) < 100.0);   // the sound IS from the place that was asked for
        CHECK(std::fabs(static_cast<double>(p.positionMs() - tgt)) < 100.0);
    }
    // PAUSE holds the position and gives silence
    p.pause();
    const std::int64_t held = p.positionMs();
    std::vector<float> out(480, 1.0f);
    steady += 10; p.service(steady);
    p.pull(out.data(), out.size());
    CHECK(p.positionMs() == held);
    CHECK(std::all_of(out.begin(), out.end(), [](float v) { return v == 0.0f; }));
    // the end of the session stops it
    p.seek(p.endMs() - 50);
    p.play();
    for (int i = 0; i < 20; ++i) { measure(p, 480, steady); }
    CHECK(!p.playing());
    CHECK(p.atEnd());
    p.close();
    CHECK(!p.isOpen());
    cleanup(dir);
}

// The tester's case: the objects come from a plugin on radio 1 (no sound of its own), the sound from radio 2.
void testTwoRadios() {
    const std::string dir = scratch("two");
    g_now.store(1'800'007'000'000ll);
    SessionWriter w(cfgFor(dir + "/s", false, 48000, 1000));
    std::string err;
    CHECK(w.start(err));
    auto tap2 = w.attachRadio(2);       // radio 1 makes no sound: no tap, no series
    feed(w, tap2, 4.0, 20, "adsb-decoder");
    w.stop();
    const Manifest m = w.manifest();
    CHECK(m.radios == std::vector<int>({2}));
    CHECK(m.plugins == std::vector<std::string>({"adsb-decoder"}));
    std::size_t s1 = 0, s2 = 0;
    for (const ChunkInfo& ci : m.chunks) { if (ci.sound && ci.radio == 1) { ++s1; } if (ci.sound && ci.radio == 2) { ++s2; } }
    CHECK(s1 == 0 && s2 == 4);
    SessionPlayer p(SessionPlayer::Options{false});
    CHECK(p.open(dir + "/s", err));
    CHECK(p.soundRadio() == 2);
    p.play();
    std::int64_t steady = 0;
    const Measured mm = measure(p, 4800, steady);
    CHECK(mm.haveMap);
    CHECK(std::fabs(circDiff(mm.soundMs, mm.mapMs)) < 100.0);
    const auto list = listSessions(dir.substr(0, dir.size()));   // (a folder with no "sessions" layer lists nothing)
    CHECK(list.empty());
    Summary sm;
    CHECK(summaryOf(dir + "/s", sm));
    CHECK(sm.ok && sm.radios == std::vector<int>({2}) && sm.objects == 20 && std::llabs(sm.lengthMs - 4000) < 50);
    p.close();
    cleanup(dir);
}

// THE MAP RECORD RATE: at most one record a second for an object that changes, one every five seconds for one that does not; no position, no record.
void testMapRateLimit() {
    const std::string dir = scratch("rate");
    g_now.store(1'800'008'000'000ll);
    SessionWriter w(cfgFor(dir + "/s", false, 48000, 60000, 1000));   // the shipped rates
    std::string err;
    CHECK(w.start(err));
    HostTrack moving, still, unplaced;
    for (HostTrack* h : {&moving, &still, &unplaced}) { std::memset(&h->t, 0, sizeof h->t); h->plugin = "adsb-decoder"; h->t.kind = CASCADE_TRACK_AIRCRAFT; h->t.altM = 1000; h->t.courseDeg = 1; h->t.speedMps = 1; }
    std::snprintf(moving.t.id, sizeof moving.t.id, "MOVING");
    std::snprintf(still.t.id, sizeof still.t.id, "STILL");
    std::snprintf(unplaced.t.id, sizeof unplaced.t.id, "UNPLACED");
    still.t.latDeg = 50; still.t.lonDeg = 0;
    unplaced.t.latDeg = std::numeric_limits<double>::quiet_NaN(); unplaced.t.lonDeg = std::numeric_limits<double>::quiet_NaN(); unplaced.t.flags = CASCADE_TRACK_FLAG_NO_POSITION;
    for (int i = 0; i < 1200; ++i) {   // 12 s at 10 ms
        g_now.fetch_add(10);
        moving.t.latDeg = 50 + i * 1e-5; moving.t.lonDeg = 0;
        w.pushTracks({moving, still, unplaced});
        w.service();
    }
    w.stop();
    std::map<std::string, int> n;
    for (const ChunkInfo& c : w.manifest().chunks) {
        if (c.sound) { continue; }
        std::ifstream in(fs::path(dir) / "s" / c.file);
        std::string line;
        while (std::getline(in, line)) { TrackRec r; if (trackFromLine(line, r)) { ++n[r.track.t.id]; } }
    }
    CHECK(n["MOVING"] >= 11 && n["MOVING"] <= 13);   // one a second
    CHECK(n["STILL"] == 3);                          // at 0, 5 and 10 s
    CHECK(n["UNPLACED"] == 0);
    cleanup(dir);
}

}  // namespace

int main() {
    testFormat();
    testOneClock();
    testRolloverLosesNothing();
    testBufferLengthAndForeignFiles();
    testSave();
    testLowDisk();
    testSlowDisk();
    testCrashRecovery();
    testPlayerInStep();
    testTwoRadios();
    testMapRateLimit();
    return testSummary("test_session_core");
}
