// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/recorder.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <thread>

#include "core/record_finish.hpp"
#include "core/record_ring.hpp"
#include "core/thread_beats.hpp"
#include "core/unique_file.hpp"

namespace fs = std::filesystem;

namespace cascade::core {

namespace {

// stdio buffer size — the writer thread's budget: 16 MB/s worst case / 256 KiB = ~64 OS spills per second, each one a wait the writer thread takes and the
// feeding thread never sees.
constexpr std::size_t kFileBufBytes = 256u * 1024u;

// The most frames encoded into one queue item (and so one fwrite). 4096 IQ frames = 32 KiB: big enough that the per-item overhead is noise, small enough
// that a queue item never has to wait for a hole of more than that.
constexpr std::size_t kStageFrames = 4096;

// THE QUEUE BETWEEN THE FEEDING THREAD AND THE WRITER: how much of a take it holds, in seconds of the take, and the bounds that keep it sane. At the app's
// default 2 MS/s an I/Q take (float32) is 16 MB/s, so the queue is 32 MB (2 s); at 8 MS/s the 64 MiB ceiling is 1 s; an audio take at 48 kHz is 96 kB/s, so the
// floor (4 MiB, about 40 s) applies. The ring is resident once it has been written round once (about two seconds of the take), so the figures above are what a take holds while it runs. See recordQueueBytes().
constexpr double kQueueSeconds = 2.0;
constexpr std::size_t kQueueMinBytes = 4u << 20;
constexpr std::size_t kQueueMaxBytes = 64u << 20;

// The RIFF size field is 32-bit and equals dataBytes + 36 for this fixed
// 44-byte layout, so the data chunk must stop just short of 4 GiB.
constexpr std::uint64_t kMaxDataBytes = 0xFFFFFFFFull - 36u;

// WAV is little-endian by definition; encode explicitly from bytes (the
// mirror of iq_file_source's decoder) so the writer is correct on any host
// endianness and free of alignment assumptions.
void putU16(unsigned char* p, std::uint16_t x) {
    p[0] = static_cast<unsigned char>(x & 0xFFu);
    p[1] = static_cast<unsigned char>((x >> 8) & 0xFFu);
}

void putU32(unsigned char* p, std::uint32_t x) {
    p[0] = static_cast<unsigned char>(x & 0xFFu);
    p[1] = static_cast<unsigned char>((x >> 8) & 0xFFu);
    p[2] = static_cast<unsigned char>((x >> 16) & 0xFFu);
    p[3] = static_cast<unsigned char>((x >> 24) & 0xFFu);
}

// The steady clock in nanoseconds since its epoch: the take's stamps. Never
// 0 (an epoch of 0 would read as "not stamped").
std::int64_t steadyNs() {
    const std::int64_t n = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    return n > 0 ? n : 1;
}

// TEST SEAM (0.99.120, lane RC1): a function called, with the byte count, on the thread that is about to hand a block to the disk (the recording's writer
// thread). A test makes it sleep to stand in for a disk that answers late. Null in every shipped build; never called by the application.
std::atomic<void (*)(std::size_t)> g_writeHook{nullptr};
// TEST SEAM: the queue's size in bytes, when not 0 (see Recorder::setQueueBytesForTest).
std::atomic<std::size_t> g_queueBytesForTest{0};

// The queue of a take: kQueueSeconds of its payload, bounded. `rateHz` 0 (a take whose opener did not say) gets the middle of the range.
std::size_t recordQueueBytes(double rateHz, std::size_t payloadFrameBytes) {
    if (const std::size_t t = g_queueBytesForTest.load(std::memory_order_relaxed)) { return t; }
    if (!(rateHz > 0.0)) { return std::size_t{8} << 20; }
    const double want = kQueueSeconds * rateHz * static_cast<double>(payloadFrameBytes);
    if (want <= static_cast<double>(kQueueMinBytes)) { return kQueueMinBytes; }
    if (want >= static_cast<double>(kQueueMaxBytes)) { return kQueueMaxBytes; }
    return static_cast<std::size_t>(want);
}

}  // namespace

void setRecorderWriteHookForTest(void (*hook)(std::size_t bytes)) { g_writeHook.store(hook); }

// ===================================================================== THE WRITER OF ONE FILE
//
// One thread, one file. It owns the file (or the RF64 / SigMF backend), its stdio buffer and the ring the feeding thread fills, and it is the only thing in the
// program that waits on this take's disk. It ends when it is told to close and the ring is empty; what it was told to do with the file after that depends on who
// told it: Recorder::finishFile (the finishing worker patches the header and closes), or, for a take that ended itself at the size limit on the feeding thread,
// the writer's own thread (selfFinish). A writer dropped without either closes the file as it stands: the header of a crash, the zero-length one the opener flushed.
class RecorderWriter : public std::enable_shared_from_this<RecorderWriter> {
public:
    enum Tag : std::uint32_t { kData = 1, kRetune = 2, kGap = 3 };

    RecorderWriter(Recorder::OpenedFile&& of, std::size_t accountedFrameBytes, std::size_t ringBytes)
        : buffer(std::move(of.buffer)),
          file(std::move(of.file)),
          backend(std::move(of.backend)),
          hasBackend(backend != nullptr),
          frameBytes(accountedFrameBytes),
          queueBytes(ringBytes),
          ring(std::make_unique<RecordRing>(ringBytes)) {}

    ~RecorderWriter() {
        // Dropped without a finish: end the thread (what is queued is written first), and let the file close as it stands. Never from the writer's own thread: a
        // selfFinish writer has detached it.
        if (th.joinable()) { closeAndJoin(); }
    }

    void start() { th = std::thread([this] { threadMain(); }); }

    // The feeding thread, after it committed something.
    void wake() {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (sleeping.load(std::memory_order_relaxed)) { cv.notify_one(); }
    }

