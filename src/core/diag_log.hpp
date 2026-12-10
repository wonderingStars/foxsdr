// diag_log.hpp - the rotating application log, and the in-memory ring the
// crash and hang reports are flushed from.
//
// WHY A RING AS WELL AS A FILE. The state leading up to a fault identifies it
// far more often than the faulting frame does: "opened the B200, set 2.4 Msps,
// started the ADS-B plugin, CAT client connected" is a reproduction; a return
// address in ucrtbase is not. The file is what a user can find and send; the
// ring is what a report can carry WITHOUT touching the file, which matters
// because the file is written through the CRT (buffers, locks, heap) and a
// crash handler that touched any of those could deadlock or fault again.
//
// WHY THE RING IS FIXED STORAGE. Every line lives in a preallocated
// char[kRingLines][kLineBytes] block that exists from the first call onwards.
// Copying it out at crash time is a memcpy from memory that was never
// allocated on the failing heap, so it cannot fail because the heap is
// corrupt - which is precisely the state a crash handler runs in.
//
// WHY THE CRASH-PATH READER TAKES NO LOCK. copyRingRaw() deliberately does
// not acquire ringMutex_. A crash can happen while a *different* thread holds it,
// and a handler that blocked there would hang the process instead of
// reporting it - turning a crash into the one thing worse than a crash, a
// hang with no report. The cost is bounded and known: at most ONE line can be
// observed half-written, and it is the newest one. A torn last line is an
// acceptable price for a report that always arrives; a deadlock is not.
// (Unchanged by 0.99.65: tests/test_diag_log_lock.cpp calls it with a file write
// parked, and tests/test_diagnostics.cpp holds its output.)
//
// TWO LOCKS, NOT ONE (0.99.65). The ring and the file each have a mutex.
//
//   ringMutex_  guards the ring's writers and ringSnapshot(), and the two facts
//               the Diagnostics panel asks every frame (fileEnabled(), filePath()).
//               It is held for a memcpy and never across I/O.
//   fileMutex_  guards the file: the append, the flush, the rotation and
//               configure(). It is held across I/O, which is the point of it.
//
// write() copies the line into the ring under ringMutex_, RELEASES it, and then
// hands the line to the file's WRITER (below).
//
// THE FILE IS WRITTEN BY A THREAD OF ITS OWN (0.99.118; docs/DIAGNOSTICS.md, "The
// window does no disk work", options B and C of the audit, taken now). Until
// 0.99.117 every line was written and flushed on the CALLER's thread, under
// fileMutex_: a once-a-minute log line on the window thread waited 6.4 s for a
// disk (freeze report, DiagLog::write), and so could the engine's control thread.
// Now write() puts the line in the ring and in a bounded queue (kFileQueueLines
// lines) and returns; ONE writer thread takes the lines in order, appends and
// flushes each (the flush per line stays - on the writer), and does the rotation.
//   * A caller never waits for the disk. When the disk is so slow that the queue
//     is full the OLDEST queued line is dropped and counted, and the writer says
//     how many, once, in the file and in the ring ("N log lines were not written
//     to the file"). The ring is never short of a line: it is filled first.
//   * NOTHING IS LOST AT A CRASH OR A FREEZE REPORT: both read the ring (copyRingRaw,
//     ringSnapshot), which has every line the moment write() returns. The file
//     catches up within microseconds on a healthy disk; flushFile() waits for it,
//     the normal exit and configure() call it, and the crash handler and the
//     shutdown guard call waitForFileWrites() (atomics only) before they end the
//     process, so the file holds what the report holds.
//   * A reader of the file straight after logging calls flushFile() first.
//
// WHAT THE FILE'S LINE ORDER MEANS. It is the order in which callers reached the
// queue. For one thread that is the order it logged in. For two threads that race
// it can differ from the ring's order, which is the order they reached ringMutex_:
// a line already in the ring may reach the file after a line that entered the ring
// later. What holds either way: every line is whole, none is lost (but for the
// counted drop above), none is duplicated, and each thread's own lines are in the
// order it wrote them. Lines carry their time, so a reader that wants the
// cross-thread order sorts by it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_DIAG_LOG_HPP
#define CASCADE_CORE_DIAG_LOG_HPP

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/stall_context.hpp"

