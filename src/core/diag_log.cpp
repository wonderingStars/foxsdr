// See diag_log.hpp for why the ring exists as well as the file, why the ring
// is fixed storage, and why the crash-path reader takes no lock.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/diag_log.hpp"
#include "core/radio_report.hpp"
#include "core/thread_beats.hpp"
#include "core/utf8_text.hpp"

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <windows.h>

#include <fcntl.h>
#include <io.h>
#endif

namespace cascade::core {

namespace {

// Captured during static initialisation, which is as close to process start
// as C++ gets, so processUptimeSec() is a subtraction and nothing else - the
// crash handler calls it with the heap and the CRT already suspect.
#if defined(_WIN32)
const unsigned long long g_startTick = ::GetTickCount64();
#else
const std::chrono::steady_clock::time_point g_startTime = std::chrono::steady_clock::now();
#endif

// The environment override, honoured by every part of the diagnostics tree.
// It is what keeps the tests out of the user's real %LOCALAPPDATA%\FoxSDR -
// the same discipline CASCADE_CONFIG_TEST applies to the config file.
const char* diagDirOverride() {
    const char* v = std::getenv("FOXSDR_DIAG_DIR");
    return (v != nullptr && *v != '\0') ? v : nullptr;
}

// "12:34:56.789 " - local wall time, milliseconds, no date. The date is in
// the file name and in the report header; repeating it on 4000 lines would
// cost a fifth of the ring for nothing.
int formatStamp(char* out, std::size_t cap) {
#if defined(_WIN32)
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    return std::snprintf(out, cap, "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond,
                         st.wMilliseconds);
#else
    const std::time_t t = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&t, &tmv);
    return std::snprintf(out, cap, "%02d:%02d:%02d.000", tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
#endif
}

}  // namespace

std::string diagBaseDir() {
    if (const char* over = diagDirOverride()) { return std::string(over); }
#if defined(_WIN32)
    // LOCALAPPDATA, not APPDATA: a log and a crash dump describe THIS machine
    // and must not follow a roaming profile onto another one.
    const char* local = std::getenv("LOCALAPPDATA");
    if (local == nullptr || *local == '\0') { return std::string(); }
    return std::string(local) + "\\FoxSDR";
#else
    if (const char* xdg = std::getenv("XDG_STATE_HOME")) {
        if (*xdg != '\0') { return std::string(xdg) + "/foxsdr"; }
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') { return std::string(); }
    return std::string(home) + "/.local/state/foxsdr";
#endif
}

std::string diagCrashDir() {
    const std::string base = diagBaseDir();
    if (base.empty()) { return std::string(); }
#if defined(_WIN32)
    return base + "\\crashes";
#else
    return base + "/crashes";
#endif
}

std::string diagLogDir() {
    const std::string base = diagBaseDir();
    if (base.empty()) { return std::string(); }
#if defined(_WIN32)
    return base + "\\logs";
#else
    return base + "/logs";
#endif
}

DiagLog& DiagLog::instance() {
    // LEAKED ON PURPOSE. The stderr reader thread (installStderrCapture) is
    // detached and can be handed a driver's line at any moment, including
    // while the CRT is running static destructors at exit; a function-local
    // static would be destroyed under it. Nothing is lost by never destroying
    // it: every file line is flushed as it is written, and the process's exit
    // closes the descriptor.
    static DiagLog* log = new DiagLog();
    return *log;
}

namespace {
// How long configure() waits for lines already queued to reach the file it is about to close, and how long the normal exit waits for the writer.
constexpr int kConfigureDrainMs = 1500;
constexpr int kExitDrainMs = 2000;
}  // namespace

void DiagLog::configure(const std::string& dir, bool enabled) {
    // THE LINES ALREADY LOGGED GO TO THE FILE THEY WERE LOGGED FOR (bounded: a disk that does not answer does not hold the caller for ever).
    (void)flushFile(kConfigureDrainMs);
    // The file's lock for all of it, held across the I/O: a configure that finds a
    // write in flight waits for it, as it always did. The ring's lock is taken only
    // at the end, for the two facts the panel reads (see publish()).
    std::lock_guard<stall::TaggedMutex> lk(fileMutex_);
    if (fp_ != nullptr) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    dir_.clear();
    path_.clear();
    fileBytes_ = 0;
    enabled_ = false;
    const auto publish = [this] {
        std::lock_guard<std::mutex> rk(ringMutex_);
        publishedPath_ = path_;
        fileEnabledFlag_.store(enabled_, std::memory_order_release);
    };
    // OFF MEANS OFF: no directory is created, so a user who never turned this
    // on has no trace of it on disk at all - not an empty folder, not a
    // zero-byte file. Asserted in tests/test_diagnostics.cpp.
    if (!enabled || dir.empty()) {
        publish();
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir), ec);
    if (ec && !std::filesystem::is_directory(std::filesystem::path(dir))) {
        publish();
        return;
    }

    dir_ = dir;
    path_ = dir_ + "/foxsdr.log";
    fp_ = std::fopen(path_.c_str(), "ab");
    if (fp_ == nullptr) {
        dir_.clear();
        path_.clear();
        publish();
        return;
    }
    std::error_code sec;
    const auto sz = std::filesystem::file_size(std::filesystem::path(path_), sec);
    fileBytes_ = sec ? 0u : static_cast<std::size_t>(sz);
    enabled_ = true;
    startWriterLocked();   // (before the flag is published: a line that finds the file on finds its writer)
    publish();
}

void DiagLog::startWriterLocked() {
    std::lock_guard<std::mutex> qk(queueMutex_);
    if (writerStarted_) { return; }
    try {
        queue_.reset(new QueuedLine[kFileQueueLines]);
        std::thread([this] { writerMain(); }).detach();
        writerStarted_ = true;
    } catch (...) {
        queue_.reset();   // no writer: writeLine() writes the line itself, as before 0.99.118
        return;
    }
    // THE NORMAL EXIT: lines still queued reach the file before the process ends (the crash handler and the shutdown guard call waitForFileWrites themselves).
    static const bool registered = [] { return std::atexit([] { (void)DiagLog::instance().flushFile(kExitDrainMs); }) == 0; }();
    (void)registered;
}

bool DiagLog::flushFile(int maxMs) {
    std::unique_lock<std::mutex> qk(queueMutex_);
    if (!writerStarted_) { return true; }
    return idleCv_.wait_for(qk, std::chrono::milliseconds(maxMs > 0 ? maxMs : 0), [this] { return qCount_ == 0 && !writing_; });
}

void DiagLog::waitForFileWrites(unsigned maxMs) const noexcept {
    try {
        const std::uint64_t target = queued_.load(std::memory_order_acquire);
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxMs);
        while (done_.load(std::memory_order_acquire) < target) {
            if (std::chrono::steady_clock::now() >= until) { return; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    } catch (...) {
    }
}

bool DiagLog::enqueueForFile(const char* line, std::size_t len) {
    {
        std::lock_guard<std::mutex> qk(queueMutex_);
        if (!writerStarted_ || !queue_) { return false; }
        if (qCount_ >= kFileQueueLines) {
            // FULL: the disk is far behind. The OLDEST queued line goes (the newest are what a reader needs), counted, and the writer says how many.
            qHead_ = (qHead_ + 1) % kFileQueueLines;
            --qCount_;
            ++dropPending_;
            dropped_.fetch_add(1, std::memory_order_relaxed);
            done_.fetch_add(1, std::memory_order_release);
        }
        QueuedLine& q = queue_[(qHead_ + qCount_) % kFileQueueLines];
        q.len = static_cast<std::uint16_t>(len);
        std::memcpy(q.text, line, len);
        q.text[len] = '\0';
        ++qCount_;
        queued_.fetch_add(1, std::memory_order_release);
    }
    queueCv_.notify_one();
    return true;
}

void DiagLog::writeDroppedNote(std::uint64_t n) {
    char line[kLineBytes];
    const int sn = formatStamp(line, sizeof(line));
    const std::size_t at = (sn > 0) ? static_cast<std::size_t>(sn) : 0u;
    const int w = std::snprintf(line + at, sizeof(line) - at, " warn %llu log lines were not written to the file: the disk could not keep up",
                                static_cast<unsigned long long>(n));
    std::size_t len = at + ((w > 0) ? static_cast<std::size_t>(w) : 0u);
    if (len > static_cast<std::size_t>(kLineBytes) - 1u) { len = static_cast<std::size_t>(kLineBytes) - 1u; }
    line[len] = '\0';
    pushRing(line, len);
    std::lock_guard<stall::TaggedMutex> fk(fileMutex_);
    appendToFileLocked(line, len);
}

void DiagLog::writerMain() {
    char line[kLineBytes];
    for (;;) {
        std::size_t len = 0;
        std::uint64_t dropNote = 0;
        {
            std::unique_lock<std::mutex> qk(queueMutex_);
            queueCv_.wait(qk, [this] { return qCount_ > 0; });
            const QueuedLine& q = queue_[qHead_];
            len = q.len;
            std::memcpy(line, q.text, len + 1);
            qHead_ = (qHead_ + 1) % kFileQueueLines;
            --qCount_;
            dropNote = dropPending_;
            dropPending_ = 0;
            writing_ = true;
        }
        {
            // THE HEARTBEAT (core/thread_beats.hpp): one registration a line, as the consent reader has one a look; a write that blocks on the disk is named by the watchdog.
            beats::Registration beat(beats::kThreadDiskJob);
            beat.beat("log");
            if (dropNote > 0) { writeDroppedNote(dropNote); }
            std::lock_guard<stall::TaggedMutex> fk(fileMutex_);
            appendToFileLocked(line, len);
        }
        done_.fetch_add(1, std::memory_order_release);
        {
            std::lock_guard<std::mutex> qk(queueMutex_);
            writing_ = false;
            if (qCount_ == 0) { idleCv_.notify_all(); }
        }
    }
}

bool DiagLog::fileEnabled() const {
    // Never waits for the file (see "TWO LOCKS" in the header).
    return fileEnabledFlag_.load(std::memory_order_acquire);
}

std::string DiagLog::filePath() const {
    std::lock_guard<std::mutex> lk(ringMutex_);
    return publishedPath_;
}

namespace {

// THE NAMES OF THIS RUN'S SOUND DEVICES (noteSoundDeviceName), longest first. A reader takes the pointer and never a lock: the log writer is called from
// everywhere. A list is never changed or freed once published - a new name makes a new list, and every list is kept (one per device name seen).
using NameList = std::vector<std::string>;
std::atomic<const NameList*> g_soundNames{nullptr};

// The system's own words for a device, in any case: not a person's, and common in ordinary sentences.
bool maySpellAnOrdinaryWord(const std::string& name) {
    static const char* const kWords[] = {"default", "sysdefault", "pulse", "pipewire", "jack", "oss", "dmix", "dsnoop", "null", "front", "rear", "side", "hdmi",
                                         "spdif", "iec958", "modem", "phoneline", "lavrate", "samplerate", "speexrate", "speex", "upmix", "vdownmix", "usbstream",
                                         "line", "line in", "input", "audio", "mic", "microphone"};
    if (name.size() < 3) { return true; }
    std::string low = name;
    for (char& c : low) { if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); } }
    for (const char* w : kWords) { if (low == w) { return true; } }
    return false;
}

bool wordByte(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || static_cast<unsigned char>(c) >= 0x80u; }

// Is the name at `at` one to mask: quoted, or standing as a whole word or phrase.
bool soundNameStandsAt(const char* text, std::size_t at, const std::string& name) {
    if (std::strncmp(text + at, name.c_str(), name.size()) != 0) { return false; }
    const char before = at == 0 ? '\0' : text[at - 1];
    const char after = text[at + name.size()];
    if (before == '"' && after == '"') { return true; }
    return !maySpellAnOrdinaryWord(name) && !wordByte(before) && !wordByte(after);
}

// No allocation: the log writer asks this of every line.
bool holdsSoundDeviceName(const char* text) {
    const NameList* names = g_soundNames.load(std::memory_order_acquire);
    if (names == nullptr) { return false; }
    for (const std::string& name : *names) {
        for (const char* p = std::strstr(text, name.c_str()); p != nullptr; p = std::strstr(p + 1, name.c_str())) {
            if (soundNameStandsAt(text, static_cast<std::size_t>(p - text), name)) { return true; }
        }
    }
    return false;
}

}  // namespace

