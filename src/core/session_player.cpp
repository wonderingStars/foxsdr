// session_player.cpp - see session_player.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/session_player.hpp"
#include "core/thread_beats.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>

namespace cascade::core::session {

namespace fs = std::filesystem;

namespace {
constexpr std::int64_t kLookbackMs = 10ll * 60ll * 1000ll;     // a seek reads this far back, so every object heard lately is on the map at once (a station quieter than this appears at its next beacon)
constexpr std::int64_t kLookaheadMs = 5ll * 60ll * 1000ll;
constexpr std::int64_t kInterpolateMaxMs = 30ll * 1000ll;      // two records further apart than this are not joined by a straight line: the object stays where it was heard
constexpr std::int64_t kSnapMs = 30;                           // chunks of one radio that meet within this are one run of sound (the stamps at a chunk's start are the tap's, a few ms off)
constexpr std::int64_t kSteadyConsumerMs = 300;

double lerp(double a, double b, double f) { return a + (b - a) * f; }
double lerpAngle(double a, double b, double f) {
    double d = std::fmod(b - a, 360.0);
    if (d > 180.0) { d -= 360.0; }
    if (d < -180.0) { d += 360.0; }
    double r = std::fmod(a + d * f, 360.0);
    return r < 0.0 ? r + 360.0 : r;
}
}  // namespace

SessionPlayer::SessionPlayer(Options o) : opt_(o) {}
SessionPlayer::~SessionPlayer() { close(); }

bool SessionPlayer::open(const std::string& folder, std::string& error) {
    close();
    std::ifstream in(fs::path(folder) / kManifestName, std::ios::binary);
    if (!in) { error = "there is no session there"; return false; }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Manifest m;
    if (!manifestFromJson(text, m, error)) { return false; }
    std::map<int, std::vector<SoundChunk>> sound;
    std::vector<std::pair<std::int64_t, std::string>> maps;
    std::int64_t a = std::numeric_limits<std::int64_t>::max(), b = 0;
    std::uint64_t objects = 0;
    for (ChunkInfo c : m.chunks) {
        if (!c.closed && !recoverChunk(folder, c)) { continue; }
        std::error_code ec;
        if (!fs::is_regular_file(fs::path(folder) / c.file, ec)) { continue; }
        a = std::min(a, c.startMs);
        b = std::max(b, c.endMs);
        if (c.sound) {
            SoundChunk s;
            s.start48 = c.startMs * 48;
            s.frames = c.frames;
            s.file = c.file;
            sound[c.radio].push_back(std::move(s));
        } else {
            maps.emplace_back(c.startMs, c.file);
            objects += c.records;
        }
    }
    for (auto& kv : sound) {
        auto& v = kv.second;
        std::sort(v.begin(), v.end(), [](const SoundChunk& x, const SoundChunk& y) { return x.start48 < y.start48; });
        for (std::size_t i = 1; i < v.size(); ++i) {
            const std::int64_t prevEnd = v[i - 1].start48 + static_cast<std::int64_t>(v[i - 1].frames);
            if (std::llabs(v[i].start48 - prevEnd) <= kSnapMs * 48) { v[i].start48 = prevEnd; }
        }
    }
    std::sort(maps.begin(), maps.end());
    if (a > b) { a = m.startMs; b = m.startMs; }
    {
        std::lock_guard<std::mutex> lk(mu_);
        folder_ = folder;
        sound_ = std::move(sound);
        mapFiles_ = std::move(maps);
        radios_.clear();
        for (const auto& kv : sound_) { radios_.push_back(kv.first); }
        startMs_.store(a);
        endMs_.store(b);
        objects_.store(objects);
        soundRadio_.store(radios_.empty() ? 0 : radios_.front());
        ring_.assign(kRingFrames, 0.0f);
        cacheFile_.clear();
        cache_.clear();
        playing_.store(false);
        atEnd_.store(false);
        pulls_.store(0);
        lastPulls_ = 0;
        lastSteadyMs_ = -1;
        seekLocked(a);
    }
    {
        std::lock_guard<std::mutex> lk(mapMu_);
        objs_.clear();
        winStart_ = 0;
        winEnd_ = -1;
        snap_ = std::make_shared<const std::vector<TrackRec>>();
        snapAt_ = -1;
    }
    open_.store(true, std::memory_order_release);
    stopThread_.store(false);
    if (opt_.ownThread) {
        thread_ = std::thread([this] {
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);   // as the writer's: it reads chunk files, so a disk that never answers is reported by name
            while (!stopThread_.load(std::memory_order_acquire)) {
                beat.beat("session-read");
                service(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
                cascade::core::beats::WaitScope parked(beat, cascade::core::beats::kWaitJob);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        });
    }
    return true;
}

void SessionPlayer::close() {
    stopThread_.store(true, std::memory_order_release);
    if (thread_.joinable()) { thread_.join(); }
    open_.store(false, std::memory_order_release);
    playing_.store(false);
    {
        std::lock_guard<std::mutex> lk(mu_);
        sound_.clear();
        mapFiles_.clear();
        radios_.clear();
        ring_.clear();
        ring_.shrink_to_fit();
        cache_.clear();
        cache_.shrink_to_fit();
        cacheFile_.clear();
        rd_ = wr_ = 0;
    }
    std::lock_guard<std::mutex> lm(mapMu_);
    objs_.clear();
    snap_.reset();
    winEnd_ = -1;
}

std::string SessionPlayer::folder() const {
    std::lock_guard<std::mutex> lk(mu_);
    return folder_;
}
std::vector<int> SessionPlayer::radios() const {
    std::lock_guard<std::mutex> lk(mu_);
    return radios_;
}

// ============================================================ the position ============================================================
std::int64_t SessionPlayer::positionRawLocked() const {
    return static_cast<std::int64_t>((static_cast<std::uint64_t>(baseMs_) * 48u + consumed_) / 48u);
}
std::int64_t SessionPlayer::positionMs() const {
    std::lock_guard<std::mutex> lk(mu_);
    const std::int64_t p = positionRawLocked() - leadMs_.load();
    return std::max(std::max(baseMs_, startMs_.load()), std::min(p, endMs_.load()));
}

void SessionPlayer::seekLocked(std::int64_t absMs) {
    const std::int64_t t = std::max(startMs_.load(), std::min(absMs, endMs_.load()));
    baseMs_ = t;
    consumed_ = 0;
    rd_ = wr_ = 0;
    ringBase48_ = static_cast<std::uint64_t>(t) * 48u;
    atEnd_.store(false);
    seekGen_.fetch_add(1);
}

void SessionPlayer::seek(std::int64_t absMs) {
    if (!isOpen()) { return; }
    std::lock_guard<std::mutex> lk(mu_);
    seekLocked(absMs);
}
void SessionPlayer::seekFraction(double f) {
    if (!isOpen()) { return; }
    f = std::max(0.0, std::min(1.0, f));
    seek(startMs_.load() + static_cast<std::int64_t>(std::llround(f * static_cast<double>(lengthMs()))));
}
void SessionPlayer::play() {
    if (!isOpen()) { return; }
    if (atEnd_.load()) { std::lock_guard<std::mutex> lk(mu_); seekLocked(startMs_.load()); }
    playing_.store(true);
}
void SessionPlayer::pause() { playing_.store(false); }
void SessionPlayer::setSoundRadio(int radio) {
    if (!isOpen()) { return; }
    std::lock_guard<std::mutex> lk(mu_);
    if (sound_.find(radio) == sound_.end() || radio == soundRadio_.load()) { return; }
    soundRadio_.store(radio);
    seekLocked(positionRawLocked());   // the ring held the other radio's sound
}

// ============================================================ the sound ============================================================
void SessionPlayer::pull(float* out, std::size_t n) {
    if (n == 0) { return; }
    std::unique_lock<std::mutex> lk(mu_, std::try_to_lock);
    std::size_t got = 0;
    if (lk.owns_lock() && playing_.load(std::memory_order_relaxed) && !ring_.empty()) {
        const std::uint64_t avail = wr_ - rd_;
        got = static_cast<std::size_t>(std::min<std::uint64_t>(avail, n));
        for (std::size_t i = 0; i < got; ++i) { out[i] = ring_[static_cast<std::size_t>((rd_ + i) % ring_.size())]; }
        rd_ += got;
        consumed_ += got;
    }
    pulls_.fetch_add(1, std::memory_order_relaxed);
    for (std::size_t i = got; i < n; ++i) { out[i] = 0.0f; }
}

bool SessionPlayer::loadSound(int radio, const SoundChunk& c) {
    if (cacheRadio_ == radio && cacheFile_ == c.file && !cache_.empty()) { return true; }
    std::ifstream in(fs::path(folder_) / c.file, std::ios::binary);
    if (!in) { return false; }
    in.seekg(44, std::ios::beg);
    cache_.assign(static_cast<std::size_t>(c.frames), 0);
    in.read(reinterpret_cast<char*>(cache_.data()), static_cast<std::streamsize>(c.frames * 2u));
    const std::size_t got = static_cast<std::size_t>(in.gcount()) / 2u;
    if (got < cache_.size()) { cache_.resize(got); }
    cacheRadio_ = radio;
    cacheFile_ = c.file;
    return true;
}

void SessionPlayer::fillRing() {
    std::uint64_t gen = 0, at = 0;
    std::size_t want = 0;
    int radio = 0;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (ring_.empty()) { return; }
        want = std::min<std::size_t>(ring_.size() - static_cast<std::size_t>(wr_ - rd_), 9600);
        at = ringBase48_ + wr_;
        gen = seekGen_.load();
        radio = soundRadio_.load();
    }
    if (want == 0) { return; }
    std::vector<float> chunk(want, 0.0f);
    std::size_t done = 0;
    const auto it = sound_.find(radio);
    const std::vector<SoundChunk>* v = it == sound_.end() ? nullptr : &it->second;
    while (done < want) {
        const std::int64_t t48 = static_cast<std::int64_t>(at + done);
        std::size_t run = want - done;
        bool inside = false;
        if (v != nullptr && !v->empty()) {
            const auto ub = std::upper_bound(v->begin(), v->end(), t48, [](std::int64_t t, const SoundChunk& c) { return t < c.start48; });
            if (ub != v->begin()) {
                const SoundChunk& c = *(ub - 1);
                const std::int64_t end48 = c.start48 + static_cast<std::int64_t>(c.frames);
                if (t48 < end48) {
                    inside = true;
                    run = std::min<std::size_t>(run, static_cast<std::size_t>(end48 - t48));
                    if (loadSound(radio, c)) {
                        const std::size_t off = static_cast<std::size_t>(t48 - c.start48);
                        const std::size_t have = off < cache_.size() ? std::min(run, cache_.size() - off) : 0;
                        for (std::size_t i = 0; i < have; ++i) { chunk[done + i] = static_cast<float>(cache_[off + i]) / 32768.0f; }
                    }
                }
            }
            if (!inside && ub != v->end()) { run = std::min<std::size_t>(run, static_cast<std::size_t>(ub->start48 - t48)); }   // silence up to the next chunk
        }
        done += std::max<std::size_t>(run, 1);
    }
    std::lock_guard<std::mutex> lk(mu_);
    if (gen != seekGen_.load() || ring_.empty()) { return; }   // a seek came while this was read: what was read is for another place
    for (std::size_t i = 0; i < want; ++i) { ring_[static_cast<std::size_t>((wr_ + i) % ring_.size())] = chunk[i]; }
    wr_ += want;
}

// ============================================================ the map ============================================================
void SessionPlayer::ensureMapWindow(std::int64_t t) {
    std::lock_guard<std::mutex> lk(mapMu_);
    if (winEnd_ >= winStart_ && t >= winStart_ && t <= winEnd_ - 10000) { return; }
    const std::int64_t a = std::max(startMs_.load() - 1000, t - kLookbackMs);
    const std::int64_t b = t + kLookaheadMs;
    objs_.clear();
    std::string folder;
    std::vector<std::pair<std::int64_t, std::string>> files;
    {
        std::lock_guard<std::mutex> lm(mu_);
        folder = folder_;
        files = mapFiles_;
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        const std::int64_t s = files[i].first;
        const std::int64_t e = i + 1 < files.size() ? files[i + 1].first : endMs_.load() + 1;   // a chunk ends where the next begins (or at the session's end)
        if (e < a || s > b) { continue; }
        std::ifstream in(fs::path(folder) / files[i].second, std::ios::binary);
        std::string line;
        while (std::getline(in, line)) {
            TrackRec r;
            if (line.empty() || line.back() != '}' || !trackFromLine(line, r)) { continue; }   // a half-written last line is not a record
            if (r.tMs < a || r.tMs > b) { continue; }
            objs_[trackKey(r.track)].recs.push_back(std::move(r));
        }
    }
    for (auto& kv : objs_) { std::stable_sort(kv.second.recs.begin(), kv.second.recs.end(), [](const TrackRec& x, const TrackRec& y) { return x.tMs < y.tMs; }); }
    winStart_ = a;
    winEnd_ = b;
}

std::vector<TrackRec> SessionPlayer::snapshotAt(std::int64_t t) const {
    std::vector<std::pair<std::string, TrackRec>> out;
    for (const auto& kv : objs_) {
        const std::vector<TrackRec>& v = kv.second.recs;
        const auto ub = std::upper_bound(v.begin(), v.end(), t, [](std::int64_t tt, const TrackRec& r) { return tt < r.tMs; });
        if (ub == v.begin()) { continue; }   // not heard yet
        const TrackRec& p = *(ub - 1);
        if (t - p.tMs > kLookbackMs) { continue; }
        TrackRec r = p;
        r.tMs = t;
        const std::uint64_t since = static_cast<std::uint64_t>(std::max<std::int64_t>(0, t - p.tMs));
        if (ub != v.end() && ub->tMs - p.tMs <= kInterpolateMaxMs && ub->tMs > p.tMs) {
            const TrackRec& q = *ub;
            const double f = static_cast<double>(t - p.tMs) / static_cast<double>(q.tMs - p.tMs);
            CascadeTrack& o = r.track.t;
            double dl = q.track.t.lonDeg - p.track.t.lonDeg;
            if (dl > 180.0) { dl -= 360.0; }
            if (dl < -180.0) { dl += 360.0; }
            double lon = p.track.t.lonDeg + dl * f;
            if (lon > 180.0) { lon -= 360.0; }
            if (lon < -180.0) { lon += 360.0; }
            o.latDeg = lerp(p.track.t.latDeg, q.track.t.latDeg, f);
            o.lonDeg = lon;
            if (std::isfinite(p.track.t.altM) && std::isfinite(q.track.t.altM)) { o.altM = lerp(p.track.t.altM, q.track.t.altM, f); }
            if (std::isfinite(p.track.t.speedMps) && std::isfinite(q.track.t.speedMps)) { o.speedMps = lerp(p.track.t.speedMps, q.track.t.speedMps, f); }
            if (std::isfinite(p.track.t.courseDeg) && std::isfinite(q.track.t.courseDeg)) { o.courseDeg = lerpAngle(p.track.t.courseDeg, q.track.t.courseDeg, f); }
            o.ageMs = p.track.t.ageMs;   // a point between two heard fixes is as fresh as the fix before it was when heard
        } else {
            r.track.t.ageMs = p.track.t.ageMs + since;
        }
        out.emplace_back(kv.first, std::move(r));
    }
    std::sort(out.begin(), out.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    std::vector<TrackRec> res;
    res.reserve(out.size());
    for (auto& o : out) { res.push_back(std::move(o.second)); }
    return res;
}

std::shared_ptr<const std::vector<TrackRec>> SessionPlayer::tracks() const {
    std::lock_guard<std::mutex> lk(mapMu_);
    return snap_;
}

std::vector<TrackRec> SessionPlayer::tracksAt(std::int64_t absMs) {
    if (!isOpen()) { return {}; }
    ensureMapWindow(absMs);
    std::lock_guard<std::mutex> lk(mapMu_);
    return snapshotAt(absMs);
}

// ============================================================ the pass ============================================================
void SessionPlayer::service(std::int64_t steadyNowMs) {
    if (!isOpen()) { return; }
    const std::uint64_t pulls = pulls_.load();
    if (lastSteadyMs_ < 0) { lastSteadyMs_ = steadyNowMs; lastPulls_ = pulls; lastPullSeenSteadyMs_ = steadyNowMs; }
    const std::int64_t dt = steadyNowMs - lastSteadyMs_;
    lastSteadyMs_ = steadyNowMs;
    if (pulls != lastPulls_) { lastPulls_ = pulls; lastPullSeenSteadyMs_ = steadyNowMs; }
    const bool consumer = steadyNowMs - lastPullSeenSteadyMs_ < kSteadyConsumerMs;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (playing_.load() && !consumer && dt > 0 && dt < 2000 && !ring_.empty()) {
            // nothing is taking the sound (no radio is running): the steady clock moves the position, and the ring's frames with it
            const std::uint64_t adv = std::min<std::uint64_t>(static_cast<std::uint64_t>(dt) * 48u, wr_ - rd_);
            rd_ += adv;
            consumed_ += adv;
        }
        if (positionRawLocked() >= endMs_.load() && playing_.load()) {
            playing_.store(false);
            atEnd_.store(true);
        }
    }
    fillRing();
    const std::int64_t t = positionMs();
    const std::uint64_t gen = seekGen_.load();
    if (t != snapAt_ || gen != snapGen_) {
        ensureMapWindow(t);
        std::vector<TrackRec> s;
        {
            std::lock_guard<std::mutex> lk(mapMu_);
            s = snapshotAt(t);
        }
        auto p = std::make_shared<const std::vector<TrackRec>>(std::move(s));
        std::lock_guard<std::mutex> lk(mapMu_);
        snap_ = std::move(p);
        snapAt_ = t;
        snapGen_ = gen;
    }
}

}  // namespace cascade::core::session
