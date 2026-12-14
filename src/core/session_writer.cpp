// session_writer.cpp - see session_writer.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/session_writer.hpp"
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

constexpr std::uint32_t kTagBlock = 1;
constexpr std::size_t kPieceFrames = 4096;
constexpr std::size_t kMapQueueMaxBytes = 8u * 1024u * 1024u;
constexpr std::int64_t kLastForgetMs = 10ll * 60ll * 1000ll;

std::atomic<void (*)(std::size_t)> g_writeHook{nullptr};

void put32(unsigned char* p, std::uint32_t v) { for (int i = 0; i < 4; ++i) { p[i] = static_cast<unsigned char>((v >> (8 * i)) & 0xFFu); } }

void wavHeader(unsigned char (&h)[44], std::uint32_t dataBytes) {
    std::memcpy(h, "RIFF", 4);
    put32(h + 4, 36u + dataBytes);
    std::memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16u);
    h[20] = 1; h[21] = 0;                     // PCM
    h[22] = 1; h[23] = 0;                     // mono
    put32(h + 24, static_cast<std::uint32_t>(kRateHz));
    put32(h + 28, static_cast<std::uint32_t>(kRateHz) * 2u);
    h[32] = 2; h[33] = 0;                     // block align
    h[34] = 16; h[35] = 0;                    // bits
    std::memcpy(h + 36, "data", 4);
    put32(h + 40, dataBytes);
}

std::string uniqueName(const std::string& folder, const std::string& name) {
    std::error_code ec;
    if (!fs::exists(fs::path(folder) / name, ec)) { return name; }
    const std::size_t dot = name.rfind('.');
    for (int i = 2; i < 1000; ++i) {
        const std::string n = name.substr(0, dot) + "-" + std::to_string(i) + (dot == std::string::npos ? std::string() : name.substr(dot));
        if (!fs::exists(fs::path(folder) / n, ec)) { return n; }
    }
    return name;
}

}  // namespace

std::int64_t systemNowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
std::uint64_t systemFreeBytes(const std::string& folder) {
    std::error_code ec;
    const fs::space_info si = fs::space(folder, ec);
    return ec ? std::numeric_limits<std::uint64_t>::max() : static_cast<std::uint64_t>(si.available);   // a drive that cannot be asked is not a reason to stop
}
void setSessionWriteHookForTest(void (*hook)(std::size_t bytes)) { g_writeHook.store(hook); }

// ============================================================ the tap ============================================================
SoundTap::SoundTap(int radio, ClockFn clock, std::size_t ringBytes) : radio_(radio), clock_(std::move(clock)), ring_(ringBytes) {}

void SoundTap::write(const float* mono, std::size_t n) {
    if (n == 0 || closed_.load(std::memory_order_acquire)) { return; }
    offered_.fetch_add(n, std::memory_order_relaxed);
    const std::int64_t now = clock_();
    std::size_t left = n;
    const float* src = mono;
    while (left > 0) {
        const std::size_t m = std::min(left, kPieceFrames);
        unsigned char* p = ring_.reserve(kTagBlock, 8u + m * 2u);
        if (p == nullptr) { dropped_.fetch_add(left, std::memory_order_relaxed); return; }   // the rest of the block is lost, counted; the radio goes on
        left -= m;
        const std::int64_t stamp = now - static_cast<std::int64_t>(std::llround(static_cast<double>(left) * 1000.0 / kRateHz));   // the END of this piece
        std::memcpy(p, &stamp, 8);
        std::int16_t* q = reinterpret_cast<std::int16_t*>(p + 8);
        for (std::size_t i = 0; i < m; ++i) {
            float v = src[i];
            v = v > 1.0f ? 1.0f : (v < -1.0f ? -1.0f : v);
            const int x = static_cast<int>(v * 32768.0f + (v >= 0.0f ? 0.5f : -0.5f));
            q[i] = static_cast<std::int16_t>(x > 32767 ? 32767 : (x < -32768 ? -32768 : x));
        }
        ring_.commit();
        src += m;
    }
}