void noteSoundDeviceName(const std::string& name) {
    if (name.empty()) { return; }
    static std::mutex* const mu = new std::mutex;                                // leaked on purpose: a worker may open a card as the program ends
    static std::vector<const NameList*>* const kept = new std::vector<const NameList*>;
    std::lock_guard<std::mutex> lk(*mu);
    const NameList* now = g_soundNames.load(std::memory_order_acquire);
    if (now != nullptr && std::find(now->begin(), now->end(), name) != now->end()) { return; }
    NameList* next = now != nullptr ? new NameList(*now) : new NameList;
    next->insert(std::find_if(next->begin(), next->end(), [&name](const std::string& n) { return n.size() < name.size(); }), name);
    kept->push_back(next);
    g_soundNames.store(next, std::memory_order_release);
}

std::string maskSoundDeviceNames(const std::string& text) {
    const NameList* names = g_soundNames.load(std::memory_order_acquire);
    if (names == nullptr) { return text; }
    // ONE PASS, the longest name first at each place, so that a name inside another (or inside the mask) is not masked twice.
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        const std::string* found = nullptr;
        for (const std::string& name : *names) {
            if (soundNameStandsAt(text.c_str(), i, name)) { found = &name; break; }
        }
        if (found == nullptr) { out.push_back(text[i]); ++i; continue; }
        out += kSoundDeviceMask;
        i += found->size();
    }
    return out;
}

void DiagLog::write(const char* level, const char* msg) { writeLine(level, msg, /*waitForFile=*/true); }

void DiagLog::writeWithoutWaitingForFile(const char* level, const char* msg) { writeLine(level, msg, /*waitForFile=*/false); }

void DiagLog::writeLine(const char* level, const char* msg, bool waitForFile) {
    // NO LINE HOLDS A SOUND DEVICE'S NAME (noteSoundDeviceName), whoever wrote the sentence: masked here, before the ring, the file and every report made of them.
    std::string masked;
    if (msg != nullptr && holdsSoundDeviceName(msg)) {
        masked = maskSoundDeviceNames(msg);
        msg = masked.c_str();
    }
    char line[kLineBytes];
    const int sn = formatStamp(line, sizeof(line));
    const std::size_t at = (sn > 0) ? static_cast<std::size_t>(sn) : 0u;
    const int n = std::snprintf(line + at, sizeof(line) - at, " %s %s",
                                (level != nullptr) ? level : "info",
                                (msg != nullptr) ? msg : "");
    std::size_t len = at + ((n > 0) ? static_cast<std::size_t>(n) : 0u);
    // Truncated, never grown: a log line is a diagnostic, not a data channel.
    const std::size_t maxLen = static_cast<std::size_t>(kLineBytes) - 1u;
    // ...at a whole character: the line is shown in the new window, and the
    // text of one that ends half way through a letter is not valid UTF-8.
    if (len > maxLen) { len = utf8Floor(line, maxLen); }
    line[len] = '\0';
    // The line may carry text the program did not write (a device's own
    // answer, a localised Windows sentence in the ANSI code page). Slint aborts
    // the process on a text that is not UTF-8 (0.99.112, crash groups
    // 6CCFD0C0E58FC30C and 104F425230C2A742), so a byte that is not part of a
    // valid sequence is read in the machine's ANSI code page here (the STL's and
    // Windows' own sentences, a localised "El sistema no puede encontrar el
    // archivo", arrive that way: the right accented letters, not marks), once,
    // for the ring, the file and every report built from them. Valid lines are
    // only scanned. Anything still invalid afterwards is made '?'.
    if (!isValidUtf8(std::string_view(line, len))) {
        const std::string fixed = utf8OrAnsiToUtf8(std::string_view(line, len));
        len = utf8Floor(fixed.c_str(), (std::min)(fixed.size(), maxLen));
        std::memcpy(line, fixed.data(), len);
        line[len] = '\0';
    }
    utf8ReplaceInvalidInPlace(line, len);

    // THE RING FIRST, under its own lock, released before the file is touched:
    // a freeze report's ringSnapshot() and the panel's questions never wait
    // behind a write that is waiting on a disk, and the line being written is
    // already in the ring when the file stage begins.
    pushRing(line, len);
    // THEN THE FILE'S QUEUE: the caller does not wait for the disk (the writer thread does the fwrite and the flush). A file that is off is not even queued for:
    // fileEnabledFlag_ says so without a lock, and the writer looks again under the file's lock.
    if (!fileEnabledFlag_.load(std::memory_order_acquire)) { return; }
    if (enqueueForFile(line, len)) { return; }
    // No writer thread could be made: the line is written here, as it was before 0.99.118.
    std::unique_lock<stall::TaggedMutex> fk(fileMutex_, std::defer_lock);
    if (waitForFile) {
        fk.lock();
    } else if (!fk.try_lock()) {
        return;
    }
    appendToFileLocked(line, len);
}

void DiagLog::pushRing(const char* line, std::size_t len) {
    std::lock_guard<std::mutex> rk(ringMutex_);
    const int slot = next_.load(std::memory_order_relaxed);
    std::memcpy(ring_[slot], line, len + 1);
    // RELEASE on both: copyRingRaw reads them with no lock at all, and the
    // line bytes above must be visible before the index that points at them.
    next_.store((slot + 1) % kRingLines, std::memory_order_release);
    written_.fetch_add(1, std::memory_order_release);
}

void DiagLog::writef(const char* level, const char* fmt, ...) {
    char msg[kFormatBytes];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), (fmt != nullptr) ? fmt : "", ap);
    va_end(ap);
    write(level, msg);
}

std::vector<std::string> DiagLog::ringSnapshot() const {
    // The RING's lock only: never behind a file write (see "TWO LOCKS").
    std::lock_guard<std::mutex> lk(ringMutex_);
    const std::uint64_t total = written_.load(std::memory_order_relaxed);
    const int count =
        (total < static_cast<std::uint64_t>(kRingLines)) ? static_cast<int>(total) : kRingLines;
    int idx = next_.load(std::memory_order_relaxed) - count;
    if (idx < 0) { idx += kRingLines; }
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) { out.emplace_back(ring_[(idx + i) % kRingLines]); }
    return out;
}

namespace {
// THE REPORT FLOORS (0.99.115, brief 79): the number of lines written (DiagLog::linesWritten) when each family's switch last moved. A report of the family reads only the lines after it.
// Plain atomics: copyRingRaw (the crash path's reader) reads the Diagnostics one without a lock.
std::atomic<std::uint64_t> g_floorUsage{0};
std::atomic<std::uint64_t> g_floorDiag{0};
std::atomic<std::uint64_t>& floorOf(DiagLog::ReportFamily f) { return f == DiagLog::ReportFamily::Usage ? g_floorUsage : g_floorDiag; }
}  // namespace

void DiagLog::markReportFloor(ReportFamily family) {
    std::lock_guard<std::mutex> lk(ringMutex_);
    floorOf(family).store(written_.load(std::memory_order_relaxed), std::memory_order_release);
}

std::vector<std::string> DiagLog::ringSnapshotFor(ReportFamily family) const {
    std::lock_guard<std::mutex> lk(ringMutex_);
    const std::uint64_t total = written_.load(std::memory_order_relaxed);
    const std::uint64_t floor = floorOf(family).load(std::memory_order_acquire);
    const std::uint64_t since = total > floor ? total - floor : 0;
    int count = (total < static_cast<std::uint64_t>(kRingLines)) ? static_cast<int>(total) : kRingLines;
    if (since < static_cast<std::uint64_t>(count)) { count = static_cast<int>(since); }
    int idx = next_.load(std::memory_order_relaxed) - count;
    if (idx < 0) { idx += kRingLines; }
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) { out.emplace_back(ring_[(idx + i) % kRingLines]); }
    return out;
}

std::uint64_t DiagLog::linesWritten() const { return written_.load(std::memory_order_relaxed); }

std::size_t DiagLog::copyRingRaw(char* out, std::size_t cap) const {
    // NO LOCK, NO ALLOCATION, NO CRT FORMATTING. See the header: a crash can
    // happen while another thread holds a lock, and blocking here would turn a
    // crash into a hang with no report at all. The bounded cost is one
    // possibly torn line, and it is the newest one.
    if (out == nullptr || cap == 0) { return 0; }
    out[0] = '\0';
    const std::uint64_t total = written_.load(std::memory_order_acquire);
    const int next = next_.load(std::memory_order_acquire);
    int count =
        (total < static_cast<std::uint64_t>(kRingLines)) ? static_cast<int>(total) : kRingLines;
    // ONLY THE LINES SINCE THE DIAGNOSTICS SWITCH LAST MOVED (0.99.115, brief 79): this reader serves the crash handlers, whose reports are Diagnostics'.
    {
        const std::uint64_t floor = g_floorDiag.load(std::memory_order_acquire);
        const std::uint64_t since = total > floor ? total - floor : 0;
        if (since < static_cast<std::uint64_t>(count)) { count = static_cast<int>(since); }
    }
    int idx = next - count;
    if (idx < 0) { idx += kRingLines; }

    std::size_t used = 0;
    for (int i = 0; i < count; ++i) {
        const char* line = ring_[(idx + i) % kRingLines];
        std::size_t len = 0;
        while (len + 1 < static_cast<std::size_t>(kLineBytes) && line[len] != '\0') { ++len; }
        if (used + len + 2 > cap) { break; }  // +1 newline, +1 terminator
        std::memcpy(out + used, line, len);
        used += len;
        out[used++] = '\n';
    }
    out[used] = '\0';
    return used;
}

void DiagLog::resetForTest() {
    std::lock_guard<stall::TaggedMutex> fk(fileMutex_);
    std::lock_guard<std::mutex> lk(ringMutex_);
    if (fp_ != nullptr) {
        std::fclose(fp_);
        fp_ = nullptr;
    }
    dir_.clear();
    path_.clear();
    enabled_ = false;
    fileEnabledFlag_.store(false, std::memory_order_release);
    publishedPath_.clear();
    fileBytes_ = 0;
    written_.store(0, std::memory_order_relaxed);
    next_.store(0, std::memory_order_relaxed);
    g_floorUsage.store(0, std::memory_order_relaxed);
    g_floorDiag.store(0, std::memory_order_relaxed);
    std::memset(ring_, 0, sizeof(ring_));
    {   // what was queued for the file that was just forgotten is forgotten with it (a line the writer has already taken finds the file off and is dropped there)
        std::lock_guard<std::mutex> qk(queueMutex_);
        done_.fetch_add(static_cast<std::uint64_t>(qCount_), std::memory_order_release);
        qHead_ = 0;
        qCount_ = 0;
        dropPending_ = 0;
        idleCv_.notify_all();
    }
}

namespace {
std::atomic<DiagLog::FileHook> g_fileHook{nullptr};
}  // namespace

void DiagLog::setFileHookForTest(FileHook hook) { g_fileHook.store(hook); }

void DiagLog::appendToFileLocked(const char* line, std::size_t len) {
    if (!enabled_ || fp_ == nullptr) { return; }
    if (const FileHook hook = g_fileHook.load()) { hook(line, len); }
    rotateIfNeededLocked(len + 1);
    if (fp_ == nullptr) { return; }
    std::fwrite(line, 1, len, fp_);
    std::fputc('\n', fp_);
    // Flushed every line on purpose: the run that most needs the log is the
    // one that does not reach a clean exit, and a buffered tail is exactly the
    // part that would be lost.
    std::fflush(fp_);
    fileBytes_ += len + 1;
}

