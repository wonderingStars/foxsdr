// WAV recorder: captures the live stream to disk from the DSP thread.
//
//   RecordKind::BasebandIq -> 2-channel IEEE float32 WAV (ch0 = I, ch1 = Q).
//       Samples are written bit-exact — no clamping, no rescaling — so a
//       recording read back through source/iq_file_source reproduces the
//       original stream float-for-float. That reader/writer symmetry is the
//       point: record here, replay through the file source, run the same DSP.
//   RecordKind::Audio -> 1-channel PCM int16 WAV. Samples are clamped to
//       [-1, 1] first, then quantized as round(v * 32768) saturated to the
//       int16 range — the exact inverse of IqFileSource's i/32768 read
//       convention, so a round trip lands within 1 LSB (the worst case is
//       +1.0, which the int16 grid cannot represent; it saturates to 32767).
//
// Hot path: writeIq()/writeAudio() run on the CALLER'S thread (the DSP thread). They encode straight into a bounded queue (core/record_ring.hpp: fixed
// storage, allocated when the take begins, wait-free) and return; a WRITER THREAD of the take's own drains the queue into the file (0.99.120, lane RC1). The
// DSP thread therefore never waits for the disk: before this, writeIq/writeAudio fwrote into a 256 KiB stdio buffer on the DSP thread, which spills to the
// operating system about 64 times a second at 2 Msps, and a disk that answered late (a sleeping drive, a synchronised folder, a scanner holding the file) held
// the DSP thread for as long as it took: the radio's samples were dropped at the ring in front of it and the sound ran late. The old comment here said a writer
// thread "would add a ring and a failure mode without buying anything at this rate"; the field reports are the proof that it buys the radio its samples.
//
// WHEN THE DISK CANNOT KEEP UP, THE RECORDING LOSES DATA AND THE RADIO DOES NOT. The queue holds two seconds of the take (kQueueSeconds in recorder.cpp: 32 MiB
// for I/Q at 2 Msps, at most 64 MiB, at least 4 MiB; an audio take at 48 kHz gets the 4 MiB floor, about forty seconds). A block that finds it full is dropped, never
// waited for, and counted: droppedFrames() / droppedBlocks(). What was kept is a valid file, with a gap where the dropped blocks were (a SigMF take says so with an
// annotation at the gap; a WAV has nowhere to say it, so the count and the log are where it is said). Every counter below counts what was ACCEPTED INTO THE QUEUE
// (what the file will hold once the writer has caught up), corrected down to what the disk really took if the disk then refuses a write; the header the finish
// patches always says what the writer put in the file.
//
// Crash contract: start() writes AND flushes a complete 44-byte RIFF header
// declaring a ZERO-length data chunk before the first sample byte. stop()
// seeks back and patches the two size fields (RIFF size at byte 4, data size
// at byte 40). If the process dies mid-record only that patch is lost: the
// flushed header is already on disk, so the orphan parses as a valid
// zero-sample WAV in any chunk-walking reader — a recoverable husk, never an
// unreadable file (the OS still persists whatever sample bytes stdio had
// flushed by then; a tool that ignores the stale data size can salvage them).
//
// Filenames: <prefix>_<YYYYMMDD>_<HHMMSS>_<rate>Hz.wav with prefix "iq" or
// "audio" and the LOCAL time at start(), e.g.
// "iq_20260815_143059_2000000Hz.wav". makeFilename() is a pure function of
// its arguments so the format is pinned by test. Restarting into the same
// directory within the same local second reuses the name and truncates the
// earlier take — accepted, because a record toggle cannot meaningfully cycle
// inside one second.
//
// Limits: the data chunk is capped so the 32-bit RIFF size field stays
// valid (just under 4 GiB) — about four and a half minutes of the app's
// default 2 Msps IQ, so it is a length real takes reach rather than an
// exotic one. Reaching it ENDS the take: the header is patched with the
// bytes actually written, the file is closed, recording() goes false and
// sizeLimitReached() latches. It used to drop that block and every block
// after it and tell nobody, so the panel kept its REC lamp and its climbing
// clock over a file that had stopped growing minutes earlier and still
// declared zero samples on disk. A short fwrite (disk full/removed) is the
// other way a take stops taking: that one leaves the file open for stop()
// to finalize, and only latches writeFailed(). Either way the counters
// report bytes stdio actually accepted, so the patched header never claims
// samples the disk refused.
//
// Threading: writeIq()/writeAudio() from one thread only, and begin() / stopForFinish() / stop()
// must not overlap an in-flight write (the caller parks the DSP thread across
// record toggles - the same serialization contract IqFileSource documents for
// its read()). The size-limit end is decided on the feeding thread (nothing else
// can be in begin()/stop() at that moment) and the file is closed by the take's own
// writer thread a moment later, once the queue is empty, so the feeding thread does
// no disk work there either (waitFinished() is how a test or a quit waits for it).
// recording(), kind(), both counters and both fault flags are atomic and may
// be polled from any thread (e.g. the GUI status bar).
//
// Slow disks: start() WAITS FOR THE DISK, and a caller that must not wait
// (the GUI thread) takes it apart. A freeze report from 0.99.58 (Windows 11,
// 151 s into the session) had the GUI thread inside Recorder::start, inside
// the C runtime's file open, for more than the hang watchdog's five seconds:
// the Record button's handler created a file in a folder that was slow to
// answer (a synchronised or network folder, a sleeping drive, a scanner
// holding the path), and the window did not draw until it did. What waits is
// exactly create_directories, fopen and the header's write and flush; the
// rest of start() is arithmetic. So the three are separate steps:
//
//   prepare()   no I/O, no state: validates the rate, builds the file name and
//               the header bytes, refuses a recorder already recording. Cheap.
//   an opener   THE BLOCKING PART, and the only one. Runs on any thread, reads
//               its OpenRequest and touches nothing else (see "Opener").
//   begin()     no I/O: attaches the opened file and arms the recorder. Cheap.
//
// start() is the three in a row on the caller's thread, which is what every
// caller that can afford to wait still does (the patch page's speaker files,
// the --record-check bench). gui::RecordStart runs the middle step on a worker
// and the other two on the GUI thread, so the window keeps drawing until the
// file is there.
//
// THE ORDER CONTRACT THAT MATTERS SURVIVES THE SPLIT: the DSP thread reaches a
// recorder only through Pipeline::set*Recorder, and Pipeline's own header says
// start() comes FIRST and the tap SECOND. With the open on a worker that reads
// "begin() returned true, THEN set*Recorder()" - the worker never sees the
// Recorder, only the OpenRequest it was handed, so nothing can be written to a
// take that has not been armed, and begin() never overlaps a write because no
// write can be in flight against a recorder the pipeline has not been given.
//

// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace cascade::core {

enum class RecordKind { BasebandIq, Audio };

// THE SAMPLE FORMAT OF A TAKE (engine serial lane A, row P7). 0 is what every take has always been (baseband I/Q: 32-bit float; audio: 16-bit integer); the others trade size or reach for it:
// baseband I/Q 1 = 16-bit integer (half the size; round(v * 32768), saturated: a sample beyond +-1 clips, which a float take would have kept; IqFileSource replays it),
// audio 1 = 24-bit integer (round(v * 8388608), saturated), audio 2 = 32-bit float (bit-exact). A take keeps the format it started with; setSampleFormat() is for the NEXT take.
inline constexpr int kRecordSampleDefault = 0;
inline constexpr int kRecordIqInt16 = 1;
inline constexpr int kRecordAudioInt24 = 1;
inline constexpr int kRecordAudioFloat32 = 2;
inline bool validRecordSampleFormat(RecordKind kind, int fmt) { return fmt >= 0 && fmt <= (kind == RecordKind::BasebandIq ? 1 : 2); }
// Bytes in one frame (one I/Q pair, or one audio sample) of a take of this kind and format.
inline std::size_t recordFrameBytes(RecordKind kind, int fmt) {
    if (kind == RecordKind::BasebandIq) { return fmt == kRecordIqInt16 ? 4u : 8u; }
    return fmt == kRecordAudioInt24 ? 3u : (fmt == kRecordAudioFloat32 ? 4u : 2u);
}