// ============================================================ the writer ============================================================
struct SessionWriter::Radio {
    int radio = 0;
    std::FILE* f = nullptr;
    std::string file;
    std::uint64_t frames = 0;         // in the open chunk
    std::uint64_t nextSample = 0;     // the number of the next frame offered, dropped stretches included
    std::uint64_t seenDropped = 0;
    double minStartMs = 0.0;          // the earliest start the open chunk's blocks imply (their stamps are late by the DSP thread's jitter, never early)
};
struct SessionWriter::Last {
    std::int64_t t = 0;
    double lat = 0, lon = 0, alt = 0, crs = 0, spd = 0;
    std::uint32_t fl = 0;
    std::string label;
};

SessionWriter::SessionWriter(WriterConfig cfg) : cfg_(std::move(cfg)) {
    if (!cfg_.nowMs) { cfg_.nowMs = &systemNowMs; }
    if (!cfg_.freeBytes) { cfg_.freeBytes = &systemFreeBytes; }
    cfg_.bufferMinutes = std::max(kBufferMinutesMin, std::min(kBufferMinutesMax, cfg_.bufferMinutes));
    bufMin_.store(cfg_.bufferMinutes, std::memory_order_relaxed);
}

SessionWriter::~SessionWriter() { stop(false); }

bool SessionWriter::lowOnSpace(std::uint64_t* freeOut) const {
    const std::uint64_t f = cfg_.freeBytes(cfg_.folder);
    if (freeOut != nullptr) { *freeOut = f; }
    return f < cfg_.minFreeBytes;
}