void DiagLog::rotateIfNeededLocked(std::size_t incoming) {
    if (fileBytes_ + incoming <= kRotateBytes) { return; }
    std::fclose(fp_);
    fp_ = nullptr;

    namespace fs = std::filesystem;
    std::error_code ec;
    // kKeptFiles COUNTS THE LIVE FILE: 3 means foxsdr.log, .1 and .2, and the
    // highest numbered file that may exist is therefore foxsdr.<kKeptFiles-1>.
    //
    // That last file is DROPPED here rather than shifted up, and getting this
    // wrong keeps one more file than the header promises - about a megabyte of
    // somebody's profile per extra file. It also stays invisible for two
    // rotations, because the extra file only appears once .2 has something in
    // it to be shifted from, which is why the test rotates three times.
    const fs::path oldest =
        fs::path(dir_) / (std::string("foxsdr.") + std::to_string(kKeptFiles - 1) + ".log");
    fs::remove(oldest, ec);
    // Then shift the rest up, oldest first, so nothing is overwritten before it
    // has been moved.
    for (int i = kKeptFiles - 2; i >= 1; --i) {
        const fs::path from =
            fs::path(dir_) / (std::string("foxsdr.") + std::to_string(i) + ".log");
        const fs::path to =
            fs::path(dir_) / (std::string("foxsdr.") + std::to_string(i + 1) + ".log");
        if (fs::exists(from, ec)) { fs::rename(from, to, ec); }
    }
    const fs::path live(path_);
    if (kKeptFiles >= 2) {
        const fs::path first = fs::path(dir_) / "foxsdr.1.log";
        fs::remove(first, ec);
        fs::rename(live, first, ec);
    } else {
        // One file kept means exactly one file: no history, and specifically
        // not a foxsdr.1.log that the count above does not allow for.
        fs::remove(live, ec);
    }

    fp_ = std::fopen(path_.c_str(), "wb");
    fileBytes_ = 0;
    if (fp_ == nullptr) { enabled_ = false; }
}

void diagLogf(const char* fmt, ...) {
    char msg[DiagLog::kFormatBytes];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), (fmt != nullptr) ? fmt : "", ap);
    va_end(ap);
    DiagLog::instance().write("info", msg);
}

void diagWarnf(const char* fmt, ...) {
    char msg[DiagLog::kFormatBytes];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), (fmt != nullptr) ? fmt : "", ap);
    va_end(ap);
    DiagLog::instance().write("warn", msg);
}

std::uint64_t processUptimeSec() {
#if defined(_WIN32)
    const unsigned long long now = ::GetTickCount64();
    return (now >= g_startTick) ? (now - g_startTick) / 1000ull : 0ull;
#else
    const auto d = std::chrono::steady_clock::now() - g_startTime;
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(d).count());
#endif
}

// ---------------------------------------------------------------------------
// Lines from code that is not ours
// ---------------------------------------------------------------------------
bool LineRateLimiter::admit(std::uint64_t nowMs, std::uint64_t& suppressedOut) {
    suppressedOut = 0;
    const std::uint64_t window = nowMs / 1000ull;
    if (window != window_) {
        // A new second. Whatever the last one dropped is reported now, once,
        // ahead of the first line of this second - which is the only moment a
        // count can be reported without a timer of its own.
        suppressedOut = suppressed_;
        suppressed_ = 0;
        count_ = 0;
        window_ = window;
    }
    if (count_ < limit_) {
        ++count_;
        return true;
    }
    ++suppressed_;
    return false;
}

namespace {

std::string lowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return out;
}

bool isTokenChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           c == '-' || c == '_';
}

bool isDigitChar(char c) { return c >= '0' && c <= '9'; }
bool isAlphaChar(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isAlnumChar(char c) { return isDigitChar(c) || isAlphaChar(c); }

constexpr char kStripped[] = "<stripped>";
constexpr std::size_t kStrippedLen = sizeof(kStripped) - 1;

// Where a serial VALUE ends: token characters, and a ':' only when more of
// them follow it. The native Airspy names itself "AIRSPY_SN:26A464DC28593E93"
// - one value - and a rule that stopped at the colon stripped the prefix and
// kept the serial (found in a field report, 0.99.33).
std::size_t serialValueEnd(const std::string& s, std::size_t p) {
    std::size_t e = p;
    while (e < s.size()) {
        if (isTokenChar(s[e])) {
            ++e;
        } else if (s[e] == ':' && e > p && e + 1 < s.size() && isTokenChar(s[e + 1])) {
            ++e;
        } else {
            break;
        }
    }
    return e;
}

// Serial numbers, wherever a line names one. The value is replaced by
// <stripped>; the word stays, so a reader still knows a serial was there.
// The lower-case shadow is rebuilt after every replacement because the
// replacement changes the offsets.
void stripSerials(std::string& out) {
    // 1. After the word: "serial=EDR04ZDB2", "Serial: 00000001", "serial
    //    number 1234", "serial_number=...", "(serial AIRSPY_SN:26A4...)".
    std::size_t from = 0;
    for (;;) {
        const std::string low = lowerAscii(out);
        const std::size_t at = low.find("serial", from);
        if (at == std::string::npos) { break; }
        std::size_t p = at + 6;
        auto skipSep = [&]() {
            while (p < out.size() && (out[p] == ' ' || out[p] == ':' || out[p] == '=' ||
                                      out[p] == '#' || out[p] == '\t' || out[p] == '"' ||
                                      out[p] == '\'')) {
                ++p;
            }
        };
        // The rest of a key the word starts: "serial_number=", "serialNumber:",
        // udev's "ID_SERIAL_SHORT=" - none of that is the value.
        for (;;) {
            if (p < out.size() && isAlphaChar(out[p])) {
                ++p;
            } else if (p + 1 < out.size() && (out[p] == '_' || out[p] == '-') &&
                       isAlphaChar(out[p + 1])) {
                p += 2;
            } else {
                break;
            }
        }
        // "serial number 1234", "serial no 1234": the word between, after a
        // space, is not the value either.
        std::size_t q = p;
        while (q < low.size() && low[q] == ' ') { ++q; }
        for (const char* w : {"number", "num", "no"}) {
            const std::size_t wl = std::strlen(w);
            if (low.compare(q, wl, w) == 0 && (q + wl >= low.size() || !isTokenChar(low[q + wl]))) {
                p = q + wl;
                break;
            }
        }
        skipSep();
        const std::size_t e = serialValueEnd(out, p);
        if (e > p) {
            out.replace(p, e - p, kStripped);
            from = p + kStrippedLen;
        } else {
            from = (p > at + 6) ? p : at + 6;
        }
    }

    // 2. A keyed serial with no word: "SN: 1234", "sn=1234", "S/N: 1234",
    //    and the Airspy's own "AIRSPY_SN:26A4..." when it appears bare. The key
    //    must start a word ('_' counts as a joiner, so AIRSPY_SN qualifies and
    //    "isn't" does not) and be followed by ':' or '='.
    from = 0;
    for (;;) {
        const std::string low = lowerAscii(out);
        std::size_t at = std::string::npos;
        std::size_t keyLen = 0;
        for (const char* k : {"s/n", "sn"}) {
            const std::size_t a = low.find(k, from);
            if (a < at) {
                at = a;
                keyLen = std::strlen(k);
            }
        }
        if (at == std::string::npos) { break; }
        from = at + keyLen;
        if (at > 0 && isAlnumChar(low[at - 1])) { continue; }
        std::size_t p = at + keyLen;
        while (p < out.size() && out[p] == ' ') { ++p; }
        if (p >= out.size() || (out[p] != ':' && out[p] != '=')) { continue; }
        ++p;
        while (p < out.size() && (out[p] == ' ' || out[p] == '"' || out[p] == '\'')) { ++p; }
        const std::size_t e = serialValueEnd(out, p);
        if (e > p) {
            out.replace(p, e - p, kStripped);
            from = p + kStrippedLen;
        }
    }
}

bool endsSegment(char c) {
    return c == '\\' || c == '/' || c == '#' || c == '\'' || c == '"' || c == ' ' || c == '\t' ||
           c == ')' || c == ']' || c == ',' || c == ';' || c == ':' || c == '{';
}

// A Windows device instance id: "USB\VID_0DB0&PID_0076\7E59240920A2", and
// the interface path form "\\?\usb#vid_0bda&pid_2838#00000001#{guid}". The
// segment after the hardware id is the device's serial number, or an id the
// bus derived from where it is plugged in; either way it names one physical
// device and becomes <stripped>. The hardware id (which kind of device) stays.
void maskUsbInstanceIds(std::string& s) {
    std::size_t from = 0;
    for (;;) {
        const std::string low = lowerAscii(s);
        const std::size_t v = low.find("vid_", from);
        if (v == std::string::npos) { break; }
        from = v + 4;
        std::size_t e = v;
        while (e < s.size() && !endsSegment(s[e])) { ++e; }
        const std::size_t pid = low.find("&pid_", v);
        if (pid == std::string::npos || pid >= e) { continue; }
        if (e >= s.size() || (s[e] != '\\' && s[e] != '#')) { continue; }
        const std::size_t p = e + 1;
        std::size_t q = p;
        while (q < s.size() && !endsSegment(s[q])) { ++q; }
        if (q > p) {
            s.replace(p, q - p, kStripped);
            from = p + kStrippedLen;
        }
    }
}

// SoapySDR's device label: "<product> :: <serial>" (rtlsdrSupport builds it
// from the product and serial strings with exactly that separator). Whatever
// follows " :: " up to the next separator becomes <stripped>.
void maskSoapyLabelSerials(std::string& s) {
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = s.find(" :: ", from);
        if (at == std::string::npos) { break; }
        const std::size_t p = at + 4;
        std::size_t e = p;
        while (e < s.size() && !endsSegment(s[e])) { ++e; }
        if (e > p) {
            s.replace(p, e - p, kStripped);
            from = p + kStrippedLen;
        } else {
            from = p;
        }
    }
}

// A libusb info/debug line that names a device instance id is libusb LISTING
// THE MACHINE'S USB DEVICES - "no DeviceInterfaceGUID registered for
// 'USB\VID_046D&PID_C336...'", "The following device has no driver: ...". It
// inventories the keyboard, the mouse and everything else plugged in, none of
// which a radio report needs, so such lines are left out of uploads entirely.
// An error or a warning naming a device is kept, with its instance id masked.
bool isUsbInventoryLine(const std::string& line) {
    const std::string low = lowerAscii(line);
    const bool listing = low.find("libusb: info") != std::string::npos ||
                         low.find("libusb: debug") != std::string::npos;
    if (!listing) { return false; }
    const std::size_t v = low.find("vid_");
    return v != std::string::npos && low.find("&pid_", v) != std::string::npos;
}

// The account name in a path: C:\Users\<name>\..., /home/<name>/...,
// /Users/<name>/... The segment after the key is replaced by <user> up to the
// next separator or quote (a Windows account name can contain spaces, so a
// space does not end it).
void maskUserDirs(std::string& s) {
    static constexpr char kUser[] = "<user>";
    // Lowercased ONCE, then kept in step with `s` by applying every edit to
    // BOTH: `kUser` is already lowercase, so writing it into `low` at the
    // same span costs nothing further and needs no re-scan of bytes already
    // passed. Recomputing lowerAscii(s) on every match - the original shape
    // of this loop - is O(line length) per match, and on the whole-bundle
    // pass problem_report.cpp added for the report-attachment preview
    // (rather than one ~192-byte ring line at a time) that is no longer a
    // rounding error: a bundle with dozens of path-bearing lines measured
    // multiple milliseconds in it alone (2026-09-28 review).
    std::string low = lowerAscii(s);
    std::size_t from = 0;
    for (;;) {
        std::size_t at = std::string::npos;
        std::size_t keyLen = 0;
        for (const char* k : {"\\users\\", "/users/", "/home/"}) {
            const std::size_t a = low.find(k, from);
            if (a < at) {
                at = a;
                keyLen = std::strlen(k);
            }
        }
        if (at == std::string::npos) { break; }
        const std::size_t p = at + keyLen;
        std::size_t e = p;
        while (e < s.size() && s[e] != '\\' && s[e] != '/' && s[e] != '\'' && s[e] != '"' &&
               s[e] != ')' && s[e] != ']' && s[e] != ',' && s[e] != ';') {
            ++e;
        }
        if (e > p) {
            s.replace(p, e - p, kUser);
            low.replace(p, e - p, kUser);
        }
        from = p + (sizeof(kUser) - 1);
    }
}