namespace cascade::core {

// %LOCALAPPDATA%/FoxSDR on Windows (the same per-user tree the plugin
// directory already lives in - LOCALAPPDATA, not APPDATA, because none of
// this should follow a roaming profile onto another machine), the XDG state
// directory elsewhere. Empty only when the environment has no usable base,
// which disables every on-disk part of diagnostics rather than scattering
// files into the current directory.
std::string diagBaseDir();

// <diagBaseDir()>/crashes and <diagBaseDir()>/logs. Neither is created by
// these functions; the owner of the feature creates them once, on the healthy
// start-up path, so that no fault path ever has to.
std::string diagCrashDir();
std::string diagLogDir();

class DiagLog {
public:
    // 256 lines of 192 bytes is 48 KiB resident, and 256 lines is roughly the
    // last few minutes of a normal session's events (this log records state
    // changes, not frames). Both are compile-time constants so the ring is a
    // plain array with no allocation anywhere in its lifetime.
    //
    // THE WIDTH IS A BUDGET, NOT A CONVENIENCE: a full ring plus the two
    // history sections must fit the problem report's 64 KiB diagnostics cap
    // (problem_report.hpp, agreed with the site; tests/test_diag_history.cpp
    // holds it to the byte). A line that needs more than 191 characters is
    // written as two lines (airspy_source.cpp's stream line, the SDRplay
    // stream-health line's service-gap tail since 0.99.85), never by widening
    // this - a line at the width is CUT, and the upload scrub then masks every
    // number on it, which is how 0.99.84's "service gaps N" reached its author
    // as "service gaps #" (GitHub issue 6).
    static constexpr int kRingLines = 256;
    static constexpr int kLineBytes = 192;  // including the terminating NUL
    // What a message is formatted into before it is cut to kLineBytes: whole, so that a sound device's name is masked and not cut in half.
    static constexpr int kFormatBytes = 1024;

    // Rotation. 1 MiB per file and three files kept: enough that a fault an
    // hour into a session still has its start-up in the log, bounded enough
    // that a user's profile never grows a log they did not ask for.
    //
    // kKeptFiles COUNTS THE LIVE FILE: 3 means foxsdr.log, foxsdr.1.log and
    // foxsdr.2.log - at most ~3 MiB, and never a foxsdr.3.log. The count is
    // asserted after three rotations in tests/test_diagnostics.cpp, because an
    // off-by-one in the shift loop keeps a fourth file and the first two
    // rotations look identical either way.
    static constexpr std::size_t kRotateBytes = 1024u * 1024u;
    static constexpr int kKeptFiles = 3;

    static DiagLog& instance();

    // `dir` empty or `enabled` false DISABLES the file entirely: no directory
    // is created, no file is opened, nothing is written to disk. The ring
    // keeps running either way - it never leaves the process unless the user
    // presses Copy diagnostics, so there is nothing to consent to, and a user
    // who turns diagnostics on mid-session should not have to reproduce the
    // fault before the log has anything in it.
    void configure(const std::string& dir, bool enabled);

    bool fileEnabled() const;
    std::string filePath() const;  // empty when the file is disabled

    void write(const char* level, const char* msg);

    // The same line for a caller that must not wait behind the file: the freeze watchdog, while it writes a report about a thread that may be the one stuck inside a
    // write to a slow disk. Since 0.99.118 write() itself never waits for the disk, so this is the same call; it is kept for the callers that name the rule.
    void writeWithoutWaitingForFile(const char* level, const char* msg);

    // THE FILE'S QUEUE. Lines handed to the writer and not yet on disk wait in a bounded queue of this many lines (192 bytes each: about 200 KiB, taken when the file is first turned on).
    static constexpr int kFileQueueLines = 1024;

    // Waits until every line queued so far has been written (or dropped), at most `maxMs` milliseconds. True when the queue is empty and the writer is idle; false when the
    // wait ran out (a slow or stuck disk). Never called from a path that must not wait: it is for a reader of the file, the normal exit and configure().
    bool flushFile(int maxMs);

