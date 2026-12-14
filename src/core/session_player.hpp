// session_player.hpp - THE PLAYER OF A KEPT SESSION (0.99.121, lane RB1). See session_format.hpp for what is on disk.
//
// ONE CLOCK. The player's position is a time on the host's clock (UTC milliseconds), the same clock the chunks were stamped with. The sound and the map are both read AT THE POSITION,
// so they are in step by construction:
//   the sound   a ring of the sound radio's samples, filled from the chunk files for the timeline from the seek point on (silence where the session has none); the DSP thread's pull()
//               takes from it, and the position moves by the frames it took, so the position is where the sound IS, not where a wall clock says it should be. With no sound consumer
//               (no radio running) the position follows the steady clock instead.
//   the map     the objects as they were at the position: for each object the record before it and the record after it, and a point between by the position's fraction of the way
//               (so a moving aircraft moves smoothly and the picture at a seek position is exact to the position, not to the record spacing).
// The sound card's own lead (the ring in front of the speakers, about 100 to 160 ms) is told to the player (setLeadMs); the position it reports is what is being HEARD.
//
// A seek, a pause, a switch of the sound radio and "back to live" (close) take effect at once; the ring is emptied and refilled from the new place.
//
// THREADS. pull() runs on the DSP thread and never waits (a try-lock; silence if it loses). Everything else is the control thread's or the player's own thread, which exists only
// while a session is open. A test with ownThread = false calls service() itself and so controls time.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/session_format.hpp"

namespace cascade::core::session {

class SessionPlayer {
public:
    struct Options {
        bool ownThread = true;
    };
    explicit SessionPlayer(Options o);
    SessionPlayer() : SessionPlayer(Options{}) {}
    ~SessionPlayer();
    SessionPlayer(const SessionPlayer&) = delete;
    SessionPlayer& operator=(const SessionPlayer&) = delete;

    // Reads the manifest and indexes the chunks; the position is the start, paused. False with a plain sentence when the session cannot be opened (not there, not readable, made
    // by a newer FoxSDR). Nothing is changed on disk.
    bool open(const std::string& folder, std::string& error);
    void close();   // back to live
    bool isOpen() const { return open_.load(std::memory_order_acquire); }

    void play();
    void pause();
    void seek(std::int64_t absMs);
    void seekFraction(double f01);
    void setSoundRadio(int radio);
    void setLeadMs(int ms) { leadMs_.store(ms < 0 ? 0 : ms); }

    // DSP thread: fills n frames, the session's sound or silence. Never waits.
    void pull(float* out, std::size_t n);

    // One pass of the reader job: refills the sound ring, advances the position by the steady clock when nothing pulls, keeps the map window, publishes the map snapshot.
    void service(std::int64_t steadyNowMs);

    int soundRadio() const { return soundRadio_.load(); }
    std::vector<int> radios() const;
    std::int64_t startMs() const { return startMs_.load(); }
    std::int64_t endMs() const { return endMs_.load(); }
    std::int64_t lengthMs() const { return endMs_.load() - startMs_.load(); }
    std::int64_t positionMs() const;     // what is being heard (the lead taken off), inside [start, end]
    bool playing() const { return playing_.load(); }
    bool atEnd() const { return atEnd_.load(); }
    std::string folder() const;
    std::uint64_t objectCount() const { return objects_.load(); }

    // The objects at the position, as the window draws them (kind, flags, label and every value; ageMs as it was heard plus the time since). The record's tMs is the position.
    std::shared_ptr<const std::vector<TrackRec>> tracks() const;
    // The objects at an arbitrary time (a test, the facts): from the window the player holds, loading another when the time is outside it.
    std::vector<TrackRec> tracksAt(std::int64_t absMs);

private:
    struct SoundChunk {
        std::int64_t start48 = 0;         // the first frame's time in 48 kHz frames since 1970 (start ms * 48)
        std::uint64_t frames = 0;
        std::string file;
    };
    struct Obj { std::vector<TrackRec> recs; };

    void seekLocked(std::int64_t absMs);
    bool loadSound(int radio, const SoundChunk& c);
    void fillRing();
    void ensureMapWindow(std::int64_t t);
    std::vector<TrackRec> snapshotAt(std::int64_t t) const;
    std::int64_t positionRawLocked() const;
    static constexpr std::size_t kRingFrames = 96000;

    Options opt_;
    std::atomic<bool> open_{false};
    std::string folder_;
    mutable std::mutex mu_;               // the ring and the position fields: held for a few microseconds by either side; the DSP thread only tries it
    std::atomic<std::int64_t> startMs_{0}, endMs_{0};
    std::atomic<bool> playing_{false}, atEnd_{false};
    std::atomic<int> soundRadio_{0};
    std::atomic<int> leadMs_{0};
    std::atomic<std::uint64_t> pulls_{0};
    std::atomic<std::uint64_t> objects_{0};
    std::vector<int> radios_;
    std::map<int, std::vector<SoundChunk>> sound_;      // per radio, sorted by start, contiguous runs snapped
    std::vector<std::pair<std::int64_t, std::string>> mapFiles_;   // start, file
    // position (mu_)
    std::int64_t baseMs_ = 0;
    std::uint64_t consumed_ = 0;          // frames the DSP thread took since the seek
    // the ring (mu_)
    std::vector<float> ring_;
    std::uint64_t rd_ = 0, wr_ = 0;       // frames since the seek
    std::uint64_t ringBase48_ = 0;        // the timeline, in 48 kHz frames, of ring frame 0 (set at a seek)
    // the decoded sound chunk the filler reads (service thread only)
    int cacheRadio_ = 0;
    std::string cacheFile_;
    std::vector<std::int16_t> cache_;
    // time
    std::int64_t lastSteadyMs_ = -1;
    std::uint64_t lastPulls_ = 0;
    std::int64_t lastPullSeenSteadyMs_ = 0;
    // map
    mutable std::mutex mapMu_;
    std::unordered_map<std::string, Obj> objs_;
    std::int64_t winStart_ = 0, winEnd_ = -1;
    std::shared_ptr<const std::vector<TrackRec>> snap_;
    std::int64_t snapAt_ = -1;
    std::atomic<std::uint64_t> seekGen_{0};
    std::uint64_t snapGen_ = ~0ull;
    std::thread thread_;
    std::atomic<bool> stopThread_{false};
};

}  // namespace cascade::core::session