// Anything in single quotes is a NAME - a patch node's, a speaker's, a
// preset's - and names are typed by the user. The text between the quotes
// becomes <name>. An apostrophe inside a word ("the tuner's PLL") is not a
// quote: an opening quote must not follow a letter or digit, and a closing
// one must not be followed by one. A quote the line was cut off inside masks
// the rest of the line, because the name is whatever came after it.
void maskQuotedNames(std::string& s) {
    static const std::string kName = "<name>";
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '\'' || (i > 0 && isAlnumChar(s[i - 1]))) {
            ++i;
            continue;
        }
        std::size_t close = std::string::npos;
        for (std::size_t j = i + 1; j < s.size(); ++j) {
            if (s[j] == '\'' && (j + 1 >= s.size() || !isAlnumChar(s[j + 1]))) {
                close = j;
                break;
            }
        }
        if (close == std::string::npos) {
            if (i + 1 < s.size()) { s.replace(i + 1, std::string::npos, kName); }
            break;
        }
        if (close == i + 1) {
            i = close + 1;
            continue;
        }
        // A quoted USB hardware id, its instance segment already stripped,
        // is which KIND of device a driver could not reach - not a name.
        const std::string inner = lowerAscii(s.substr(i + 1, close - (i + 1)));
        if (inner.rfind("usb\\vid_", 0) == 0 || inner.rfind("\\\\?\\usb#vid_", 0) == 0) {
            i = close + 1;
            continue;
        }
        s.replace(i + 1, close - (i + 1), kName);
        i = i + 1 + kName.size() + 1;
    }
}

// A POSSESSIVE NAME inside a PARENTHESISED label a vendor API handed back
// verbatim - "Headset (Alice's AirPods Pro)", "Microphone (Bob's iPhone)".
// Windows hands FoxSDR the OS's own device-friendly-name text unchanged, and
// that name is very often someone's Bluetooth or paired-phone label, not
// anything this application chose. Only the word immediately before an "'s"
// is masked - "AirPods Pro" and "iPhone" stay, because the make and model are
// what a report is actually diagnosing; the person's name never is. Scoped to
// text inside parentheses (not the whole line) so an ordinary contraction in
// prose elsewhere is never touched - this project's log lines do not use any
// today, but nothing should depend on that staying true forever.
void maskPossessiveWordsInPlace(std::string& span) {
    static const std::string kName = "<name>";
    std::size_t i = 0;
    while (i < span.size()) {
        if (span[i] != '\'' || i == 0 || !isAlnumChar(span[i - 1])) {
            ++i;
            continue;
        }
        if (i + 1 >= span.size() || (span[i + 1] != 's' && span[i + 1] != 'S')) {
            ++i;
            continue;
        }
        std::size_t wordStart = i;
        while (wordStart > 0 && isAlnumChar(span[wordStart - 1])) { --wordStart; }
        const std::size_t wordLen = i - wordStart;
        span.replace(wordStart, wordLen, kName);
        i = wordStart + kName.size() + 2;  // past "<name>" + "'s"
    }
}

void maskPossessiveNamesInParens(std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '(') {
            ++i;
            continue;
        }
        const std::size_t close = s.find(')', i + 1);
        if (close == std::string::npos) { break; }
        std::string inner = s.substr(i + 1, close - (i + 1));
        maskPossessiveWordsInPlace(inner);
        s.replace(i + 1, close - (i + 1), inner);
        i = i + 1 + inner.size() + 1;
    }
}

// --- NETWORK ADDRESSES AND HOST NAMES (0.99.59) ------------------------------
//
// PRIVACY.md has always said a report never carries your IP address or your
// machine name, and until 0.99.59 nothing enforced it: the Pluto's open line
// printed the address the user typed, its source name ("Pluto: ADALM-Pluto at
// ip:pluto.local") reached the tune lines, and a network driver (SoapyRemote,
// rtl_tcp, SpyServer) writes addresses and URLs of its own. Every IPv4 and
// IPv6 literal, and a host name wherever FoxSDR or such a driver puts one,
// becomes <host>. A port after it is kept: it says which service, not who.

constexpr char kHost[] = "<host>";

bool oneOf(const std::string& w, std::initializer_list<const char*> set);  // below

bool isHostChar(char c) { return isAlnumChar(c) || c == '-' || c == '_' || c == '.'; }

// A dotted name's last label that is a FILE's extension, not a domain: a
// module ("SoapyUHD.dll", "cascade.exe+0x1A2B") or a file a line names after
// "at", "to" or "from" is not a host.
bool isFileExtension(const std::string& lowLabel) {
    return oneOf(lowLabel, {"dll", "exe", "so", "dylib", "sys", "pdb", "json", "txt", "log", "ini",
                            "cfg", "conf", "xml", "yaml", "yml", "csv", "tsv", "wav", "mp3", "flac",
                            "ogg", "iq", "raw", "bin", "hex", "img", "ihx", "rbf", "fw", "cu8", "cs8",
                            "cs16", "cf32", "sigmf", "png", "jpg", "jpeg", "bmp", "gif", "zip", "gz",
                            "tar", "msix", "appx", "lnk", "dat", "db", "sqlite", "py", "js", "html",
                            "htm", "css", "md", "tmp", "bak", "cache", "lua", "toml", "pem", "crt"});
}

// "pluto.local", "sdr.example.org": two or more labels, the last of them two
// or more letters and not a file extension. A version ("v0.38", "1.0.0") ends
// in digits and a sentence's "e.g." in one letter, so neither is a host.
bool looksLikeDottedHost(const std::string& tok) {
    if (tok.empty() || !isAlnumChar(tok[0]) || tok.find("..") != std::string::npos) { return false; }
    const std::size_t dot = tok.rfind('.');
    if (dot == std::string::npos || dot + 1 >= tok.size()) { return false; }
    const std::string last = lowerAscii(tok.substr(dot + 1));
    if (last.size() < 2) { return false; }
    for (const char c : last) {
        if (!isAlphaChar(c)) { return false; }
    }
    return !isFileExtension(last);
}

// Four dotted decimal octets starting at `i`, each 0-255: their length, or 0.
// Not four (a version "0.99.58", or five parts) and not an octet over 255 (an
// OS build "10.0.22631.4317") is not an address.
std::size_t ipv4Length(const std::string& s, std::size_t i) {
    std::size_t p = i;
    for (int part = 0; part < 4; ++part) {
        if (part > 0) {
            if (p >= s.size() || s[p] != '.') { return 0; }
            ++p;
        }
        const std::size_t start = p;
        unsigned value = 0;
        while (p < s.size() && isDigitChar(s[p]) && p - start < 4) {
            value = value * 10u + static_cast<unsigned>(s[p] - '0');
            ++p;
        }
        if (p == start || p - start > 3 || value > 255u) { return 0; }
    }
    if (p < s.size() && (isAlphaChar(s[p]) || isDigitChar(s[p]) || s[p] == '_')) { return 0; }
    if (p + 1 < s.size() && s[p] == '.' && isDigitChar(s[p + 1])) { return 0; }
    return p - i;
}

// One of the colon-separated groups of an IPv6 address: 1-4 hex digits.
bool ipv6Group(const std::string& g) {
    if (g.empty() || g.size() > 4) { return false; }
    for (const char c : g) {
        if (std::isxdigit(static_cast<unsigned char>(c)) == 0) { return false; }
    }
    return true;
}

// An IPv6 literal, whole: eight groups, or fewer with one "::", the last
// group allowed to be a dotted IPv4 address (counting as two). A time
// ("12:34:56"), a USB VID:PID ("0bda:2838"), a MAC address (six groups) and
// C++'s "::" between words are none of these.
bool validIpv6(const std::string& t) {
    if (std::count(t.begin(), t.end(), ':') < 2) { return false; }
    if (std::none_of(t.begin(), t.end(), [](char c) { return isDigitChar(c); })) { return false; }
    if (t.find(":::") != std::string::npos) { return false; }
    const std::size_t dc = t.find("::");
    if (dc != std::string::npos && t.find("::", dc + 1) != std::string::npos) { return false; }
    std::vector<std::string> groups;
    auto split = [&groups](const std::string& part) {
        if (part.empty()) { return; }
        std::size_t a = 0;
        for (;;) {
            const std::size_t c = part.find(':', a);
            groups.push_back(part.substr(a, c == std::string::npos ? std::string::npos : c - a));
            if (c == std::string::npos) { break; }
            a = c + 1;
        }
    };
    if (dc != std::string::npos) {
        split(t.substr(0, dc));
        split(t.substr(dc + 2));
    } else {
        split(t);
    }
    std::size_t count = 0;
    for (std::size_t k = 0; k < groups.size(); ++k) {
        const std::string& g = groups[k];
        if (g.find('.') != std::string::npos) {
            if (k + 1 != groups.size() || ipv4Length(g, 0) != g.size()) { return false; }
            count += 2;
        } else {
            if (!ipv6Group(g)) { return false; }
            ++count;
        }
    }
    return dc != std::string::npos ? count <= 7 : count == 8;
}

// This machine talking to itself names nobody, and whether a listener was
// bound to every interface or to loopback only is worth keeping.
bool isOwnMachine(const std::string& host) {
    const std::string h = lowerAscii(host);
    if (h == "localhost" || h == "0.0.0.0" || h == "::" || h == "::1" || h == "[::1]") { return true; }
    return h.rfind("127.", 0) == 0 && ipv4Length(h, 0) == h.size();
}

// The word just before `start`, past spaces, ':', '=' and '(' - for a
// version printed after its word ("version 1.99.58.0", "package 1.99.58.0").
bool followsVersionWord(const std::string& s, std::size_t start) {
    std::size_t e = start;
    while (e > 0 && (s[e - 1] == ' ' || s[e - 1] == ':' || s[e - 1] == '=' || s[e - 1] == '(')) { --e; }
    std::size_t b = e;
    while (b > 0 && isAlnumChar(s[b - 1])) { --b; }
    if (b == e) { return false; }
    return oneOf(lowerAscii(s.substr(b, e - b)),
                 {"version", "ver", "v", "firmware", "fw", "build", "package", "api", "rev",
                  "revision", "release", "driver", "foxsdr", "msix"});
}

// The host-name token at `v` (letters, digits, '-', '_', '.'), up to a ':' or
// anything else; a full stop that ends a sentence is not part of it.
std::size_t hostTokenEnd(const std::string& s, std::size_t v) {
    std::size_t e = v;
    while (e < s.size() && isHostChar(s[e])) { ++e; }
    while (e > v && s[e - 1] == '.') { --e; }
    return e;
}

// 1. After a URL scheme ("tcp://", "rtsp://", "http://"...): the whole
//    authority - a user name and password included - becomes <host>, the
//    port and the path after it kept.
void maskUrlHosts(std::string& s) {
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = s.find("://", from);
        if (at == std::string::npos) { return; }
        from = at + 3;
        std::size_t b = at;
        while (b > 0 && (isAlnumChar(s[b - 1]) || s[b - 1] == '+' || s[b - 1] == '-')) { --b; }
        if (at - b < 2 || !isAlphaChar(s[b])) { continue; }
        const std::size_t p = at + 3;
        std::size_t e = p;
        bool bracket = false;
        while (e < s.size()) {
            const char c = s[e];
            if (c == '[') { bracket = true; }
            if (c == ']') { bracket = false; }
            if (!bracket && (c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '<' || c == '>' ||
                             c == ',' || c == ';' || c == '(' || c == ')' || c == '/' || c == '?' ||
                             c == '#' || c == '\\' || c == '\x01' || c == '\x02')) {
                break;
            }
            ++e;
        }
        while (e > p && s[e - 1] == '.') { --e; }
        if (e == p) { continue; }
        const std::string authority = s.substr(p, e - p);
        const std::size_t atSign = authority.rfind('@');
        const std::string hostPort = atSign == std::string::npos ? authority : authority.substr(atSign + 1);
        std::string host = hostPort;
        std::string port;
        if (!hostPort.empty() && hostPort[0] == '[') {
            const std::size_t close = hostPort.find(']');
            if (close != std::string::npos) {
                host = hostPort.substr(1, close - 1);
                port = hostPort.substr(close + 1);
            }
        } else {
            const std::size_t colon = hostPort.rfind(':');
            if (colon != std::string::npos) {
                host = hostPort.substr(0, colon);
                port = hostPort.substr(colon);
            }
        }
        // A port is ":" and digits; anything else stays part of what is masked.
        bool portOk = port.empty();
        if (!port.empty() && port[0] == ':' && port.size() > 1) {
            portOk = std::all_of(port.begin() + 1, port.end(), [](char c) { return isDigitChar(c); });
        }
        if (!portOk) {
            host = hostPort;
            port.clear();
        }
        if (atSign == std::string::npos && isOwnMachine(host)) { continue; }
        const std::string replacement = std::string(kHost) + port;
        s.replace(p, e - p, replacement);
        from = p + replacement.size();
    }
}