    // Tell the thread to end once the ring is empty, and wait for it. Used by the finishing worker (after the take was detached), the destructor and tests.
    void closeAndJoin() {
        closing.store(true, std::memory_order_release);
        cv.notify_all();
        if (th.joinable()) { th.join(); }
    }

    // THE FEEDING THREAD, at the size limit: the file is closed by the writer's own thread, a moment after, so the feeding thread does no disk work. The quit drain
    // counts it (RecordFinisher::externalBegin / externalEnd) like every other close that is not a Recorder's request.
    void selfFinishNow() {
        RecordFinisher::externalBegin();
        selfRef = shared_from_this();
        selfFinish.store(true, std::memory_order_release);
        closing.store(true, std::memory_order_release);
        th.detach();
        cv.notify_all();
    }

    void releaseRing() { ring.reset(); }

    // What the thread has put on disk, in the take's own bytes (header excluded).
    std::atomic<std::uint64_t> writtenBytes{0};
    // The disk refused a write (or the backend did): what is queued after it is discarded and nothing more is written.
    std::atomic<bool> failed{false};
    std::atomic<bool> ended{false};

    // Owned until a finish takes them (declaration order: the buffer outlives the stream that uses it).
    std::vector<char> buffer;
    Recorder::FilePtr file;
    std::unique_ptr<IqBackend> backend;
    const bool hasBackend;
    const std::size_t frameBytes;   // the take's bytes per frame, for the counters (a backend take's queue payload is 8 per frame, whatever it writes)
    const std::size_t queueBytes;   // the size of the queue
    std::unique_ptr<RecordRing> ring;

private:
    void threadMain() {
        run();
        // A selfFinish writer keeps itself alive until here; the last reference may be this one, and then it dies on this thread (which is detached).
        std::shared_ptr<RecorderWriter> keep = std::move(selfRef);
        ended.store(true, std::memory_order_release);
    }

    void run() {
        // THE HEARTBEAT (core/thread_beats.hpp): parked on the ring when idle (a declared wait, no cap), alive when it writes, so a disk that never answers is reported by
        // the watchdog by this thread's name, like every other disk worker.
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDiskJob);
        for (;;) {
            std::uint32_t tag = 0;
            const unsigned char* p = nullptr;
            std::size_t len = 0;
            if (ring->front(tag, p, len)) {
                beat.beat("write");
                handle(tag, p, len);
                ring->pop();
                continue;
            }
            if (closing.load(std::memory_order_acquire)) {
                if (ring->empty()) { break; }   // closing was set after the last commit: a look at the ring now is the last one
                continue;
            }
            cascade::core::beats::WaitScope parked(beat, cascade::core::beats::kWaitJob);
            std::unique_lock<std::mutex> lk(m);
            sleeping.store(true, std::memory_order_seq_cst);
            if (ring->empty() && !closing.load(std::memory_order_acquire)) { cv.wait_for(lk, std::chrono::milliseconds(20)); }
            sleeping.store(false, std::memory_order_relaxed);
        }
        beat.beat("close");
        if (selfFinish.load(std::memory_order_acquire)) { finishInPlace(); }
    }

    void handle(std::uint32_t tag, const unsigned char* p, std::size_t len) {
        if (failed.load(std::memory_order_relaxed)) { return; }   // after a refused write what is queued is thrown away
        switch (tag) {
            case kData: {
                if (const auto h = g_writeHook.load(std::memory_order_relaxed)) { h(len); }
                if (hasBackend) {
                    const std::size_t frames = len / sizeof(std::complex<float>);
                    if (backend->write(reinterpret_cast<const std::complex<float>*>(p), frames)) {
                        writtenBytes.fetch_add(frames * frameBytes, std::memory_order_relaxed);
                    } else {
                        failed.store(true, std::memory_order_release);
                    }
                } else {
                    const std::size_t w = std::fwrite(p, 1, len, file.get());
                    writtenBytes.fetch_add(w, std::memory_order_relaxed);
                    if (w != len) { failed.store(true, std::memory_order_release); }
                }
                break;
            }
            case kRetune: {
                double c = 0.0;
                std::memcpy(&c, p, sizeof c);
                if (hasBackend) { backend->retune(c); }
                break;
            }
            case kGap: {
                std::uint64_t n = 0;
                std::memcpy(&n, p, sizeof n);
                if (hasBackend) { backend->gap(n); }
                break;
            }
            default: break;
        }
    }

    // The take ended itself at the size limit: patch the header and close, here.
    void finishInPlace() {
        Recorder::FinishRequest req;
        req.buffer = std::move(buffer);
        req.file = std::move(file);
        req.backend = std::move(backend);
        req.dataBytes = writtenBytes.load(std::memory_order_relaxed);
        (void)Recorder::finishFile(std::move(req));
        releaseRing();
        RecordFinisher::externalEnd();
    }

    std::thread th;
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> closing{false};
    std::atomic<bool> sleeping{false};
    std::atomic<bool> selfFinish{false};
    std::shared_ptr<RecorderWriter> selfRef;
};

namespace {
// A writer for an opened file: the ring sized from the take's rate and frame size, the thread started.
std::shared_ptr<RecorderWriter> makeWriter(Recorder::OpenedFile&& of) {
    const std::size_t fb = recordFrameBytes(of.kind, of.sampleFormat);
    const std::size_t payload = of.backend ? sizeof(std::complex<float>) : fb;
    const std::size_t qbytes = recordQueueBytes(of.sampleRateHz, payload);
    auto w = std::make_shared<RecorderWriter>(std::move(of), fb, qbytes);
    w->start();
    return w;
}
}  // namespace

// ===================================================================== THE RECORDER

Recorder::Recorder() : maxDataBytes_(kMaxDataBytes), opener_(&Recorder::openFile) {}

Recorder::~Recorder() {
    stop();
}