bool SessionWriter::start(std::string& error) {
    if (started_.load()) { error = "already started"; return false; }
    std::error_code ec;
    const fs::path dir(cfg_.folder);
    if (!cfg_.buffer && fs::exists(dir / kManifestName, ec)) { error = "that session folder is in use"; return false; }
    fs::create_directories(dir, ec);
    if (ec || !fs::is_directory(dir, ec)) { error = "the folder cannot be made"; return false; }
    const std::int64_t now = cfg_.nowMs();
    Manifest m;
    m.kind = cfg_.buffer ? "buffer" : "session";
    m.startMs = now;
    if (cfg_.buffer) {
        // A BUFFER FOLDER A CRASH LEFT: adopt what its manifest lists and the disk still has. Nothing that is not in the manifest is looked at.
        const fs::path mp = dir / kManifestName;
        if (fs::exists(mp, ec)) {
            std::ifstream in(mp, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            in.close();
            Manifest old;
            std::string why;
            if (manifestFromJson(text, old, why) && old.kind == "buffer") {
                for (ChunkInfo c : old.chunks) {
                    if (!fs::is_regular_file(dir / c.file, ec)) { continue; }
                    if (!c.closed) { if (!recoverChunk(cfg_.folder, c)) { continue; } }
                    m.chunks.push_back(std::move(c));
                }
                m.radios = old.radios;
                m.plugins = old.plugins;
                m.gaps = old.gaps;
                m.startMs = old.startMs != 0 ? old.startMs : now;
            } else {
                fs::rename(mp, dir / "session.json.unreadable", ec);   // kept, not deleted: it may be all that is left of what the files were
            }
        }
        fs::remove(dir / "session.json.tmp", ec);   // the writer's own half-written manifest, by its exact name
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        man_ = std::move(m);
    }
    if (lowOnSpace()) { error = "the drive has too little free space"; stopReason_.store(static_cast<int>(StopReason::LowDisk)); return false; }
    started_.store(true);
    running_.store(true, std::memory_order_release);
    writeManifest();
    lastEvictMs_ = now;
    lastFlushMs_ = now;
    if (cfg_.ownThread) {
        thread_ = std::thread([this] {
            // THE HEARTBEAT (core/thread_beats.hpp), as the recorder's writer has: alive when it writes, parked between passes, so a disk that never answers is reported by this thread's name
            cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);
            while (!stopRequested_.load(std::memory_order_acquire) && running_.load(std::memory_order_acquire)) {
                beat.beat("session-write");
                service();
                cascade::core::beats::WaitScope parked(beat, cascade::core::beats::kWaitJob);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    }
    return true;
}

std::shared_ptr<SoundTap> SessionWriter::attachRadio(int radio) {
    if (!running_.load(std::memory_order_acquire)) { return nullptr; }
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& t : taps_) { if (t->radio() == radio && !t->retired_) { return t; } }
    auto t = std::make_shared<SoundTap>(radio, cfg_.nowMs);
    taps_.push_back(t);
    return t;
}

void SessionWriter::detachRadio(int radio) {
    std::lock_guard<std::mutex> lk(mu_);
    for (const auto& t : taps_) { if (t->radio() == radio && !t->retired_) { t->close(); t->retired_ = true; } }
}

void SessionWriter::pushTracks(const std::vector<HostTrack>& tracks) {
    if (!running_.load(std::memory_order_acquire) || tracks.empty()) { return; }
    const std::int64_t now = cfg_.nowMs();
    std::vector<std::pair<std::int64_t, std::string>> out;
    std::vector<std::string> newPlugins;
    for (const HostTrack& h : tracks) {
        if (!trackHasPosition(h.t) || !trackPresentation(h.t).visible) { continue; }
        const std::string key = trackKey(h);
        Last& L = last_[key];
        const std::string label(h.t.label, strnlen(h.t.label, sizeof h.t.label));
        bool write = L.t == 0;
        if (!write) {
            const std::int64_t dt = now - L.t;
            const bool same = L.lat == h.t.latDeg && L.lon == h.t.lonDeg && ((std::isnan(L.alt) && std::isnan(h.t.altM)) || L.alt == h.t.altM) &&
                              ((std::isnan(L.crs) && std::isnan(h.t.courseDeg)) || L.crs == h.t.courseDeg) && ((std::isnan(L.spd) && std::isnan(h.t.speedMps)) || L.spd == h.t.speedMps) &&
                              L.fl == h.t.flags && L.label == label;
            write = (dt >= cfg_.mapMinGapMs && !same) || dt >= cfg_.mapKeepAliveMs;
        }
        if (!write) { continue; }
        L.t = now; L.lat = h.t.latDeg; L.lon = h.t.lonDeg; L.alt = h.t.altM; L.crs = h.t.courseDeg; L.spd = h.t.speedMps; L.fl = h.t.flags; L.label = label;
        out.emplace_back(now, trackToLine(now, h));   // THE ONE FUNCTION (session_format.cpp)
        if (!h.plugin.empty()) { newPlugins.push_back(h.plugin); }
    }
    if (last_.size() > 4096) {
        for (auto it = last_.begin(); it != last_.end();) { if (now - it->second.t > kLastForgetMs) { it = last_.erase(it); } else { ++it; } }
    }
    if (!newPlugins.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        for (const std::string& p : newPlugins) {
            if (std::find(man_.plugins.begin(), man_.plugins.end(), p) == man_.plugins.end()) { man_.plugins.push_back(p); manifestDirty_ = true; }
        }
    }
    if (out.empty()) { return; }
    std::lock_guard<std::mutex> lk(mapMu_);
    for (auto& o : out) {
        if (mapQueueBytes_ + o.second.size() > kMapQueueMaxBytes) { mapDropped_.fetch_add(1); continue; }
        mapQueueBytes_ += o.second.size();
        mapQueue_.push_back(std::move(o));
    }
}

void SessionWriter::requestSave(const std::string& destFolder) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!cfg_.buffer || !running_.load()) { saveState_.store(static_cast<int>(SaveState::Failed)); return; }
    savePending_ = destFolder;
    saveState_.store(static_cast<int>(SaveState::Working));
}

std::string SessionWriter::savedFolder() const {
    std::lock_guard<std::mutex> lk(mu_);
    return savedFolder_;
}

WriterStats SessionWriter::stats() const {
    WriterStats s;
    s.droppedFrames = 0;
    std::int64_t oldest = 0, newestEnd = 0;
    bool any = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const auto& t : taps_) { s.droppedFrames += t->droppedFrames(); }
        for (const ChunkInfo& c : man_.chunks) {
            if (!any || c.startMs < oldest) { oldest = c.startMs; }
            newestEnd = std::max(newestEnd, c.closed ? c.endMs : c.startMs);
            any = true;
        }
        s.chunks = man_.chunks.size();
        s.startMs = man_.startMs;
    }
    s.mapDropped = mapDropped_.load();
    s.records = records_.load();
    if (any) {
        const std::int64_t end = running() ? std::max(newestEnd, cfg_.nowMs()) : newestEnd;
        s.heldMs = std::max<std::int64_t>(0, end - oldest);
    }
    return s;
}

Manifest SessionWriter::manifest() const {
    std::lock_guard<std::mutex> lk(mu_);
    return man_;
}

