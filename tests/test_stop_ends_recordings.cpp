// test_stop_ends_recordings.cpp - a recording belongs to one unbroken run of
// one source: every way the receiver stops, faults or changes source ends the
// takes it should, through the real application.
//
// THE BUGS (0.99.35, found by review of app_window.cpp).
//   * The desktop STOP dome and the Start/Stop key ended any IQ or audio take
//     before stopping the pipeline, but the old control-request path with
//     running=false (the stop used by the WEB REMOTE and by PLUGINS through
//     the host API; CAT has no command that sets the run state) and the radar
//     scope's POWER button only called pipeline_.stop(). The take was left
//     open: REC still on, the WAV header still declaring zero samples on
//     disk, and the next start appended to the same file across the gap.
//   * A DRIVER FAULT drops the run flag, so nothing ended the takes at all:
//     the REC card kept its clock running over files nothing was reaching,
//     and a START (or the automatic reopen of a SoapySDR radio) restarted the
//     receiver with the recorders still hooked in, splicing the same take
//     across the fault.
//   * A SOURCE SWITCH AT THE SAME SAMPLE RATE (to the generator, or the patch
//     page borrowing the receiver's radio) kept an I/Q take open and filled
//     it with the NEW source's samples. Only a rate change ended it.
//
// TWO HALVES, because the paths are not equally reachable from a test:
//
// 1. END TO END. The application is started as a child with the web server
//    on a loopback port and driven over HTTP; what it reports AND the files
//    on disk are checked. Four sessions:
//      web stop   - on the generator: record, stop, restart; both takes must
//                   end at the stop with honest headers and stay ended.
//      idle stop  - on the generator, nothing recording, the audio mutex held
//                   by the application itself (0.99.68): the stop must spend
//                   no time on the recorders, which had nothing to end.
//      fault      - on an I/Q file, which is the fault seam: the file is
//                   overwritten with a stub mid-take, the source's read fails
//                   and the pipeline latches the fault. Both takes must end
//                   on that alone, with the reason reported BESIDE an earlier
//                   refused start (never over it); a take armed after the
//                   fault must survive until a stop; a SECOND fault within a
//                   frame of a START (both takes armed, START pressed on the
//                   still-broken file) must end them too; and a START after
//                   all that must not reopen or grow any file.
//      switch     - on an I/Q file at the generator's own 2 MS/s, switched
//                   to the generator from the web remote: the I/Q take must
//                   end at the switch with the reason as a NOTICE (not an
//                   error, which would light the web FAIL lamp), and the
//                   audio take carries on.
//    Every session runs with every profile directory, the recording
//    directory and every network endpoint in scratch or at a closed port,
//    asserts its source before recording anything (never a radio), and
//    removes its scratch tree on every path out.
//
// 2. EVERY STOP, START AND SOURCE SWAP GOES THROUGH ONE ROUTINE. POWER, the
//    key and the patch page cannot be pressed from here without pixel
//    coordinates, so the source of src/gui is read: pipeline_.stop() may
//    appear only in stopReceiver() and run()'s teardown, pipeline_.start()
//    only in startReceiver(), pipeline_.setSource only in installSource();
//    stopReceiver() must end both takes before it stops the pipeline;
//    startReceiver() must ask about a fault before it starts and forget the
//    old fault after; and each of the four user stop paths must call
//    stopReceiver().
//
// WHAT IS NOT COVERED. The dome, the key and POWER are held only by the
// source scan, never pressed. A fault that lands AFTER a frame's check and is
// then cleared by a start in the SAME frame is closed by startReceiver()
// asking first, which the scan pins; the timing itself is not staged, since
// nothing here can place a fault between two lines of one frame. The
// SoapySDR automatic reopen (pollSoapyRecovery) needs a vendor driver that
// faults and is covered by reading only. The web page's FAIL lamp is
// JavaScript in the browser; this test checks the field it reads
// (recordError) and not the lamp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/recorder.hpp"
#include "core/unique_file.hpp"
#include "net/web_auth.hpp"
#include "test_check.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace fs = std::filesystem;

namespace {

// --- Environment for the child ------------------------------------------------

// Set in BOTH the CRT and the OS copy on Windows: CreateProcess hands the
// child the OS block, and a later getenv in this process reads the CRT's.
void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::_putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

fs::path scratchDir() {
#if defined(_WIN32)
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
    return base / (std::string("cascade-stoprec-") + std::to_string(::GetCurrentProcessId()));
#else
    return fs::path("/tmp") / (std::string("cascade-stoprec-") + std::to_string(::getpid()));
#endif
}

// A port nobody is listening on right now: bind one, read it back, CLOSE it.
// Raw sockets on purpose - an httplib::Server that was bound but never
// listened keeps its socket open, and Windows lets the child bind the same
// port beside it, so connections went to a listener nobody accepted on.
int freeLoopbackPort() {
#if defined(_WIN32)
    WSADATA wsa;
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { return 0; }
    const SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { return 0; }
#else
    const int s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { return 0; }
#endif
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    int port = 0;
    if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        socklen_t len = sizeof a;
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0) {
            port = ntohs(a.sin_port);
        }
    }
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
    return port;
}

// --- The child application ------------------------------------------------------

constexpr char kTestPassword[] = "a-test-only-password-for-the-child";

class Child {
public:
    bool start(const fs::path& logPath) {
#if defined(_WIN32)
        // FOXSDR_TEST_APP_EXE: another build of the application to run instead (the stage-5e measurement ran this test against the 5d binary
        // and this tree's, side by side). Unset: the one built beside this test.
        const char* other = std::getenv("FOXSDR_TEST_APP_EXE");
        const std::string exe = (other != nullptr && *other != '\0') ? std::string(other) : std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof sa;
        sa.bInheritHandle = TRUE;
        log_ = ::CreateFileW(logPath.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (log_ == INVALID_HANDLE_VALUE) { return false; }
        // The child inherits the log handle and NOTHING else: sockets are
        // inheritable by default on Windows, so a plain bInheritHandles=TRUE
        // would hand it every socket this process holds.
        SIZE_T attrBytes = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attrBytes);
        std::vector<unsigned char> attrBuf(attrBytes);
        auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
        if (!::InitializeProcThreadAttributeList(attrs, 1, 0, &attrBytes)) { return false; }
        HANDLE inherit[1] = {log_};
        ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                    sizeof inherit, nullptr, nullptr);
        STARTUPINFOEXA si{};
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = nullptr;
        si.StartupInfo.hStdOutput = log_;
        si.StartupInfo.hStdError = log_;
        si.lpAttributeList = attrs;
        // A frame count far beyond anything this test needs: the child is
        // ended by closing its window once the checks are done, so the run
        // never races its own frame budget.
        std::string cmd = "\"" + exe + "\" --frames 200000";
        std::vector<char> buf(cmd.begin(), cmd.end());
        buf.push_back('\0');
        const BOOL ok = ::CreateProcessA(nullptr, buf.data(), nullptr, nullptr, TRUE,
                                         EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr,
                                         &si.StartupInfo, &pi_);
        ::DeleteProcThreadAttributeList(attrs);
        return ok != FALSE;
#else
        const std::string exe = std::string(CASCADE_APP_BINDIR) + "/cascade";
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC,
                                         0644);
        posix_spawn_file_actions_adddup2(&fa, 1, 2);
        std::string a0 = exe, a1 = "--frames", a2 = "200000";
        char* argv[] = {a0.data(), a1.data(), a2.data(), nullptr};
        const int rc = posix_spawn(&pid_, exe.c_str(), &fa, nullptr, argv, environ);
        posix_spawn_file_actions_destroy(&fa);
        return rc == 0;