// wire-a second pass begin: THE CONTAINER OF A BASEBAND I/Q TAKE. 0 is what every take has always been: this recorder's own WAV writer (4 GiB ceiling, then the take ends). 1 is RF64: the same samples in a WAV
// whose header reserves room to become RF64, so a take is no longer ended at 4 GiB (source/rf64_writer.hpp). 2 is SigMF: a .sigmf-data file of raw I/Q beside a .sigmf-meta file that logs the take's centre
// frequency, and every retune as a new capture segment (source/sigmf_writer.hpp). Audio takes ignore it. A take keeps the container it started with; the setting is for the NEXT take.
// The two writers live behind IqBackend (core/recorder_containers.cpp); the recorder keeps its own counters, so recording(), bytesWritten() and samplesWritten() mean the same thing for all three.
inline constexpr int kIqContainerWav = 0;
inline constexpr int kIqContainerRf64 = 1;
inline constexpr int kIqContainerSigmf = 2;
// All of it runs on the take's WRITER THREAD (0.99.120), in the order the feeding thread produced it; never on the DSP thread.
class IqBackend {
public:
    virtual ~IqBackend() = default;
    // The writer thread. False: the disk refused a write (the recorder latches writeFailed()).
    virtual bool write(const std::complex<float>* s, std::size_t n) = 0;
    // The writer thread, before the next block: the centre frequency changed. Only SigMF records it.
    virtual void retune(double centreHz) { (void)centreHz; }
    // The writer thread, before the next block: `frames` frames were dropped here because the disk could not keep up. Only SigMF says so (an annotation).
    virtual void gap(std::uint64_t frames) { (void)frames; }
    // The finishing thread, once the take is detached: the headers / metadata. False if they did not reach the disk.
    virtual bool close() = 0;
};

class RecorderWriter;   // the take's writer thread and its queue (core/recorder.cpp)

// The recorder's test seam: a function called, with the byte count, on the thread that is about to hand a block to the disk (the take's writer thread). A test makes it
// sleep to stand in for a disk that answers late. Null in every shipped build; the application never sets it.
void setRecorderWriteHookForTest(void (*hook)(std::size_t bytes));
// wire-a second pass end

class Recorder {
public:
    Recorder();
    ~Recorder();  // stop(): a Recorder leaving scope finalizes its file

    // The FILE* and its buffer are single-owner by nature.
    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    // Opens <directory>/<makeFilename(...)> for the current local time,
    // creating missing directories. Writes + flushes the zero-length header
    // (see crash contract above). False with a reason in `error` if already
    // recording, the rate is unrepresentable in a WAV header, the directory
    // cannot be created, or the file cannot be opened/written. BLOCKS for as
    // long as the disk takes (see "Slow disks"): not for the GUI thread, which
    // goes through gui::RecordStart.
    bool start(RecordKind kind, const std::string& directory,
               double sampleRateHz, std::string& error);

    // The same, with the file named "<namePrefix>_<YYYYMMDD>_<HHMMSS>.wav"
    // instead of makeFilename's. Several patch speakers record at once, each
    // to its own file, so each carries its node in the name (0.99.17). An
    // empty prefix is the plain start() above.
    bool start(RecordKind kind, const std::string& directory, double sampleRateHz,
               std::string& error, const std::string& namePrefix);

    // The sample format of the NEXT take (kRecord* above; 0 = the default for its kind). False, nothing changed, for a value its kind does not have. A take under way is not touched.
    bool setSampleFormat(RecordKind kind, int fmt) {
        if (!validRecordSampleFormat(kind, fmt)) { return false; }
        (kind == RecordKind::BasebandIq ? iqFormat_ : audioFormat_).store(fmt, std::memory_order_relaxed);
        return true;
    }
    int sampleFormat(RecordKind kind) const { return (kind == RecordKind::BasebandIq ? iqFormat_ : audioFormat_).load(std::memory_order_relaxed); }