std::string Recorder::makeFilename(RecordKind kind, double sampleRateHz,
                                   std::tm localTime) {
    // %04d keeps pre-2000 or post-9999 tm_year values readable rather than
    // truncated; the rate is rounded because WAV stores integer Hz anyway.
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s_%04d%02d%02d_%02d%02d%02d_%lldHz.wav",
                  kind == RecordKind::BasebandIq ? "iq" : "audio",
                  localTime.tm_year + 1900, localTime.tm_mon + 1,
                  localTime.tm_mday, localTime.tm_hour, localTime.tm_min,
                  localTime.tm_sec, std::llround(sampleRateHz));
    return buf;
}

void Recorder::setQueueBytesForTest(std::size_t bytes) { g_queueBytesForTest.store(bytes); }

bool Recorder::start(RecordKind kind, const std::string& directory,
                     double sampleRateHz, std::string& error) {
    return start(kind, directory, sampleRateHz, error, std::string{});
}

std::string Recorder::path() const { return path_; }

bool Recorder::start(RecordKind kind, const std::string& directory, double sampleRateHz,
                     std::string& error, const std::string& namePrefix) {
    // THE THREE STEPS IN A ROW, ON THIS THREAD: the open in the middle waits
    // for the disk, so a caller that cannot wait does not come through here
    // (see "Slow disks" in the header).
    OpenRequest req;
    if (!prepare(kind, directory, sampleRateHz, namePrefix, req, error)) { return false; }
    // Set before the open, as it always was, so a refused open still leaves
    // path() naming the file it tried for.
    path_ = req.path;
    OpenedFile opened;
    if (!opener_(req, opened, error)) { return false; }
    return begin(std::move(opened), error);
}

bool Recorder::prepare(RecordKind kind, const std::string& directory, double sampleRateHz,
                       const std::string& namePrefix, OpenRequest& out,
                       std::string& error) const {
    error.clear();
    if (recording_.load(std::memory_order_acquire)) {
        // Refusing beats implicitly finalizing the current take: an implicit
        // stop would silently destroy a recording on a double-click.
        error = "recorder: already recording — stop the current file first";
        return false;
    }

    // The WAV fmt chunk stores the rate (and the derived byte rate) as
    // uint32; a rate they cannot hold would write a header that lies.
    const int fmt = sampleFormat(kind);
    const std::uint16_t channels = (kind == RecordKind::BasebandIq) ? 2 : 1;
    const std::uint16_t bits = (kind == RecordKind::BasebandIq) ? (fmt == kRecordIqInt16 ? 16 : 32) : (fmt == kRecordAudioInt24 ? 24 : (fmt == kRecordAudioFloat32 ? 32 : 16));
    const std::uint16_t blockAlign =
        static_cast<std::uint16_t>(channels * (bits / 8u));
    if (!(sampleRateHz >= 1.0) || sampleRateHz > 4294967295.0) {
        error = "recorder: sample rate " + std::to_string(sampleRateHz) +
                " Hz is not representable in a WAV header";
        return false;
    }
    const std::uint32_t rate =
        static_cast<std::uint32_t>(std::llround(sampleRateHz));
    const std::uint64_t byteRate =
        static_cast<std::uint64_t>(rate) * blockAlign;
    if (byteRate > 0xFFFFFFFFull) {
        error = "recorder: byte rate overflows the WAV header at " +
                std::to_string(rate) + " Hz";
        return false;
    }

    // An empty directory means "here": a blank GUI field should record next
    // to the executable, not fail with a confusing filesystem error.
    const fs::path dir = directory.empty() ? fs::path(".") : fs::path(directory);

    std::tm tmv{};
    const std::time_t now = std::time(nullptr);
#ifdef _WIN32
    localtime_s(&tmv, &now);
#else
    localtime_r(&now, &tmv);
#endif
    std::string fileName = makeFilename(kind, sampleRateHz, tmv);
    if (!namePrefix.empty()) {
        char stamp[32];
        std::snprintf(stamp, sizeof stamp, "_%04d%02d%02d_%02d%02d%02d.wav",
                      tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
                      tmv.tm_min, tmv.tm_sec);
        fileName = namePrefix + stamp;
    }

    out.kind = kind;
    out.sampleFormat = fmt;
    out.directory = dir.string();
    // wire-a second pass begin: an I/Q take in RF64 is the same .wav name; one in SigMF is a .sigmf-data (its .sigmf-meta is made beside it)
    out.container = kind == RecordKind::BasebandIq ? iqContainer_.load(std::memory_order_relaxed) : kIqContainerWav;
    out.sampleRateHz = sampleRateHz;
    out.centreHz = centreHz_.load(std::memory_order_relaxed);
    out.startUnixNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (out.container == kIqContainerSigmf && fileName.size() > 4 && fileName.compare(fileName.size() - 4, 4, ".wav") == 0) {
        fileName.replace(fileName.size() - 4, 4, ".sigmf-data");
    }
    // wire-a second pass end
    out.path = (dir / fileName).string();

    // The zero-length header, flushed by the opener as soon as the file
    // exists: this is the crash contract from the class comment. Everything
    // before the data payload is fixed-size, so stop() can patch by absolute
    // offset.
    unsigned char* h = out.header.data();
    std::memcpy(h, "RIFF", 4);
    putU32(h + 4, 36);  // RIFF size for an empty data chunk
    std::memcpy(h + 8, "WAVE", 4);
    std::memcpy(h + 12, "fmt ", 4);
    putU32(h + 16, 16);  // classic 16-byte fmt block
    putU16(h + 20, (kind == RecordKind::BasebandIq ? fmt == 0 : fmt == kRecordAudioFloat32) ? 3u : 1u);  // float/PCM
    putU16(h + 22, channels);
    putU32(h + 24, rate);
    putU32(h + 28, static_cast<std::uint32_t>(byteRate));
    putU16(h + 32, blockAlign);
    putU16(h + 34, bits);
    std::memcpy(h + 36, "data", 4);
    putU32(h + 40, 0);
    return true;
}