ChunkInfo* SessionWriter::chunkOf(const std::string& file) {
    for (ChunkInfo& c : man_.chunks) { if (c.file == file) { return &c; } }
    return nullptr;
}

void SessionWriter::writeManifest() {
    std::string text;
    {
        std::lock_guard<std::mutex> lk(mu_);
        text = manifestToJson(man_);
        manifestDirty_ = false;
    }
    const fs::path tmp = fs::path(cfg_.folder) / "session.json.tmp";
    const fs::path fin = fs::path(cfg_.folder) / kManifestName;
    std::FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (f == nullptr) { std::lock_guard<std::mutex> lk(mu_); manifestDirty_ = true; return; }
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    std::fclose(f);
    std::error_code ec;
    if (ok) { fs::rename(tmp, fin, ec); }
    if (!ok || ec) { std::lock_guard<std::mutex> lk(mu_); manifestDirty_ = true; }
}

// ------------------------------------------------------------ sound chunks
bool SessionWriter::openSound(Radio& r, std::int64_t provisionalStartMs) {
    if (lowOnSpace()) { failStop(StopReason::LowDisk); return false; }
    const std::string name = uniqueName(cfg_.folder, soundFileName(r.radio, provisionalStartMs));
    std::FILE* f = std::fopen((fs::path(cfg_.folder) / name).string().c_str(), "wb");
    if (f == nullptr) { failStop(StopReason::DiskError); return false; }
    unsigned char h[44];
    wavHeader(h, 0);   // the crash contract: a complete header declaring no samples is on disk before the first sample
    if (std::fwrite(h, 1, 44, f) != 44 || std::fflush(f) != 0) { std::fclose(f); failStop(StopReason::DiskError); return false; }
    r.f = f;
    r.file = name;
    r.frames = 0;
    r.minStartMs = std::numeric_limits<double>::max();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ChunkInfo c;
        c.sound = true;
        c.radio = r.radio;
        c.file = name;
        c.startMs = provisionalStartMs;
        c.endMs = provisionalStartMs;
        c.firstSample = r.nextSample;
        man_.chunks.push_back(std::move(c));
        if (std::find(man_.radios.begin(), man_.radios.end(), r.radio) == man_.radios.end()) { man_.radios.push_back(r.radio); std::sort(man_.radios.begin(), man_.radios.end()); }
    }
    writeManifest();
    return true;
}

void SessionWriter::closeSound(Radio& r) {
    if (r.f == nullptr) { return; }
    unsigned char sz[4];
    const std::uint32_t data = static_cast<std::uint32_t>(r.frames * 2u);
    std::fseek(r.f, 4, SEEK_SET);
    put32(sz, 36u + data);
    std::fwrite(sz, 1, 4, r.f);
    std::fseek(r.f, 40, SEEK_SET);
    put32(sz, data);
    std::fwrite(sz, 1, 4, r.f);
    std::fclose(r.f);
    r.f = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (ChunkInfo* c = chunkOf(r.file)) {
            if (r.minStartMs < std::numeric_limits<double>::max()) { c->startMs = static_cast<std::int64_t>(std::llround(r.minStartMs)); }
            c->frames = r.frames;
            c->endMs = c->startMs + static_cast<std::int64_t>(std::llround(static_cast<double>(r.frames) * 1000.0 / kRateHz));
            c->closed = true;
        }
    }
    writeManifest();
    if (cfg_.buffer) { evict(cfg_.nowMs()); }
}

void SessionWriter::handleBlock(Radio& r, std::int64_t stampMs, const std::int16_t* pcm, std::size_t n, std::uint64_t pendingGap) {
    if (pendingGap > 0) {
        closeSound(r);
        {
            std::lock_guard<std::mutex> lk(mu_);
            man_.gaps.push_back({r.radio, stampMs, pendingGap});
            manifestDirty_ = true;
        }
        r.nextSample += pendingGap;
    }
    std::size_t off = 0;
    while (off < n && running_.load(std::memory_order_acquire)) {
        if (r.f == nullptr) {
            const std::int64_t prov = stampMs - static_cast<std::int64_t>(std::llround(static_cast<double>(n - off) * 1000.0 / kRateHz));
            if (!openSound(r, prov)) { return; }
        }
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(n - off, cfg_.chunkFrames - r.frames));
        if (void (*hook)(std::size_t) = g_writeHook.load()) { hook(take * 2u); }
        if (std::fwrite(pcm + off, 2, take, r.f) != take) { failStop(StopReason::DiskError); return; }
        r.frames += take;
        r.nextSample += take;
        off += take;
        // the time of the chunk's first sample, as this block says it: the block's end, minus what is still to come in it, minus all that the chunk holds
        const double implied = static_cast<double>(stampMs) - static_cast<double>(n - off) * 1000.0 / kRateHz - static_cast<double>(r.frames) * 1000.0 / kRateHz;
        r.minStartMs = std::min(r.minStartMs, implied);
        if (r.frames >= cfg_.chunkFrames) { closeSound(r); }
    }
}