// 2. After a key a device-argument string or a driver writes a host with:
//    "ip:" (FoxSDR's own "Pluto at ip:<host>" and libiio's "ip:<host>" URI),
//    "host=", "hostname=", "remote=", "rtltcp=", "server=", "uri=", "addr=",
//    "address=", and the network radios' own keys "kiwisdr=", "soapyremote=",
//    "sdrconnect=" (the address a user typed is a person's host). A single label - a machine name - is masked here as well as
//    a dotted one. A value that is itself a scheme ("uri=ip:...",
//    "remote=tcp://...") is left to the rule for that scheme.
void maskKeyedHosts(std::string& s) {
    for (const char* key : {"ip:", "host=", "hostname=", "remote=", "rtltcp=", "server=", "uri=",
                            "addr=", "address=", "kiwisdr=", "soapyremote=", "sdrconnect="}) {
        const std::size_t keyLen = std::strlen(key);
        std::size_t from = 0;
        for (;;) {
            const std::string low = lowerAscii(s);
            const std::size_t at = low.find(key, from);
            if (at == std::string::npos) { break; }
            from = at + keyLen;
            if (at > 0 && isAlnumChar(s[at - 1])) { continue; }
            std::size_t v = at + keyLen;
            const bool quoted = v < s.size() && s[v] == '"';
            if (quoted) { ++v; }
            const std::size_t e = hostTokenEnd(s, v);
            if (e == v) { continue; }
            if (!quoted && e + 1 < s.size() && s[e] == ':' && !isDigitChar(s[e + 1])) { continue; }
            if (isOwnMachine(s.substr(v, e - v))) { continue; }
            s.replace(v, e - v, kHost);
            from = v + std::strlen(kHost);
        }
    }
}

// 3. A host in a sentence: after " at ", " to " or " from " ("could not reach
//    the Pluto at sdr.example.org:30431", "Connecting to spy.example.net:5555")
//    when it is plainly one - a dotted name, or a name with a port after it.
//    "at 2400000 S/s", "at the edge", "to WFM" and "at cascade.exe+0x1A2B"
//    are not. Also a double-quoted dotted name ("could not find
//    \"pluto.local\""), anything double-quoted after the word "host", and a
//    name under one of the local-network suffixes (".local", ".lan",
//    ".home", ".internal"...) wherever it stands.
void maskSentenceHosts(std::string& s) {
    for (const char* lead : {" at ", " to ", " from "}) {
        const std::size_t leadLen = std::strlen(lead);
        std::size_t from = 0;
        for (;;) {
            const std::size_t at = lowerAscii(s).find(lead, from);
            if (at == std::string::npos) { break; }
            const std::size_t v = at + leadLen;
            from = v;
            const std::size_t e = hostTokenEnd(s, v);
            if (e == v) { continue; }
            const std::string tok = s.substr(v, e - v);
            const bool hasLetter = std::any_of(tok.begin(), tok.end(), [](char c) { return isAlphaChar(c); });
            const bool withPort = e + 1 < s.size() && s[e] == ':' && isDigitChar(s[e + 1]);
            if (!(looksLikeDottedHost(tok) || (hasLetter && withPort)) || isOwnMachine(tok)) { continue; }
            s.replace(v, e - v, kHost);
            from = v + std::strlen(kHost);
        }
    }
    // Double quotes: a dotted name on its own, or anything after "host ".
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '"') {
            ++i;
            continue;
        }
        const std::size_t close = s.find('"', i + 1);
        if (close == std::string::npos) { break; }
        const std::string inner = s.substr(i + 1, close - (i + 1));
        const bool afterHostWord = i >= 5 && lowerAscii(s.substr(i - 5, 5)) == "host " &&
                                   (i == 5 || !isAlnumChar(s[i - 6]));
        const bool dotted = hostTokenEnd(inner, 0) == inner.size() && looksLikeDottedHost(inner);
        if (!inner.empty() && inner.find('"') == std::string::npos && (afterHostWord || dotted) &&
            !isOwnMachine(inner)) {
            s.replace(i + 1, inner.size(), kHost);
            i = i + 1 + std::strlen(kHost) + 1;
            continue;
        }
        i = close + 1;
    }
    // Local-network names, anywhere.
    i = 0;
    while (i < s.size()) {
        if (!isHostChar(s[i]) || (i > 0 && (isHostChar(s[i - 1]) || s[i - 1] == '/' || s[i - 1] == '\\'))) {
            ++i;
            continue;
        }
        const std::size_t e = hostTokenEnd(s, i);
        if (e == i) {
            ++i;
            continue;
        }
        const std::string tok = s.substr(i, e - i);
        const std::size_t dot = tok.rfind('.');
        if (dot != std::string::npos && dot > 0 && looksLikeDottedHost(tok) &&
            oneOf(lowerAscii(tok.substr(dot + 1)), {"local", "lan", "home", "internal", "localdomain",
                                                    "intranet", "corp", "arpa", "localnet"})) {
            s.replace(i, e - i, kHost);
            i += std::strlen(kHost);
            continue;
        }
        i = e;
    }
}

// 4. The machine in a Windows network path: "\\NAS-01\radio\plugins". The
//    device prefixes "\\.\" and "\\?\" are not machines.
void maskUncHosts(std::string& s) {
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = s.find("\\\\", from);
        if (at == std::string::npos) { return; }
        from = at + 2;
        if (at > 0 && s[at - 1] == '\\') { continue; }
        const std::size_t v = at + 2;
        std::size_t e = v;
        while (e < s.size() && isHostChar(s[e])) { ++e; }
        if (e == v || e >= s.size() || s[e] != '\\') { continue; }
        const std::string tok = s.substr(v, e - v);
        if (tok == "." || tok == "?" || isOwnMachine(tok)) { continue; }
        s.replace(v, e - v, kHost);
        from = v + std::strlen(kHost);
    }
}

// 5. IPv6 literals, then IPv4 literals, anywhere on the line. A dotted quad
//    glued to a word ("FoxSDR_1.99.58.0_x64", "UHD_4.6.0.0") or printed after
//    a version word ("version 1.99.58.0") is a version, and stays.
void maskIpLiterals(std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        const bool start = (std::isxdigit(static_cast<unsigned char>(c)) != 0 || c == ':') &&
                           (i == 0 || !(isAlnumChar(s[i - 1]) || s[i - 1] == '_' || s[i - 1] == ':' ||
                                        s[i - 1] == '.'));
        if (!start) {
            ++i;
            continue;
        }
        std::size_t j = i;
        while (j < s.size() && (std::isxdigit(static_cast<unsigned char>(s[j])) != 0 || s[j] == ':' ||
                                s[j] == '.')) {
            ++j;
        }
        std::size_t e = j;
        while (e > i && (s[e - 1] == '.' || (s[e - 1] == ':' && !(e >= i + 2 && s[e - 2] == ':')))) { --e; }
        std::string cand = s.substr(i, e - i);
        if (!validIpv6(cand)) {
            i = j > i ? j : i + 1;
            continue;
        }
        std::size_t z = e;
        if (z < s.size() && s[z] == '%') {
            ++z;
            while (z < s.size() && (isAlnumChar(s[z]) || s[z] == '_' || s[z] == '-')) { ++z; }
        }
        if (z < s.size() && (isAlnumChar(s[z]) || s[z] == '_')) {
            i = j;
            continue;
        }
        if (isOwnMachine(cand)) {
            i = z;
            continue;
        }
        s.replace(i, z - i, kHost);
        i += std::strlen(kHost);
    }
    i = 0;
    while (i < s.size()) {
        if (!isDigitChar(s[i]) ||
            (i > 0 && (isAlnumChar(s[i - 1]) || s[i - 1] == '_' || s[i - 1] == '.'))) {
            ++i;
            continue;
        }
        const std::size_t n = ipv4Length(s, i);
        if (n == 0 || followsVersionWord(s, i) || isOwnMachine(s.substr(i, n))) {
            while (i < s.size() && (isDigitChar(s[i]) || s[i] == '.')) { ++i; }
            continue;
        }
        s.replace(i, n, kHost);
        i += std::strlen(kHost);
    }
}

// 0. What a person typed as a host, whatever it looks like. "192.168.1.256", "192.168.178" and
//    "192,168,1,20" are neither an address nor a name to the rules below, and are somebody's own
//    network all the same. So after the words the program puts before a typed host, EVERYTHING up to
//    the words it puts after one becomes <host>: " on the network", a closing bracket, "; ", " - ",
//    the next sentence, or the end of the line. A quoted host is rule 3's.
std::size_t typedHostEnd(const std::string& s, std::size_t v) {
    std::size_t e = v;
    for (; e < s.size(); ++e) {
        const char c = s[e];
        if (c == ')' || c == '\n' || c == '\r') { break; }
        if (s.compare(e, 2, "; ") == 0 || s.compare(e, 3, " - ") == 0 || s.compare(e, 15, " on the network") == 0) { break; }
        if (c == '.' && e + 2 < s.size() && s[e + 1] == ' ' && isAlphaChar(s[e + 2])) { break; }
    }
    while (e > v && (s[e - 1] == '.' || s[e - 1] == ' ')) { --e; }
    return e;
}

void maskTypedHosts(std::string& s) {
    for (const char* lead : {"could not find the host ", "no hpsdr radio answered at "}) {
        const std::size_t leadLen = std::strlen(lead);
        std::size_t from = 0;
        for (;;) {
            const std::size_t at = lowerAscii(s).find(lead, from);
            if (at == std::string::npos) { break; }
            const std::size_t v = at + leadLen;
            from = v;
            if (v >= s.size() || s[v] == '"' || s.compare(v, std::strlen(kHost), kHost) == 0) { continue; }
            std::size_t e = typedHostEnd(s, v);
            // a port typed or printed after it says which service, not who: it stays
            std::size_t p = e;
            while (p > v && isDigitChar(s[p - 1])) { --p; }
            // (a host with a ':' of its own is an IPv6 address, and its last group is no port)
            if (p < e && p > v + 1 && s[p - 1] == ':' && s.find(':', v) == p - 1) { e = p - 1; }
            if (e == v || isOwnMachine(s.substr(v, e - v))) { continue; }
            s.replace(v, e - v, kHost);
            from = v + std::strlen(kHost);
        }
    }
    // The sentences that repeat a typed host with its port ("could not reach the radio at X:50000"):
    // digits and dots in three parts or more, directly before ":port", is a host. Windows and Linux
    // both read "192.168.178" as an address, so a mistype like it gets as far as these.
    std::size_t i = 0;
    while (i < s.size()) {
        if (!isDigitChar(s[i]) || (i > 0 && (isAlnumChar(s[i - 1]) || s[i - 1] == '_' || s[i - 1] == '.'))) {
            ++i;
            continue;
        }
        std::size_t e = i;
        int dots = 0;
        while (e < s.size() && (isDigitChar(s[e]) || s[e] == '.')) {
            if (s[e] == '.') { ++dots; }
            ++e;
        }
        const bool withPort = e + 1 < s.size() && s[e] == ':' && isDigitChar(s[e + 1]) && s[e - 1] != '.';
        if (dots < 2 || !withPort || isOwnMachine(s.substr(i, e - i))) {
            i = e;
            continue;
        }
        s.replace(i, e - i, kHost);
        i += std::strlen(kHost);
    }
}