bool Recorder::openFile(const OpenRequest& req, OpenedFile& out, std::string& error) {
    if (req.container != kIqContainerWav && req.kind == RecordKind::BasebandIq) { return openIqContainer(req, out, error); }   // wire-a second pass
    // EVERYTHING IN HERE WAITS ON THE DISK, and nothing in here may touch a
    // Recorder: it runs on a worker that can be abandoned at quit.
    const fs::path dir(req.directory);
    std::error_code ec;
    fs::create_directories(dir, ec);
    // create_directories is a silent no-op on an existing directory but
    // reports when a plain FILE squats on the path — check both ways.
    if (ec || !fs::is_directory(dir)) {
        error = "recorder: cannot create directory \"" + dir.string() +
                "\": " + (ec ? ec.message() : "path exists and is not a directory");
        return false;
    }

    // THE NAME IS DECIDED HERE, ON THE WORKER, AND THE FILE IS CREATED EXCLUSIVELY (0.99.65,
    // core/unique_file.hpp). req.path is the name the take WANTS (the second it was asked for);
    // when something is there already - the take just finished, one still being finalised, another
    // writer of this process, a stranger's file - the take goes to "name-2.wav", "name-3.wav" ...
    // and never opens over a file. opened.path is the name actually used, which is what begin()
    // keeps and everything that shows a take's name reads. Past kMaxUniqueNames the create fails
    // in the words a refused create always had.
    std::string usedPath;
    bool exhausted = false;
    std::FILE* f = createUnique(req.path, usedPath, exhausted);
    if (f == nullptr) {
        (void)exhausted;  // taken to the end, or refused outright: the same words
        error = "recorder: cannot create \"" + req.path + "\"";
        return false;
    }
    OpenedFile opened;
    opened.kind = req.kind;
    opened.sampleFormat = req.sampleFormat;
    opened.path = usedPath;
    opened.sampleRateHz = req.sampleRateHz;
    opened.file.reset(f);  // from here a failure closes the file by itself
    // setvbuf must precede the first I/O on the stream. Failure (it cannot
    // realistically fail with valid arguments) just leaves stdio's default
    // buffer — slower flush cadence, still correct — so no check.
    opened.buffer.resize(kFileBufBytes);
    std::setvbuf(f, opened.buffer.data(), _IOFBF, kFileBufBytes);

    if (std::fwrite(req.header.data(), 1, req.header.size(), f) != req.header.size() ||
        std::fflush(f) != 0) {
        error = "recorder: writing the WAV header to \"" + usedPath + "\" failed";
        return false;
    }
    out = std::move(opened);
    return true;
}

bool Recorder::begin(OpenedFile&& opened, std::string& error) {
    error.clear();
    if (recording_.load(std::memory_order_acquire)) {
        error = "recorder: already recording — stop the current file first";
        return false;
    }
    if (!opened.file && !opened.backend) {   // wire-a second pass: a take in RF64 / SigMF has a backend and no stdio file
        error = "recorder: no file was opened";
        return false;
    }
    const RecordKind kind = opened.kind;
    const int fmt = opened.sampleFormat;
    const int container = opened.container;
    const bool hasBackend = opened.backend != nullptr;
    std::string usedPath = opened.path;
    // The file, its stdio buffer and the queue go to the take's writer, whose thread starts here: no disk is touched (the file is already open).
    std::shared_ptr<RecorderWriter> w = makeWriter(std::move(opened));
    std::shared_ptr<RecorderWriter> old;
    {
        std::lock_guard<std::mutex> lk(rollMu_);
        old = std::move(cur_);
        cur_ = w;
    }
    old.reset();   // the last take's writer, long since ended: only its counters were left
    w_ = w.get();
    writeFailed_.store(false, std::memory_order_relaxed);
    sizeLimit_.store(false, std::memory_order_relaxed);
    frames_.store(0, std::memory_order_relaxed);
    dataBytes_.store(0, std::memory_order_relaxed);
    droppedFrames_.store(0, std::memory_order_relaxed);
    droppedBlocks_.store(0, std::memory_order_relaxed);
    pendingGap_ = 0;
    kind_.store(kind, std::memory_order_relaxed);
    takeFormat_.store(fmt, std::memory_order_relaxed);
    frameBytes_.store(recordFrameBytes(kind, fmt), std::memory_order_relaxed);
    takeContainer_.store(hasBackend ? container : kIqContainerWav, std::memory_order_relaxed);   // wire-a second pass
    centreDirty_.store(false, std::memory_order_relaxed);
    path_ = usedPath;
    // The take's clock starts here, before recording() can read true: a
    // reader that sees the take running finds its start already stamped.
    endedNs_.store(0, std::memory_order_relaxed);
    startedNs_.store(steadyNs(), std::memory_order_relaxed);
    recording_.store(true, std::memory_order_release);
    return true;
}

bool Recorder::noteDiskFailure(RecorderWriter& w) {
    if (!w.failed.load(std::memory_order_acquire)) { return false; }
    // The disk refused a write (full, removed, read-only): what is queued after it is thrown away by the writer, so the counters come down to what the disk
    // really took (the writer's count is final once `failed` is set) and the take stops being fed.
    const std::uint64_t got = w.writtenBytes.load(std::memory_order_relaxed);
    const std::size_t fb = frameBytes_.load(std::memory_order_relaxed);
    if (dataBytes_.load(std::memory_order_relaxed) > got) { dataBytes_.store(got, std::memory_order_relaxed); }
    if (frames_.load(std::memory_order_relaxed) > got / fb) { frames_.store(got / fb, std::memory_order_relaxed); }
    writeFailed_.store(true, std::memory_order_release);
    return true;
}