void SessionWriter::drainTap(const std::shared_ptr<SoundTap>& t, bool all) {
    (void)all;
    auto it = radios_.find(t->radio());
    if (it == radios_.end()) {
        auto r = std::make_unique<Radio>();
        r->radio = t->radio();
        it = radios_.emplace(t->radio(), std::move(r)).first;
    }
    Radio& r = *it->second;
    std::uint32_t tag = 0;
    const unsigned char* payload = nullptr;
    std::size_t len = 0;
    while (running_.load(std::memory_order_acquire) && t->ring_.front(tag, payload, len)) {
        if (tag == kTagBlock && len >= 8) {
            std::int64_t stamp = 0;
            std::memcpy(&stamp, payload, 8);
            const std::size_t n = (len - 8) / 2;
            std::vector<std::int16_t> pcm(n);
            std::memcpy(pcm.data(), payload + 8, n * 2);
            t->ring_.pop();
            const std::uint64_t total = t->dropped_.load(std::memory_order_relaxed);
            const std::uint64_t gap = total - r.seenDropped;
            r.seenDropped = total;
            handleBlock(r, stamp, pcm.data(), n, gap);
        } else {
            t->ring_.pop();
        }
    }
}

// Sound the ring had no room for after the last block that was queued: no later block is there to carry the count, so it is marked here, when the tap is finished with.
void SessionWriter::markTrailingGap(const std::shared_ptr<SoundTap>& t, std::int64_t now) {
    const auto it = radios_.find(t->radio());
    if (it == radios_.end()) { return; }
    Radio& r = *it->second;
    const std::uint64_t total = t->dropped_.load(std::memory_order_relaxed);
    if (total <= r.seenDropped) { return; }
    const std::uint64_t gap = total - r.seenDropped;
    r.seenDropped = total;
    r.nextSample += gap;
    std::lock_guard<std::mutex> lk(mu_);
    man_.gaps.push_back({r.radio, now, gap});
    manifestDirty_ = true;
}

// ------------------------------------------------------------ map chunks
bool SessionWriter::openMap(std::int64_t startMs) {
    if (lowOnSpace()) { failStop(StopReason::LowDisk); return false; }
    const std::string name = uniqueName(cfg_.folder, mapFileName(startMs));
    mapFile_ = std::fopen((fs::path(cfg_.folder) / name).string().c_str(), "wb");
    if (mapFile_ == nullptr) { failStop(StopReason::DiskError); return false; }
    mapFileName_ = name;
    mapStartMs_ = startMs;
    mapCount_ = 0;
    mapBuf_.clear();
    {
        std::lock_guard<std::mutex> lk(mu_);
        ChunkInfo c;
        c.sound = false;
        c.file = name;
        c.startMs = startMs;
        c.endMs = startMs + cfg_.mapChunkMs;
        man_.chunks.push_back(std::move(c));
    }
    writeManifest();
    return true;
}

void SessionWriter::closeMap(std::int64_t endMs) {
    if (mapFile_ == nullptr) { return; }
    if (!mapBuf_.empty()) { std::fwrite(mapBuf_.data(), 1, mapBuf_.size(), mapFile_); mapBuf_.clear(); }
    std::fclose(mapFile_);
    mapFile_ = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (ChunkInfo* c = chunkOf(mapFileName_)) {
            c->records = mapCount_;
            c->endMs = std::max(endMs, c->startMs);
            c->closed = true;
        }
    }
    writeManifest();
    if (cfg_.buffer) { evict(cfg_.nowMs()); }
}

