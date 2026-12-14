// session_writer.hpp - THE WRITER OF A SESSION OR OF THE BUFFER (0.99.121, lane RB1). See session_format.hpp for what is on disk.
//
// WHO CALLS WHAT
//   the DSP thread     SoundTap::write(): the receiver's final mono sound, 48 kHz. Wait-free: it encodes into a bounded ring (core/record_ring.hpp) and returns. A block that does
//                      not fit is DROPPED AND COUNTED: a slow disk costs the recording a stretch of sound, never the radio a sample. The dropped stretch is written in the manifest.
//   the control thread attachRadio / detachRadio / pushTracks / requestSave / stop. pushTracks is cheap (it formats lines under a lock and queues them, bounded).
//   the writer thread  service(): drains the rings and the map queue into chunk files, closes a chunk at one minute, writes the manifest, deletes what the buffer no longer needs.
//                      It exists only while a writer does (a writer exists only while the user has a recording or the buffer on): with both off there is no object, no thread, no file.
//
// WHAT IS NEVER DELETED. The buffer deletes a file only when the file is named by this writer's own manifest, by its exact path (the folder plus the manifest's file name, which
// can hold no separator), and only inside its own folder. A file that is in the folder and not in the manifest is never touched (a test places one there and checks it survives).
// A buffer folder left by a crash is ADOPTED through its manifest at the next start: chunks the manifest lists and the disk has are kept (an unfinished one is closed from its
// file's size), chunks the disk lost are forgotten, and anything else in the folder is left alone.
//
// DISK. Before every chunk file is opened the drive's free space is read; below kMinFreeBytes (2 GiB) the writer stops CLEANLY (chunks closed, manifest written, stopReason low_disk)
// and says so through stopReason(); a write the disk refuses stops it the same way (disk_error). It never retries in a loop and never blocks the radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/record_ring.hpp"
#include "core/session_format.hpp"

namespace cascade::core::session {

using ClockFn = std::function<std::int64_t()>;                          // UTC milliseconds since 1970
using FreeFn = std::function<std::uint64_t(const std::string& folder)>;  // bytes free for the folder's drive

std::int64_t systemNowMs();
std::uint64_t systemFreeBytes(const std::string& folder);

// The test seam of the writer thread: called with the byte count before each write of sound to the disk. Null in every shipped build.
void setSessionWriteHookForTest(void (*hook)(std::size_t bytes));

// ONE RADIO'S FEED INTO ONE WRITER. The DSP thread calls write(); nothing else does.
class SoundTap {
public:
    SoundTap(int radio, ClockFn clock, std::size_t ringBytes = 4u * 96000u + 65536u);
    int radio() const { return radio_; }
    // The block's mono samples (-1..1). The time of the call is the block's END on the host's clock.
    void write(const float* mono, std::size_t n);
    std::uint64_t droppedFrames() const { return dropped_.load(std::memory_order_relaxed); }
    std::uint64_t offeredFrames() const { return offered_.load(std::memory_order_relaxed); }
    bool closed() const { return closed_.load(std::memory_order_acquire); }
    void close() { closed_.store(true, std::memory_order_release); }

private:
    friend class SessionWriter;
    int radio_;
    ClockFn clock_;
    RecordRing ring_;
    std::atomic<std::uint64_t> dropped_{0}, offered_{0};
    std::atomic<bool> closed_{false};
    bool retired_ = false;   // writer thread / mu_
};

struct WriterConfig {
    std::string folder;                              // the session's folder, or the buffer's
    bool buffer = false;
    int bufferMinutes = kBufferMinutesDefault;
    std::int64_t bufferMsForTest = 0;                // when not 0, the buffer's length in ms instead of the minutes (tests)
    ClockFn nowMs;                                   // null: the system's
    FreeFn freeBytes;                                // null: the system's
    std::uint64_t minFreeBytes = kMinFreeBytes;
    std::uint64_t chunkFrames = kChunkFrames;        // tests lower these two
    std::int64_t mapChunkMs = kChunkMs;
    std::int64_t mapMinGapMs = 1000;                 // one record a second for an object at most while it changes
    std::int64_t mapKeepAliveMs = 5000;              // and one every five seconds when it does not
    bool ownThread = true;                           // false: the caller runs service() (tests)
};

struct WriterStats {
    std::uint64_t droppedFrames = 0;     // sound the rings had no room for
    std::uint64_t mapDropped = 0;        // map lines the queue had no room for
    std::uint64_t records = 0;           // map lines written (queued: the file holds them once the writer has caught up)
    std::size_t chunks = 0;              // chunks the manifest holds
    std::int64_t heldMs = 0;             // from the oldest chunk's start to now (to the last chunk's end for a stopped writer)
    std::int64_t startMs = 0;
};

class SessionWriter {
public:
    explicit SessionWriter(WriterConfig cfg);
    ~SessionWriter();
    SessionWriter(const SessionWriter&) = delete;
    SessionWriter& operator=(const SessionWriter&) = delete;