void maskNetworkAddresses(std::string& s) {
    maskTypedHosts(s);
    maskUrlHosts(s);
    maskKeyedHosts(s);
    maskSentenceHosts(s);
    maskUncHosts(s);
    maskIpLiterals(s);
}

// SERIAL PORT NUMBERS (0.99.59): "COM5" becomes "COM#" and "/dev/ttyUSB0"
// "/dev/ttyUSB#". A report needs to know that a port was tried, opened or
// refused, and in which order; which number this machine gave it is not
// something it needs.
void maskSerialPortNumbers(std::string& s) {
    std::string low = lowerAscii(s);
    std::size_t i = 0;
    while (i + 3 < s.size()) {
        std::size_t d = std::string::npos;
        if (low.compare(i, 3, "com") == 0 && (i == 0 || !isAlnumChar(s[i - 1]))) {
            d = i + 3;
        } else if (low.compare(i, 8, "/dev/tty") == 0) {
            d = i + 8;
            while (d < s.size() && isAlphaChar(s[d])) { ++d; }
        }
        if (d == std::string::npos) {
            ++i;
            continue;
        }
        std::size_t e = d;
        while (e < s.size() && isDigitChar(s[e])) { ++e; }
        const bool free = e == s.size() || !(isAlnumChar(s[e]) || s[e] == '_');
        if (e > d && e - d <= 3 && free) {
            // Kept in step with `s`: '#' is the same in both.
            s.replace(d, e - d, "#");
            low.replace(d, e - d, "#");
            i = d + 1;
            continue;
        }
        i = d > i ? d : i + 1;
    }
}

// Words that make a line one whose unlabelled numbers might be a frequency.
bool mentionsFrequency(const std::string& low) {
    for (const char* k : {"hz", "freq", "tune", "tuning", "centre", "center", "vfo", "asked for",
                          "answered", "range", "transmit", "keyed", "preset", "offset",
                          "carrier"}) {
        if (low.find(k) != std::string::npos) { return true; }
    }
    return false;
}

bool oneOf(const std::string& w, std::initializer_list<const char*> set) {
    for (const char* s : set) {
        if (w == s) { return true; }
    }
    return false;
}

// Units that say a number is NOT a frequency: sample rates, time, level,
// size, counts. A number carrying one survives on any line.
bool isSafeUnit(const std::string& u) {
    return oneOf(u, {"s/s",   "ks/s",   "ms/s",   "gs/s",    "sps",   "ksps",  "msps",   "gsps",
                     "ms",    "s",      "sec",    "secs",    "second", "seconds", "us",   "\xc2\xb5s",
                     "ns",    "min",    "mins",   "minutes", "db",    "dbm",   "dbfs",   "%",
                     "bytes", "byte",   "b",      "kb",      "kib",   "mb",    "mib",    "gb",
                     "gib",   "bit",    "bits",   "lines",   "line",  "blocks", "block", "samples",
                     "sample", "frames", "frame", "times",   "tries", "attempts", "tune", "tunes",
                     "ppm",   "x"});
}

bool isHertzUnit(const std::string& u) { return oneOf(u, {"hz", "khz", "mhz", "ghz", "thz"}); }

// A number directly after one of these words is an identifier or a code,
// never a frequency: "firmware 2.1", "board id 0", "tuner 2", "error 5".
bool followsSafeWord(const std::string& s, std::size_t start) {
    std::size_t e = start;
    while (e > 0 && (s[e - 1] == ' ' || s[e - 1] == ':' || s[e - 1] == '=')) { --e; }
    std::size_t b = e;
    while (b > 0 && isAlnumChar(s[b - 1])) { --b; }
    if (b == e) { return false; }
    const std::string w = lowerAscii(s.substr(b, e - b));
    return oneOf(w, {"firmware", "version", "ver", "api", "build", "rev", "revision", "id",
                     "tuner", "error", "err", "errno", "code", "exit", "status", "rc", "attempt",
                     "retry"});
}

// DEFAULT DENY, for a line that mentions a frequency: every free-standing
// number becomes "#" unless something says it is not a frequency - a safe
// unit, a safe word before it, a 0x prefix, or a small negative integer (a
// driver error code, "(-5)"). A number glued to a word is part of a name
// (B200, R820T, v1.0.0-rc10, AD9363) and is left alone. A number carrying a
// hertz unit is masked whatever else is true of it.
void maskNumbers(std::string& s) {
    std::string out;
    out.reserve(s.size());
    const std::size_t n = s.size();
    std::size_t i = 0;
    while (i < n) {
        const char c = s[i];
        const bool prevWordy = i > 0 && (isAlnumChar(s[i - 1]) || s[i - 1] == '_');
        const bool signStart = (c == '-' || c == '+') && i + 1 < n && isDigitChar(s[i + 1]) &&
                               !prevWordy && !(i > 0 && s[i - 1] == '.');
        if (!isDigitChar(c) && !signStart) {
            out += c;
            ++i;
            continue;
        }
        if (isDigitChar(c) && prevWordy) {
            // Inside an identifier: copy the rest of it untouched.
            std::size_t e = i;
            while (e < n && (isAlnumChar(s[e]) || s[e] == '_' || s[e] == '.' || s[e] == '-')) { ++e; }
            out.append(s, i, e - i);
            i = e;
            continue;
        }
        const std::size_t start = i;
        if (c == '0' && i + 2 < n && (s[i + 1] == 'x' || s[i + 1] == 'X') &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2])) != 0) {
            std::size_t e = i + 2;
            while (e < n && std::isxdigit(static_cast<unsigned char>(s[e])) != 0) { ++e; }
            out.append(s, i, e - i);
            i = e;
            continue;
        }
        if (signStart) { ++i; }
        bool fraction = false;
        while (i < n && isDigitChar(s[i])) { ++i; }
        while (i + 1 < n && (s[i] == '.' || s[i] == ',') && isDigitChar(s[i + 1])) {
            fraction = true;
            ++i;
            while (i < n && isDigitChar(s[i])) { ++i; }
        }
        if (i < n && (s[i] == 'e' || s[i] == 'E')) {
            std::size_t j = i + 1;
            if (j < n && (s[j] == '+' || s[j] == '-')) { ++j; }
            if (j < n && isDigitChar(s[j])) {
                i = j;
                while (i < n && isDigitChar(s[i])) { ++i; }
                fraction = true;
            }
        }
        const std::size_t end = i;
        std::size_t u = end;
        if (u < n && s[u] == ' ') { ++u; }
        std::size_t ue = u;
        while (ue < n && (isAlphaChar(s[ue]) || s[ue] == '/' || s[ue] == '%' ||
                          static_cast<unsigned char>(s[ue]) == 0xC2 ||
                          static_cast<unsigned char>(s[ue]) == 0xB5)) {
            ++ue;
        }
        if (u == end && ue > u && ue < n && (isDigitChar(s[ue]) || s[ue] == '_')) {
            // Digits, letters, digits with no space: a hex id or a part
            // number ("651FD5EB77...", "2832U2"), not a quantity with a unit.
            std::size_t e = ue;
            while (e < n && (isAlnumChar(s[e]) || s[e] == '_')) { ++e; }
            out.append(s, start, e - start);
            i = e;
            continue;
        }
        const std::string unit = lowerAscii(s.substr(u, ue - u));
        const std::size_t digits = end - start - (signStart ? 1u : 0u);
        bool keep = false;
        if (isHertzUnit(unit)) {
            keep = false;
        } else if (isSafeUnit(unit)) {
            keep = true;
        } else if (s[start] == '-' && !fraction && digits <= 4) {
            keep = true;
        } else if (followsSafeWord(s, start)) {
            keep = true;
        }
        if (keep) {
            out.append(s, start, end - start);
        } else {
            out += '#';
        }
    }
    s.swap(out);
}

// "###.######" -> "#". A run of masked digits still says how many there were,
// and the count of digits in a frequency says which band it is in. Any run of
// '#' with only '.' and ',' between them becomes one '#'.
void collapseMasks(std::string& s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '#') {
            out += s[i++];
            continue;
        }
        std::size_t last = i;
        std::size_t j = i + 1;
        while (j < s.size() && (s[j] == '#' || s[j] == '.' || s[j] == ',')) {
            if (s[j] == '#') { last = j; }
            ++j;
        }
        out += '#';
        i = last + 1;
    }
    s.swap(out);
}

// The DiagLog stamp, "HH:MM:SS.mmm", which is not data about anybody.
std::size_t stampLength(const std::string& s) {
    if (s.size() < 12) { return 0; }
    static const char kShape[] = "dd:dd:dd.ddd";
    for (std::size_t k = 0; k < 12; ++k) {
        if (kShape[k] == 'd' ? !isDigitChar(s[k]) : s[k] != kShape[k]) { return 0; }
    }
    return 12;
}