void SessionWriter::drainMap(std::int64_t now, bool force) {
    std::vector<std::pair<std::int64_t, std::string>> q;
    {
        std::lock_guard<std::mutex> lk(mapMu_);
        q.swap(mapQueue_);
        mapQueueBytes_ = 0;
    }
    for (auto& rec : q) {
        if (!running_.load(std::memory_order_acquire)) { return; }
        if (mapFile_ != nullptr && rec.first >= mapStartMs_ + cfg_.mapChunkMs) { closeMap(mapStartMs_ + cfg_.mapChunkMs); }
        if (mapFile_ == nullptr && !openMap(rec.first)) { return; }
        mapBuf_ += rec.second;
        mapBuf_ += '\n';
        ++mapCount_;
        records_.fetch_add(1, std::memory_order_relaxed);
        if (mapBuf_.size() >= 32768) { std::fwrite(mapBuf_.data(), 1, mapBuf_.size(), mapFile_); mapBuf_.clear(); }
    }
    if (mapFile_ != nullptr) {
        if (now >= mapStartMs_ + cfg_.mapChunkMs && !force) { closeMap(mapStartMs_ + cfg_.mapChunkMs); }
        else if (force || now - lastFlushMs_ >= 1000) {
            if (!mapBuf_.empty()) { std::fwrite(mapBuf_.data(), 1, mapBuf_.size(), mapFile_); mapBuf_.clear(); }
            std::fflush(mapFile_);
            lastFlushMs_ = now;
        }
    }
}

// ------------------------------------------------------------ the buffer's length
void SessionWriter::evict(std::int64_t now) {
    lastEvictMs_ = now;
    const std::int64_t cutoff = now - (cfg_.bufferMsForTest > 0 ? cfg_.bufferMsForTest : static_cast<std::int64_t>(bufferMinutes()) * 60000);
    std::vector<std::string> gone;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (const ChunkInfo& c : man_.chunks) { if (c.closed && c.endMs < cutoff) { gone.push_back(c.file); } }
    }
    if (gone.empty()) { return; }
    for (const std::string& name : gone) {
        // by the exact path: this folder plus the name the manifest holds (a name holds no separator), and nothing else
        std::error_code ec;
        const fs::path p = fs::path(cfg_.folder) / name;
        const bool existed = fs::exists(p, ec);
        if (existed) { fs::remove(p, ec); }
        if (existed && ec) { continue; }   // refused (a file held open elsewhere): it stays in the manifest and is tried again
        std::lock_guard<std::mutex> lk(mu_);
        man_.chunks.erase(std::remove_if(man_.chunks.begin(), man_.chunks.end(), [&](const ChunkInfo& c) { return c.file == name; }), man_.chunks.end());
        manifestDirty_ = true;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        man_.gaps.erase(std::remove_if(man_.gaps.begin(), man_.gaps.end(), [&](const GapInfo& g) { return g.atMs < cutoff; }), man_.gaps.end());
        std::vector<int> radios;
        for (const ChunkInfo& c : man_.chunks) { if (c.sound && std::find(radios.begin(), radios.end(), c.radio) == radios.end()) { radios.push_back(c.radio); } }
        std::sort(radios.begin(), radios.end());
        if (!radios.empty()) { man_.radios = radios; }
    }
    writeManifest();
}

// ------------------------------------------------------------ Save
void SessionWriter::doSave(const std::string& destIn, std::int64_t now) {
    for (auto& kv : radios_) { closeSound(*kv.second); }
    closeMap(now);
    {
        std::lock_guard<std::mutex> lk(mu_);
        man_.kind = "session";
        man_.endMs = now;
    }
    writeManifest();
    std::error_code ec;
    fs::path to(destIn);
    for (int i = 2; fs::exists(to, ec) && i < 1000; ++i) { to = fs::path(destIn + "-" + std::to_string(i)); }
    const fs::path from(cfg_.folder);
    bool ok = true;
    fs::create_directories(to.parent_path(), ec);
    fs::rename(from, to, ec);   // the folder moves as it is: same drive, nothing re-encoded
    if (ec) {
        // a file of it is held open elsewhere (a scanner, an indexer): move the files one by one, the manifest last
        fs::create_directories(to, ec);
        Manifest m = manifest();
        for (const ChunkInfo& c : m.chunks) {
            std::error_code e2;
            fs::rename(from / c.file, to / c.file, e2);
            if (e2) { ok = false; }
        }
        std::error_code e3;
        fs::rename(from / kManifestName, to / kManifestName, e3);
        if (e3) { ok = false; }
    }
    if (!ok) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            man_.kind = "buffer";
            man_.endMs = 0;
        }
        writeManifest();
        saveState_.store(static_cast<int>(SaveState::Failed));
        return;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        savedFolder_ = to.string();
        Manifest fresh;
        fresh.kind = "buffer";
        fresh.startMs = now;
        man_ = std::move(fresh);
    }
    fs::create_directories(from, ec);
    writeManifest();
    saveState_.store(static_cast<int>(SaveState::Done));
}