    // Creates the folder (the buffer adopts what a crash left), writes the manifest, starts the thread. False with a plain sentence for a folder that cannot be made.
    bool start(std::string& error);
    // The tap for a radio; the same one when it is attached already. Null when the writer has stopped.
    std::shared_ptr<SoundTap> attachRadio(int radio);
    // Closes the radio's tap: its queued sound is still written.
    void detachRadio(int radio);
    // The tracks the host holds now (the track poll). Only those with a position and still shown are recorded; one record a second for an object at most unless it moved, and one
    // every five seconds even when it did not.
    void pushTracks(const std::vector<HostTrack>& tracks);

    // BUFFER ONLY: turn what it holds into a kept session folder <parent>/<name> and go on from empty. Asynchronous: poll saveState().
    void requestSave(const std::string& destFolder);
    enum class SaveState { Idle = 0, Working = 1, Done = 2, Failed = 3 };
    SaveState saveState() const { return static_cast<SaveState>(saveState_.load()); }
    std::string savedFolder() const;

    // Finishes everything queued, closes the chunks, writes the manifest. discard: the buffer's files are deleted by their exact paths from the manifest, then the manifest, then the
    // folder if it is empty (never recursively).
    void stop(bool discard = false);

    // One pass of the writer's job. The thread calls it; a test with ownThread = false does.
    void service();

    bool running() const { return running_.load(std::memory_order_acquire); }
    StopReason stopReason() const { return static_cast<StopReason>(stopReason_.load()); }
    WriterStats stats() const;
    Manifest manifest() const;
    std::string folder() const { return cfg_.folder; }
    bool isBuffer() const { return cfg_.buffer; }
    int bufferMinutes() const { return bufMin_.load(std::memory_order_relaxed); }
    // the buffer's length may be changed while it runs (the person's setting); a shorter one lets the next eviction pass remove the minutes that no longer belong
    void setBufferMinutes(int m) { bufMin_.store(std::max(kBufferMinutesMin, std::min(kBufferMinutesMax, m)), std::memory_order_relaxed); }

private:
    struct Radio;
    struct Last;
    bool openSound(Radio& r, std::int64_t provisionalStartMs);
    void closeSound(Radio& r);
    void handleBlock(Radio& r, std::int64_t stampMs, const std::int16_t* pcm, std::size_t n, std::uint64_t pendingGap);
    void drainTap(const std::shared_ptr<SoundTap>& t, bool all);
    void markTrailingGap(const std::shared_ptr<SoundTap>& t, std::int64_t now);
    void drainMap(std::int64_t now, bool force);
    bool openMap(std::int64_t startMs);
    void closeMap(std::int64_t endMs);
    void evict(std::int64_t now);
    std::atomic<int> bufMin_{kBufferMinutesDefault};
    void writeManifest();
    void doSave(const std::string& dest, std::int64_t now);
    void failStop(StopReason why);
    void finalize();
    bool lowOnSpace(std::uint64_t* freeOut = nullptr) const;
    ChunkInfo* chunkOf(const std::string& file);

    WriterConfig cfg_;
    mutable std::mutex mu_;                           // the manifest, the tap list, the commands
    Manifest man_;
    std::vector<std::shared_ptr<SoundTap>> taps_;
    std::map<int, std::unique_ptr<Radio>> radios_;    // writer thread
    std::mutex mapMu_;
    std::vector<std::pair<std::int64_t, std::string>> mapQueue_;   // (time, line)
    std::size_t mapQueueBytes_ = 0;
    std::unordered_map<std::string, Last> last_;      // control thread (pushTracks)
    std::atomic<std::uint64_t> mapDropped_{0}, records_{0};
    std::FILE* mapFile_ = nullptr;                    // writer thread
    std::string mapFileName_;
    std::int64_t mapStartMs_ = 0;
    std::uint64_t mapCount_ = 0;
    std::string mapBuf_;
    std::int64_t lastFlushMs_ = 0, lastEvictMs_ = 0;
    std::string savePending_;
    std::string savedFolder_;
    std::atomic<int> saveState_{0};
    std::atomic<bool> running_{false}, stopRequested_{false}, started_{false};
    std::atomic<int> stopReason_{0};
    std::thread thread_;
    bool manifestDirty_ = false;
    std::atomic<bool> finalized_{false};
};

}  // namespace cascade::core::session