void Recorder::noteDropped(std::size_t frames) {
    droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
    droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
    pendingGap_ += frames;
}

void Recorder::writeIq(const std::complex<float>* s, std::size_t n) {
    if (!recording_.load(std::memory_order_acquire) ||
        kind_.load(std::memory_order_relaxed) != RecordKind::BasebandIq ||
        s == nullptr || n == 0 || writeFailed_.load(std::memory_order_acquire)) {
        return;
    }
    if (rollDue()) { rotate(); }   // screen lane S3
    RecorderWriter* const w = w_;
    if (w == nullptr || noteDiskFailure(*w)) { return; }
    if (w->hasBackend) {
        // wire-a second pass: a take in RF64 or SigMF. No 4 GiB ceiling, no encoding here: the writer thread's backend encodes. A retune since the last block is queued
        // first, so the new capture segment starts at this block's first sample.
        if (centreDirty_.exchange(false, std::memory_order_acq_rel)) {
            if (unsigned char* q = w->ring->reserve(RecorderWriter::kRetune, sizeof(double))) {
                const double c = pendingCentre_.load(std::memory_order_relaxed);
                std::memcpy(q, &c, sizeof c);
                w->ring->commit();
            } else {
                centreDirty_.store(true, std::memory_order_release);   // no room now: with the next block
            }
        }
        const std::size_t fb = frameBytes_.load(std::memory_order_relaxed);
        bool queued = false;
        std::size_t done = 0;
        while (done < n) {
            const std::size_t take = std::min(n - done, 2 * kStageFrames);
            if (pendingGap_ != 0) {   // the frames dropped since the last block that was queued are marked where they were
                if (unsigned char* g = w->ring->reserve(RecorderWriter::kGap, sizeof(std::uint64_t))) {
                    std::memcpy(g, &pendingGap_, sizeof pendingGap_);
                    w->ring->commit();
                    pendingGap_ = 0;
                }
            }
            unsigned char* d = w->ring->reserve(RecorderWriter::kData, take * sizeof(std::complex<float>));
            if (d == nullptr) {
                noteDropped(take);
                done += take;
                continue;
            }
            std::memcpy(d, s + done, take * sizeof(std::complex<float>));
            w->ring->commit();
            dataBytes_.fetch_add(take * fb, std::memory_order_relaxed);
            frames_.fetch_add(take, std::memory_order_relaxed);
            queued = true;
            done += take;
        }
        if (queued) { w->wake(); }
        return;
    }
    bool queued = false;
    std::size_t done = 0;
    while (done < n) {
        if (noteDiskFailure(*w)) { break; }
        // 4 GiB WAV ceiling: `room` is the frames the data chunk can still
        // hold, and none left is the END of the take, not a reason to drop
        // this block. It used to set take = 0 and return — so the file stayed
        // open with the zero-length header start() flushed, recording() went
        // on saying true, and every sample from there on vanished without a
        // word. Truncating the last block to `room` still holds: what fits is
        // queued, and the chunk going full ends the take on the spot,
        // either on the next pass of this loop or in the check after it.
        const std::size_t fb = frameBytes_.load(std::memory_order_relaxed);
        const bool int16 = fb == 4u;
        const std::uint64_t room =
            (maxDataBytes_ - dataBytes_.load(std::memory_order_relaxed)) / fb;
        if (room == 0) {
            if (queued) { w->wake(); }
            endAtSizeLimit();
            return;
        }
        std::size_t take = n - done;
        if (take > kStageFrames) {
            take = kStageFrames;
        }
        if (take > room) {
            take = static_cast<std::size_t>(room);
        }
        unsigned char* p = w->ring->reserve(RecorderWriter::kData, take * fb);
        if (p == nullptr) {   // no room in the queue: the disk is behind. This block is the recording's loss, not the radio's.
            noteDropped(take);
            done += take;
            continue;
        }
        for (std::size_t i = 0; i < take; ++i) {
            if (int16) {
                // P7: 16-bit integer I/Q, the mirror of IqFileSource's i / 32768 read.
                auto q16 = [](float v) {
                    if (!(v == v)) { v = 0.0f; }
                    long q = std::lround(static_cast<double>(v) * 32768.0);
                    q = q > 32767 ? 32767 : (q < -32768 ? -32768 : q);
                    return static_cast<std::uint16_t>(static_cast<std::int16_t>(q));
                };
                putU16(p + 4 * i, q16(s[done + i].real()));
                putU16(p + 4 * i + 2, q16(s[done + i].imag()));
            } else {
                // bit_cast + explicit LE bytes: the exact mirror of the file
                // source's decoder, which is what makes the round trip bit-exact.
                putU32(p + 8 * i,
                       std::bit_cast<std::uint32_t>(s[done + i].real()));
                putU32(p + 8 * i + 4,
                       std::bit_cast<std::uint32_t>(s[done + i].imag()));
            }
        }
        w->ring->commit();
        dataBytes_.fetch_add(take * fb, std::memory_order_relaxed);
        frames_.fetch_add(take, std::memory_order_relaxed);
        queued = true;
        done += take;
    }
    if (queued) { w->wake(); }
    // A block that lands exactly ON the ceiling leaves the loop with the
    // chunk full and nothing left to write, so end the take here rather than
    // wait for a next call to notice: the user may stop the pipeline, or tune
    // away, and that call may never come. A latched writeFailed_ means the
    // loop stopped for the OTHER reason — the disk refused a write, which can
    // leave the chunk within a frame of full without it being what happened —
    // and that case stays a stall for stop() to finalize.
    if (!writeFailed_.load(std::memory_order_relaxed) &&
        (maxDataBytes_ - dataBytes_.load(std::memory_order_relaxed)) / frameBytes_.load(std::memory_order_relaxed) == 0) {
        endAtSizeLimit();
    }
}