// ------------------------------------------------------------ the loop
void SessionWriter::service() {
    if (!running_.load(std::memory_order_acquire)) { return; }
    const std::int64_t now = cfg_.nowMs();
    std::vector<std::shared_ptr<SoundTap>> taps;
    {
        std::lock_guard<std::mutex> lk(mu_);
        taps = taps_;
    }
    for (const auto& t : taps) {
        drainTap(t, false);
        if (!running_.load(std::memory_order_acquire)) { return; }
        if (t->retired_ && t->ring_.empty()) {
            markTrailingGap(t, now);
            auto it = radios_.find(t->radio());
            if (it != radios_.end()) { closeSound(*it->second); }
            std::lock_guard<std::mutex> lk(mu_);
            taps_.erase(std::remove(taps_.begin(), taps_.end(), t), taps_.end());
        }
    }
    drainMap(now, false);
    if (!running_.load(std::memory_order_acquire)) { return; }
    if (cfg_.buffer && now - lastEvictMs_ >= 1000) { evict(now); }
    std::string dest;
    {
        std::lock_guard<std::mutex> lk(mu_);
        dest.swap(savePending_);
    }
    if (!dest.empty()) { doSave(dest, now); }
    bool dirty = false;
    { std::lock_guard<std::mutex> lk(mu_); dirty = manifestDirty_; }
    if (dirty) { writeManifest(); }
}

void SessionWriter::failStop(StopReason why) {
    stopReason_.store(static_cast<int>(why));
    {
        std::lock_guard<std::mutex> lk(mu_);
        man_.stopReason = stopReasonWord(why);
    }
    finalize();
}

void SessionWriter::finalize() {
    bool expected = false;
    if (!finalized_.compare_exchange_strong(expected, true)) { return; }
    running_.store(false, std::memory_order_release);   // nothing more is accepted; what is queued is written below
    const std::int64_t now = cfg_.nowMs();
    std::vector<std::shared_ptr<SoundTap>> taps;
    {
        std::lock_guard<std::mutex> lk(mu_);
        taps = taps_;
    }
    const bool lowDisk = stopReason() != StopReason::None;
    if (!lowDisk) {
        // a stop the user asked for: write what the rings still hold (the writer's own loop is gone). running_ is down, so drain by hand.
        running_.store(true, std::memory_order_release);
        for (const auto& t : taps) { t->close(); drainTap(t, true); markTrailingGap(t, now); }
        drainMap(now, true);
        running_.store(false, std::memory_order_release);
    } else {
        for (const auto& t : taps) { t->close(); }
    }
    for (auto& kv : radios_) { closeSound(*kv.second); }
    closeMap(now);
    {
        std::lock_guard<std::mutex> lk(mu_);
        man_.endMs = now;
    }
    writeManifest();
}

void SessionWriter::stop(bool discard) {
    if (!started_.load()) { return; }
    stopRequested_.store(true, std::memory_order_release);
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) { thread_.join(); }
    finalize();
    if (discard && cfg_.buffer) {
        Manifest m = manifest();
        std::error_code ec;
        for (const ChunkInfo& c : m.chunks) { fs::remove(fs::path(cfg_.folder) / c.file, ec); }
        fs::remove(fs::path(cfg_.folder) / kManifestName, ec);
        fs::remove(fs::path(cfg_.folder) / "session.json.tmp", ec);
        fs::remove(fs::path(cfg_.folder), ec);   // only if it is empty: a folder with anything else in it stays
        std::lock_guard<std::mutex> lk(mu_);
        man_.chunks.clear();
    }
    started_.store(false);
}

}  // namespace cascade::core::session