    // THE FAULT PATH'S VERSION: no lock, no allocation, no CRT formatting; sleeps in 1 ms steps for at most `maxMs` milliseconds until the writer has taken every line queued up
    // to the call. For the crash handler and the shutdown guard, just before they end the process, so the file holds what the report holds. Returns at once when nothing is queued.
    void waitForFileWrites(unsigned maxMs) const noexcept;

    // How many lines were dropped from the queue (never written to the file) since the process started: tests, and the line that says so.
    std::uint64_t droppedFileLines() const { return dropped_.load(std::memory_order_relaxed); }

    // printf-style. Anything longer than kLineBytes-1 is TRUNCATED rather
    // than allocated for: a log line is a diagnostic, not a data channel.
    void writef(const char* level, const char* fmt, ...);

    // Oldest first, newest last, at most kRingLines entries. Normal-path
    // reader: takes the lock, allocates, and is used by Copy diagnostics.
    std::vector<std::string> ringSnapshot() const;

    // THE RING AND THE RULE "NOTHING FROM A SWITCHED-OFF PERIOD IS EVER SENT" (0.99.115, brief 79). The ring keeps running whatever the switches say (it
    // is the person's own, for Copy diagnostics), so a report built from it would carry lines written while its family's switch was OFF. A report of a family
    // therefore reads the ring through its FLOOR: only the lines written since that family's switch was last turned ON (or off: the floor moves at both edges).
    // Usage: the radio failure report. Diagnostics: crash, freeze and issue reports (copyRingRaw, the crash path's reader, honours this floor too).
    enum class ReportFamily : int { Usage = 0, Diagnostics = 1 };
    void markReportFloor(ReportFamily family);
    std::vector<std::string> ringSnapshotFor(ReportFamily family) const;

    // Total lines ever written, including the ones the ring has dropped.
    // A report that says "last 256 of 4011 lines" is honest about what it is
    // not carrying.
    std::uint64_t linesWritten() const;

    // CRASH-PATH READER. No lock, no allocation, no CRT: copies the ring into
    // `out` as NUL-terminated lines separated by '\n' and returns the number
    // of bytes written (never more than cap, always NUL-terminated when
    // cap > 0). See the header comment for the torn-line trade.
    std::size_t copyRingRaw(char* out, std::size_t cap) const;

    // Test hook: empties the ring and forgets the file. Never called by the
    // application.
    void resetForTest();

    // Test hook: holds the FILE's lock, the one a write waiting on a slow disk
    // holds, for as long as the returned lock lives - which is what a write stuck
    // behind a slow disk looks like to every OTHER thread that wants to log.
    // Exists so a test can prove that a thread which must never wait (a vendor
    // driver's stream callback, tests/test_sdrplay_stall.cpp) does not wait on the
    // log. Never called by the application.
    std::unique_lock<stall::TaggedMutex> lockForTest() { return std::unique_lock<stall::TaggedMutex>(fileMutex_); }

    // Test seam (0.99.65): called with each line the file is about to take, from
    // INSIDE the file append, so a test can park a write exactly where a slow disk
    // would hold it. A plain function pointer, null in every shipped build and set
    // only by tests.
    using FileHook = void (*)(const char* line, std::size_t len);
    static void setFileHookForTest(FileHook hook);

private:
    DiagLog() = default;

    void appendToFileLocked(const char* line, std::size_t len);
    void rotateIfNeededLocked(std::size_t incoming);
    // write()'s two halves in one place: the line is formatted and put in the ring, then handed to the file's writer.
    void writeLine(const char* level, const char* msg, bool waitForFile);
    void pushRing(const char* line, std::size_t len);
    // The file's writer: started (once) by configure() when the file is turned on, never joined (the log is leaked on purpose).
    void startWriterLocked();
    void writerMain();
    // False when the writer is not running (its thread could not be made): the caller then writes the line itself, as it did before 0.99.118.
    bool enqueueForFile(const char* line, std::size_t len);
    void writeDroppedNote(std::uint64_t n);

    // The ring's lock and the file's lock (see "TWO LOCKS" above). Lock order,
    // where both are needed (configure, resetForTest): fileMutex_ first, then
    // ringMutex_. write() never holds both.
    mutable std::mutex ringMutex_;
    mutable stall::TaggedMutex fileMutex_{"diag-log-file"};   // tagged: a freeze report names who holds it (core/stall_context.hpp)