#endif
    }

    bool alive() {
#if defined(_WIN32)
        return pi_.hProcess != nullptr && ::WaitForSingleObject(pi_.hProcess, 0) == WAIT_TIMEOUT;
#else
        if (pid_ <= 0) { return false; }
        int st = 0;
        const pid_t r = ::waitpid(pid_, &st, WNOHANG);
        if (r == pid_) {
            pid_ = -1;
            return false;
        }
        return r == 0;
#endif
    }

    // Ends THIS child and nothing else: addressed by the process id it was
    // started with, never by name. Windows closes the main window, which
    // runs the application's own teardown; returns false if that did not
    // end it and it had to be terminated. POSIX has no close to send to an
    // Xvfb window from here, so the child is signalled.
    bool finish() {
#if defined(_WIN32)
        if (pi_.hProcess == nullptr) { return true; }
        bool clean = true;
        if (alive()) {
            struct Ctx {
                DWORD pid;
                int posted;
            } ctx{pi_.dwProcessId, 0};
            ::EnumWindows(
                [](HWND h, LPARAM lp) -> BOOL {
                    auto* c = reinterpret_cast<Ctx*>(lp);
                    DWORD pid = 0;
                    ::GetWindowThreadProcessId(h, &pid);
                    if (pid != c->pid) { return TRUE; }
                    char title[128] = {};
                    ::GetWindowTextA(h, title, sizeof title);
                    if (std::strncmp(title, "FoxSDR ", 7) == 0) {
                        ::PostMessageA(h, WM_CLOSE, 0, 0);
                        ++c->posted;
                    }
                    return TRUE;
                },
                reinterpret_cast<LPARAM>(&ctx));
            if (ctx.posted == 0 || ::WaitForSingleObject(pi_.hProcess, 30000) != WAIT_OBJECT_0) {
                clean = false;
                ::TerminateProcess(pi_.hProcess, 1);
                ::WaitForSingleObject(pi_.hProcess, 10000);
            }
        }
        ::CloseHandle(pi_.hThread);
        ::CloseHandle(pi_.hProcess);
        pi_ = PROCESS_INFORMATION{};
        if (log_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(log_);
            log_ = INVALID_HANDLE_VALUE;
        }
        return clean;
#else
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            int st = 0;
            ::waitpid(pid_, &st, 0);
            pid_ = -1;
        }
        return true;
#endif
    }

    ~Child() { finish(); }

private:
#if defined(_WIN32)
    PROCESS_INFORMATION pi_{};
    HANDLE log_ = INVALID_HANDLE_VALUE;
#else
    pid_t pid_ = -1;
#endif
};

// --- HTTP ---------------------------------------------------------------------