// THE NAMES A REPORT ALREADY LISTS, as scrubUploadLog(lines, inventory) keeps
// them: each "name version" entry and the name without its version, longest
// first so the whole entry wins over its own name. Only entries with a letter
// in them and at least three characters: a bare number is exactly what the
// rule below exists to mask, whoever claims it as a name.
std::vector<std::string> namesToKeep(const std::vector<std::string>& inventory) {
    std::vector<std::string> out;
    auto add = [&out](const std::string& s) {
        if (s.size() < 3) { return; }
        bool letter = false;
        for (const char c : s) { letter = letter || isAlphaChar(c); }
        if (!letter) { return; }
        if (std::find(out.begin(), out.end(), s) == out.end()) { out.push_back(s); }
    };
    for (const std::string& e : inventory) {
        add(e);
        const std::size_t sp = e.find_last_of(' ');
        if (sp != std::string::npos && sp > 0) { add(e.substr(0, sp)); }
    }
    std::stable_sort(out.begin(), out.end(),
                     [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    return out;
}

// A kept name is swapped for a token while the rules run and put back after.
// The token is \x01, letters from {Q,W,X,J} (the index in base 4) and \x02:
// no digit for the number rule to mask, and no letter run that could spell
// any of mentionsFrequency's words, so a token neither is masked nor makes
// its line look like one that names a frequency.
std::string keepToken(std::size_t index) {
    static const char kDigits[4] = {'Q', 'W', 'X', 'J'};
    std::string t(1, '\x01');
    do {
        t += kDigits[index % 4u];
        index /= 4u;
    } while (index != 0);
    t += '\x02';
    return t;
}

std::string scrubLineKeeping(const std::string& line, const std::vector<std::string>& keep) {
    const std::size_t stamp = stampLength(line);
    // A SOUND DEVICE'S NAME FIRST (noteSoundDeviceName): the rules below change letters inside a name ("<name>'s"), and a changed name is not found.
    std::string body = maskSoundDeviceNames(line.substr(stamp));
    // THE FREQUENCY JUDGEMENT READS THIS, UNTOUCHED BY THE KEEP SUBSTITUTION
    // BELOW (0.99.44 repair). A kept name can itself carry one of
    // mentionsFrequency's words - "406 MHz Beacons" reads exactly like a tuned
    // frequency - and once that name is swapped for its token the word is
    // gone from `body`, so a line whose ONLY frequency word was inside the
    // kept name looked like it never mentioned one at all, and a genuine bare
    // frequency elsewhere on the same line ("... 406 MHz Beacons 1.0.0 ...
    // 144800000 ...") escaped masking entirely. Judging the ORIGINAL text
    // means the kept name still marks its line as frequency-bearing even
    // after its own token has taken its place.
    const std::string originalBody = body;
    // Only where the name stands on its own: "406 MHz Beacons" inside
    // "X406 MHz Beacons2" is somebody else's text.
    std::vector<std::pair<std::string, std::string>> held;
    for (const std::string& name : keep) {
        std::size_t at = 0;
        while ((at = body.find(name, at)) != std::string::npos) {
            const std::size_t end = at + name.size();
            const bool freeStart = at == 0 || !isAlnumChar(body[at - 1]);
            const bool freeEnd = end >= body.size() || !isAlnumChar(body[end]);
            if (!freeStart || !freeEnd) {
                ++at;
                continue;
            }
            const std::string token = keepToken(held.size());
            held.emplace_back(token, name);
            body.replace(at, name.size(), token);
            at += token.size();
        }
    }
    stripSerials(body);
    maskUsbInstanceIds(body);
    maskSoapyLabelSerials(body);
    maskUserDirs(body);
    maskNetworkAddresses(body);
    maskSerialPortNumbers(body);
    maskQuotedNames(body);
    maskPossessiveNamesInParens(body);
    // A line at the ring's width was CUT: whatever named its numbers may be
    // in the part that was lost ("... at 2048000 S/s, 127.825" with the
    // " MHz" gone), so it is treated as naming a frequency.
    const bool cut = line.size() >= static_cast<std::size_t>(DiagLog::kLineBytes) - 1u;
    if (cut || mentionsFrequency(lowerAscii(originalBody))) { maskNumbers(body); }
    collapseMasks(body);
    // The kept names back, each where its token still stands. A token some
    // rule consumed (a name inside quotes becomes '<name>') stays consumed,
    // which errs the safe way.
    for (const auto& [token, name] : held) {
        const std::size_t at = body.find(token);
        if (at != std::string::npos) { body.replace(at, token.size(), name); }
    }
    return line.substr(0, stamp) + body;
}

}  // namespace

std::string scrubUploadLine(const std::string& line) {
    return scrubLineKeeping(line, std::vector<std::string>());
}

std::string scrubUploadPath(const std::string& path) {
    std::string out = path;
    // 1. The base directory, written as the variable it came from. This finds
    //    the account name wherever the profile lives (a redirected profile on
    //    D:\ has no \Users\ in it for step 2 to find).
#if defined(_WIN32)
    const char* const vars[] = {"LOCALAPPDATA"};
#else
    const char* const vars[] = {"XDG_STATE_HOME", "HOME"};
#endif
    for (const char* var : vars) {
        const char* v = std::getenv(var);
        if (v == nullptr) { continue; }
        std::string base = v;
        while (base.size() > 1 && (base.back() == '\\' || base.back() == '/')) { base.pop_back(); }
        if (base.size() < 2 || out.size() < base.size()) { continue; }
#if defined(_WIN32)
        const bool prefix = lowerAscii(out.substr(0, base.size())) == lowerAscii(base);
        const std::string name = std::string("%") + var + "%";
#else
        const bool prefix = out.compare(0, base.size(), base) == 0;
        const std::string name = std::string("$") + var;
#endif
        const bool whole = out.size() == base.size() || out[base.size()] == '\\' ||
                           out[base.size()] == '/';
        if (prefix && whole) {
            out = name + out.substr(base.size());
            break;
        }
    }
    // 2. Whatever is left (a FOXSDR_DIAG_DIR override, say) is still shown,
    //    because where the files ARE is the point of the field - with the
    //    account name masked by the same rule a log line gets.
    maskUserDirs(out);
    return out;
}

std::string maskAccountNames(const std::string& text) {
    std::string out = text;
    maskUserDirs(out);
    return out;
}

std::vector<std::string> scrubUploadLog(const std::vector<std::string>& lines) {
    return scrubUploadLog(lines, std::vector<std::string>());
}

std::vector<std::string> scrubUploadLog(const std::vector<std::string>& lines,
                                        const std::vector<std::string>& inventory) {
    const std::vector<std::string> keep = namesToKeep(inventory);
    std::vector<std::string> out;
    out.reserve(lines.size());
    std::size_t i = 0;
    while (i < lines.size()) {
        if (!isUsbInventoryLine(lines[i])) {
            out.push_back(scrubLineKeeping(lines[i], keep));
            ++i;
            continue;
        }
        // A run of listing lines becomes ONE line that says how many were left
        // out, stamped like the first of them, so a reader knows the driver
        // was listing devices and that the report is not hiding anything else.
        const std::size_t first = i;
        while (i < lines.size() && isUsbInventoryLine(lines[i])) { ++i; }
        const std::size_t stamp = stampLength(lines[first]);
        std::string marker = lines[first].substr(0, stamp);
        if (stamp > 0) { marker += " info "; }
        marker += "vendor: libusb: " + std::to_string(i - first) +
                  ((i - first) == 1 ? " line" : " lines") +
                  " listing this machine's USB devices left out";
        out.push_back(marker);
    }
    return out;
}

std::string scrubVendorLine(const std::string& line) {
    std::string out = line;

    // Serial numbers - the same rule every uploaded line gets, see
    // stripSerials above.
    stripSerials(out);

    // Anything that names a frequency, tuning or hertz has its digits masked.
    // What somebody listens to must never reach a report, and a driver's
    // "Setting center freq: 101100000" is exactly that.
    const std::string low = lowerAscii(out);
    if (low.find("freq") != std::string::npos || low.find("tune") != std::string::npos ||
        low.find("hz") != std::string::npos) {
        for (char& c : out) {
            if (c >= '0' && c <= '9') { c = '#'; }
        }
    }
    return out;
}

std::string stderrFileName(unsigned long processId) {
    return "stderr-" + std::to_string(processId) + ".txt";
}

namespace {

// The part of a panic's source path that belongs to the LIBRARY and not to whoever built it or runs it, or "" when there is none. Three shapes only:
//   .../registry/src/<index folder>/<crate>-<version>/src/<file>.rs   -> "<crate>-<version>/src/<file>.rs"   (a crate from the package registry)
//   /rustc/<commit>/library/core/src/<file>.rs                         -> "library/core/src/<file>.rs"         (the toolchain's own library)
//   internal/... api/... library/... src/... (relative, nothing above)  -> as it is                              (a path the build made relative: Slint's own)
// Every character is a letter, a digit or one of "_.-+", a component is never "." or "..", and there are at most eight: anything else, an absolute path with
// no registry or toolchain anchor above all, is "" and the caller masks the whole path.
std::string libraryRelativePath(const std::string& token) {
    std::string t = token;
    for (char& c : t) { if (c == '\\') { c = '/'; } }
    std::string low = t;
    for (char& c : low) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    std::string rest;
    const std::size_t reg = low.find("/registry/src/");
    const std::size_t rustc = low.find("/rustc/");
    if (reg != std::string::npos) {
        const std::size_t slash = t.find('/', reg + 14);          // past "/registry/src/": the index folder, then the crate
        if (slash == std::string::npos) { return std::string(); }
        rest = t.substr(slash + 1);
    } else if (rustc != std::string::npos) {
        const std::size_t slash = t.find('/', rustc + 7);         // the commit's folder
        if (slash == std::string::npos) { return std::string(); }
        rest = t.substr(slash + 1);
        if (rest.rfind("library/", 0) != 0) { return std::string(); }
    } else {
        if (t.empty() || t[0] == '/' || t.find(':') != std::string::npos) { return std::string(); }
        static const char* const roots[] = {"internal/", "api/", "library/", "src/"};
        bool known = false;
        for (const char* r : roots) { known = known || t.rfind(r, 0) == 0; }
        if (!known) { return std::string(); }
        rest = t;
    }
    if (rest.empty()) { return std::string(); }
    // a registry path is "<crate>-<version>/src/<file>.rs" at the least; anything shorter (a path that only looks like one) is masked whole
    if (reg != std::string::npos && std::count(rest.begin(), rest.end(), '/') < 2) { return std::string(); }
    int parts = 0;
    std::size_t at = 0;
    while (at <= rest.size()) {
        std::size_t end = rest.find('/', at);
        if (end == std::string::npos) { end = rest.size(); }
        const std::string comp = rest.substr(at, end - at);
        if (comp.empty() || comp == "." || comp == ".." || ++parts > 8) { return std::string(); }
        for (const char c : comp) {
            if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '.' && c != '-' && c != '+') { return std::string(); }
        }
        at = end + 1;
    }
    return rest;
}

}  // namespace

std::string keepPanicLocations(const std::string& line) {
    // A RUST PANIC NAMES THE LINE THAT PANICKED: "thread 'main' panicked at internal\core\string.rs:581:85:". The position decides a crash
    // group (0.99.110's Option::unwrap report lost it to the path scrub). 0.99.112 to 0.99.120 sent the position only, the whole path-and-file token
    // becoming "<path>", because a crash report carries no file paths and a path may run through a user's folders. SP2 (0.99.121): the position of a
    // panic inside a LIBRARY says little without the library's file (the one 0.99.119 Slint panic read "<path>:47:5"), so the part of the path that
    // belongs to the library is kept (libraryRelativePath above: the crate's folder under the registry, the toolchain's "library/...", or a relative path
    // from a known library root) and every other path, whole, still becomes the literal "<path>". ":<line>:<column>" stays. A ".rs" without both numbers
    // is left as found. THE PRIVACY PAGE SAYS "no file names" for crash reports: this needs the owner's word on that sentence before it ships.
    static const auto pathChar = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.' || c == '-' || c == '\\' || c == '/' || c == ':';
    };
    std::string out;
    std::size_t i = 0;
    while (i < line.size()) {
        const std::size_t dot = line.find(".rs:", i);
        if (dot == std::string::npos) { out.append(line, i, std::string::npos); break; }
        std::size_t p = dot + 4;
        const std::size_t lineStart = p;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p])) != 0) { ++p; }
        if (p == lineStart || p >= line.size() || line[p] != ':') { out.append(line, i, dot + 4 - i); i = dot + 4; continue; }
        const std::size_t colStart = ++p;
        while (p < line.size() && std::isdigit(static_cast<unsigned char>(line[p])) != 0) { ++p; }
        if (p == colStart) { out.append(line, i, dot + 4 - i); i = dot + 4; continue; }
        std::size_t k = dot;
        while (k > i && pathChar(line[k - 1])) { --k; }
        while (k < dot && line[k] == ':') { ++k; }   // a ':' that only punctuates ("at:") is not part of the path
        out.append(line, i, k - i);
        const std::string keep = libraryRelativePath(line.substr(k, dot + 3 - k));
        out += keep.empty() ? std::string("<path>") : keep;
        out.append(line, dot + 3, p - (dot + 3));   // ".rs"'s tail is not repeated: ":<line>:<column>"
        i = p;
    }
    return out;
}