    // The file the current or most recent take went to; "" before any start.
    std::string path() const;

    // wire-a second pass begin: the container of the NEXT baseband I/Q take (see kIqContainer*); false (unchanged) for a value outside 0..2.
    bool setIqContainer(int c) {
        if (c < kIqContainerWav || c > kIqContainerSigmf) { return false; }
        iqContainer_.store(c, std::memory_order_relaxed);
        return true;
    }
    int iqContainer() const { return iqContainer_.load(std::memory_order_relaxed); }
    // The container of the take under way (or the last one), set when it began.
    int takeContainer() const { return takeContainer_.load(std::memory_order_relaxed); }
    // The radio's centre frequency: the SigMF metadata of a take that starts now opens with it, and a take under way logs a change as a new capture segment. Any thread; the same value twice is ignored.
    void noteCentre(double hz);
    // wire-a second pass end

    // --- start() taken apart (see "Slow disks" above) ------------------------

    // Everything the blocking step needs, by value: the directory to create,
    // the file to create in it and the 44 header bytes to write into it. Built
    // by prepare(); carries no pointer to any Recorder, which is what lets a
    // worker that is still inside the filesystem at quit be abandoned.
    struct OpenRequest {
        RecordKind kind = RecordKind::BasebandIq;
        std::string directory;  // created if missing; "." for "here"
        // Directory + file name: the name the take WANTS (the second it was asked
        // for). The opener creates it exclusively and, when something is there,
        // takes "name-2.wav", "name-3.wav" ... (core/unique_file.hpp); the name it
        // used comes back in OpenedFile::path.
        std::string path;
        std::array<unsigned char, 44> header{};  // zero-length data chunk
        int sampleFormat = 0;                    // the take's kRecord* format (P7)
        int container = 0;                       // wire-a second pass: kIqContainer*
        double sampleRateHz = 0.0;               // (for the containers that write their own header)
        double centreHz = 0.0;
        std::int64_t startUnixNs = 0;
    };

    // A closed-over FILE*: fclose by default, replaceable only so a test can
    // count closes. A function pointer rather than a type so that an OpenedFile
    // is the same type whoever made it.
    using FilePtr = std::unique_ptr<std::FILE, void (*)(std::FILE*)>;
    static void closeFile(std::FILE* f) {
        if (f != nullptr) { std::fclose(f); }
    }

    // A take's file, open, its header written and flushed, and not yet armed.
    // MOVE-ONLY AND SELF-CLEANING: one that is dropped (a take stopped while it
    // was still opening, or a worker abandoned at quit) closes its file, so
    // nothing leaks a handle however the take ends. What it leaves on disk is
    // the same zero-sample WAV that Record followed at once by Stop leaves.
    struct OpenedFile {
        // Declared BEFORE `file` so that it is destroyed AFTER it: the stream
        // is closed (flushed) while its setvbuf buffer is still alive.
        std::vector<char> buffer;
        FilePtr file{nullptr, &Recorder::closeFile};
        std::string path;  // the name ACTUALLY USED (see OpenRequest::path): what begin() keeps
        RecordKind kind = RecordKind::BasebandIq;
        int sampleFormat = 0;
        std::unique_ptr<IqBackend> backend;   // wire-a second pass: a take in RF64 / SigMF has this and no stdio file
        int container = 0;
        double sampleRateHz = 0.0;            // the take's rate: sizes the queue between the feeding thread and the writer (0 = the opener did not say)

        OpenedFile() = default;
        OpenedFile(OpenedFile&&) = default;
        // Closes what it holds BEFORE taking the other's buffer. The defaulted
        // assignment moves members in declaration order, which would free this
        // stream's setvbuf buffer first and fclose the stream into it after.
        OpenedFile& operator=(OpenedFile&& other) noexcept {
            if (this != &other) {
                file.reset();
                buffer = std::move(other.buffer);
                file = std::move(other.file);
                path = std::move(other.path);
                kind = other.kind;
                sampleFormat = other.sampleFormat;
                backend = std::move(other.backend);   // wire-a
                container = other.container;
                sampleRateHz = other.sampleRateHz;
            }
            return *this;
        }
    };