void Recorder::writeAudio(const float* s, std::size_t n) { writeAudioImpl(s, n, false); }

void Recorder::writeAudioPreRoll(const float* s, std::size_t n) { writeAudioImpl(s, n, true); }

void Recorder::writeAudioImpl(const float* s, std::size_t n, bool waitForRoom) {
    if (!recording_.load(std::memory_order_acquire) ||
        kind_.load(std::memory_order_relaxed) != RecordKind::Audio ||
        s == nullptr || n == 0 || writeFailed_.load(std::memory_order_acquire)) {
        return;
    }
    if (rollDue()) { rotate(); }   // screen lane S3
    RecorderWriter* const w = w_;
    if (w == nullptr || noteDiskFailure(*w)) { return; }
    bool queued = false;
    std::size_t done = 0;
    while (done < n) {
        if (noteDiskFailure(*w)) { break; }
        // The ceiling ends the take here too — see writeIq. An audio take is
        // 96 kB/s, so this is a WAV nobody will reach in a sitting; it shares
        // the path anyway because "the file quietly stopped growing" is not a
        // behaviour worth keeping for the rare case either.
        const std::size_t fb = frameBytes_.load(std::memory_order_relaxed);
        const int afmt = takeFormat_.load(std::memory_order_relaxed);
        const std::uint64_t room =
            (maxDataBytes_ - dataBytes_.load(std::memory_order_relaxed)) / fb;
        if (room == 0) {
            if (queued) { w->wake(); }
            endAtSizeLimit();
            return;
        }
        std::size_t take = n - done;
        if (take > kStageFrames) {
            take = kStageFrames;
        }
        if (take > room) {
            take = static_cast<std::size_t>(room);
        }
        unsigned char* p = w->ring->reserve(RecorderWriter::kData, take * fb);
        if (p == nullptr && waitForRoom) {
            // THE CONTROL THREAD'S PRE-ROLL (see writeAudioPreRoll): wait, bounded, for the writer to make room. Never the DSP thread.
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (p == nullptr && std::chrono::steady_clock::now() < until && !w->failed.load(std::memory_order_relaxed)) {
                w->wake();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                p = w->ring->reserve(RecorderWriter::kData, take * fb);
            }
            if (p == nullptr && w->failed.load(std::memory_order_relaxed)) { continue; }   // the failure is seen at the top of the loop
        }
        if (p == nullptr) {   // no room in the queue: the disk is behind. This block is the recording's loss, not the radio's.
            noteDropped(take);
            done += take;
            continue;
        }
        for (std::size_t i = 0; i < take; ++i) {
            if (afmt == kRecordAudioFloat32) {
                // P7: 32-bit float audio, bit-exact (a NaN from a demod glitch is written as silence).
                const float f = (s[done + i] == s[done + i]) ? s[done + i] : 0.0f;
                putU32(p + 4 * i, std::bit_cast<std::uint32_t>(f));
                continue;
            }
            float v = s[done + i];
            if (!(v == v)) {
                v = 0.0f;  // a NaN from a demod glitch must not write garbage
            } else if (v > 1.0f) {
                v = 1.0f;
            } else if (v < -1.0f) {
                v = -1.0f;
            }
            // round(v * 32768) in double: float->double and the power-of-two
            // multiply are both exact, so the quantizer is deterministic.
            // +1.0 lands on 32768, which int16 cannot hold -> saturate.
            if (afmt == kRecordAudioInt24) {
                // P7: 24-bit integer audio, round(v * 8388608), saturated, three little-endian bytes.
                long q24 = std::lround(static_cast<double>(v) * 8388608.0);
                if (q24 > 8388607) { q24 = 8388607; }
                const std::uint32_t u = static_cast<std::uint32_t>(q24) & 0xFFFFFFu;
                p[3 * i] = static_cast<unsigned char>(u & 0xFFu);
                p[3 * i + 1] = static_cast<unsigned char>((u >> 8) & 0xFFu);
                p[3 * i + 2] = static_cast<unsigned char>((u >> 16) & 0xFFu);
                continue;
            }
            long q = std::lround(static_cast<double>(v) * 32768.0);
            if (q > 32767) {
                q = 32767;
            }
            putU16(p + 2 * i,
                   static_cast<std::uint16_t>(static_cast<std::int16_t>(q)));
        }
        w->ring->commit();
        dataBytes_.fetch_add(take * fb, std::memory_order_relaxed);
        frames_.fetch_add(take, std::memory_order_relaxed);
        queued = true;
        done += take;
    }
    if (queued) { w->wake(); }
    // See writeIq: a block that lands exactly on the ceiling ends the take
    // here rather than leaving a full file open for a call that may not come,
    // and a refused write is the other reason to be here, not this one.
    if (!writeFailed_.load(std::memory_order_relaxed) &&
        (maxDataBytes_ - dataBytes_.load(std::memory_order_relaxed)) / frameBytes_.load(std::memory_order_relaxed) == 0) {
        endAtSizeLimit();
    }
}