bool getStatus(httplib::Client& cli, nlohmann::json& out) {
    auto res = cli.Get("/api/status");
    if (!res || res->status != 200) { return false; }
    try {
        out = nlohmann::json::parse(res->body);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

bool control(httplib::Client& cli, const std::string& body) {
    auto res = cli.Post("/api/control", body, "application/json");
    return res && res->status == 202;
}

// Polls the status until `pred` holds or `ms` pass. The last status read is
// left in `s` either way, so a failed wait can still report what was seen.
bool waitStatus(httplib::Client& cli, nlohmann::json& s, int ms,
                const std::function<bool(const nlohmann::json&)>& pred) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        nlohmann::json j;
        if (getStatus(cli, j)) {
            s = j;
            if (pred(j)) { return true; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

bool jb(const nlohmann::json& j, const char* k) {
    return j.contains(k) && j[k].is_boolean() && j[k].get<bool>();
}
std::uint64_t ju(const nlohmann::json& j, const char* k) {
    return (j.contains(k) && j[k].is_number()) ? j[k].get<std::uint64_t>() : 0u;
}

// --- The takes on disk ------------------------------------------------------------

struct Take {
    fs::path path;
    std::uintmax_t fileBytes = 0;
    std::uint32_t declaredData = 0;  // the data chunk size the header claims
    bool headerOk = false;
};

std::vector<Take> takes(const fs::path& dir, const char* prefix) {
    std::vector<Take> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind(prefix, 0) != 0 || e.path().extension() != ".wav") { continue; }
        if (!e.is_regular_file(ec)) { continue; }  // the fault session's blockers
        Take t;
        t.path = e.path();
        t.fileBytes = fs::file_size(e.path(), ec);
        std::ifstream in(e.path(), std::ios::binary);
        unsigned char h[44] = {};
        if (in.read(reinterpret_cast<char*>(h), 44) && std::memcmp(h, "RIFF", 4) == 0 &&
            std::memcmp(h + 36, "data", 4) == 0) {
            t.headerOk = true;
            t.declaredData = static_cast<std::uint32_t>(h[40]) |
                             (static_cast<std::uint32_t>(h[41]) << 8) |
                             (static_cast<std::uint32_t>(h[42]) << 16) |
                             (static_cast<std::uint32_t>(h[43]) << 24);
        }
        out.push_back(t);
    }
    return out;
}

// THE TAKES AS THEY ARE ONCE THEY ARE CLOSED. A take's file is closed - its tail flushed, its header
// patched - by the record finisher's worker (core/record_finish.hpp, 0.99.65) AFTER the stop that
// asked for it has returned, in another process from this test, so the only way to know it is closed
// is to look at the file: wait, bounded, until every take with `prefix` has a header that declares
// exactly the bytes after it (and, with `wantData`, at least one of them - an unpatched take declares
// none). A fixed sleep after the stop is a hope that the worker was scheduled in time; this is a check.
std::vector<Take> takesWhenClosed(const fs::path& dir, const char* prefix, bool wantData) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::vector<Take> t;
    for (;;) {
        t = takes(dir, prefix);
        bool closed = !t.empty() || !wantData;
        for (const Take& k : t) {
            if (!k.headerOk || static_cast<std::uintmax_t>(k.declaredData) + 44u != k.fileBytes ||
                (wantData && k.declaredData == 0)) {
                closed = false;
            }
        }
        if (closed || std::chrono::steady_clock::now() >= until) { return t; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// A finished take: one file, whose header declares every byte after it and
// at least one of them.
void checkFinalised(const std::vector<Take>& t, const char* what) {
    CHECK(t.size() == 1);
    for (const Take& k : t) {
        std::printf("  %s: %s  file %llu bytes, header declares %u data bytes\n", what,
                    k.path.filename().string().c_str(),
                    static_cast<unsigned long long>(k.fileBytes), k.declaredData);
        CHECK(k.headerOk);
        CHECK(k.declaredData > 0);
        CHECK(static_cast<std::uintmax_t>(k.declaredData) + 44u == k.fileBytes);
    }
}

// Every take in the directory is CLOSED: its header declares exactly the
// bytes after it. Zero is allowed - a take armed while stopped may end before
// a sample reached it - but a header that disagrees with its file is a take
// nothing finalised.
void checkAllClosed(const fs::path& dir, const char* what) {
    for (const char* prefix : {"iq_", "audio_"}) {
        for (const Take& k : takesWhenClosed(dir, prefix, /*wantData=*/false)) {
            std::printf("  %s: %s  file %llu bytes, header declares %u data bytes\n", what,
                        k.path.filename().string().c_str(),
                        static_cast<unsigned long long>(k.fileBytes), k.declaredData);
            CHECK(k.headerOk);
            CHECK(static_cast<std::uintmax_t>(k.declaredData) + 44u == k.fileBytes);
        }
    }
}

// Directories squatting on the names an audio take started in the next few
// seconds would be given, so the recorder's open fails: a real refused start
// with a real error, to prove a later fault does not write over it. Named by
// the recorder's own pure makeFilename, so a format change moves them too.
//
// EVERY NAME THE RECORDER WOULD TRY (0.99.65, core/unique_file.hpp): a take whose second's name
// is taken goes on to "name-2.wav", "name-3.wav" ... up to "name-99.wav", and steps past a folder
// as it does past a file, so the refusal needs all ninety-nine of each second's names taken.
std::vector<fs::path> blockAudioNames(const fs::path& recDir) {
    std::vector<fs::path> made;
    std::error_code ec;
    const std::time_t now = std::time(nullptr);
    for (int k = -1; k <= 5; ++k) {
        const std::time_t t = now + k;
        std::tm tm{};
#if defined(_WIN32)
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        const std::string wanted =
            (recDir / cascade::core::Recorder::makeFilename(cascade::core::RecordKind::Audio, 48000.0,
                                                            tm))
                .string();
        for (int n = 1; n <= cascade::core::kMaxUniqueNames; ++n) {
            const fs::path p = cascade::core::numberedPath(wanted, n);
            if (!fs::exists(p, ec) && fs::create_directories(p, ec)) { made.push_back(p); }
        }
    }
    return made;
}

// --- An I/Q file for the file-source sessions ----------------------------------------

void putU16(std::vector<unsigned char>& v, std::uint16_t x) {
    v.push_back(static_cast<unsigned char>(x & 0xFFu));
    v.push_back(static_cast<unsigned char>((x >> 8) & 0xFFu));
}

void putU32(std::vector<unsigned char>& v, std::uint32_t x) {
    for (int s = 0; s < 32; s += 8) { v.push_back(static_cast<unsigned char>((x >> s) & 0xFFu)); }
}

// 16-bit PCM I/Q, the layout test_pipeline_file_fault uses.
std::vector<unsigned char> iqWav(std::uint32_t rateHz, std::uint32_t frames) {
    std::vector<unsigned char> v;
    const std::uint32_t dataBytes = frames * 4u;
    v.insert(v.end(), {'R', 'I', 'F', 'F'});
    putU32(v, 36u + dataBytes);
    v.insert(v.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    putU32(v, 16u);
    putU16(v, 1u);           // PCM
    putU16(v, 2u);           // I and Q
    putU32(v, rateHz);
    putU32(v, rateHz * 4u);  // byte rate
    putU16(v, 4u);           // block align
    putU16(v, 16u);          // bits
    v.insert(v.end(), {'d', 'a', 't', 'a'});
    putU32(v, dataBytes);
    for (std::uint32_t i = 0; i < frames; ++i) {
        putU16(v, static_cast<std::uint16_t>(1000 + (i % 97)));
        putU16(v, static_cast<std::uint16_t>(2000 + (i % 89)));
    }
    return v;
}

bool writeBytes(const fs::path& path, const std::vector<unsigned char>& bytes) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(f);
}

// The generator's rate, so a file at this rate makes a switch to the
// generator a SAME-RATE switch - the case the input-rate follow never caught.
constexpr std::uint32_t kFileRateHz = 2000000u;

// --- One child application, from start to scratch removed --------------------------

class Session {
public:
    // `sourceCfg` is extra config JSON (with a trailing comma) naming the
    // source; `wantKind` is the source the status must report before anything
    // is recorded.
    bool open(const char* name, const std::string& sourceCfg, const char* wantKind) {
        failedAtStart_ = g_checksFailed;
        dir_ = scratchDir() / name;
        std::error_code ec;
        fs::remove_all(dir_, ec);
        for (const char* sub : {"appdata", "localappdata", "diag", "home", "xdg"}) {
            fs::create_directories(dir_ / sub, ec);
        }
        recDir_ = dir_ / "home" / "Documents" / "SDR-recordings";

        const int port = freeLoopbackPort();
        CHECK(port > 0);
        if (port <= 0) { return false; }
        port_ = port;

        // R1 (security review 2): a web server with no password is read-only, so the child runs WITH a password and this test signs in.
        cascade::net::PasswordRecord rec;
        std::string hashErr;
        CHECK(cascade::net::hashPassword(kTestPassword, rec, hashErr));
        const std::string recordText = rec.serialize();

        const fs::path cfgPath = dir_ / "config.json";
        {
            std::ofstream cfg(cfgPath, std::ios::binary | std::ios::trunc);
            cfg << "{\n" << sourceCfg
                << "  \"webEnabled\": true,\n"
                   "  \"webBindAddress\": \"127.0.0.1\",\n"
                   "  \"webPort\": "
                << port
                << ",\n"
                   "  \"webUsername\": \"admin\",\n"
                   "  \"webPasswordRecord\": \""
                << recordText
                << "\",\n"
                   "  \"telemetryEnabled\": false,\n"
                   "  \"updateCheckEnabled\": false\n"
                   "}\n";
        }

        setEnv("CASCADE_CONFIG_TEST", cfgPath.string());
        setEnv("APPDATA", (dir_ / "appdata").string());
        setEnv("LOCALAPPDATA", (dir_ / "localappdata").string());
        setEnv("FOXSDR_DIAG_DIR", (dir_ / "diag").string());
        // The recording directory is <profile>/Documents/SDR-recordings, so
        // the profile goes into scratch too. Nothing here opens a radio, so
        // hiding vendor SDKs under the real profile costs nothing.
        setEnv("USERPROFILE", (dir_ / "home").string());
        setEnv("HOME", (dir_ / "home").string());
        setEnv("XDG_CONFIG_HOME", (dir_ / "xdg" / "config").string());
        setEnv("XDG_DATA_HOME", (dir_ / "xdg" / "data").string());
        setEnv("XDG_CACHE_HOME", (dir_ / "xdg" / "cache").string());
        setEnv("XDG_STATE_HOME", (dir_ / "xdg" / "state").string());
        for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL",
                                "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL",
                                "FOXSDR_PROBLEM_URL"}) {
            setEnv(url, "http://127.0.0.1:9/");
        }

        const bool started = child_.start(dir_ / "child.log");
        CHECK(started);
        if (!started) { return false; }

        cli_ = std::make_unique<httplib::Client>("127.0.0.1", port);
        cli_->set_connection_timeout(2, 0);
        cli_->set_read_timeout(5, 0);
        // sign in as soon as the page answers; every request of this test carries the session cookie
        {
            const auto signInBy = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            while (std::chrono::steady_clock::now() < signInBy && child_.alive() && cookie_.empty()) {
                const auto res = cli_->Post("/api/login", std::string("{\"username\":\"admin\",\"password\":\"") + kTestPassword + "\"}", "application/json");
                if (res && res->status == 200) {
                    const std::string sc = res->get_header_value("Set-Cookie");
                    const std::size_t end = sc.find(';');
                    cookie_ = sc.substr(0, end);
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
            }
            CHECK(!cookie_.empty());
            cli_->set_default_headers({{"Cookie", cookie_}});
        }

        nlohmann::json s;
        bool up = false;
        const auto upBy = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < upBy && child_.alive()) {
            // The server answers from startup, before the first frame has
            // published a snapshot; an empty recordDir is that default.
            if (getStatus(*cli_, s) && !s.value("recordDir", std::string()).empty()) {
                up = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        CHECK(up);
        if (!up) { return false; }
        const std::string kind = s.value("sourceKind", std::string());
        const std::string shownDir = s.value("recordDir", std::string());
        std::printf("  [%s] source %s, recording into %s\n", name, kind.c_str(), shownDir.c_str());
        CHECK(kind == wantKind);
        const bool inScratch =
            fs::weakly_canonical(fs::path(shownDir), ec) == fs::weakly_canonical(recDir_, ec);
        CHECK(inScratch);
        // Never record anywhere but scratch, never from anything but the
        // source this session asked for.
        return kind == wantKind && inScratch;
    }

    // Receiver on, both takes running and growing.
    bool startTaping(nlohmann::json& s) {
        CHECK(control(*cli_, R"({"running":true})"));
        CHECK(waitStatus(*cli_, s, 20000, [](const nlohmann::json& j) { return jb(j, "running"); }));
        CHECK(control(*cli_, R"({"recordIq":true,"recordAudio":true})"));
        const bool taping = waitStatus(*cli_, s, 20000, [](const nlohmann::json& j) {
            return jb(j, "iqRecording") && jb(j, "audioRecording") && ju(j, "iqBytes") > 0 &&
                   ju(j, "audioBytes") > 0;
        });
        CHECK(taping);
        std::printf("  recording: iq %llu bytes, audio %llu bytes\n",
                    static_cast<unsigned long long>(ju(s, "iqBytes")),
                    static_cast<unsigned long long>(ju(s, "audioBytes")));
        return taping;
    }

    void print(const char* when, const nlohmann::json& s) const {
        std::printf("  %s: running=%d faulted=%d iqRecording=%d audioRecording=%d iq %llu audio "
                    "%llu\n",
                    when, jb(s, "running") ? 1 : 0, jb(s, "faulted") ? 1 : 0,
                    jb(s, "iqRecording") ? 1 : 0, jb(s, "audioRecording") ? 1 : 0,
                    static_cast<unsigned long long>(ju(s, "iqBytes")),
                    static_cast<unsigned long long>(ju(s, "audioBytes")));
        const std::string err = s.value("recordError", std::string());
        if (!err.empty()) { std::printf("  %s: recordError \"%s\"\n", when, err.c_str()); }
        const std::string note = s.value("recordNotice", std::string());
        if (!note.empty()) { std::printf("  %s: recordNotice \"%s\"\n", when, note.c_str()); }
    }

    // A few frames more, so a take that is going to end has had every chance.
    nlohmann::json settle(int ms = 500) {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        nlohmann::json s;
        CHECK(getStatus(*cli_, s));
        return s;
    }

    // Closes the child through its own window, then removes the scratch tree.
    // Runs on EVERY path out: the destructor calls it too, so an early return
    // cannot leave a child running or a directory behind.
    void close() {
        if (closed_) { return; }
        closed_ = true;
        cli_.reset();
        const bool clean = child_.finish();
        CHECK(clean);
        if (g_checksFailed > failedAtStart_) {
            std::ifstream in(dir_ / "child.log", std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            std::printf("--- child output ---\n%s\n--------------------\n", ss.str().c_str());
        }
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    ~Session() { close(); }

    httplib::Client& cli() { return *cli_; }
    const std::string& cookie() const { return cookie_; }
    int port() const { return port_; }
    const fs::path& dir() const { return dir_; }
    const fs::path& recDir() const { return recDir_; }

private:
    fs::path dir_;
    fs::path recDir_;
    int port_ = 0;
    Child child_;
    std::unique_ptr<httplib::Client> cli_;
    std::string cookie_;
    int failedAtStart_ = 0;
    bool closed_ = false;
};

bool sameSize(const std::vector<Take>& a, const std::vector<Take>& b) {
    return a.size() == 1 && b.size() == 1 && a[0].fileBytes == b[0].fileBytes;
}

// The session's diagnostic log as it stands (FOXSDR_DIAG_DIR/logs/foxsdr.log).
std::string diagLogOf(const Session& ss) {
    std::ifstream in(ss.dir() / "diag" / "logs" / "foxsdr.log", std::ios::binary);
    std::stringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

// The first slow-frame line ("frame: N ms, M ms of it in <scope>",
// core/frame_timing.cpp) at or after `from`, whole and without its line end;
// empty when there is none. For the test's printout only.
std::string firstSlowFrameLine(const std::string& text, std::size_t from) {
    for (std::size_t at = text.find("frame: ", from); at != std::string::npos;
         at = text.find("frame: ", at + 7)) {
        const std::size_t digit = at + 7;
        if (digit >= text.size() || text[digit] < '0' || text[digit] > '9') { continue; }
        std::size_t eol = text.find('\n', at);
        if (eol == std::string::npos) { eol = text.size(); }
        std::string line = text.substr(at, eol - at);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) { line.pop_back(); }
        return line;
    }
    return std::string();
}

// --- Session 1: a stop from the web remote ----------------------------------------------

void webStopEndsTakes() {
    Session ss;
    if (!ss.open("webstop", "", "siggen")) { return; }
    httplib::Client& cli = ss.cli();
    nlohmann::json s;
    if (!ss.startTaping(s)) { return; }

    // STOP, from the web remote: a control request with running=false, through the web server's session (RUN 0).
    CHECK(control(cli, R"({"running":false})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return !jb(j, "running"); }));
    s = ss.settle();
    ss.print("after web stop", s);
    CHECK(!jb(s, "iqRecording"));
    CHECK(!jb(s, "audioRecording"));
    // A user's own stop is not news: no reason line for it.
    CHECK(s.value("recordError", std::string()).empty());
    // ...but the log says who asked and what the stop ended (0.99.68).
    CHECK(diagLogOf(ss).find("receiver: stop requested by a control request (the web remote or a "
                             "plugin); ending the I/Q and audio recordings") != std::string::npos);
    // ...and on disk: both files closed with honest headers (waited for: the close is a worker's).
    const std::vector<Take> iq1 = takesWhenClosed(ss.recDir(), "iq_", /*wantData=*/true);
    const std::vector<Take> au1 = takesWhenClosed(ss.recDir(), "audio_", /*wantData=*/true);
    checkFinalised(iq1, "iq take after stop");
    checkFinalised(au1, "audio take after stop");

    // START again. No take may reopen, and no file may grow: the old bug
    // appended the second run to the first take across the gap.
    CHECK(control(cli, R"({"running":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return jb(j, "running"); }));
    s = ss.settle(700);
    ss.print("after restart", s);
    CHECK(!jb(s, "iqRecording"));
    CHECK(!jb(s, "audioRecording"));
    CHECK(sameSize(takes(ss.recDir(), "iq_"), iq1));
    CHECK(sameSize(takes(ss.recDir(), "audio_"), au1));

    // A stop sent to a receiver that is ALREADY stopped must not end a take
    // armed while stopped ("press Play to feed the recorders") - the dome
    // cannot do that either, since it reads START on a stopped receiver.
    CHECK(control(cli, R"({"running":false})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return !jb(j, "running"); }));
    CHECK(control(cli, R"({"recordAudio":true})"));
    CHECK(waitStatus(cli, s, 20000,
                     [](const nlohmann::json& j) { return jb(j, "audioRecording"); }));
    CHECK(control(cli, R"({"running":false})"));
    s = ss.settle();
    std::printf("  armed while stopped, then stop again: audioRecording=%d\n",
                jb(s, "audioRecording") ? 1 : 0);
    CHECK(jb(s, "audioRecording"));
}

// --- Session 1b: a stop with nothing recording does not wait on the recorders ------------

void idleStopDoesNotWaitOnTheRecorders() {
    // The 0.99.65 field report: four seconds into a session with nothing
    // recording, a stop's frame spent 701 ms in `recorder` - the recorder
    // setters queued behind the DSP thread's block, which a plugin can stretch
    // - eight seconds before a fast-fail nobody has explained. Here a thread of
    // the application's takes that mutex for 1500 ms the moment the stop is
    // applied (FOXSDR_HOLD_AUDIO_LOCK, bounded runs only: the stop arrives in
    // the middle of a block). A stop asked for with nothing recording must not
    // spend that time on the recorders, and the log says who asked, that there
    // was nothing to end, and what the recorders' part of the stop cost.
    //
    // WHAT IS ASSERTED, AND WHY NOT THE FRAME'S SCOPE: the first version of
    // this test began the hold in the frame loop and read the slow-frame line
    // that followed, and its break-it check (the guard removed) did not fail in
    // five runs of twelve. The GUI thread's next ask of the mutex was the web
    // remote's audio push (publishWebAudio -> Pipeline::audioTap, in pre-draw),
    // which waited out the whole hold there; the stop, applied a frame later,
    // found the mutex free, and the slow frame in the log was that earlier
    // one. The hold now begins inside the stop's own request, and the number
    // asserted on is the recorders' part of the stop as stopReceiver measures
    // it (~1490 ms with the guard removed, 0 ms with it). (Since stage 5e the window pushes nothing to the page - the audio is the
    // engine's - so the next case below holds the other half: a browser LISTENING does not stall the window under the same hold.)
    setEnv("FOXSDR_HOLD_AUDIO_LOCK", "1500");
    Session ss;
    const bool opened = ss.open("idlestop", "", "siggen");
    setEnv("FOXSDR_HOLD_AUDIO_LOCK", "");
    if (!opened) { return; }
    httplib::Client& cli = ss.cli();
    nlohmann::json s;
    CHECK(control(cli, R"({"running":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return jb(j, "running"); }));

    const auto t0 = std::chrono::steady_clock::now();
    CHECK(control(cli, R"({"running":false})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return !jb(j, "running"); }));
    const long long stopMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t0)
                                 .count();
    s = ss.settle();  // the frame that carried the stop has committed its timing by now
    const std::string text = diagLogOf(ss);
    // The hold is logged once the mutex really is held, inside the stop and
    // before the attribution line; everything below is read from there on.
    const std::size_t held = text.find("test: holding the audio lock for 1500 ms");
    CHECK(held != std::string::npos);
    const std::size_t from = held == std::string::npos ? 0 : held;
    const std::string askedBy =
        "receiver: stop requested by a control request (the web remote or a plugin); ";
    const std::size_t asked = text.find(askedBy, from);
    CHECK(asked != std::string::npos);
    // That line, whatever it says it ended: the recorders' milliseconds are read
    // from it either way, so a stop that did end them fails with the number.
    std::string askedLine;
    long long recordersMs = -1;
    if (asked != std::string::npos) {
        const std::size_t eol = text.find('\n', asked);
        askedLine = text.substr(asked, eol == std::string::npos ? std::string::npos : eol - asked);
        const std::size_t paren = askedLine.find("(recorders ");
        if (paren == std::string::npos ||
            std::sscanf(askedLine.c_str() + paren, "(recorders %lld ms)", &recordersMs) != 1) {
            recordersMs = -1;
        }
    }
    const std::string slowLine = firstSlowFrameLine(text, from);
    std::printf("  idle stop under a 1500 ms hold of the audio lock: the stop took %lld ms; "
                "recorders %lld ms; first slow frame after the hold: %s\n",
                stopMs, recordersMs, slowLine.empty() ? "(none logged)" : slowLine.c_str());
    CHECK(askedLine.find(askedBy + "no recording to end (recorders ") == 0);
    CHECK(!jb(s, "iqRecording") && !jb(s, "audioRecording"));
    // The recorders had nothing to end, so the stop spent no time on them - not
    // the hold, which would be 1000 ms and more.
    CHECK(recordersMs >= 0 && recordersMs < 100);
}

// --- Session 1c: a browser LISTENING does not make the window wait for the signal thread (stage 5e; the 0.99.68 ledger line) -----------

void aListeningBrowserDoesNotStallTheWindowUnderAHeldAudioLock() {
    // THE LEDGER'S LINE (docs/engine-merge-0.99.84.md): "the browser remote no longer makes the window wait for the signal thread each frame
    // - carried by the architecture (the pass publishes the audio; unverified)". What 0.99.68 fixed: the window's frame read the audio tap for
    // the page (publishWebAudio -> Pipeline::audioTap) and the tap queued behind the DSP thread's whole block - 1 507 ms inside the frame with
    // the block stretched to 1 500 ms. Since stage 5e the window reads nothing for the page at all (the engine's read_audio feeds the ring, on
    // the HTTP thread that reads and in the pass), so this holds the property on the real application: a browser LISTENING (the audio stream
    // open, the spectrum long-poll running) while the pipeline's audio mutex is held for 1 500 ms by the seam, and the window's frames - read
    // from the slow-frame lines the frame timer writes for a frame of 250 ms and more - never stall. The instrument has that resolution: a
    // stall of the old kind is a line of ~1 500 ms.
    //
    // THE PASS MUST BE THE PRODUCT'S (FOXSDR_PASS=free). A bounded run (--frames N, which every session here is, and which the hold seam needs)
    // STEPS the engine's pass from the window's frame: the frame waits for each part of it, so a pass held 1 500 ms in the stop is a window
    // frame held 1 500 ms - by the test's arrangement, not by the product's (the first runs of this case, stepped, read "frame: 1514 ms, 1513 ms
    // of it in pre-draw" on this tree and on the 5d build alike - stepPass(Front), found by timing the frame's calls - which is what sent the
    // search for the cause to the arrangement).
    setEnv("FOXSDR_PASS", "free");
    setEnv("FOXSDR_HOLD_AUDIO_LOCK", "1500");
    Session ss;
    const bool opened = ss.open("holdlisten", "", "siggen");
    setEnv("FOXSDR_HOLD_AUDIO_LOCK", "");
    setEnv("FOXSDR_PASS", "");
    if (!opened) { return; }
    httplib::Client& cli = ss.cli();
    nlohmann::json s;
    CHECK(control(cli, R"({"running":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return jb(j, "running"); }));

    // The browser listening: audio stream and spectrum long-poll, each on its own connection, until told to stop.
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> audioBytes{0};
    std::atomic<int> spectrumFrames{0};
    const int port = ss.port();
    std::thread audio([&] {
        httplib::Client c("127.0.0.1", port);
        c.set_connection_timeout(5, 0);
        c.set_read_timeout(30, 0);
        c.set_default_headers({{"Cookie", ss.cookie()}});
        (void)c.Get("/api/audio", [&](const char*, std::size_t len) {
            audioBytes += len;
            return !stop.load();
        });
    });
    std::thread spectrum([&] {
        httplib::Client c("127.0.0.1", port);
        c.set_connection_timeout(5, 0);
        c.set_read_timeout(10, 0);
        c.set_default_headers({{"Cookie", ss.cookie()}});
        std::uint64_t cursor = 0;
        while (!stop.load()) {
            const auto r = c.Get(("/api/spectrum?since=" + std::to_string(cursor)).c_str());
            if (r && r->status == 200) {
                const nlohmann::json j = nlohmann::json::parse(r->body, nullptr, false);
                if (!j.is_discarded() && j.value("fresh", false)) {
                    cursor = j.value("seq", std::uint64_t{0});
                    ++spectrumFrames;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    const auto flowing = [&] {
        for (int i = 0; i < 400; ++i) {
            if (audioBytes.load() >= 48000 && spectrumFrames.load() >= 5) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    };
    const bool upAndListening = flowing();
    CHECK(upAndListening);

    // THE STOP: the first stop of a running receiver that a control request makes takes the hold (inside the stop). Meanwhile this thread asks
    // the page's status as a browser's own poll does, and reports how long each answer took: the HTTP side is not held up by the block either.
    CHECK(control(cli, R"({"running":false})"));
    long long worstStatusMs = 0;
    int polls = 0;
    const auto holdEnds = std::chrono::steady_clock::now() + std::chrono::milliseconds(2200);
    while (std::chrono::steady_clock::now() < holdEnds) {
        const auto t0 = std::chrono::steady_clock::now();
        nlohmann::json j;
        if (getStatus(cli, j)) {
            ++polls;
            worstStatusMs = std::max<long long>(worstStatusMs, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    const std::size_t bytesAtEnd = audioBytes.load();
    const int framesAtEnd = spectrumFrames.load();
    stop = true;
    audio.join();
    spectrum.join();
    s = ss.settle();
    const std::string text = diagLogOf(ss);
    const std::size_t held = text.find("test: holding the audio lock for 1500 ms");
    CHECK(held != std::string::npos);
    const std::size_t from = held == std::string::npos ? 0 : held;
    // The arrangement under test is the product's: the log says which pass this run had.
    const std::size_t passAt = text.find("engine pass: free-running");
    const std::size_t steppedAt = text.find("engine pass: STEPPED");
    const std::string passLine = passAt != std::string::npos
                                     ? text.substr(passAt, text.find('\n', passAt) - passAt)
                                     : (steppedAt != std::string::npos ? text.substr(steppedAt, text.find('\n', steppedAt) - steppedAt) : std::string("(not logged)"));
    std::printf("  [holdlisten] %s\n", passLine.c_str());
    CHECK(passAt != std::string::npos && steppedAt == std::string::npos);
    const std::string slowLine = firstSlowFrameLine(text, from);
    std::printf("  a browser listening (audio %zu bytes, %d spectrum frames by the end) under a 1500 ms hold of the audio lock: %d status polls, "
                "the slowest answered in %lld ms; first slow window frame (250 ms and over) after the hold began: %s\n",
                bytesAtEnd, framesAtEnd, polls, worstStatusMs, slowLine.empty() ? "(none logged)" : slowLine.c_str());
    CHECK(slowLine.empty());       // no frame of the window waited for the signal thread
    CHECK(polls >= 10);
    CHECK(worstStatusMs < 500);    // a status poll is the HTTP side of the same property
}

// --- Session 2: a fault mid-take ---------------------------------------------------------

void faultEndsTakes() {
    // The I/Q file lives BESIDE the session tree, which open() recreates, and
    // exists before open() because the config restore opens it at startup.
    // Declared before the session so it is removed AFTER the child has gone.
    const fs::path src = scratchDir() / "fault-src";
    struct RemoveSrc {
        fs::path p;
        ~RemoveSrc() {
            std::error_code e;
            fs::remove_all(p, e);
        }
    } removeSrc{src};
    std::error_code ec;
    fs::create_directories(src, ec);
    const fs::path in = src / "in.wav";
    CHECK(writeBytes(in, iqWav(kFileRateHz, 1000000u)));
    const std::string cfg = "  \"sourceKind\": \"file\",\n  \"iqFilePath\": \"" +
                            in.generic_string() + "\",\n";
    Session ss;
    if (!ss.open("fault", cfg, "file")) { return; }
    httplib::Client& cli = ss.cli();
    nlohmann::json s;
    if (!ss.startTaping(s)) { return; }

    // AN EARLIER ERROR, A REAL ONE: the audio take is stopped and restarted
    // into a directory whose next names are taken, so the recorder refuses
    // it. The I/Q take is still running into the fault below.
    CHECK(control(cli, R"({"recordAudio":false})"));
    CHECK(waitStatus(cli, s, 20000,
                     [](const nlohmann::json& j) { return !jb(j, "audioRecording"); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));  // a fresh name
    const std::vector<fs::path> blockers = blockAudioNames(ss.recDir());
    CHECK(!blockers.empty());
    CHECK(control(cli, R"({"recordAudio":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) {
        return !j.value("recordError", std::string()).empty();
    }));
    const std::string refused = s.value("recordError", std::string());
    std::printf("  refused audio start: \"%s\"\n", refused.c_str());
    CHECK(!refused.empty());
    CHECK(!jb(s, "audioRecording"));
    for (const fs::path& p : blockers) {
        std::error_code e;
        fs::remove(p, e);
    }

    // THE FAULT: the file shrinks under the source's read position, the read
    // fails, the source latches it and the pipeline goes down with it. Nobody
    // presses anything.
    CHECK(writeBytes(in, iqWav(kFileRateHz, 8u)));
    const bool faulted =
        waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return jb(j, "faulted"); });
    CHECK(faulted);
    s = ss.settle();
    ss.print("after the fault", s);
    CHECK(jb(s, "faulted"));
    CHECK(!jb(s, "running"));
    CHECK(!jb(s, "iqRecording"));
    CHECK(!jb(s, "audioRecording"));
    // Said, not left to be noticed - and said BESIDE the refused start, not
    // over it: both are still true.
    const std::string afterFault = s.value("recordError", std::string());
    CHECK(afterFault.find("fault") != std::string::npos);
    CHECK(afterFault.find(refused) != std::string::npos);
    const std::vector<Take> iq1 = takesWhenClosed(ss.recDir(), "iq_", /*wantData=*/true);
    const std::vector<Take> au1 = takesWhenClosed(ss.recDir(), "audio_", /*wantData=*/true);
    checkFinalised(iq1, "iq take after the fault");
    checkFinalised(au1, "audio take stopped before the fault");

    // A take armed AFTER the fault is the user's choice and survives the
    // frames that follow (the fault is acted on at its edge, not every frame
    // it stays latched)... Armed a second later so its file cannot take the
    // first one's name (names are to the second, and a same-second name
    // truncates).
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(control(cli, R"({"recordAudio":true})"));
    CHECK(waitStatus(cli, s, 20000,
                     [](const nlohmann::json& j) { return jb(j, "audioRecording"); }));
    s = ss.settle();
    std::printf("  armed after the fault: audioRecording=%d\n", jb(s, "audioRecording") ? 1 : 0);
    CHECK(jb(s, "audioRecording"));
    // ...and a STOP sent to the faulted receiver ends it: a latched fault is
    // proof the receiver was running, so this stop stops something.
    CHECK(control(cli, R"({"running":false})"));
    s = ss.settle();
    std::printf("  stop on the faulted receiver: audioRecording=%d\n",
                jb(s, "audioRecording") ? 1 : 0);
    CHECK(!jb(s, "audioRecording"));

    // A SECOND FAULT WITHIN A FRAME OF THE START (the reviewer's reproduction
    // of 2026-09-25). Both takes are armed after the fault, and START is
    // pressed with the file still broken: start() clears the latch, the
    // source is still faulted, and the pipeline faults again before the next
    // frame. Before startReceiver() forgot the old edge, the GUI saw the
    // latch up both before and after and never acted: iqRecording=1
    // audioRecording=1 on a faulted receiver, no reason shown.
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(control(cli, R"({"recordIq":true,"recordAudio":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) {
        return jb(j, "iqRecording") && jb(j, "audioRecording");
    }));
    CHECK(s.value("recordError", std::string()).empty());  // a Record clears it
    CHECK(control(cli, R"({"running":true})"));
    s = ss.settle(700);
    ss.print("after START into a second fault", s);
    CHECK(jb(s, "faulted"));
    CHECK(!jb(s, "running"));
    CHECK(!jb(s, "iqRecording"));
    CHECK(!jb(s, "audioRecording"));
    CHECK(s.value("recordError", std::string()).find("fault") != std::string::npos);
    checkAllClosed(ss.recDir(), "after the second fault");
    struct Size {
        fs::path p;
        std::uintmax_t n;
    };
    std::vector<Size> sizes;
    for (const char* prefix : {"iq_", "audio_"}) {
        for (const Take& t : takes(ss.recDir(), prefix)) { sizes.push_back({t.path, t.fileBytes}); }
    }

    // START after the fault, for real. A faulted I/Q file stays faulted until
    // it is opened again (its latch clears only in open(), which a browser
    // cannot reach), so the user does what the FAIL lamp invites: picks the
    // generator and presses START. The pipeline's fault latch is still up
    // when START arrives - a source swap never clears it - so this is the
    // START-after-a-fault path, and the receiver really runs again. No take
    // may come back with it; on 0.99.35 the same take resumed here, the
    // file's samples before the fault spliced to the generator's after it.
    CHECK(control(cli, R"({"sourceKind":"siggen"})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) {
        return j.value("sourceKind", std::string()) == "siggen";
    }));
    CHECK(control(cli, R"({"running":true})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) { return jb(j, "running"); }));
    s = ss.settle(700);
    ss.print("after START", s);
    CHECK(!jb(s, "iqRecording"));
    CHECK(!jb(s, "audioRecording"));
    // Every file already written stays exactly as it was closed.
    for (const Size& z : sizes) {
        std::error_code e;
        CHECK(fs::file_size(z.p, e) == z.n);
    }
    CHECK(sizes.size() >= 4);  // first I/Q + stopped audio + armed audio + the pair
    ss.close();
}

// --- Session 3: a source switch at the same rate -------------------------------------------

void sameRateSwitchEndsIqTake() {
    // The I/Q file lives BESIDE the session tree, which open() recreates, and
    // exists before open() because the config restore opens it at startup.
    // Declared before the session so it is removed AFTER the child has gone.
    const fs::path src = scratchDir() / "switch-src";
    struct RemoveSrc {
        fs::path p;
        ~RemoveSrc() {
            std::error_code e;
            fs::remove_all(p, e);
        }
    } removeSrc{src};
    std::error_code ec;
    fs::create_directories(src, ec);
    const fs::path in = src / "in.wav";
    CHECK(writeBytes(in, iqWav(kFileRateHz, 1000000u)));
    const std::string cfg = "  \"sourceKind\": \"file\",\n  \"iqFilePath\": \"" +
                            in.generic_string() + "\",\n";
    Session ss;
    if (!ss.open("switch", cfg, "file")) { return; }
    httplib::Client& cli = ss.cli();
    nlohmann::json s;
    if (!ss.startTaping(s)) { return; }
    const double rateBefore = s.value("sampleRateHz", 0.0);

    // To the generator, from the web remote: the same selectSource(0) the
    // patch page uses when it borrows the receiver's radio.
    CHECK(control(cli, R"({"sourceKind":"siggen"})"));
    CHECK(waitStatus(cli, s, 20000, [](const nlohmann::json& j) {
        return j.value("sourceKind", std::string()) == "siggen";
    }));
    s = ss.settle();
    ss.print("after the switch", s);
    const double rateAfter = s.value("sampleRateHz", 0.0);
    std::printf("  rate %.0f -> %.0f S/s\n", rateBefore, rateAfter);
    // The case under test: nothing about the RATE changed.
    CHECK(rateBefore == static_cast<double>(kFileRateHz));
    CHECK(rateAfter == rateBefore);
    CHECK(jb(s, "running"));
    CHECK(!jb(s, "iqRecording"));
    // Said as a NOTICE, not an error: nothing went wrong, and the web page's
    // FAIL lamp lights for any recordError (lampFail in web_server.cpp).
    CHECK(s.value("recordNotice", std::string()).find("source") != std::string::npos);
    CHECK(s.value("recordError", std::string()).empty());
    const std::vector<Take> iq1 = takesWhenClosed(ss.recDir(), "iq_", /*wantData=*/true);
    checkFinalised(iq1, "iq take after the switch");
    // The audio take carries on: it is what the speaker plays, and a source
    // change does not change its format any more than a retune does.
    CHECK(jb(s, "audioRecording"));
    const std::uint64_t audioAt = ju(s, "audioBytes");
    s = ss.settle(700);
    CHECK(jb(s, "audioRecording"));
    CHECK(ju(s, "audioBytes") > audioAt);
    CHECK(sameSize(takes(ss.recDir(), "iq_"), iq1));
    ss.close();
}

// --- Half 2: the source ----------------------------------------------------------

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// The lines of `text` with // and /* */ comments blanked (string literals are
// not parsed; none of the patterns looked for appears in one).
std::vector<std::string> codeLines(const std::string& text) {
    std::vector<std::string> out;
    std::string line;
    bool inBlock = false;
    std::istringstream is(text);
    while (std::getline(is, line)) {
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        std::string code;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (inBlock) {
                if (line.compare(i, 2, "*/") == 0) {
                    inBlock = false;
                    ++i;
                }
                continue;
            }
            if (line.compare(i, 2, "//") == 0) { break; }
            if (line.compare(i, 2, "/*") == 0) {
                inBlock = true;
                ++i;
                continue;
            }
            code += line[i];
        }
        out.push_back(code);
    }
    return out;
}

// The AppWindow or Engine member a line belongs to: the nearest preceding
// definition that starts in column 0 and names AppWindow::<fn>( or, since
// engine stage 3a moved the receiver's machinery into src/engine verbatim,
// Engine::<fn>(.
std::string enclosingMember(const std::vector<std::string>& lines, std::size_t at) {
    for (std::size_t i = at + 1; i-- > 0;) {
        const std::string& l = lines[i];
        if (l.empty() || l[0] == ' ' || l[0] == '\t' || l[0] == '}' || l[0] == '#') { continue; }
        std::size_t p = l.find("AppWindow::");
        std::size_t len = std::strlen("AppWindow::");
        if (p == std::string::npos) {
            p = l.find("Engine::");
            len = std::strlen("Engine::");
        }
        if (p == std::string::npos) { continue; }
        const std::size_t b = p + len;
        const std::size_t e = l.find('(', b);
        if (e == std::string::npos) { continue; }
        return l.substr(b, e - b);
    }
    return "?";
}

// THE ONE SWAP ALLOWED OUTSIDE installSource(), BY NAME: Receiver's destructor (engine/receiver.hpp) takes the source OUT, never puts one in, when a setting is still inside the
// radio, and hands the radio to the lane (0baff6e5). It can swap nothing under a take: a receiver is destroyed only by a radio's removal, which ends its takes first, or with the
// engine, after teardown() has ended every radio's (~Engine calls teardown() if nobody did). Both are pinned below, because the allowance rests on them.
bool inReceiverDestructor(const std::vector<std::string>& lines, std::size_t at) {
    for (std::size_t i = at + 1; i-- > 0;) {
        if (lines[i].rfind("    ~Receiver() {", 0) == 0) { return true; }
        if (lines[i].rfind("    }", 0) == 0 || lines[i].rfind("};", 0) == 0) { return false; }  // another member ends first
    }
    return false;
}

// Back from `at` to the nearest line at the file's left edge (the start of its function): does any line between hold `what`?
bool saidEarlierInTheFunction(const std::vector<std::string>& lines, std::size_t at, const char* what) {
    for (std::size_t i = at + 1; i-- > 0;) {
        if (lines[i].find(what) != std::string::npos) { return true; }
        const std::string& l = lines[i];
        if (!l.empty() && l[0] != ' ' && l[0] != '\t' && l[0] != '\r' && l[0] != '#') { return false; }
    }
    return false;
}

void everyStopUsesTheRoutine() {
    // The window and, since engine stage 3a, the engine it holds: the
    // receiver's routines moved into src/engine verbatim.
    std::vector<fs::path> dirs = {fs::path(CASCADE_SOURCE_DIR) / "src" / "gui",
                                  fs::path(CASCADE_SOURCE_DIR) / "src" / "engine"};
    std::error_code ec;
    for (const fs::path& d : dirs) { CHECK(fs::is_directory(d, ec)); }

    int inRoutine = 0;
    int inTeardown = 0;
    int elsewhere = 0;
    int swapsInInstall = 0;
    int swapsElsewhere = 0;
    int swapsInDestructor = 0;
    int removalsAfterTheTakes = 0;
    std::string teardownBody;
    int startsInRoutine = 0;
    int startsElsewhere = 0;
    std::string startBody;
    std::vector<std::string> callers;  // members that call stopReceiver()
    std::vector<std::string> runSenders;  // members that send or apply FOXAPI_OP_RUN
    std::string routineBody;
    for (const fs::path& dir : dirs)
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string ext = e.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp") { continue; }
        const std::vector<std::string> lines = codeLines(readFile(e.path()));
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const std::string& l = lines[i];
            if (l.find("pipeline_.stop()") != std::string::npos) {
                const std::string m = enclosingMember(lines, i);
                if (m == "stopReceiver") {
                    ++inRoutine;
                } else if (m == "shutdownStop") {
                    // The teardown's own stop: AppWindow::run()'s until
                    // engine/stage3b-pre OPEN 9 moved the engine's teardown
                    // into Engine::shutdownStop, which run() calls.
                    ++inTeardown;
                } else {
                    ++elsewhere;
                    std::printf("FAIL: pipeline_.stop() outside stopReceiver(), in "
                                "AppWindow::%s at %s:%zu\n",
                                m.c_str(), e.path().filename().string().c_str(), i + 1);
                }
            }
            if (l.find("pipeline_.setSource(") != std::string::npos) {
                const std::string m = enclosingMember(lines, i);
                if (m == "installSource") {
                    ++swapsInInstall;
                } else if (e.path().filename().string() == "receiver.hpp" && l.find("pipeline_.setSource(nullptr,") != std::string::npos &&
                           inReceiverDestructor(lines, i)) {
                    ++swapsInDestructor;
                } else {
                    ++swapsElsewhere;
                    std::printf("FAIL: pipeline_.setSource() outside installSource(), in "
                                "AppWindow::%s at %s:%zu\n",
                                m.c_str(), e.path().filename().string().c_str(), i + 1);
                }
            }
            if (l.find("pipeline_.start()") != std::string::npos) {
                const std::string m = enclosingMember(lines, i);
                if (m == "startReceiver") {
                    ++startsInRoutine;
                } else {
                    ++startsElsewhere;
                    std::printf("FAIL: pipeline_.start() outside startReceiver(), in "
                                "AppWindow::%s at %s:%zu\n",
                                m.c_str(), e.path().filename().string().c_str(), i + 1);
                }
            }
            if (l.find("dead.reset();") != std::string::npos && saidEarlierInTheFunction(lines, i, "endTakes(true, true,")) { ++removalsAfterTheTakes; }
            if (l.rfind("void Engine::teardown()", 0) == 0) {
                for (std::size_t k = i; k < lines.size(); ++k) {
                    teardownBody += lines[k] + "\n";
                    if (k > i && lines[k].rfind("}", 0) == 0) { break; }
                }
            }
            if (l.rfind("void AppWindow::startReceiver()", 0) == 0 || l.rfind("void Engine::startReceiver()", 0) == 0) {
                for (std::size_t k = i; k < lines.size(); ++k) {
                    startBody += lines[k] + "\n";
                    if (k > i && lines[k].rfind("}", 0) == 0) { break; }
                }
            }
            if (l.find("stopReceiver(") != std::string::npos &&
                l.find("AppWindow::stopReceiver(") == std::string::npos &&
                l.find("Engine::stopReceiver(") == std::string::npos &&
                l.find("void stopReceiver(") == std::string::npos) {
                callers.push_back(enclosingMember(lines, i));
            }
            if (l.find("FOXAPI_OP_RUN") != std::string::npos) {
                runSenders.push_back(enclosingMember(lines, i));
            }
            if (l.rfind("void AppWindow::stopReceiver(", 0) == 0 || l.rfind("void Engine::stopReceiver(", 0) == 0) {
                for (std::size_t k = i; k < lines.size(); ++k) {
                    routineBody += lines[k] + "\n";
                    if (k > i && lines[k].rfind("}", 0) == 0) { break; }
                }
            }
        }
    }
    std::printf("  pipeline_.stop(): %d in stopReceiver, %d in the teardown (Engine::shutdownStop), %d elsewhere\n",
                inRoutine, inTeardown, elsewhere);
    CHECK(inRoutine == 1);
    CHECK(inTeardown == 1);
    CHECK(elsewhere == 0);
    std::printf("  pipeline_.setSource(): %d in installSource, %d elsewhere\n", swapsInInstall,
                swapsElsewhere);
    CHECK(swapsInInstall == 1);
    CHECK(swapsElsewhere == 0);
    // the destructor's one, and what makes it harmless to a take
    CHECK(swapsInDestructor == 1);
    CHECK(removalsAfterTheTakes == 1);
    for (const char* end : {"stopIqRecording();", "stopAudioRecording();", "stopMpxRecording();", "stopIfRecording();"}) {
        CHECK(teardownBody.find(end) != std::string::npos);
    }
    std::printf("  pipeline_.start(): %d in startReceiver, %d elsewhere\n", startsInRoutine,
                startsElsewhere);
    CHECK(startsInRoutine == 1);
    CHECK(startsElsewhere == 0);
    // startReceiver asks about a fault BEFORE the start clears the latch, and
    // forgets the old edge AFTER it.
    const std::size_t sAsk = startBody.find("endTakesOnFault()");
    const std::size_t sStart = startBody.find("pipeline_.start()");
    const std::size_t sReset = startBody.find("faultSeen_ = false");
    CHECK(sAsk != std::string::npos && sStart != std::string::npos && sAsk < sStart);
    CHECK(sReset != std::string::npos && sStart != std::string::npos && sStart < sReset);

    // The routine ends both takes, and does it BEFORE the pipeline stops.
    const std::size_t iq = routineBody.find("stopIqRecording()");
    const std::size_t au = routineBody.find("stopAudioRecording()");
    const std::size_t st = routineBody.find("pipeline_.stop()");
    CHECK(!routineBody.empty());
    CHECK(iq != std::string::npos);
    CHECK(au != std::string::npos);
    CHECK(st != std::string::npos);
    CHECK(iq < st);
    CHECK(au < st);

    // THE ONE CONTROL PATH (engine extraction stage 1). Every user stop is a
    // RUN 0 command, and the command's one implementation - applyCommand -
    // is what calls stopReceiver(). So: applyCommand must call it, and each
    // of the desktop's three stop paths - the dome (drawToolbar), the key
    // (applyKeyAction) and the radar scope's POWER (drawScopeMode) - must
    // send FOXAPI_OP_RUN. The web remote's and a plugin's stop reach the same
    // RUN through net::controlRequestToCommands and pluginControlToCommand,
    // whose field-by-field mapping tests/test_control_ops.cpp pins; the
    // end-to-end web stop above still proves the takes end.
    {
        bool found = false;
        for (const std::string& c : callers) { found = found || c == "applyCommand"; }
        if (!found) { std::printf("FAIL: AppWindow::applyCommand does not call stopReceiver()\n"); }
        CHECK(found);
    }
    for (const char* m : {"drawToolbar", "applyKeyAction", "drawScopeMode"}) {
        bool found = false;
        for (const std::string& c : runSenders) { found = found || c == m; }
        if (!found) { std::printf("FAIL: AppWindow::%s does not send FOXAPI_OP_RUN\n", m); }
        CHECK(found);
    }
    // ...and nothing else calls stopReceiver() any more: a new widget that
    // stopped the receiver directly would bypass the command path.
    for (const std::string& c : callers) {
        if (c != "applyCommand") {
            std::printf("FAIL: AppWindow::%s calls stopReceiver() directly\n", c.c_str());
        }
        CHECK(c == "applyCommand");
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // a hang still shows how far it got
    everyStopUsesTheRoutine();
    webStopEndsTakes();
    idleStopDoesNotWaitOnTheRecorders();
    aListeningBrowserDoesNotStallTheWindowUnderAHeldAudioLock();
    faultEndsTakes();
    sameRateSwitchEndsIqTake();
    std::error_code ec;
    fs::remove_all(scratchDir(), ec);
    return testSummary("test_stop_ends_recordings");
}