    // A take's file, taken OFF the recorder to be finished somewhere else
    // (0.99.65). stop() patches the header and closes the file, and BOTH wait for
    // the disk: the same slow answer that froze the Record button on its way in
    // freezes the Stop button on its way out. So stop() is two steps, as start()
    // is three:
    //
    //   stopForFinish()   no I/O: marks the recorder stopped and moves the file,
    //                     its stdio buffer and the byte count into a FinishRequest.
    //   finishFile()      THE BLOCKING PART: flush, patch the two size fields,
    //                     close. Static, reads nothing but its argument, so a
    //                     worker that is abandoned at quit touches no recorder.
    //
    // stop() is still the two in a row, for every caller that can wait (the bench,
    // the tests, a size-limit end, which happens on the writing thread). The
    // GUI hands the request to core::RecordFinisher (core/record_finish.hpp).
    //
    // MOVE-ONLY AND SELF-CLEANING, as OpenedFile is: one that is dropped closes
    // its file, which leaves what a crash leaves - the zero-length header the
    // opener flushed (a husk any chunk-walking reader parses).
    struct FinishRequest {
        // Declared BEFORE `file` so that it is destroyed AFTER it: the stream is
        // closed (flushed) while its setvbuf buffer is still alive.
        std::vector<char> buffer;
        FilePtr file{nullptr, &Recorder::closeFile};
        std::uint64_t dataBytes = 0;  // what the header's two size fields must say (a request that holds a writer is patched with what the WRITER put in the file)
        std::unique_ptr<IqBackend> backend;   // wire-a second pass: closed instead of the stdio file
        // 0.99.120: a take's file lives in its writer (core/recorder.cpp), which has a thread and a queue; the finish waits for the queue to be written, then closes.
        std::shared_ptr<RecorderWriter> writer;

        FinishRequest() = default;
        FinishRequest(FinishRequest&&) = default;
        FinishRequest& operator=(FinishRequest&& other) noexcept {
            if (this != &other) {
                file.reset();
                buffer = std::move(other.buffer);
                file = std::move(other.file);
                dataBytes = other.dataBytes;
                backend = std::move(other.backend);   // wire-a
                writer = std::move(other.writer);
            }
            return *this;
        }
        // Something to finish: a file, a container writer or a take's writer.
        bool valid() const { return file != nullptr || backend != nullptr || writer != nullptr; }
    };

    // The blocking step. Called with the request, fills `out` and returns true,
    // or returns false with the reason in `error`. Runs on whatever thread it
    // is given and MUST touch nothing but its arguments.
    using Opener = std::function<bool(const OpenRequest&, OpenedFile&, std::string&)>;

    // Production opener: create_directories, fopen("wb"), setvbuf with the
    // 256 KiB buffer the hot path is budgeted on, then the header written and
    // flushed (the crash contract). Static and stateless on purpose.
    static bool openFile(const OpenRequest& req, OpenedFile& out, std::string& error);

    // Step one. False with the reason in `error` if already recording, or the
    // rate is unrepresentable in a WAV header; otherwise `out` is the request.
    // Does NOT touch the filesystem. The file's timestamp is taken HERE, so a
    // take that waited seconds for its disk is still named for the moment the
    // user asked.
    bool prepare(RecordKind kind, const std::string& directory, double sampleRateHz,
                 const std::string& namePrefix, OpenRequest& out, std::string& error) const;

    // Step three. Arms the recorder on an opened file: counters reset, kind set,
    // recording() true. False (and the file left to the caller, who still owns
    // it) if already recording or `opened` holds no file. Call it only when no
    // write can be in flight (see "Threading"), then install the pipeline tap.
    bool begin(OpenedFile&& opened, std::string& error);