void Recorder::endAtSizeLimit() {
    // THE DATA CHUNK IS FULL, AND THAT IS THE END OF THE TAKE — said out
    // loud, because the alternative was saying nothing at all. At the app's
    // default 2 Msps an IQ take fills it in about four and a half minutes,
    // and until now that moment produced no file change, no state change and
    // no message: the panel and the status card went on showing REC with the
    // elapsed clock climbing over a recording that had already stopped.
    //
    // Ending it means the three things stop() means. The header is patched
    // with the bytes actually written, so the file on disk is a complete,
    // playable WAV of everything that fitted rather than the zero-length husk
    // start() flushed. recording() goes false, so nothing goes on claiming a
    // take that is over. And the fault flags latch: writeFailed_ because its
    // question is "is anything still reaching the file", whose answer is no,
    // and sizeLimit_ because a UI needs to know the answer is "it is full and
    // safely closed" rather than "the disk refused it".
    sizeLimit_.store(true, std::memory_order_relaxed);
    // recording_ BEFORE writeFailed_: a reader that samples recording() and
    // then writeFailed() would otherwise have a wide window to catch the pair
    // as "recording, and the disk refused it" — a sentence about a fault that
    // did not happen. This order shrinks that window to the gap between the
    // reader's own two loads.
    recording_.store(false, std::memory_order_release);
    writeFailed_.store(true, std::memory_order_release);
    // THIS IS THE FEEDING THREAD (the DSP thread): it does no disk work. The take's writer writes what is queued, patches the header and closes the file on its own
    // thread, a moment later (the quit drain counts it).
    FinishRequest req;
    if (detachFile(req) && req.writer) { req.writer->selfFinishNow(); }
}

namespace {
std::atomic<Recorder::FinishHook> g_finishHook{nullptr};
}  // namespace

void Recorder::setFinishHookForTest(FinishHook hook) { g_finishHook.store(hook); }

bool Recorder::detachFile(FinishRequest& out) {
    if (w_ == nullptr) {
        return false;  // idempotent, and safe without a prior start()
    }
    noteDiskFailure(*w_);   // the counters say what the disk really took
    // The writer goes to the request WITH its thread, its queue and the file, without touching the disk and without waiting for it. cur_ stays too: it is what the
    // status getters read (the counters and the failure flag) until the next begin().
    out.writer = cur_;
    w_ = nullptr;
    // THE TAKE'S END, stamped once: this is the one place every way of ending
    // passes through (stop(), the size limit), and only the first of them gets
    // here with a take.
    endedNs_.store(steadyNs(), std::memory_order_release);
    out.dataBytes = dataBytes_.load(std::memory_order_relaxed);
    return true;
}

bool Recorder::finishFile(FinishRequest&& req) {
    // EVERYTHING FROM HERE WAITS ON THE DISK, and nothing in here may touch a
    // Recorder: it runs on a worker that can be abandoned at quit.
    FinishRequest owned = std::move(req);
    if (owned.writer) {
        // The take's writer thread writes what is still queued, then ends; the file, its buffer and the byte count it really put there come back to this request.
        RecorderWriter& w = *owned.writer;
        w.closeAndJoin();
        owned.buffer = std::move(w.buffer);
        owned.file = std::move(w.file);
        owned.backend = std::move(w.backend);
        owned.dataBytes = w.writtenBytes.load(std::memory_order_relaxed);
        w.releaseRing();
        owned.writer.reset();
    }
    if (owned.backend) { return owned.backend->close(); }   // wire-a second pass: RF64 / SigMF write their own headers and metadata
    if (!owned.file) { return true; }  // nothing to finish
    std::FILE* f = owned.file.get();
    if (const FinishHook hook = g_finishHook.load()) { hook(f); }
    const std::uint64_t data = owned.dataBytes;
    unsigned char sz[4];
    bool ok = true;
    // Flush the tail of the sample stream before seeking: fseek on an
    // update stream requires it anyway, and it puts every accepted byte on
    // disk before the header starts claiming them.
    if (std::fflush(f) != 0) { ok = false; }
    // Best effort from here: if the patch itself fails (device vanished),
    // closing still leaves the parseable zero-length header from start().
    if (std::fseek(f, 4, SEEK_SET) == 0) {
        putU32(sz, static_cast<std::uint32_t>(36u + data));
        if (std::fwrite(sz, 1, 4, f) != 4) { ok = false; }
    } else {
        ok = false;
    }
    if (std::fseek(f, 40, SEEK_SET) == 0) {
        putU32(sz, static_cast<std::uint32_t>(data));
        if (std::fwrite(sz, 1, 4, f) != 4) { ok = false; }
    } else {
        ok = false;
    }
    // fclose flushes the two patches: its answer is the last word on whether they
    // reached the file. Released from the owner so it is closed exactly once.
    std::FILE* raw = owned.file.release();
    if (std::fclose(raw) != 0) { ok = false; }
    return ok;
}

// ---- screen lane S3, G3-10: rollover --------------------------------------------------------------------------------------------------------------------------
void Recorder::setRollover(std::uint64_t maxDataBytes, std::uint64_t maxFrames) {
    rollBytes_.store(maxDataBytes, std::memory_order_relaxed);
    rollFrames_.store(maxFrames, std::memory_order_relaxed);
}

bool Recorder::rollDue() const {
    const std::uint64_t b = rollBytes_.load(std::memory_order_relaxed), f = rollFrames_.load(std::memory_order_relaxed);
    if (b == 0 && f == 0) { return false; }
    return (b != 0 && dataBytes_.load(std::memory_order_relaxed) >= b) || (f != 0 && frames_.load(std::memory_order_relaxed) >= f);
}

bool Recorder::rolloverWanted() const {
    if (!recording_.load(std::memory_order_acquire) || nextReady_.load(std::memory_order_acquire)) { return false; }
    const std::uint64_t b = rollBytes_.load(std::memory_order_relaxed), f = rollFrames_.load(std::memory_order_relaxed);
    if (b == 0 && f == 0) { return false; }
    // asked for at four fifths of the limit (and at once for a limit so small that the file is full before the pass looks)
    return (b != 0 && dataBytes_.load(std::memory_order_relaxed) * 5 >= b * 4) || (f != 0 && frames_.load(std::memory_order_relaxed) * 5 >= f * 4);
}