std::vector<std::string> readStderrTailForReport(const std::string& logDir, unsigned long processId,
                                                 std::size_t maxLines) {
    std::vector<std::string> out;
    if (logDir.empty() || maxLines == 0) { return out; }
    std::string bytes;
    bool partialFirst = false;
    {
        std::ifstream in(std::filesystem::path(logDir) / stderrFileName(processId), std::ios::binary);
        if (!in) { return out; }
        in.seekg(0, std::ios::end);
        const std::streamoff size = in.tellg();
        if (size <= 0) { return out; }
        const std::streamoff want = static_cast<std::streamoff>(kStderrTailReadBytes);
        const std::streamoff start = size > want ? size - want : 0;
        partialFirst = start > 0;
        in.seekg(start, std::ios::beg);
        bytes.resize(static_cast<std::size_t>(size - start));
        in.read(&bytes[0], static_cast<std::streamsize>(bytes.size()));
        bytes.resize(static_cast<std::size_t>(in.gcount()));
    }
    // Lines, on LF or CR; the first is dropped when the read began part-way through the file.
    std::vector<std::string> lines;
    std::string cur;
    for (const char c : bytes) {
        if (c == '\n' || c == '\r') {
            lines.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    lines.push_back(cur);
    if (partialFirst && !lines.empty()) { lines.erase(lines.begin()); }
    for (std::string& line : lines) {
        // Printable ASCII only: a control character or a byte of an unknown encoding is '?'.
        for (char& c : line) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u >= 0x7F) { c = (u == '\t') ? ' ' : '?'; }
        }
        std::size_t b = 0;
        std::size_t e = line.size();
        while (b < e && line[b] == ' ') { ++b; }
        while (e > b && line[e - 1] == ' ') { --e; }
        if (b == e) { continue; }
        // THE WHOLE LINE is scrubbed before it is cut into pieces, so that a name or an address
        // is never split across two of them; the pieces are short enough that the upload
        // scrub does not take one for a line cut at the ring's width.
        // ... and every file path in it becomes the one token "<path>" (radioreport::pathsToToken, the rule the radio reports use): a library's last
        // words often name a file (a file it could not open, a panic's source location), and a report carries no file names and no paths. The words
        // around the path, which say WHAT failed, stay.
        // (a Rust panic's "file.rs:line:column" first becomes "<path>:line:column": keepPanicLocations keeps the position, never the file name)
        const std::string clean = radioreport::pathsToToken(scrubUploadLine(scrubVendorLine(keepPanicLocations(line.substr(b, e - b)))));
        for (std::size_t at = 0; at < clean.size(); at += kStderrTailLineChars) {
            out.push_back("stderr: " + clean.substr(at, kStderrTailLineChars));
        }
    }
    if (out.size() > maxLines) {
        // THE PANIC MUST SURVIVE THE CUT. With RUST_BACKTRACE set a panic is followed by a long backtrace, and the newest
        // lines alone would drop "panicked at <file>:<line>:<column>" and its message, which is what decides the crash group.
        // The newest panic line and the line after it (the message) are kept, then the newest of the rest.
        std::size_t panic = out.size();
        for (std::size_t q = out.size(); q > 0; --q) {
            if (out[q - 1].find("panicked at") != std::string::npos) { panic = q - 1; break; }
        }
        const std::size_t cut = out.size() - maxLines;
        if (panic < cut && maxLines >= 3) {
            std::vector<std::string> kept;
            kept.push_back(out[panic]);
            if (panic + 1 < out.size()) { kept.push_back(out[panic + 1]); }
            for (std::size_t q = cut + kept.size(); q < out.size(); ++q) { kept.push_back(out[q]); }
            out.swap(kept);
        } else {
            out.erase(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(cut));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// stderr capture
// ---------------------------------------------------------------------------
#if defined(_WIN32)
namespace {

std::mutex g_captureMutex;
bool g_captureActive = false;
HANDLE g_origStderr = nullptr;

void emitVendorLine(LineRateLimiter& limiter, const std::string& raw) {
    std::uint64_t suppressed = 0;
    const bool ok = limiter.admit(::GetTickCount64(), suppressed);
    if (suppressed != 0) {
        DiagLog::instance().writef("info", "vendor: %llu more lines suppressed",
                                   static_cast<unsigned long long>(suppressed));
    }
    if (ok) {
        DiagLog::instance().writef("info", "vendor: %s", scrubVendorLine(raw).c_str());
    }
}

// What the reader does with each run of bytes, pipe or file: whole lines become vendor: lines.
void pumpStderrBytes(LineRateLimiter& limiter, std::string& pending, const char* buf, DWORD n) {
    pending.append(buf, n);
    std::size_t at = 0;
    for (;;) {
        const std::size_t nl = pending.find('\n', at);
        if (nl == std::string::npos) { break; }
        std::string line = pending.substr(at, nl - at);
        at = nl + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (!line.empty()) { emitVendorLine(limiter, line); }
    }
    pending.erase(0, at);
    // A driver that never sends a newline (UHD's "O" and "D" indicators
    // are single characters) must not be able to hold a line back for
    // ever, nor grow it without bound.
    if (pending.size() >= 512) {
        emitVendorLine(limiter, pending);
        pending.clear();
    }
}

// The reader. Blocks in ReadFile for the life of the process; the write end
// is fd 2 and is never closed, so this thread ends when the process does.
void stderrReaderMain(HANDLE rd) {
    LineRateLimiter limiter;
    std::string pending;
    char buf[1024];
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(rd, buf, sizeof(buf), &n, nullptr) == 0 || n == 0) { break; }
        pumpStderrBytes(limiter, pending, buf, n);
    }
    ::CloseHandle(rd);
}

// THE LAST-WORDS FILE (see stderrFileName in diag_log.hpp): fd 2 itself, opened append-only
// and write-through in the log folder, so that what a dying process prints is already in the
// file system when it dies. Replaced at each start (the name carries the process id, and a
// reused id's old file is deleted first); files of other processes left more than three days
// are cleared. INVALID_HANDLE_VALUE when diagnostics are off or the folder is not there - the
// capture then uses its pipe, as it always did.
HANDLE openStderrFile(std::wstring& pathOut) {
    DiagLog& log = DiagLog::instance();
    if (!log.fileEnabled()) { return INVALID_HANDLE_VALUE; }
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(log.filePath()).parent_path();
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) { return INVALID_HANDLE_VALUE; }
    {
        int examined = 0;
        const auto now = std::filesystem::file_time_type::clock::now();
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end && examined < 400;
             it.increment(ec), ++examined) {
            const std::string name = it->path().filename().string();
            if (name.rfind("stderr-", 0) != 0 || name.size() < 12 ||
                name.compare(name.size() - 4, 4, ".txt") != 0) {
                continue;
            }
            std::error_code te;
            const auto when = std::filesystem::last_write_time(it->path(), te);
            if (!te && now - when > std::chrono::hours(72)) {
                std::error_code re;
                std::filesystem::remove(it->path(), re);
            }
        }
    }
    const std::filesystem::path path = dir / stderrFileName(::GetCurrentProcessId());
    ::DeleteFileW(path.c_str());
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;   // the enumeration child is handed it, as it was handed the pipe
    const HANDLE h = ::CreateFileW(path.c_str(), FILE_APPEND_DATA,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                                   nullptr);
    if (h == INVALID_HANDLE_VALUE) { return INVALID_HANDLE_VALUE; }
    pathOut = path.wstring();
    return h;
}

// The reader of that file: the same lines to the log as the pipe's reader gave, polled (a
// file cannot be waited on for data) every 20 ms, and the file emptied when it has been read
// to its end past kStderrFileMaxBytes - the writer only ever appends, so emptying is safe.
void stderrFileReaderMain(std::wstring path) {
    const HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    LineRateLimiter limiter;
    std::string pending;
    char buf[1024];
    for (;;) {
        DWORD n = 0;
        if (::ReadFile(h, buf, sizeof(buf), &n, nullptr) == 0) { break; }
        if (n != 0) {
            pumpStderrBytes(limiter, pending, buf, n);
            continue;
        }
        LARGE_INTEGER pos{};
        LARGE_INTEGER size{};
        LARGE_INTEGER zero{};
        if (::SetFilePointerEx(h, zero, &pos, FILE_CURRENT) != 0 && ::GetFileSizeEx(h, &size) != 0 &&
            size.QuadPart >= static_cast<LONGLONG>(kStderrFileMaxBytes) && pos.QuadPart == size.QuadPart) {
            ::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN);
            ::SetEndOfFile(h);
        }
        ::Sleep(20);
    }
    ::CloseHandle(h);
}

}  // namespace
#endif

bool stderrIsWatchedConsole() {
#if defined(_WIN32)
    HANDLE h = ::GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) { return false; }
    if (::GetFileType(h) != FILE_TYPE_CHAR) { return false; }
    DWORD mode = 0;
    // A character device that is not a console (NUL, a serial port) has no
    // reader either.
    if (::GetConsoleMode(h, &mode) == 0) { return false; }
    // THE DISTINCTION THAT MATTERS. Until 0.99.69 cascade.exe was a console-
    // subsystem binary, so a Start Menu launch got a console too - one Windows
    // created for it, with nothing else attached and nobody reading it (now such a
    // launch has none, and the check above has already said no). A terminal
    // launch shares the shell's console (borrowed, console_owner.hpp), so the
    // shell is on the list as well. Only the second is a person watching.
    DWORD pids[4] = {};
    const DWORD n = ::GetConsoleProcessList(pids, 4);
    return n > 1;
#else
    return false;
#endif
}

bool installStderrCapture(bool evenIfConsole) {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lk(g_captureMutex);
    if (g_captureActive) { return true; }
    if (!evenIfConsole && stderrIsWatchedConsole()) { return false; }

    // The write end is INHERITABLE on purpose: the device-enumeration child
    // (soapy_enum_proc.cpp) is handed the parent's stderr so that UHD's
    // discovery errors go where they always went - which is now this log.
    // The read end must not be, or a child would hold it open.
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    // THE WRITE END IS A FILE when diagnostics are on (see stderrFileName), a pipe otherwise.
    HANDLE rd = nullptr;
    HANDLE wr = nullptr;
    std::wstring filePath;
    bool toFile = false;
    {
        const HANDLE f = openStderrFile(filePath);
        if (f != INVALID_HANDLE_VALUE) {
            wr = f;
            toFile = true;
        }
    }
    if (!toFile) {
        if (::CreatePipe(&rd, &wr, &sa, 0) == 0) { return false; }
        ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    }

    // A PRIVATE duplicate of the old stderr, taken before the CRT's fd 2 is
    // replaced: _dup2 closes whatever fd 2 held, and the CRT's copy is the
    // same handle GetStdHandle returns. The crash handler writes its one
    // attribution line to this so it does not come back through the pipe.
    HANDLE orig = ::GetStdHandle(STD_ERROR_HANDLE);
    HANDLE origDup = nullptr;
    if (orig != nullptr && orig != INVALID_HANDLE_VALUE) {
        if (::DuplicateHandle(::GetCurrentProcess(), orig, ::GetCurrentProcess(), &origDup, 0,
                              FALSE, DUPLICATE_SAME_ACCESS) == 0) {
            origDup = nullptr;
        }
    }

    // The CRT first: fd 2 is what fprintf(stderr) in this process and in every
    // DLL sharing ucrtbase writes to. `wfd` is kept open deliberately - closing
    // it would close `wr`, which the std handle below hands to later-loaded
    // vendor modules with their own CRT.
    const int wfd = ::_open_osfhandle(reinterpret_cast<intptr_t>(wr), _O_WRONLY | _O_BINARY);
    if (wfd < 0) {
        if (rd != nullptr) { ::CloseHandle(rd); }
        ::CloseHandle(wr);
        if (origDup != nullptr) { ::CloseHandle(origDup); }
        return false;
    }
    if (::_dup2(wfd, 2) != 0) {
        ::_close(wfd);
        if (rd != nullptr) { ::CloseHandle(rd); }
        if (origDup != nullptr) { ::CloseHandle(origDup); }
        return false;
    }
    // Then the process std handle, which is what a vendor module with its own
    // statically linked CRT reads when it is loaded (all of them are loaded
    // after this point - at the first enumeration - so they inherit the pipe).
    ::SetStdHandle(STD_ERROR_HANDLE, wr);
    // stderr is unbuffered by contract, but a redirected one can be given a
    // buffer by code that does not know about this capture; a driver's line
    // must be in the pipe before the driver goes on to fault.
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    g_origStderr = origDup;
    if (toFile) {
        std::thread(stderrFileReaderMain, filePath).detach();
    } else {
        std::thread(stderrReaderMain, rd).detach();
    }
    g_captureActive = true;
    diagLogf("diag: stderr capture on - driver and library lines are recorded as vendor:");
    if (toFile) {
        diagLogf("diag: stderr is also kept in a file in the log folder for the sentinel (stderr-%lu.txt)",
                 static_cast<unsigned long>(::GetCurrentProcessId()));
    }
    return true;
#else
    (void)evenIfConsole;
    return false;
#endif
}

bool stderrCaptureActive() {
#if defined(_WIN32)
    std::lock_guard<std::mutex> lk(g_captureMutex);
    return g_captureActive;
#else
    return false;
#endif
}

void* originalStderrHandle() {
#if defined(_WIN32)
    // No lock: the crash handler reads this and must not wait on a mutex
    // another thread may hold. Both values are written once, before the
    // capture is announced active, and never again.
    return g_captureActive ? static_cast<void*>(g_origStderr) : nullptr;
#else
    return nullptr;
#endif
}

}  // namespace cascade::core