    // How the blocking step is done: openFile unless bound otherwise, and
    // gui::RecordStart copies it to its worker. Replacing it is the seam for
    // slow I/O - a test binds one that sleeps (a slow disk as far as the
    // caller can tell) or fails late. Never called by the application.
    void bindOpener(Opener opener) { opener_ = std::move(opener); }
    Opener opener() const { return opener_; }

    // No-op unless recording the matching kind (wrong-kind and pre-start
    // calls are silently ignored so the DSP loop needs no conditionals).
    // NEVER WAIT FOR THE DISK: a block that does not fit the queue is dropped and counted (droppedFrames()).
    void writeIq(const std::complex<float>* s, std::size_t n);
    void writeAudio(const float* s, std::size_t n);
    // The same for audio that must NOT be dropped and is not the radio's: the replay buffer's pre-roll, written by the control thread between begin() and the
    // pipeline tap (up to 120 s of audio at once). It waits, bounded (10 s), for the writer to make room; a disk that stands still longer than that loses the rest.
    void writeAudioPreRoll(const float* s, std::size_t n);

    // THE LOSS WHEN THE DISK CANNOT KEEP UP, of the take under way or the last one: frames and blocks the queue had no room for. Any thread. 0 on a disk that keeps up.
    std::uint64_t droppedFrames() const { return droppedFrames_.load(std::memory_order_relaxed); }
    std::uint64_t droppedBlocks() const { return droppedBlocks_.load(std::memory_order_relaxed); }
    // The size of the queue of the take under way (or the last), in bytes; 0 before any take. Any thread.
    std::size_t queueBytes() const;
    // The queue a take of this rate and payload frame size gets (a pure function, for the bound the report states).
    static std::size_t queueBytesFor(double rateHz, std::size_t payloadFrameBytes);
    // Waits until the take's writer thread has ended (its queue written, its file closed, and for a take that ended at the size limit its header patched), up to
    // `timeoutMs`. True when it has; false for a take still running. For tests and for a quit that wants the size-limit close to have landed.
    bool waitFinished(int timeoutMs);
    // Test seam: the size in bytes of the queue of the takes that begin afterwards, when not 0.
    static void setQueueBytesForTest(std::size_t bytes);

    // Patches the RIFF/data sizes and closes the file. Idempotent; safe
    // without a prior start(), and a no-op on a take that already ended
    // itself at the size limit. Counters keep their final values until the
    // next start() so the GUI can show "recorded N samples" after the fact.
    // BLOCKS for as long as the disk takes (see FinishRequest): not for the GUI
    // thread, which goes through stopForFinish() and core::RecordFinisher.
    void stop();

    // Step one of stop(): recording() goes false and the file, its buffer and the
    // byte count move into `out`. NO DISK. True when there was a file to finish; a
    // no-op returning false when the recorder was idle or the take had already
    // ended itself at the size limit. Call it only when no write can be in flight,
    // exactly as stop() requires. The counters keep their final values.
    bool stopForFinish(FinishRequest& out);

    // Step two: patch the header and close. Returns whether the header patch
    // reached the file (a false return leaves the zero-length header the opener
    // flushed - a husk, not an unreadable file); the file is closed either way.
    // Reads nothing but `req`. Runs the finish hook first (below).
    static bool finishFile(FinishRequest&& req);

    // Test seam (0.99.65): called by finishFile immediately before it touches the
    // file, with the stream it is about to flush, patch and close - so a test can
    // make the finish as slow as a bad disk, or pull the file out from under it
    // (the handle closed, the device gone). A plain function pointer, null in every
    // shipped build, set only by tests.
    using FinishHook = void (*)(std::FILE* file);
    static void setFinishHookForTest(FinishHook hook);

    bool recording() const;
    RecordKind kind() const;