void Recorder::queueNext(OpenedFile&& next) {
    // The next file's writer (its queue, its thread) is made HERE, on the control thread, so that the swap on the feeding thread is a pointer move.
    std::string path = next.path;
    std::shared_ptr<RecorderWriter> w;
    if (next.file || next.backend) { w = makeWriter(std::move(next)); }
    std::shared_ptr<RecorderWriter> unused;
    {
        std::lock_guard<std::mutex> lk(rollMu_);
        unused = std::move(nextWriter_);   // (an unused one that was waiting closes below, outside the lock)
        nextWriter_ = std::move(w);
        nextPath_ = std::move(path);
        nextReady_.store(nextWriter_ != nullptr, std::memory_order_release);
    }
}

bool Recorder::takeRolled(FinishRequest& out) {
    std::lock_guard<std::mutex> lk(rollMu_);
    if (rolled_.empty()) { return false; }
    out = std::move(rolled_.front());
    rolled_.erase(rolled_.begin());
    return true;
}

bool Recorder::takeNextUnused(std::string& path) {
    std::shared_ptr<RecorderWriter> unused;
    {
        std::lock_guard<std::mutex> lk(rollMu_);
        if (!nextReady_.load(std::memory_order_acquire)) { return false; }
        path = nextPath_;
        unused = std::move(nextWriter_);
        nextReady_.store(false, std::memory_order_release);
    }
    return true;   // the writer ends here, closing the empty file, so that its name can be removed
}

void Recorder::rotate() {
    std::unique_lock<std::mutex> lk(rollMu_, std::try_to_lock);   // never waits: the control thread holds it for a pointer move only
    if (!lk.owns_lock() || !nextReady_.load(std::memory_order_acquire)) { return; }
    FinishRequest old;
    if (!detachFile(old)) { return; }
    rolled_.push_back(std::move(old));
    cur_ = std::move(nextWriter_);
    w_ = cur_.get();
    path_ = nextPath_;
    frames_.store(0, std::memory_order_relaxed);
    dataBytes_.store(0, std::memory_order_relaxed);
    pendingGap_ = 0;
    endedNs_.store(0, std::memory_order_relaxed);   // detachFile stamped an end; the take goes on
    nextReady_.store(false, std::memory_order_release);
    rollCount_.fetch_add(1, std::memory_order_relaxed);
}

void Recorder::finalizeFile() {
    FinishRequest req;
    if (detachFile(req)) { (void)finishFile(std::move(req)); }
}

bool Recorder::stopForFinish(FinishRequest& out) {
    recording_.store(false, std::memory_order_release);
    // False when the take already ended at the size limit (its writer closes its own
    // file), so the Stop button after that still works and still leaves the
    // counters alone.
    return detachFile(out);
}

void Recorder::stop() {
    recording_.store(false, std::memory_order_release);
    // A no-op when the take already ended at the size limit, so the Stop button
    // after that still works and still leaves the counters alone.
    finalizeFile();
    // Counters deliberately keep their final values until the next start().
}

// wire-a second pass: the radio's centre frequency (see the header)
void Recorder::noteCentre(double hz) {
    if (!std::isfinite(hz)) { return; }
    if (hz == centreHz_.load(std::memory_order_relaxed)) { return; }
    centreHz_.store(hz, std::memory_order_relaxed);
    pendingCentre_.store(hz, std::memory_order_relaxed);
    centreDirty_.store(true, std::memory_order_release);
}

void Recorder::setMaxDataBytesForTest(std::uint64_t bytes) {
    maxDataBytes_ = bytes;
}

bool Recorder::recording() const {
    return recording_.load(std::memory_order_acquire);
}

RecordKind Recorder::kind() const {
    return kind_.load(std::memory_order_relaxed);
}

bool Recorder::writeFailed() const {
    if (writeFailed_.load(std::memory_order_acquire)) { return true; }
    std::lock_guard<std::mutex> lk(rollMu_);
    return cur_ != nullptr && cur_->failed.load(std::memory_order_acquire);
}

std::uint64_t Recorder::samplesWritten() const {
    const std::uint64_t acc = frames_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(rollMu_);
    if (cur_ != nullptr && cur_->failed.load(std::memory_order_acquire)) {   // the disk refused a write: what it took is what counts
        return std::min<std::uint64_t>(acc, cur_->writtenBytes.load(std::memory_order_relaxed) / frameBytes_.load(std::memory_order_relaxed));
    }
    return acc;
}

std::uint64_t Recorder::bytesWritten() const {
    const std::uint64_t acc = dataBytes_.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(rollMu_);
    if (cur_ != nullptr && cur_->failed.load(std::memory_order_acquire)) {
        return std::min<std::uint64_t>(acc, cur_->writtenBytes.load(std::memory_order_relaxed));
    }
    return acc;
}

std::size_t Recorder::queueBytes() const {
    std::lock_guard<std::mutex> lk(rollMu_);
    return cur_ != nullptr ? cur_->queueBytes : 0;
}

std::size_t Recorder::queueBytesFor(double rateHz, std::size_t payloadFrameBytes) { return recordQueueBytes(rateHz, payloadFrameBytes); }

bool Recorder::waitFinished(int timeoutMs) {
    std::shared_ptr<RecorderWriter> w;
    {
        std::lock_guard<std::mutex> lk(rollMu_);
        w = cur_;
    }
    if (!w) { return true; }
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!w->ended.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= until) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

double Recorder::elapsedSeconds() const {
    const std::int64_t start = startedNs_.load(std::memory_order_acquire);
    if (start == 0) { return 0.0; }  // no take has started
    // A take that is running is measured to now. One that has ended is
    // measured to its stamped end; the few microseconds between recording()
    // going false and finalizeFile()'s stamp read as "to now", which is the
    // length it has.
    std::int64_t end = recording_.load(std::memory_order_acquire) ? 0 : endedNs_.load(std::memory_order_acquire);
    if (end == 0) { end = steadyNs(); }
    return end > start ? static_cast<double>(end - start) * 1.0e-9 : 0.0;
}

}  // namespace cascade::core