    // Under fileMutex_:
    std::string dir_;
    std::string path_;
    bool enabled_ = false;
    std::FILE* fp_ = nullptr;
    std::size_t fileBytes_ = 0;

    // The same facts as enabled_ and path_, published for the readers that must
    // not wait for the file: fileEnabled() reads the flag, filePath() copies the
    // string under ringMutex_. Written by configure() and resetForTest() after
    // their file work is done.
    std::atomic<bool> fileEnabledFlag_{false};
    std::string publishedPath_;

    // THE QUEUE FOR THE FILE'S WRITER. queueMutex_ is a leaf lock held for a memcpy and never across I/O or another lock: a caller waits at most for another caller's memcpy.
    struct QueuedLine {
        std::uint16_t len = 0;
        char text[kLineBytes] = {};
    };
    std::mutex queueMutex_;
    std::condition_variable queueCv_;   // the writer waits here for a line
    std::condition_variable idleCv_;    // flushFile() waits here for an empty queue and an idle writer
    std::unique_ptr<QueuedLine[]> queue_;
    int qHead_ = 0;
    int qCount_ = 0;
    bool writing_ = false;              // the writer holds a line it has taken off the queue and not yet appended
    bool writerStarted_ = false;
    std::uint64_t dropPending_ = 0;     // dropped since the last note
    std::atomic<std::uint64_t> dropped_{0};
    // Lines accepted into the queue, and lines the writer has finished with (appended, or dropped, or discarded by a reset): atomics, so waitForFileWrites reads them with no lock.
    std::atomic<std::uint64_t> queued_{0};
    std::atomic<std::uint64_t> done_{0};

    // ATOMIC because copyRingRaw reads them WITHOUT the lock (see the header
    // comment). Plain ints here would be a data race in the letter as well as
    // the spirit, and the compiler would be within its rights to keep one of
    // them in a register across the crash handler's read. `next_` is the slot
    // the NEXT line goes into, so the oldest surviving line is at
    // next_ - min(written_, kRingLines).
    std::atomic<std::uint64_t> written_{0};
    std::atomic<int> next_{0};
    char ring_[kRingLines][kLineBytes] = {};
};

// Convenience wrappers so call sites read as prose. Every one of these is a
// no-op beyond the ring when the file is disabled.
void diagLogf(const char* fmt, ...);
void diagWarnf(const char* fmt, ...);

// Seconds since this process started. Read from the tick counter against a
// value captured during static initialisation, so the fault path can call it:
// no CRT, no lock, no allocation. A report that says "45 s in" and one that
// says "3 h in" describe different bugs at the same address.
std::uint64_t processUptimeSec();

// ---------------------------------------------------------------------------
// Lines from code that is not ours: the SoapySDR logger and vendor stderr
// ---------------------------------------------------------------------------
//
// WHY THESE ARE RATE-LIMITED. A radio driver that has lost its device says so
// on every failed read, which at 2.4 Msps is hundreds of identical lines a
// second. Recorded verbatim they would push every state-change line - the
// rate set, the plugin opened, the retune - out of the ring in a few seconds,
// and the report would carry the symptom 256 times and the cause not at all.
// The limit is per second, and the lines it dropped are COUNTED and said, so
// a reader knows the driver was shouting and how loudly.
class LineRateLimiter {
public:
    explicit LineRateLimiter(unsigned perSecond = kDefaultPerSecond) : limit_(perSecond) {}

    static constexpr unsigned kDefaultPerSecond = 20;