    // SCREEN LANE S3, G3-10 (docs/multi-radio-records/screen-s3-recplay.md): ROLLOVER. A take that is long can go on into a NEXT FILE with no sample lost: the engine's pass opens the next file on a
    // worker a little before the limit (rolloverWanted() says when) and hands it over with queueNext(); the writing thread then swaps files between two blocks - pointer moves only, no disk
    // work, no wait - and the file it leaves goes to takeRolled() for the finishing worker. A file ends at the first block boundary at or after its limit (a block is at most 16 384 frames); a
    // next file that is not ready in time is not waited for: the take simply goes on in its file (up to the WAV ceiling, which still ends it). Limits: data bytes (0 = none) and frames (0 = none).
    void setRollover(std::uint64_t maxDataBytes, std::uint64_t maxFrames);
    bool rolloverWanted() const;
    void queueNext(OpenedFile&& next);
    bool takeRolled(FinishRequest& out);
    // The next file that was handed over but never used (the take ended first): closed, and its name returned so the empty file can be removed. False when none waits.
    bool takeNextUnused(std::string& path);
    std::uint64_t rolloverCount() const { return rollCount_.load(std::memory_order_relaxed); }

    // Sample frames / data-chunk payload bytes accepted so far. bytesWritten
    // excludes the 44-byte header: it is the amount of signal captured, which
    // is the number a recording UI wants.
    std::uint64_t samplesWritten() const;
    std::uint64_t bytesWritten() const;

    // True once nothing more is reaching the file: the disk refused a write
    // (full, removed, or gone read-only), or the data chunk hit its 4 GiB
    // ceiling. Read by the status column so a frozen MB counter is explained
    // rather than left for the user to notice. Cleared by the next start().
    //
    // The two causes differ in what follows, and a UI with a sentence for
    // each must ask sizeLimitReached() FIRST, because this flag is set for
    // both: a refused write leaves the take "on" until stop() is called,
    // while the ceiling has already ended and finalized it.
    bool writeFailed() const;

    // True once this take ended by filling the data chunk. Nothing was lost
    // when this is seen: the header is patched, the file is closed and
    // recording() is already false — the recording simply reached the length
    // a 32-bit RIFF size field can describe. Cleared by the next start().
    bool sizeLimitReached() const { return sizeLimit_.load(std::memory_order_acquire); }

    // How long the current take has been running, in seconds, and for a take
    // that has ended the length it had when it ended (stop(), the size limit);
    // 0 before any take has started. From the STEADY clock, stamped by start()
    // and by the finalising of the file - the same clock for the whole take,
    // and nobody's frame clock: any thread may read it (the engine API's
    // RECORDINGS list does, live, like bytesWritten()). Two atomic stores a
    // take and nothing on the sample path.
    double elapsedSeconds() const;

    // Pure and testable: "iq_20260815_143059_2000000Hz.wav",
    // "audio_20260815_143059_48000Hz.wav". The rate is rounded to the
    // nearest integer Hz (WAV itself stores an integer rate anyway).
    static std::string makeFilename(RecordKind kind, double sampleRateHz,
                                    std::tm localTime);

    // TEST HOOK. What happens at the data-chunk ceiling cannot be staged the
    // honest way — nothing in ctest is going to write 4 GiB to find out — so
    // this moves the ceiling down to a handful of bytes and the same room
    // arithmetic and the same end-of-take path run over a few frames. Call it
    // before start(); lowering it under a take already in progress underflows
    // the room subtraction. Never called by the application.
    void setMaxDataBytesForTest(std::uint64_t bytes);
    // wire-a second pass: the size at which an RF64-container take promotes its header, lowered so a test proves the promotion without writing 4 GiB (0 = the format's own limit). Applies to takes OPENED afterwards.
    static void setRf64PlainLimitForTest(std::uint64_t bytes);

private:
    // The writer thread has seen the disk refuse a write: the counters are brought down to what it really took and writeFailed_ latches, so a dead disk is not
    // fed once per block forever. True when the take has failed.
    bool noteDiskFailure(RecorderWriter& w);
    // A block the queue had no room for: counted (and, for a container that can say so, remembered as a gap to be marked before the next block).
    void noteDropped(std::size_t frames);
    void writeAudioImpl(const float* s, std::size_t n, bool waitForRoom);