    // True when the line may be logged. `suppressedOut` receives the number of
    // lines dropped in an EARLIER second that has not yet been reported, and
    // is zero otherwise: the caller logs "N more lines suppressed" once, before
    // the line it was called about. Reported at most once per second because a
    // new second is the only thing that resets the count.
    bool admit(std::uint64_t nowMs, std::uint64_t& suppressedOut);

private:
    unsigned limit_;
    std::uint64_t window_ = ~0ull;  // nowMs / 1000 of the current second
    unsigned count_ = 0;
    std::uint64_t suppressed_ = 0;
};

// A vendor line, made safe to keep. Serial numbers are stripped ("serial=X",
// "Serial: X", "SN: X", "AIRSPY_SN:X") and every digit in a line that
// mentions a frequency, tuning or hertz is masked, because PRIVACY.md
// promises that no report ever carries what somebody was listening to, and a
// driver's "Setting center freq: N" is exactly that. Sample rates and error
// codes on other lines pass untouched. Pure: tested directly in
// tests/test_vendor_lines.cpp.
std::string scrubVendorLine(const std::string& line);

// A log line, made safe to LEAVE THE MACHINE. Applied to every line - ours,
// a driver's, a plugin host's - at the one point each upload is assembled
// (crash_upload.cpp's payload, diag_report.cpp's bundle), because a rule that
// relies on every call site remembering it has already failed once: until
// 0.99.33 only driver lines were scrubbed, and the application's own
// "asked for 433.917000 MHz" went out verbatim.
//
// The rule, in order (tests/test_upload_scrub.cpp holds each part):
//   1. a leading "HH:MM:SS.mmm" stamp is kept as it is;
//   2. serial numbers become <stripped>: after the word "serial" (and keys it
//      starts, "serial_number=", udev's "ID_SERIAL_SHORT="), after a key
//      "SN:", "S/N:", "AIRSPY_SN:", after SoapySDR's "<product> :: ", and the
//      instance segment of a Windows USB device id ("USB\VID_x&PID_y\<this>",
//      "\\?\usb#vid_x&pid_y#<this>#{guid}");
//   3. the account name in a path (\Users\X\, /home/X/, /Users/X/) becomes
//      <user>;
//   4. network addresses and host names become <host>, a port after one
//      kept (0.99.59): every IPv4 literal (four octets of 0-255, so a
//      three-part version or "10.0.22631.4317" is not one, and neither is a
//      dotted quad glued to a word - "FoxSDR_1.99.58.0_x64" - or after a
//      version word - "version 1.99.58.0"), every IPv6 literal, the
//      authority after a URL scheme ("tcp://", "rtsp://", "http(s)://", a
//      user name and password with it), the value after "ip:", "host=",
//      "hostname=", "remote=", "rtltcp=", "server=", "uri=", "addr=",
//      "address=", a dotted name or a name with a port after " at ", " to "
//      or " from ", a double-quoted dotted name or anything double-quoted
//      after the word "host", a name under a local-network suffix (".local",
//      ".lan", ".home", ".internal"...) anywhere, and the machine in a
//      Windows network path ("\\NAS\share"). This machine itself (127.x,
//      0.0.0.0, ::1, localhost) is kept;
//   5. the number of a serial port becomes '#' (0.99.59): "COM5" and
//      "\\.\COM12" read "COM#", "/dev/ttyUSB0" reads "/dev/ttyUSB#" - that a
//      port was tried, opened or refused is kept, which number this machine
//      gave it is not;
//   6. anything in single quotes - the names users type for patch nodes,
//      speakers, presets - becomes '<name>' (a quoted USB hardware id is
//      kept, its instance segment already stripped);
//   7. inside parentheses, a possessive word ("Alice's" in "Headset (Alice's
//      AirPods Pro)") becomes <name>'s - the make and model that follow are
//      kept, because a device-friendly-name string handed back by the
//      operating system is frequently a Bluetooth or paired-phone label a
//      person chose, never something this application generated;
//   8. on a line that mentions hertz, a frequency, tuning, a centre, the VFO,
//      a range, an offset, a carrier, a preset, transmitting or keying, or
//      "asked for"/"answered" - and on a line cut off at the ring's width -
//      EVERY free-standing number becomes '#', except a number with a sample
//      rate, time, level, size or count unit (S/s, Msps, ms, dB, bytes,
//      tunes...), a hex number, a small negative error code, or a number
//      after "firmware", "version", "id", "tuner", "error", "code"...; a
//      number with a hertz unit is masked whatever else is true of it, and
//      a number glued to a word (B200, R820T, v1.0.0) is part of a name;
//   9. any run of '#' becomes a single '#', so a masked frequency does not
//      say how many digits it had.
// A line with none of these in it is returned byte for byte.
std::string scrubUploadLine(const std::string& line);

// A SOUND DEVICE'S NAME IS NEVER WRITTEN TO THE LOG AND NEVER SENT. The name is the operating system's and is often a person's ("Anna's AirPods"), and the
// sound card source's failure sentences quote it, for the line on screen. Whatever learns a device's name says it here, once, and from then on BOTH the log
// writer (every line, before it is cut to length) and the upload scrub above (every report's reason and log lines) put kSoundDeviceMask where it stood -
// in any sentence, whoever wrote it, so a new error text or a new log line cannot carry it out. The screen is not touched.
//
// A name in double quotes is always masked. Outside quotes it is masked where it stands as a whole word or phrase, unless it is only a word of the sound
// system ("default", "pulse", "Microphone") or shorter than three characters, which are nobody's name and would mask ordinary text.
inline constexpr const char* kSoundDeviceMask = "<sound device>";
void noteSoundDeviceName(const std::string& name);
std::string maskSoundDeviceNames(const std::string& text);

// THE ENTRY POINT the upload assemblers call: every line through
// scrubUploadLine, and libusb's info/debug lines that LIST the machine's USB
// devices ("no DeviceInterfaceGUID registered for 'USB\VID_046D&PID_C336...'")
// left out entirely - they inventory the keyboard and mouse, not the radio. A
// run of them becomes one line saying how many were left out.
std::vector<std::string> scrubUploadLog(const std::vector<std::string>& lines);

// THE SAME, KEEPING THE NAMES THE REPORT ALREADY LISTS (0.99.44, GitHub issue
// 5). `inventory` is the report's own plugin list, "name version" per entry,
// exactly as its context block prints it unscrubbed ("plugin: 406 MHz
// Beacons 1.0.0"). Each entry, and its name without the version, is left
// intact wherever it appears in a line - protected by a token before the
// masking rule runs, so it survives whether or not the line is judged to
// mention a frequency - so "plugin: loaded 406 MHz Beacons 1.0.0" is no
// longer turned into "plugin: loaded # MHz Beacons #". WHETHER THE LINE
// MENTIONS A FREQUENCY is judged from the line AS WRITTEN, kept name and all
// (0.99.44 repair): a name that itself reads like one ("406 MHz Beacons")
// still marks its line as frequency-bearing for every OTHER number on it, so
// a plugin's own name can never smuggle a genuine, unlabelled frequency past
// the mask just by sharing a line with it. Every other number on the line is
// judged exactly as before: a frequency beside a plugin's name is still
// masked. An entry with no letter in it, or shorter than three characters, is
// never kept - a bare number is not a name.
std::vector<std::string> scrubUploadLog(const std::vector<std::string>& lines,
                                        const std::vector<std::string>& inventory);

// A PATH made safe to show outside the machine - the bundle's `log-path` and
// `crash-dir`. The base directory is written as the variable it came from
// ("%LOCALAPPDATA%\FoxSDR\logs/foxsdr.log", "$HOME/.local/state/foxsdr/..."),
// which removes the account name wherever the profile lives; anything else
// (a FOXSDR_DIAG_DIR override) keeps its shape with the account name after
// \Users\, /home/ or /Users/ masked as <user>. A real bundle pasted into a bug
// report in 0.99.32 read "C:\Users\Utente\AppData\Local\FoxSDR\logs/...".
std::string scrubUploadPath(const std::string& path);

// THE ACCOUNT-NAME MASK ALONE, exposed for core/problem_report.cpp's
// belt-and-braces pass over a WHOLE bundle of text (the "REPORT A BUG /
// DISLIKE" page's attached diagnostics log) rather than one line or one path
// at a time. This is exactly step 3 of scrubUploadLine() and the second half
// of scrubUploadPath() - \Users\, /users/ and /home/ segments (case-
// insensitive, either slash) become <user> - run once over text that has
// already been through both of those, which is harmless (the rule cannot
// un-mask an already-masked path) and catches anything a future context
// field might ever add that neither of those two call sites sees. Does NOT
// touch any other occurrence of the same name elsewhere in a path: only the
// segment immediately after one of those three keys is a profile directory,
// and a name appearing again later (a build path, a project folder) is not
// masked, because this function has no way to know it is the same person.
std::string maskAccountNames(const std::string& text);

// STDERR CAPTURE (Windows only; elsewhere returns false and changes nothing).
//
// librtlsdr, libusb and UHD print their warnings with fprintf(stderr, ...),
// which in a windowed session goes nowhere and in a console session goes to
// a window nobody is looking at when the fault is reported a week later. This
// replaces the process's stderr with a pipe and logs every line read from it
// as "vendor: <line>" through the ring and the file, so a report carries what
// the driver said.
//
// It is only installed for an interactive session (main.cpp decides), and
// only when nobody is watching stderr: a pipe or a file, or a console this
// process is the ONLY thing attached to (what a Start Menu launch had until
// 0.99.69; it has no console now, core/console_owner.hpp). A developer running from a terminal keeps their stderr.
// `evenIfConsole` overrides that rule for the test, which runs under ctest
// (a pipe) and from a terminal (a console) and must behave the same in both.
//
// Safe to call more than once: the second call returns the first's answer and
// installs nothing.
//
// THE LOOP GUARD. DiagLog itself writes a file and the ring and never
// stderr, so nothing it does can come back through the pipe. The one place
// this application still writes to stderr on purpose - the crash handler's
// attribution line - writes to originalStderrHandle() while the capture is
// on, so it reaches whatever stderr was before, not the log.
bool installStderrCapture(bool evenIfConsole = false);

// THE LAST WORDS (field report 6CCFD0C0E58FC30C, 0.99.109). A Rust panic inside the Slint
// library prints its message to stderr and then fast-fails the process (abort): the pipe
// above is drained by a thread inside the dying process, and the message never reached the
// log. With Diagnostics on, the capture therefore makes stderr a WRITE-THROUGH FILE in the log
// folder instead of a pipe - `stderr-<process id>.txt`, opened for append only, replaced at
// each start, kept to kStderrFileMaxBytes (the thread that reads it for the log also empties it
// once it has been read to the end past that size) - and the same thread turns it into
// `vendor:` lines exactly as the pipe's reader did. A file survives the process that wrote it,
// so the sentinel (core/sentinel.hpp), a second process, can read what the dying one printed.
// With Diagnostics off, or when the file cannot be made, the pipe is used as before.
inline constexpr std::size_t kStderrFileMaxBytes = 256u * 1024u;
// What the sentinel carries into its report: the last kStderrTailMaxLines lines (of at most
// kStderrTailLineChars characters each; a longer one is wrapped), read from at most the last
// kStderrTailReadBytes of the file.
inline constexpr std::size_t kStderrTailMaxLines = 40;
inline constexpr std::size_t kStderrTailLineChars = 170;
inline constexpr std::size_t kStderrTailReadBytes = 16u * 1024u;
std::string stderrFileName(unsigned long processId);   // "stderr-<id>.txt"
// The scrubbed tail of that file for the process `processId`, oldest line first, each as a
// report log line starting "stderr: ". EVERY line goes through scrubVendorLine and then
// scrubUploadLine - the rules a driver's line and a log line already get - and control and
// non-ASCII characters become '?'. Empty when the file is missing or empty. Platform-neutral
// (it only reads).
// A Rust panic location keeps its position and the LIBRARY-RELATIVE part of its file ("...\registry\src\<index>\crate-1.0\src\a.rs:47:5" becomes "crate-1.0/src/a.rs:47:5");
// any other path becomes "<path>:47:5" (see diag_log.cpp; the privacy page's "no file names" sentence needs the owner's word before this ships).
std::string keepPanicLocations(const std::string& line);
std::vector<std::string> readStderrTailForReport(const std::string& logDir, unsigned long processId,
                                                 std::size_t maxLines = kStderrTailMaxLines);
bool stderrCaptureActive();
// The stderr HANDLE the process had before the capture replaced it, or
// nullptr when the capture is not active. Windows only.
void* originalStderrHandle();
// "Is a person reading fd 2": a console (character device) that some other
// process - the shell - is also attached to. Exposed for the test.
bool stderrIsWatchedConsole();

}  // namespace cascade::core

#endif  // CASCADE_CORE_DIAG_LOG_HPP