    // Hand the file to the writer to patch and close: the two steps in a row, on the calling thread, which waits for the queue to be written. Shared by stop().
    void finalizeFile();
    // The recorder's half of stopForFinish: the take's writer and the byte count into `out`. No disk, no wait. False when there is no take.
    bool detachFile(FinishRequest& out);

    // The data chunk is full: end the take (the writer closes the file, a moment later, on its own thread).
    void endAtSizeLimit();

    // wire-a second pass begin: the container of the next / the current take, and the live backend of a take in RF64 or SigMF (file_ is null then)
    std::atomic<int> iqContainer_{0};
    std::atomic<int> takeContainer_{0};
    std::atomic<double> centreHz_{0.0};
    std::atomic<double> pendingCentre_{0.0};
    std::atomic<bool> centreDirty_{false};
    // wire-a second pass end
    std::atomic<RecordKind> kind_{RecordKind::BasebandIq};
    std::atomic<int> iqFormat_{0};           // P7: the format the next baseband I/Q take starts with
    std::atomic<int> audioFormat_{0};        // and the next audio take
    std::atomic<int> takeFormat_{0};         // the format of the take under way (set by begin())
    std::atomic<std::size_t> frameBytes_{8}; // its frame size (set by begin())
    std::atomic<bool> recording_{false};
    std::atomic<std::uint64_t> frames_{0};
    std::atomic<std::uint64_t> dataBytes_{0};
    // Atomic because the DSP thread latches it and the GUI thread reads it
    // through writeFailed() to say so on the RECORDER card.
    std::atomic<std::uint64_t> rollBytes_{0}, rollFrames_{0}, rollCount_{0};   // screen lane S3
    std::atomic<bool> nextReady_{false};
    // Guards cur_, nextWriter_, nextPath_ and rolled_ against the readers on other threads (the status getters) and the control thread (queueNext, takeRolled);
    // the feeding thread only ever TRIES it (rotate), so it never waits for any of them.
    mutable std::mutex rollMu_;
    std::shared_ptr<RecorderWriter> cur_;         // the writer of the take under way, or of the last one (its counters and flags stay readable until the next begin())
    RecorderWriter* w_ = nullptr;                 // the feeding thread's own pointer to cur_ while a take is under way; null otherwise
    std::shared_ptr<RecorderWriter> nextWriter_;  // the next file of a rolling take, opened and waiting
    std::string nextPath_;
    std::vector<FinishRequest> rolled_;
    bool rollDue() const;
    void rotate();   // the feeding thread: swap to nextWriter_ when one is ready (pointer moves only)
    std::atomic<std::uint64_t> droppedFrames_{0}, droppedBlocks_{0};
    std::uint64_t pendingGap_ = 0;                // the feeding thread's: frames dropped since the last block that was queued
    std::atomic<bool> writeFailed_{false};
    // Same reason, and the discriminator between the two ways a take stops
    // taking — see writeFailed()/sizeLimitReached().
    std::atomic<bool> sizeLimit_{false};
    // The take's stamps on the steady clock, in nanoseconds since its epoch
    // (never 0 once set): start() writes the first and clears the second
    // BEFORE recording_ goes true; finalizeFile() writes the second, once, when
    // it closes the file. See elapsedSeconds().
    std::atomic<std::int64_t> startedNs_{0};
    std::atomic<std::int64_t> endedNs_{0};
    // The data-chunk ceiling in bytes: kMaxDataBytes (just under 4 GiB) in
    // the product, and only setMaxDataBytesForTest ever moves it. Plain
    // rather than atomic because nothing changes it while a take runs.
    std::uint64_t maxDataBytes_;
    std::string path_;                   // set by start(), on the caller's thread
    Opener opener_;                      // the blocking step; see bindOpener()
};

// wire-a second pass: opens the RF64 or SigMF file of a take on the opener's worker (core/recorder_containers.cpp). The name is reserved exclusively first, like a WAV take's.
bool openIqContainer(const Recorder::OpenRequest& req, Recorder::OpenedFile& out, std::string& error);

}  // namespace cascade::core
