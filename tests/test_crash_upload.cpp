// Tests for core/crash_upload.hpp - the half of the diagnostics feature that
// carries a captured report off the machine.
//
// Most of these are NEGATIVE, because every rule the owner set is a rule about
// something NOT happening:
//
//   - nothing is sent when the Settings switch is off (asserted against the
//     REAL binary, with a socket listening that must never be connected to);
//   - a minidump is never uploaded, ever (a .dmp with recognisable bytes sits
//     beside a report, and no request body may contain them);
//   - a machine in a crash loop stops sending before the server has to say so;
//   - a 429 that does arrive is honoured;
//   - a dead OR HANGING endpoint does not block, crash, or delay shutdown -
//     measured against the real binary, because a unit test that calls the
//     transport directly cannot see the shutdown path at all.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/breadcrumb.hpp"
#include "core/crash_upload.hpp"
#include "core/frame_timing.hpp"
#include "core/plugin_reload_phases.hpp"
#include "core/sentinel.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <winsock2.h>

#include <windows.h>

#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <unistd.h>

#include <condition_variable>

// Must match every other TU in the program that includes httplib.h on
// non-Windows (plugin_repo.cpp, crash_upload.cpp, telemetry.cpp,
// web_server.cpp), or a client/server layout mismatch reproduces a SEGV
// inside ClientImpl::create_client_socket - see the comment in
// web_server.cpp for the ASan trace this was found from.
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
#define CPPHTTPLIB_OPENSSL_SUPPORT
#endif
#include <httplib.h>
#endif

namespace fs = std::filesystem;
using namespace cascade::core;

namespace {

// BOUNDS-SAFE INDEXING. CHECK records and continues, so v[0] guarded only by a
// preceding size CHECK is an out-of-bounds read in exactly the run that has
// something to report - the test then dies at 0xC0000005 instead of naming the
// broken expectation. This project has lost red-phase runs to that twice.
template <typename T>
T at(const std::vector<T>& v, std::size_t i) {
    return (i < v.size()) ? v[i] : T();
}

// THE SAME RULE FOR JSON, and it was needed immediately: the red phase feeds
// these assertions an EMPTY payload, and nlohmann::json::parse throws on that,
// which kills the process instead of failing the checks. Parsing without
// exceptions and normalising a failure to an empty object keeps every
// assertion below live and failing on its own terms - it is not a guard the
// assertions hide inside, because they all still run.
nlohmann::json parseOrEmpty(const std::string& s) {
    nlohmann::json j = nlohmann::json::parse(s, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { return nlohmann::json::object(); }
    return j;
}

nlohmann::json arrayAt(const nlohmann::json& j, const char* key) {
    if (j.contains(key) && j[key].is_array()) { return j[key]; }
    return nlohmann::json::array();
}

std::string jsonStr(const nlohmann::json& arr, std::size_t i, const char* key) {
    if (i >= arr.size() || !arr[i].is_object()) { return std::string(); }
    return arr[i].value(key, std::string());
}

std::uint64_t jsonNum(const nlohmann::json& arr, std::size_t i, const char* key) {
    if (i >= arr.size() || !arr[i].is_object()) { return 0; }
    return arr[i].value(key, static_cast<std::uint64_t>(0));
}

// ---------------------------------------------------------------------------
// PRIVACY.md, parsed
// ---------------------------------------------------------------------------
//
// The inventory in the CODE and the payload have been compared both ways since
// phase one, and that pair can still be wrong TOGETHER: rename a field in both
// and the document silently describes something the application no longer
// sends. PRIVACY.md is the promise a user actually reads, so it is the third
// party to the comparison rather than a copy nobody checks.
std::string readPrivacyDoc() {
    std::ifstream in(fs::path(CASCADE_SOURCE_DIR) / "PRIVACY.md", std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<std::string> backtickedIn(const std::string& cell) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (true) {
        const std::size_t a = cell.find('`', at);
        if (a == std::string::npos) { break; }
        const std::size_t b = cell.find('`', a + 1);
        if (b == std::string::npos) { break; }
        const std::string tok = cell.substr(a + 1, b - a - 1);
        // Field names only: an example value in the same cell (`0.62.0`,
        // `crash`) is not a field, and neither is prose.
        bool ident = !tok.empty();
        for (char c : tok) {
            if (!std::isalnum(static_cast<unsigned char>(c))) { ident = false; }
        }
        if (ident) { out.push_back(tok); }
        at = b + 1;
    }
    return out;
}

// The uploaded-payload table's first column (top-level fields), and the second
// column of its `context` row (the context sub-fields).
void documentedUploadFields(std::set<std::string>& top, std::set<std::string>& context) {
    const std::string doc = readPrivacyDoc();
    const std::size_t start = doc.find("## What is sent when a report is uploaded");
    if (start == std::string::npos) { return; }
    const std::size_t end = doc.find("\n## ", start + 4);
    const std::string section = doc.substr(start, (end == std::string::npos) ? end : end - start);

    std::size_t at = 0;
    while (at < section.size()) {
        const std::size_t nl = section.find('\n', at);
        const std::string line =
            section.substr(at, (nl == std::string::npos) ? std::string::npos : nl - at);
        at = (nl == std::string::npos) ? section.size() : nl + 1;
        if (line.rfind("| `", 0) != 0) { continue; }
        // "| a | b | c |" -> cells after the leading pipe.
        std::vector<std::string> cells;
        std::size_t p = 1;
        while (p <= line.size()) {
            const std::size_t bar = line.find('|', p);
            if (bar == std::string::npos) { break; }
            cells.push_back(line.substr(p, bar - p));
            p = bar + 1;
        }
        if (cells.empty()) { continue; }
        const std::vector<std::string> names = backtickedIn(cells[0]);
        bool isContextRow = false;
        for (const std::string& n : names) {
            top.insert(n);
            if (n == "context") { isContextRow = true; }
        }
        if (isContextRow && cells.size() > 1) {
            for (const std::string& n : backtickedIn(cells[1])) { context.insert(n); }
        }
    }
}

fs::path scratchDir(const char* tag) {
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    const fs::path dir =
        base / (std::string("cascade-upload-") + tag + "-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeFile(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << text;
}

// A crash report in EXACTLY the shape crash_handler.cpp writes one: the header
// lines its inventory declares, the shared context block, one stack, the module
// table with build ids, and the log ring. Written out by hand rather than
// produced by faulting a child process, because these tests are about what
// happens to a report AFTER it exists - tests/test_crash_capture.cpp already
// proves a real fault produces this shape.
std::string crashReportText(const std::string& signature = "0123456789ABCDEF",
                            const std::string& logLine = "source opened") {
    return "kind: crash\n"
           "reason: access violation\n"
           "code: 0xC0000005\n"
           "address: cascade.exe+0x1A2B\n"
           "signature: " + signature + "\n"
           "thread: 24180\n"
           "--- context ---\n"
           "version: 0.62.0\n"
           "commit: abc123def456\n"
           "os: Windows 10.0.22631\n"
           "arch: x64\n"
           "mode: WFM\n"
           "source: soapy\n"
           "sample-rate: 2400000\n"
           "device-open: yes\n"
           "sdr-model: uhd b200\n"
           "plugin: ADS-B 1.1.0\n"
           "plugin: APRS 1.0.0\n"
           "--- stack (thread 24180) ---\n"
           "  cascade.exe+0x1A2B\n"
           "  cascade.exe+0x5C10\n"
           "  0x00007FFAB0001234\n"
           // The process block (0.89.0), written after the stack because the
           // fault-thread answer is derived from it.
           "--- process ---\n"
           "uptime-sec: 45\n"
           "fault-thread-own: no\n"
           "--- modules ---\n"
           "  cascade.exe base=0x00007FF700000000 size=0x2C8000 pdb=cascade.pdb "
           "build=651FD5EB776649E7B91461B1EB1EB8C525\n"
           "  ntdll.dll base=0x00007FFAB0000000 size=0x200000 pdb=ntdll.pdb build=(none)\n"
           "--- log (last 2 of 4011 lines) ---\n" +
           logLine + "\n" +
           "plugin started\n";
}

// The other writer's shape: hang_watchdog.cpp. Multiple thread sections, a
// different header, and the same context block.
std::string hangReportText() {
    return "kind: hang\n"
           "stalled-ms: 7213\n"
           "threshold-ms: 5000\n"
           "signature: FEDCBA9876543210\n"
           "threads: 2\n"
           "--- context ---\n"
           "version: 0.62.0\n"
           "commit: abc123def456\n"
           "os: Windows 10.0.22631\n"
           "arch: x64\n"
           "mode: NFM\n"
           "source: generator\n"
           "sample-rate: 1000000\n"
           "device-open: no\n"
           "sdr-model: (none)\n"
           "plugin: (none)\n"
           "--- modules ---\n"
           "  cascade.exe base=0x00007FF700000000 size=0x2C8000 pdb=cascade.pdb "
           "build=651FD5EB776649E7B91461B1EB1EB8C525\n"
           "--- thread 100 (gui, stalled) ---\n"
           "  cascade.exe+0x9999\n"
           "--- thread 200 (watchdog) ---\n"
           "  cascade.exe+0x1111\n"
           "--- log (last 1 of 7 lines) ---\n"
           "watchdog armed\n";
}

#if defined(_WIN32)

// ---------------------------------------------------------------------------
// A local HTTP stub, so every transport assertion is made against a real
// socket rather than a mock. The three behaviours that matter are the three
// the wire contract names plus the one it cannot: a server that accepts the
// connection and never answers.
// ---------------------------------------------------------------------------
class StubServer {
public:
    enum class Mode { Accept204, RateLimit429, TooLarge413, Hang, Refuse };

    bool start(Mode mode) {
        mode_ = mode;
        WSADATA wsa{};
        ::WSAStartup(MAKEWORD(2, 2), &wsa);
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) { return false; }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            return false;
        }
        int len = sizeof(addr);
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ::ntohs(addr.sin_port);
        if (mode_ == Mode::Refuse) {
            // Nothing listens. The port was bound only to learn a number that
            // is very unlikely to be in use, then released - which is as close
            // to "the server is down" as a test can get deterministically.
            ::closesocket(listen_);
            listen_ = INVALID_SOCKET;
            return true;
        }
        if (::listen(listen_, 8) != 0) { return false; }
        run_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        run_ = false;
        if (listen_ != INVALID_SOCKET) {
            ::closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (thread_.joinable()) { thread_.join(); }
        for (SOCKET s : held_) { ::closesocket(s); }
        held_.clear();
    }

    ~StubServer() { stop(); }

    int port() const { return port_; }
    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/api/crash";
    }
    int connections() const { return connections_.load(); }
    std::vector<std::string> bodies() {
        std::lock_guard<std::mutex> lk(mu_);
        return bodies_;
    }

private:
    void loop() {
        while (run_) {
            fd_set rd;
            FD_ZERO(&rd);
            if (listen_ == INVALID_SOCKET) { break; }
            FD_SET(listen_, &rd);
            timeval tv{0, 100 * 1000};
            const int n = ::select(0, &rd, nullptr, nullptr, &tv);
            if (n <= 0) { continue; }
            SOCKET c = ::accept(listen_, nullptr, nullptr);
            if (c == INVALID_SOCKET) { continue; }
            connections_.fetch_add(1);
            std::string req;
            // Read headers, then exactly Content-Length bytes.
            char buf[4096];
            std::size_t contentLength = 0;
            std::size_t headerEnd = std::string::npos;
            while (run_) {
                const int got = ::recv(c, buf, sizeof(buf), 0);
                if (got <= 0) { break; }
                req.append(buf, buf + got);
                if (headerEnd == std::string::npos) {
                    headerEnd = req.find("\r\n\r\n");
                    if (headerEnd != std::string::npos) {
                        const std::size_t at = lowerFind(req, "content-length:");
                        if (at != std::string::npos) {
                            contentLength = static_cast<std::size_t>(
                                std::strtoull(req.c_str() + at + 15, nullptr, 10));
                        }
                    }
                }
                if (headerEnd != std::string::npos &&
                    req.size() >= headerEnd + 4 + contentLength) {
                    break;
                }
            }
            if (headerEnd != std::string::npos) {
                std::lock_guard<std::mutex> lk(mu_);
                bodies_.push_back(req.substr(headerEnd + 4));
            }
            if (mode_ == Mode::Hang) {
                // Accepted, read, and DELIBERATELY never answered. The client
                // must not sit here, and must not make the application sit
                // here either.
                held_.push_back(c);
                continue;
            }
            const char* resp = "HTTP/1.1 204 No Content\r\nContent-Length: 0\r\n\r\n";
            if (mode_ == Mode::RateLimit429) {
                resp =
                    "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 120\r\n"
                    "Content-Length: 0\r\n\r\n";
            } else if (mode_ == Mode::TooLarge413) {
                resp = "HTTP/1.1 413 Payload Too Large\r\nContent-Length: 0\r\n\r\n";
            }
            ::send(c, resp, static_cast<int>(std::strlen(resp)), 0);
            ::shutdown(c, SD_BOTH);
            ::closesocket(c);
        }
    }

    static std::size_t lowerFind(const std::string& hay, const std::string& needle) {
        std::string l;
        l.reserve(hay.size());
        for (char ch : hay) {
            l.push_back((ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch);
        }
        return l.find(needle);
    }

    Mode mode_ = Mode::Accept204;
    SOCKET listen_ = INVALID_SOCKET;
    int port_ = 0;
    std::atomic<bool> run_{false};
    std::atomic<int> connections_{0};
    std::thread thread_;
    std::mutex mu_;
    std::vector<std::string> bodies_;
    std::vector<SOCKET> held_;
};

// Runs the SHIPPED binary with the diagnostics tree and the config redirected
// into caller-owned scratch directories, and returns how long it took. This is
// the only way to see the shutdown path: every unit test in this file calls the
// transport directly and so cannot tell whether closing the window waits for it.
double runAppMs(const fs::path& diagDir, const fs::path& cfgPath, const std::string& crashUrl,
                int frames) {
    ::SetEnvironmentVariableA("FOXSDR_DIAG_DIR", diagDir.string().c_str());
    ::SetEnvironmentVariableA("CASCADE_CONFIG_TEST", cfgPath.string().c_str());
    ::SetEnvironmentVariableA("FOXSDR_CRASH_URL",
                              crashUrl.empty() ? nullptr : crashUrl.c_str());
    const std::string exe = std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
    const std::string cmd = "\"\"" + exe + "\" --frames " + std::to_string(frames) + " 2>&1\"";
    const auto t0 = std::chrono::steady_clock::now();
    FILE* p = _popen(cmd.c_str(), "r");
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { /* drained */ }
    if (p != nullptr) { _pclose(p); }
    const auto t1 = std::chrono::steady_clock::now();
    ::SetEnvironmentVariableA("FOXSDR_DIAG_DIR", nullptr);
    ::SetEnvironmentVariableA("CASCADE_CONFIG_TEST", nullptr);
    ::SetEnvironmentVariableA("FOXSDR_CRASH_URL", nullptr);
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void writeConfig(const fs::path& p, bool diagnostics) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << "{\n";
    out << "  \"schemaVersion\": 1,\n";
    out << "  \"diagnosticsEnabled\": " << (diagnostics ? "true" : "false") << ",\n";
    out << "  \"diagnosticsMinidump\": false,\n";
    out << "  \"telemetryEnabled\": false\n";
    out << "}\n";
}

#else  // !_WIN32

// ---------------------------------------------------------------------------
// The POSIX mirror of the stub server above: a local httplib::Server, so
// every transport assertion below is made against a real socket rather than a
// mock. Same four behaviours the wire contract names plus the one it cannot:
// a server that accepts the connection and never answers.
// ---------------------------------------------------------------------------
class StubServer {
public:
    enum class Mode { Accept204, RateLimit429, TooLarge413, Hang, Refuse };

    bool start(Mode mode) {
        mode_ = mode;
        if (mode_ == Mode::Refuse) {
            // Bind port 0 to learn a port number, then release it immediately -
            // nothing is listening there, which is as close to "the server is
            // down" as a test can get deterministically. Same trick the
            // Windows StubServer uses for this mode.
            //
            // httplib::Server's destructor is `= default` - it does NOT close
            // the listening socket, so without an explicit stop() the port
            // stays bound and actively listening (just never accept()ed) for
            // the rest of the process. A client connecting to it then
            // succeeds at the TCP level and hangs until the READ timeout
            // fires, not the connection timeout - measured at ~5000 ms
            // against this test's 5 s read timeout before this fix, when the
            // point of Refuse mode is to be refused in microseconds.
            httplib::Server probe;
            port_ = probe.bind_to_any_port("127.0.0.1");
            probe.stop();
            return port_ > 0;
        }
        port_ = server_.bind_to_any_port("127.0.0.1");
        if (port_ <= 0) { return false; }
        server_.Post("/api/crash", [this](const httplib::Request& req, httplib::Response& res) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                bodies_.push_back(req.body);
            }
            connections_.fetch_add(1);
            if (mode_ == Mode::Hang) {
                // Accepted and read, and DELIBERATELY never answered. The
                // client must not sit here, and must not make the
                // application sit here either. Woken early by stop() via the
                // condition variable so tearing down this fixture is never
                // what is slow; bounded on its own besides.
                std::unique_lock<std::mutex> lk(hangMu_);
                hangCv_.wait_for(lk, std::chrono::seconds(30),
                                 [this] { return hangStop_.load(); });
                return;
            }
            if (mode_ == Mode::RateLimit429) {
                res.status = 429;
                res.set_header("Retry-After", "120");
            } else if (mode_ == Mode::TooLarge413) {
                res.status = 413;
            } else {
                res.status = 204;
            }
        });
        thread_ = std::thread([this] { server_.listen_after_bind(); });
        server_.wait_until_ready();
        return true;
    }

    void stop() {
        hangStop_.store(true);
        hangCv_.notify_all();
        server_.stop();
        if (thread_.joinable()) { thread_.join(); }
    }

    ~StubServer() { stop(); }

    int port() const { return port_; }
    std::string url() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/api/crash";
    }
    int connections() const { return connections_.load(); }
    std::vector<std::string> bodies() {
        std::lock_guard<std::mutex> lk(mu_);
        return bodies_;
    }

private:
    Mode mode_ = Mode::Accept204;
    httplib::Server server_;
    int port_ = 0;
    std::thread thread_;
    std::atomic<int> connections_{0};
    std::mutex mu_;
    std::vector<std::string> bodies_;
    std::mutex hangMu_;
    std::condition_variable hangCv_;
    std::atomic<bool> hangStop_{false};
};

// The POSIX mirror of runAppMs(): spawns the shipped binary with the
// diagnostics tree and the config redirected into caller-owned scratch
// directories, and returns how long it took. Same reason as the Windows
// version - every unit test in this file calls the transport directly and so
// cannot tell whether closing the window waits for it.
double runAppMs(const fs::path& diagDir, const fs::path& cfgPath, const std::string& crashUrl,
                int frames) {
    ::setenv("FOXSDR_DIAG_DIR", diagDir.string().c_str(), 1);
    ::setenv("CASCADE_CONFIG_TEST", cfgPath.string().c_str(), 1);
    if (crashUrl.empty()) {
        ::unsetenv("FOXSDR_CRASH_URL");
    } else {
        ::setenv("FOXSDR_CRASH_URL", crashUrl.c_str(), 1);
    }
    const std::string exe = std::string(CASCADE_APP_BINDIR) + "/cascade";
    const std::string cmd = "\"" + exe + "\" --frames " + std::to_string(frames) + " 2>&1";
    const auto t0 = std::chrono::steady_clock::now();
    FILE* p = popen(cmd.c_str(), "r");
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { /* drained */ }
    if (p != nullptr) { pclose(p); }
    const auto t1 = std::chrono::steady_clock::now();
    ::unsetenv("FOXSDR_DIAG_DIR");
    ::unsetenv("CASCADE_CONFIG_TEST");
    ::unsetenv("FOXSDR_CRASH_URL");
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

void writeConfig(const fs::path& p, bool diagnostics) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << "{\n";
    out << "  \"schemaVersion\": 1,\n";
    out << "  \"diagnosticsEnabled\": " << (diagnostics ? "true" : "false") << ",\n";
    out << "  \"diagnosticsMinidump\": false,\n";
    out << "  \"telemetryEnabled\": false\n";
    out << "}\n";
}

#endif  // _WIN32

// A config with diagnostics ON and the usage switch as the caller says, with the install id the engine will take from it (a valid
// one: the loader drops anything of another shape and switches reporting off with it).
void writeConfigWithUsage(const fs::path& p, bool usageOn, const std::string& installId) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << "{\n";
    out << "  \"schemaVersion\": 1,\n";
    out << "  \"diagnosticsEnabled\": true,\n";
    out << "  \"diagnosticsMinidump\": false,\n";
    out << "  \"telemetryEnabled\": " << (usageOn ? "true" : "false") << ",\n";
    out << "  \"telemetryInstallId\": \"" << installId << "\"\n";
    out << "}\n";
}

// This process's id, either platform (the pending-report tests name files after it).
unsigned long thisProcessId() {
#if defined(_WIN32)
    return static_cast<unsigned long>(::GetCurrentProcessId());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

// One environment variable, either platform (an empty value removes it).
void setEnvVar(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
#else
    if (value.empty()) {
        ::unsetenv(name);
    } else {
        ::setenv(name, value.c_str(), 1);
    }
#endif
}

}  // namespace

// THE SWEEP AND THE SENTINEL'S REPORTS (0.99.64), against a real socket: a report
// the sentinel wrote of a window that had stopped drawing is sent, with exactly the
// documented fields and nothing new; a report of an ending from outside while the
// window was drawing (the user ended it from Task Manager) never reaches the wire,
// spends none of the day's five, and says why in its sidecar. See core/sentinel.hpp.
// A free function, called once from main() after both platforms' blocks, because
// the StubServer above exists on both.
static void sentinelSweepBlock() {
    const fs::path dir = scratchDir("sentinel");
    SentinelReportInfo info;
    info.version = "0.99.64";
    info.commit = "abc123def456";
    info.os = "Windows 10.0.22631";
    info.arch = "x64";
    info.uptimeSec = 3600;
    info.logLines = {"12:00:00.000 info FoxSDR 0.99.64 (abc123def456) starting",
                     "12:00:09.000 info source: opened"};
    info.logTotalLines = 2;
    breadcrumb::Snapshot crumb;
    crumb.valid = true;
    crumb.startedMs = 1000;
    crumb.phase = breadcrumb::Phase::Running;
    crumb.frames = 500;
    auto verdictFor = [&](unsigned long code, std::uint64_t silentMs) {
        SentinelFacts f;
        f.exitKnown = true;
        f.exitCode = code;
        f.nowMs = 10'000'000;
        crumb.beatMs = f.nowMs - silentMs;
        crumb.phaseMs = f.nowMs - silentMs;
        f.crumb = crumb;
        return decideSentinel(f);
    };
    const SentinelVerdict frozen = verdictFor(1, 9000);
    const SentinelVerdict outside = verdictFor(1, 100);
    CHECK(frozen.cls == SentinelClass::Frozen && frozen.upload());
    CHECK(outside.cls == SentinelClass::Outside && !outside.upload());
    const fs::path sendable = dir / "crash-20260825-120000-1234-999999.txt";
    const fs::path kept = dir / "crash-20260825-130000-1235-999999.txt";
    writeFile(sendable, renderSentinelReport(frozen, info));
    writeFile(kept, renderSentinelReport(outside, info));

    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.nowEpoch = 1'700'000'000ull;
    auto cancel = std::make_shared<UploadCancel>();
    const SweepOutcome out = sweepCrashDir(p, cancel);

    CHECK(out.considered == 2);
    CHECK(out.sent == 1);
    CHECK(out.refused == 1);  // the one kept here
    CHECK(srv.connections() == 1);
    // Only the sendable one used any of the day's five.
    CHECK(out.state.windowCount == 1 && out.state.recent.size() == 1);
    const std::vector<std::string> bodies = srv.bodies();
    CHECK(bodies.size() == 1);
    if (bodies.size() == 1) {
        const nlohmann::json j = nlohmann::json::parse(bodies[0], nullptr, false);
        CHECK(!j.is_discarded());
        if (!j.is_discarded()) {
            // Exactly the documented request: the sentinel adds no field.
            std::set<std::string> keys;
            for (auto it = j.begin(); it != j.end(); ++it) { keys.insert(it.key()); }
            CHECK(keys == std::set<std::string>(uploadFieldNames().begin(), uploadFieldNames().end()));
            std::set<std::string> ctxKeys;
            for (auto it = j["context"].begin(); it != j["context"].end(); ++it) { ctxKeys.insert(it.key()); }
            CHECK(ctxKeys == std::set<std::string>(uploadContextFieldNames().begin(),
                                                   uploadContextFieldNames().end()));
            CHECK(j["kind"] == "crash");
            CHECK(j["reason"].get<std::string>().rfind(kSentinelReasonFrozen, 0) == 0);
            CHECK(j["code"] == "0x00000001");
            CHECK(j["context"]["uptimeSec"] == 3600);
            CHECK(j["threads"].empty() && j["plugins"].empty());
            // ...and the kept one is nowhere in it.
            CHECK(bodies[0].find("ended from outside") == std::string::npos);
        }
    }
    CHECK(readFile(uploadSidecarPath(sendable.string())).find("status: sent") != std::string::npos);
    const std::string side = readFile(uploadSidecarPath(kept.string()));
    CHECK(side.find("status: local-only") != std::string::npos);
    CHECK(side.find("not a fault in FoxSDR") != std::string::npos);
    // A second start: neither is looked at again, and nothing is sent.
    const SweepOutcome again = sweepCrashDir(p, cancel);
    CHECK(again.considered == 0 && again.sent == 0);
    CHECK(srv.connections() == 1);
    srv.stop();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// AN ISSUE REPORT IS SENT (0.99.100): an issue-*.txt in the folder is opened by the sweep,
// parsed as the third kind, and posted with kind "issue" - the one thing the feature needs
// from this file.
static void issueSweepBlock() {
    const fs::path dir = scratchDir("issue");
    writeFile(dir / "issue-20261028-210000-4242-1.txt",
              "kind: issue\n"
              "reason: issue: viewport - the graphics driver refused a second window\n"
              "signature: 0123456789ABCDEF\n--- context ---\nversion: 0.99.100\n"
              "commit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
              "--- process ---\nuptime-sec: 180\n--- log (last 1 of 1 lines) ---\n"
              "window: GLFW error 65543: WGL: Failed to create OpenGL context\n");
    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.nowEpoch = 1'700'000'000ull;
    auto cancel = std::make_shared<UploadCancel>();
    const SweepOutcome out = sweepCrashDir(p, cancel);
    CHECK(out.considered == 1);
    CHECK(out.sent == 1);
    const std::vector<std::string> bodies = srv.bodies();
    CHECK(bodies.size() == 1);
    if (bodies.size() == 1) {
        const nlohmann::json j = nlohmann::json::parse(bodies[0], nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j.value("kind", std::string()) == "issue");
        CHECK(j.value("signature", std::string()) == "0123456789ABCDEF");
        CHECK(j.value("reason", std::string()).rfind("issue: viewport", 0) == 0);
        CHECK(j.value("module", std::string("x")).empty());
        CHECK(j.value("log", nlohmann::json::array()).size() == 1);
    }
}

// A REPORT THAT NAMES AN INSTALLED PLUGIN NEEDS USAGE REPORTING TOO, AT THE MOMENT IT IS SENT (0.99.119). It can have been written while Usage was on and still be waiting
// after it was switched off (no network, the daily limit): then it stays on this machine, for good. The sweep's install id is blank exactly while Usage reporting is off.
static void pluginReportNeedsUsageBlock() {
    const std::string plugin =
        "kind: issue\n"
        "reason: issue: pluginload - a plugin would not load, and FoxSDR carried on without it (example-plugin 1.0.0 os-refused)\n"
        "signature: 1111222233334444\n--- context ---\nversion: 0.99.119\n"
        "commit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
        "--- process ---\nuptime-sec: 5\n--- log (last 0 of 7 lines) ---\n";
    const std::string other =
        "kind: issue\n"
        "reason: issue: viewport - the graphics driver refused a second window\n"
        "signature: 0123456789ABCDEF\n--- context ---\nversion: 0.99.119\n"
        "commit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
        "--- process ---\nuptime-sec: 5\n--- log (last 0 of 7 lines) ---\n";
    const fs::path dir = scratchDir("issue-plugin");
    writeFile(dir / "issue-20261207-100000-4242-1.txt", plugin);
    writeFile(dir / "issue-20261207-100000-4242-2.txt", other);
    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;   // Diagnostics on
    p.nowEpoch = 1'700'000'000ull;
    auto cancel = std::make_shared<UploadCancel>();
    // Usage off: the plugin report stays; every other report goes as before.
    p.installId.clear();
    const SweepOutcome off = sweepCrashDir(p, cancel);
    CHECK(off.sent == 1);
    CHECK(srv.bodies().size() == 1);
    for (const std::string& b : srv.bodies()) { CHECK(b.find("example-plugin") == std::string::npos && b.find("pluginload") == std::string::npos); }
    // Usage on again later: what was withheld stays withheld.
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.state = off.state;
    const SweepOutcome later = sweepCrashDir(p, cancel);
    CHECK(later.considered == 0);
    CHECK(srv.bodies().size() == 1);
    // Usage on from the start: it is sent like any issue report.
    const fs::path onDir = scratchDir("issue-plugin-on");
    writeFile(onDir / "issue-20261207-100000-4242-1.txt", plugin);
    p.crashDir = onDir.string();
    p.state = {};
    const SweepOutcome on = sweepCrashDir(p, cancel);
    CHECK(on.sent == 1);
    CHECK(srv.bodies().size() == 2);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::remove_all(onDir, ec);
}

// A FREEZE THIS PROCESS FILED AND HAS NOT SEEN THE END OF IS NOT SENT YET (freeze diagnosis section 7): its header says `outcome: pending` until the watchdog appends
// the outcome. The same file left by an EARLIER process is sent, as `not-recovered`.
static void pendingFreezeSweepBlock() {
    const fs::path dir = scratchDir("pending");
    const std::string body =
        "kind: hang\nstalled-ms: 7213\nthreshold-ms: 5000\nsignature: FEDCBA9876543210\nthreads: 1\nframe-scope: other\nwatchdog: control\nthread-role: control\n"
        "pass-phase: plugins\noutcome: pending\n"
        "--- context ---\nversion: 0.99.112\ncommit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
        "--- modules ---\n  cascade.exe base=0x00007FF700000000 size=0x2C8000 pdb=cascade.pdb build=651FD5EB776649E7B91461B1EB1EB8C525\n"
        "--- thread 100 (gui, stalled) ---\n  cascade.exe+0x9999\n--- log (last 1 of 1 lines) ---\nwatchdog armed\n";
    const unsigned long myPid = thisProcessId();
    writeFile(dir / ("hang-" + std::to_string(myPid) + "-1.txt"), body);                   // this process's, still pending
    std::string other = body;
    other.replace(other.find("FEDCBA9876543210"), 16, "0123456789ABCDEF");                  // (another signature: not a duplicate of the first)
    writeFile(dir / ("hang-" + std::to_string(myPid + 1000u) + "-1.txt"), other);           // an earlier process's, never recovered
    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.nowEpoch = 1'700'000'000ull;
    auto cancel = std::make_shared<UploadCancel>();
    const SweepOutcome out = sweepCrashDir(p, cancel);
    CHECK(out.sent == 1);                       // only the earlier process's
    const std::vector<std::string> bodies = srv.bodies();
    CHECK(bodies.size() == 1);
    if (bodies.size() == 1) {
        const nlohmann::json j = nlohmann::json::parse(bodies[0], nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j["context"].value("outcome", std::string()) == "not-recovered");
        CHECK(j["context"].value("watchdog", std::string()) == "control");
        CHECK(j.value("signature", std::string()) == "0123456789ABCDEF");
    }
    // The pending one is still there, unmarked, and is sent when its outcome has been appended.
    CHECK(fs::exists(dir / ("hang-" + std::to_string(myPid) + "-1.txt")));
    {
        std::ofstream o(dir / ("hang-" + std::to_string(myPid) + "-1.txt"), std::ios::binary | std::ios::app);
        o << "--- outcome ---\nrecovered-after-ms: 7300\n";
    }
    const SweepOutcome later = sweepCrashDir(p, cancel);
    CHECK(later.sent == 1);
    const std::vector<std::string> bodies2 = srv.bodies();
    CHECK(bodies2.size() == 2);
    if (bodies2.size() == 2) {
        const nlohmann::json j = nlohmann::json::parse(bodies2[1], nullptr, false);
        CHECK(!j.is_discarded() && j["context"].value("outcome", std::string()) == "recovered:7300");
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// PENDING FILES NEVER USE UP THE PER-SWEEP CAP (review of fix/freezes, finding 1). `hang-<pid>-w<N>` (the thread monitor's) sorts ahead of every other name, so with the
// pending check applied AFTER the cap, `maxReports` pending files of this process took every slot of every sweep and an older, finished report never went.
static void pendingFilesDoNotUseTheCapBlock() {
    const fs::path dir = scratchDir("pendingcap");
    const std::string body =
        "kind: hang\nstalled-ms: 7213\nthreshold-ms: 5000\nsignature: FEDCBA9876543210\nthreads: 1\nframe-scope: other\nwatchdog: worker\nthread-role: other\n"
        "pass-phase: none\noutcome: pending\n"
        "--- context ---\nversion: 0.99.112\ncommit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
        "--- modules ---\n  cascade.exe base=0x00007FF700000000 size=0x2C8000 pdb=cascade.pdb build=651FD5EB776649E7B91461B1EB1EB8C525\n"
        "--- thread 100 (disk-job, stalled) ---\n  cascade.exe+0x9999\n--- log (last 1 of 1 lines) ---\nwatchdog armed\n";
    const unsigned long myPid = thisProcessId();
    writeFile(dir / ("hang-" + std::to_string(myPid) + "-w1.txt"), body);
    writeFile(dir / ("hang-" + std::to_string(myPid) + "-w2.txt"), body);
    std::string other = body;
    other.replace(other.find("FEDCBA9876543210"), 16, "0123456789ABCDEF");
    writeFile(dir / "hang-0-1.txt", other);   // an earlier process's, sorts after the two above
    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.nowEpoch = 1'700'000'000ull;
    p.maxReports = 2;
    auto cancel = std::make_shared<UploadCancel>();
    const SweepOutcome out = sweepCrashDir(p, cancel);
    CHECK(out.sent == 1);          // the finished one went: the two pending ones were not counted against the cap of two
    CHECK(srv.bodies().size() == 1);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// A SWEEP STARTED MID-SESSION SEES WHAT THE START-UP SWEEP COULD NOT (0.99.101): running()
// says when a sweep has finished without a join, stop() then joins at once, and a second
// start() on the same uploader sweeps the folder again - and finds the issue report filed
// after the first sweep listed it. The window does exactly this (AppWindow::crashUploadPoll),
// carrying each sweep's policy state into the next as it does at start-up.
static void uploaderRestartBlock() {
    const fs::path dir = scratchDir("restart");
    StubServer srv;
    CHECK(srv.start(StubServer::Mode::Accept204));
    SweepParams p;
    p.crashDir = dir.string();
    p.url = srv.url();
    p.enabled = true;
    p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
    p.nowEpoch = 1'700'000'000ull;
    CrashUploader up;
    CHECK(!up.running());
    CHECK(!up.busy());
    up.start(p);
    // The first sweep finds an empty folder and ends; running() falls without a join.
    for (int i = 0; i < 2000 && up.running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(!up.running());
    CHECK(up.busy());  // not joined yet: that is stop()'s job, and it is instant now
    writeFile(dir / "issue-20261029-110000-4242-1.txt",
              "kind: issue\n"
              "reason: issue: ringdrop - the radio delivered samples faster than they were taken off\n"
              "signature: 5A76C1C886A78DC5\n--- context ---\nversion: 0.99.101\n"
              "commit: abc123def456\nos: Windows 10.0.22631\narch: x64\n"
              "--- process ---\nuptime-sec: 9\n--- log (last 1 of 1 lines) ---\n"
              "dsp: 7168 samples dropped between the source and the DSP in the last minute\n");
    up.stop();
    CHECK(!up.busy());
    CHECK(up.outcome().considered == 0);
    CHECK(srv.bodies().empty());
    // The second sweep, with the first's policy state, as the window carries it - and left
    // to finish, as the window leaves it: stop() cancels whatever is in flight, and a sweep
    // cancelled before it has listed the folder considers nothing (that is the shutdown rule).
    p.state = up.outcome().state;
    up.start(p);
    CHECK(up.busy());
    for (int i = 0; i < 2000 && up.running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(!up.running());
    up.stop();
    CHECK(up.outcome().considered == 1);
    CHECK(up.outcome().sent == 1);
    CHECK(srv.bodies().size() == 1);
    if (srv.bodies().size() == 1) {
        const nlohmann::json j = nlohmann::json::parse(srv.bodies()[0], nullptr, false);
        CHECK(!j.is_discarded());
        CHECK(j.value("kind", std::string()) == "issue");
        CHECK(j.value("signature", std::string()) == "5A76C1C886A78DC5");
    }
    // A third, with nothing new filed: the sidecar says sent, nothing is sent again.
    p.state = up.outcome().state;
    up.start(p);
    for (int i = 0; i < 2000 && up.running(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    up.stop();
    CHECK(up.outcome().considered == 0);
    CHECK(srv.bodies().size() == 1);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

int main() {
    // --- The report parses back into the fields the wire contract needs -----
    {
        ParsedReport r;
        CHECK(parseReportText(crashReportText(), r));
        CHECK(r.kind == "crash");
        CHECK(r.signature == "0123456789ABCDEF");
        CHECK(r.version == "0.62.0");
        CHECK(r.commit == "abc123def456");
        CHECK(r.os == "Windows 10.0.22631");
        CHECK(r.arch == "x64");
        // The faulting module and offset, taken apart from the address line -
        // the offset is what a PDB turns back into a function, and a report
        // that carried "cascade.exe+0x1A2B" as one opaque string would make
        // every consumer parse it again.
        CHECK(r.module == "cascade.exe");
        CHECK(r.offset == 0x1A2Bull);
        // ...and the BUILD ID of that module, which is the only key that finds
        // the right PDB. Read from the report's own module table.
        CHECK(r.buildId == "651FD5EB776649E7B91461B1EB1EB8C525");
        CHECK(r.mode == "WFM");
        CHECK(r.source == "soapy");
        CHECK(r.sampleRateHz == 2400000.0);
        CHECK(r.deviceOpen);
        CHECK(r.sdrModel == "uhd b200");
        CHECK(r.plugins.size() == 2);
        CHECK(at(r.plugins, 0) == "ADS-B 1.1.0");
        CHECK(r.threads.size() == 1);
        CHECK(at(r.threads, 0).id == 24180);
        CHECK(at(r.threads, 0).frames.size() == 3);
        CHECK(at(at(r.threads, 0).frames, 0).module == "cascade.exe");
        CHECK(at(at(r.threads, 0).frames, 0).offset == 0x1A2Bull);
        CHECK(at(at(r.threads, 0).frames, 0).buildId == "651FD5EB776649E7B91461B1EB1EB8C525");
        // A frame in no known module keeps its raw address rather than being
        // dropped: "we could not attribute this" is information.
        CHECK(at(at(r.threads, 0).frames, 2).module.empty());
        CHECK(at(at(r.threads, 0).frames, 2).rawAddress == 0x00007FFAB0001234ull);
        // "(none)" is the report's way of writing "no PDB recorded" and must
        // not travel as a literal build id.
        CHECK(at(at(r.threads, 0).frames, 1).buildId == "651FD5EB776649E7B91461B1EB1EB8C525");
        CHECK(r.log.size() == 2);
        CHECK(at(r.log, 0) == "source opened");
        // The process block: how long the session had run, and whether the
        // faulting thread was one of ours - the two questions the 0.88.0
        // RTL-SDR report could not answer.
        CHECK(r.uptimeSec == 45u);
        CHECK(r.faultThreadOwn == "no");
        // ...and the shape they take on the wire: seconds as a number, the
        // three-way answer as "true"/"false"/"".
        const nlohmann::json cj = parseOrEmpty(uploadJson(r, std::string()));
        CHECK(cj.contains("context"));
        CHECK(cj["context"].value("uptimeSec", 0ull) == 45ull);
        CHECK(cj["context"].value("faultThreadOwn", std::string("x")) == "false");
        ParsedReport own = r;
        own.faultThreadOwn = "yes";
        CHECK(parseOrEmpty(uploadJson(own, std::string()))["context"].value(
                  "faultThreadOwn", std::string("x")) == "true");
        own.faultThreadOwn = "unknown";
        CHECK(parseOrEmpty(uploadJson(own, std::string()))["context"].value(
                  "faultThreadOwn", std::string("x")).empty());
        // The process block lives after the stack, and the stack must not
        // have swallowed its lines as frames.
        CHECK(at(r.threads, 0).frames.size() == 3);
    }

    // --- A freeze report is the same payload from a different writer --------
    {
        ParsedReport r;
        CHECK(parseReportText(hangReportText(), r));
        CHECK(r.kind == "hang");
        CHECK(r.signature == "FEDCBA9876543210");
        CHECK(r.threads.size() == 2);
        CHECK(at(r.threads, 0).id == 100);
        CHECK(at(r.threads, 1).id == 200);
        // The stalled thread's top frame is what `module`/`offset` name. (Until
        // 0.99.62 it was also what the signature was built from; the signature is
        // now the first frame of the main executable, and the uploader carries the
        // file's own `signature:` line as written - tests/test_hang_signature.cpp.)
        CHECK(r.module == "cascade.exe");
        CHECK(r.offset == 0x9999ull);
        CHECK(r.mode == "NFM");
        CHECK(!r.deviceOpen);
        // "plugin: (none)" is not a plugin.
        CHECK(r.plugins.empty());
        // A hang writer emits no reason/code lines, and the payload says so
        // honestly: empty strings, not invented values. The keys are still
        // present — the inventory is exact both ways, and an optional field
        // would let a future writer drop them silently.
        CHECK(r.reason.empty());
        CHECK(r.code.empty());
        const nlohmann::json hj = parseOrEmpty(uploadJson(r, std::string()));
        CHECK(hj.contains("reason"));
        CHECK(hj.value("reason", std::string("x")).empty());
        CHECK(hj.value("code", std::string("x")).empty());
        // A report with no process block - this fixture, and every report
        // written before 0.89.0 - answers 0 and "" rather than inventing.
        CHECK(r.uptimeSec == 0u);
        CHECK(r.faultThreadOwn.empty());
        CHECK(hj.contains("context"));
        CHECK(hj["context"].value("uptimeSec", 99ull) == 0ull);
        CHECK(hj["context"].value("faultThreadOwn", std::string("x")).empty());
    }

    // --- WHO STALLED AND WHAT IT WAITED FOR (freeze diagnosis section 7) ----------
    //
    // The freeze header's new lines go up as closed words and numbers, each validated where the file is parsed and again where the request is built. A line that is
    // anything else - a path, a host, free text, a number with a unit - is dropped, never forwarded: the file is read back off the disk of a machine we do not control.
    {
        auto withLines = [](const std::string& lines) {
            std::string text = hangReportText();
            const std::string anchor = "threads: 2\n";
            const std::size_t at = text.find(anchor);
            CHECK(at != std::string::npos);
            if (at != std::string::npos) { text.insert(at + anchor.size(), lines); }
            return text;
        };
        // A control thread's freeze that waited for the plugin runner's lock, held by the control thread inside dvb-receiver's create(), and later recovered.
        const std::string good =
            "frame-scope: other\n"
            "watchdog: control\n"
            "thread-role: control\n"
            "pass-phase: plugins\n"
            "outcome: pending\n"
            "waiting-lock: plugin-runner\n"
            "lock-holder-role: control\n"
            "lock-site: start\n"
            "lock-held-ms: 5012\n"
            "blamed-plugin: dvb-receiver\n"
            "blamed-plugin-entry: create\n"
            "blamed-plugin-version: 0.4.0\n"
            "blamed-plugin-how: lock-holder\n";
        ParsedReport r;
        CHECK(parseReportText(withLines(good) + "--- outcome ---\nrecovered-after-ms: 7300\n", r));
        CHECK(r.watchdog == "control" && r.threadRole == "control" && r.passPhase == "plugins");
        CHECK(r.stalledMs == "7213" && r.thresholdMs == "5000");
        CHECK(r.lockWait == "plugin-runner|control|start|5012");
        CHECK(r.blamedPlugin == "dvb-receiver" && r.blamedPluginVersion == "0.4.0" && r.blamedPluginHow == "lock-holder:create");
        CHECK(r.recoveredAfterMs == 7300 && !r.outcomePending);   // (the header said pending; the section followed: not pending any more)
        CHECK(r.reason == std::string(kFreezeControlReasonPrefix) + "plugins");
        nlohmann::json j = parseOrEmpty(uploadJson(r, std::string()));
        const nlohmann::json ctx = j.contains("context") ? j["context"] : nlohmann::json::object();
        CHECK(ctx.value("watchdog", std::string()) == "control");
        CHECK(ctx.value("threadRole", std::string()) == "control");
        CHECK(ctx.value("passPhase", std::string()) == "plugins");
        CHECK(ctx.value("stalledMs", 0ll) == 7213 && ctx.value("thresholdMs", 0ll) == 5000);
        CHECK(ctx.value("outcome", std::string()) == "recovered:7300");
        CHECK(ctx.value("lockWait", std::string()) == "plugin-runner|control|start|5012");
        CHECK(ctx.value("blamedPlugin", std::string()) == "dvb-receiver");
        CHECK(ctx.value("blamedPluginVersion", std::string()) == "0.4.0");
        CHECK(ctx.value("blamedPluginHow", std::string()) == "lock-holder:create");
        // a file with `pending` and no section: the process ended while stalled
        ParsedReport pend;
        CHECK(parseReportText(withLines(good), pend));
        CHECK(pend.outcomePending && pend.recoveredAfterMs < 0);
        CHECK(parseOrEmpty(uploadJson(pend, std::string()))["context"].value("outcome", std::string()) == "not-recovered");
        // an older build's file has no outcome line at all: nothing is claimed
        ParsedReport old;
        CHECK(parseReportText(hangReportText(), old));
        CHECK(!old.outcomePending);
        CHECK(parseOrEmpty(uploadJson(old, std::string()))["context"].value("outcome", std::string("x")).empty());

        // NOTHING THAT IS NOT A WORD OF THE LIST OR A FIGURE LEAVES: each hostile line is dropped (empty), the rest of the report is untouched.
        const std::string hostile =
            "watchdog: C:\\Users\\bob\\foxsdr\n"
            "thread-role: my.host.example.com\n"
            "pass-phrase: x\n"
            "pass-phase: 14.2 MHz\n"
            "waiting-lock: plugin-runner\n"
            "lock-holder-role: control\n"
            "lock-site: secret site name\n"
            "lock-held-ms: 12 s\n"
            "blamed-plugin: dvb-receiver\n"
            "blamed-plugin-entry: C:\\x\n"
            "blamed-plugin-version: 0.4.0\n"
            "blamed-plugin-how: whatever the user typed\n";
        ParsedReport h;
        CHECK(parseReportText(withLines(hostile), h));
        CHECK(h.watchdog.empty() && h.threadRole.empty() && h.passPhase.empty());
        CHECK(h.lockWait.empty());   // one bad part (the site, the number) drops the whole string
        CHECK(h.blamedPluginHow.empty());
        const nlohmann::json hctx = parseOrEmpty(uploadJson(h, std::string()))["context"];
        CHECK(hctx.value("watchdog", std::string("x")).empty() && hctx.value("threadRole", std::string("x")).empty() && hctx.value("passPhase", std::string("x")).empty());
        CHECK(hctx.value("lockWait", std::string("x")).empty() && hctx.value("blamedPluginHow", std::string("x")).empty());
        const std::string body = uploadJson(h, std::string());
        CHECK(body.find("bob") == std::string::npos && body.find("example.com") == std::string::npos && body.find("MHz") == std::string::npos &&
              body.find("secret") == std::string::npos && body.find("typed") == std::string::npos);
        // and the same filter at the second place: a member set by hand (a later reader, a test) is re-validated as the request is built
        ParsedReport forged = r;
        forged.watchdog = "C:\\Users\\bob";
        forged.passPhase = "14.2 MHz";
        forged.lockWait = "plugin-runner|control|start|5012 ms";
        forged.blamedPluginHow = "in-call:C:\\x";
        const nlohmann::json fctx = parseOrEmpty(uploadJson(forged, std::string()))["context"];
        CHECK(fctx.value("watchdog", std::string("x")).empty() && fctx.value("passPhase", std::string("x")).empty() && fctx.value("lockWait", std::string("x")).empty());
        CHECK(fctx.value("blamedPluginHow", std::string("x")) == "in-call");   // the how is a word of its list; the entry that was not is dropped
        CHECK(parseOrEmpty(uploadJson(forged, std::string())).dump().find("bob") == std::string::npos);
    }

    // --- A freeze's reason is the part of the frame it was in (0.99.64) ------
    //
    // The freeze writer's `frame-scope:` line goes up as the reason, as ONE fixed
    // sentence ending in a name from the frame timer's closed list - and nothing
    // that is not such a name is ever forwarded, because the reason is shown to
    // whoever reads the report and this line is read back off a file on disk.
    {
        auto withScope = [](const std::string& line) {
            std::string text = hangReportText();
            const std::string anchor = "threads: 2\n";
            const std::size_t at = text.find(anchor);
            CHECK(at != std::string::npos);
            if (at != std::string::npos) { text.insert(at + anchor.size(), line); }
            return text;
        };
        ParsedReport r;
        CHECK(parseReportText(withScope("frame-scope: rail\n"), r));
        CHECK(r.kind == "hang");
        CHECK(r.reason == "freeze: the frame was in rail");
        CHECK(r.reason.rfind(kFreezeReasonPrefix, 0) == 0);
        const nlohmann::json j = parseOrEmpty(uploadJson(r, std::string()));
        CHECK(j.value("reason", std::string()) == "freeze: the frame was in rail");
        // Everything else about the report is as it was without the line.
        CHECK(r.signature == "FEDCBA9876543210" && r.threads.size() == 2 && r.code.empty());

        // Every name the timer has is accepted, and comes back as itself.
        for (int i = 0; i < kFrameScopeCount; ++i) {
            ParsedReport each;
            CHECK(parseReportText(
                withScope(std::string("frame-scope: ") + kFrameScopeNames[i] + "\n"), each));
            CHECK(each.reason == std::string(kFreezeReasonPrefix) + kFrameScopeNames[i]);
        }

        // Anything that is not one of those names is dropped, not forwarded.
        for (const char* bad : {"frame-scope: C:\\Users\\someone\\secret.wav\n",
                                "frame-scope: rail; tuned to 145.500 MHz\n", "frame-scope: Rail\n",
                                "frame-scope: \n", "frame-scope: rail extra\n"}) {
            ParsedReport dropped;
            CHECK(parseReportText(withScope(bad), dropped));
            CHECK(dropped.kind == "hang");
            CHECK(dropped.reason.empty());
        }

        // A crash report's reason is its own line; a stray frame-scope line in a
        // crash header changes nothing.
        std::string crash = "kind: crash\nreason: access violation\nframe-scope: rail\n"
                            "code: 0xC0000005\nsignature: 0123456789ABCDEF\n"
                            "--- context ---\nversion: 0.99.64\n";
        ParsedReport c;
        CHECK(parseReportText(crash, c));
        CHECK(c.reason == "access violation");
    }

    // --- A freeze's reload step rides in the context (0.99.84) ---------------
    //
    // The freeze writer's `reload-phase:` line - which step of a plugin reload
    // the stall was captured in - goes up as `context.reloadPhase`, under the
    // same closed-list rule as frame-scope above: only a word from
    // core/plugin_reload_phases.hpp is ever forwarded, because this line too is
    // read back off a file on disk. This is the field report 7591C65EFB69DD94
    // lacked: a reload stalled past the cap, and nothing could say which of its
    // six waits held the GUI thread.
    {
        auto withPhase = [](const std::string& line) {
            std::string text = hangReportText();
            const std::string anchor = "threads: 2\n";
            const std::size_t at = text.find(anchor);
            CHECK(at != std::string::npos);
            if (at != std::string::npos) { text.insert(at + anchor.size(), line); }
            return text;
        };
        ParsedReport r;
        CHECK(parseReportText(withPhase("reload-phase: unload\n"), r));
        CHECK(r.kind == "hang");
        CHECK(r.reloadPhase == "unload");
        const nlohmann::json j = parseOrEmpty(uploadJson(r, std::string()));
        CHECK(j["context"].value("reloadPhase", std::string("x")) == "unload");

        // Every step the reload has is accepted, and comes back as itself -
        // `panels and map`, the one with spaces, included.
        for (const char* name : kPluginReloadPhaseNames) {
            ParsedReport each;
            CHECK(parseReportText(withPhase(std::string("reload-phase: ") + name + "\n"), each));
            CHECK(each.reloadPhase == name);
        }

        // `none` - every freeze outside a reload - and anything that is not a
        // step's name is dropped, not forwarded.
        for (const char* bad :
             {"reload-phase: none\n", "reload-phase: C:\\Users\\someone\\plugin.dll\n",
              "reload-phase: unload; tuned to 145.500 MHz\n", "reload-phase: Unload\n",
              "reload-phase: \n", "reload-phase: unload extra\n"}) {
            ParsedReport dropped;
            CHECK(parseReportText(withPhase(bad), dropped));
            CHECK(dropped.kind == "hang");
            CHECK(dropped.reloadPhase.empty());
        }

        // A report with no such line - every crash, and every freeze written
        // before 0.99.84 - answers empty rather than inventing, and the key is
        // still present in the payload: the inventory is exact both ways.
        ParsedReport plain;
        CHECK(parseReportText(hangReportText(), plain));
        CHECK(plain.reloadPhase.empty());
        const nlohmann::json pj = parseOrEmpty(uploadJson(plain, std::string()));
        CHECK(pj["context"].contains("reloadPhase"));
        CHECK(pj["context"].value("reloadPhase", std::string("x")).empty());

        // A stray reload-phase line in a CRASH header is not carried: the step
        // of a reload is a freeze's fact.
        std::string crash = "kind: crash\nreason: access violation\nreload-phase: unload\n"
                            "code: 0xC0000005\nsignature: 0123456789ABCDEF\n"
                            "--- context ---\nversion: 0.99.84\n";
        ParsedReport c;
        CHECK(parseReportText(crash, c));
        CHECK(c.reloadPhase.empty());
    }

    // --- The breadcrumb trail rides in the context (field-early-warning) -----
    //
    // Both fault writers put a `trail:` line in the `--- process ---` block: the last thirty
    // state transitions (core/event_trail.hpp), oldest first, `<secs>:<event>[.<word>]` joined by
    // `;`. It goes up as ONE string, `context.trail`, and - like frame-scope and reload-phase -
    // only entries that are members of the closed tables are ever forwarded, because the line is
    // read back off a file on disk that a hand or a later build may have written.
    {
        auto withTrail = [](std::string text, const std::string& value) {
            const std::string line = "trail: " + value + "\n";
            const std::string proc = "--- process ---\n";
            const std::size_t at = text.find(proc);
            if (at != std::string::npos) {
                text.insert(at + proc.size(), line);
            } else {
                const std::size_t mods = text.find("--- modules ---\n");
                CHECK(mods != std::string::npos);
                if (mods != std::string::npos) { text.insert(mods, proc + line); }
            }
            return text;
        };
        const std::string good = "412:src-open.rtlsdr;405:mode.wfm;3:rescan.unload;0:rec-start";
        for (const std::string& base : {crashReportText(), hangReportText()}) {
            ParsedReport r;
            CHECK(parseReportText(withTrail(base, good), r));
            CHECK(r.trail == good);
            const nlohmann::json j = parseOrEmpty(uploadJson(r, std::string()));
            CHECK(j["context"].value("trail", std::string("x")) == good);
        }
        // Entries that are not members of the tables are dropped one by one, the rest kept in
        // order: a path, a serial number, a frequency, an address, a plugin's name, a bad time.
        {
            ParsedReport r;
            CHECK(parseReportText(
                withTrail(hangReportText(),
                          "9:src-open.rtlsdr;C:\\Users\\someone\\rec.wav;8:mode.wfm;7:src-open.0000000123;"
                          "6:rec-start.145500000;5:rescan.my-plugin;1000000:rec-stop;4:plug-fit;"
                          "x:rec-stop;3:src-close.192.168.1.7;2:rec-stop"),
                r));
            CHECK(r.trail == "9:src-open.rtlsdr;8:mode.wfm;4:plug-fit;2:rec-stop");
        }
        // More than thirty entries: the newest thirty.
        {
            std::string many;
            for (int i = 0; i < 45; ++i) {
                many += (many.empty() ? "" : ";") + std::to_string(500 - i) + ":rec-start";
            }
            ParsedReport r;
            CHECK(parseReportText(withTrail(crashReportText(), many), r));
            std::size_t entries = r.trail.empty() ? 0 : 1;
            for (char ch : r.trail) { entries += (ch == ';') ? 1 : 0; }
            CHECK(entries == 30);
            CHECK(r.trail.rfind("485:rec-start;", 0) == 0);          // entries 16..45 of 45
            CHECK(r.trail.size() >= 13 && r.trail.substr(r.trail.size() - 13) == "456:rec-start");
        }
        // `none` (what the writers say for an empty ring), an empty value, and a report with no
        // line at all (every report before this build) all answer empty - and the key is still in
        // the payload, because the inventory is exact both ways.
        for (const char* nothing : {"none", "", "garbage", "5 :rec-start"}) {
            ParsedReport r;
            CHECK(parseReportText(withTrail(hangReportText(), nothing), r));
            CHECK(r.trail.empty());
        }
        ParsedReport plain;
        CHECK(parseReportText(crashReportText(), plain));
        CHECK(plain.trail.empty());
        const nlohmann::json pj = parseOrEmpty(uploadJson(plain, std::string()));
        CHECK(pj["context"].contains("trail"));
        CHECK(pj["context"].value("trail", std::string("x")).empty());
        // A line in the wrong section is not read: the header of a crash is not the process block.
        {
            std::string text = crashReportText();
            text.insert(text.find("signature:"), "trail: 5:rec-start\n");
            ParsedReport r;
            CHECK(parseReportText(text, r));
            CHECK(r.trail.empty());
        }
    }

    // --- The update channel rides in the context (field-early-warning) ------
    //
    // The shared context block carries `update-channel:` (stable or beta, the Updates section's
    // setting); it goes up as `context.updateChannel` so the receiving end can read each
    // version's crash rate per channel. Only the two words are forwarded - the line is read back
    // off a file on disk - and a report without it (every report before this build, a sentinel's)
    // sends the key empty: the inventory is exact both ways.
    {
        auto withChannel = [](std::string text, const std::string& value) {
            const std::string ctx = "--- context ---\n";
            const std::size_t at = text.find(ctx);
            CHECK(at != std::string::npos);
            if (at != std::string::npos) { text.insert(at + ctx.size(), "update-channel: " + value + "\n"); }
            return text;
        };
        for (const std::string& base : {crashReportText(), hangReportText()}) {
            for (const char* ok : {"stable", "beta"}) {
                ParsedReport r;
                CHECK(parseReportText(withChannel(base, ok), r));
                CHECK(r.updateChannel == ok);
                const nlohmann::json j = parseOrEmpty(uploadJson(r, std::string()));
                CHECK(j["context"].value("updateChannel", std::string("x")) == ok);
            }
            // (A trailing space is trimmed by the line parser for every key, so "beta " is "beta".)
            for (const char* bad : {"(not recorded)", "", "Beta", "nightly", "beta x", "stable beta",
                                    "C:/Users/someone/x", "beta; tuned to 145.500 MHz"}) {
                ParsedReport r;
                CHECK(parseReportText(withChannel(base, bad), r));
                if (!r.updateChannel.empty()) { std::printf("FAIL channel \"%s\" was carried\n", bad); }
                CHECK(r.updateChannel.empty());
            }
            ParsedReport plain;
            CHECK(parseReportText(base, plain));
            CHECK(plain.updateChannel.empty());
            const nlohmann::json pj = parseOrEmpty(uploadJson(plain, std::string()));
            CHECK(pj["context"].contains("updateChannel"));
            CHECK(pj["context"].value("updateChannel", std::string("x")).empty());
        }
    }

    // --- Rubbish is refused rather than posted ------------------------------
    {
        ParsedReport r;
        CHECK(!parseReportText("", r));
        CHECK(!parseReportText("this is not a report\n", r));
        CHECK(!parseReportText("kind: something-else\nsignature: X\n", r));
        // AN ISSUE REPORT (0.99.100, core/issue_report.hpp) is the third kind, and it
        // parses with its reason and its log and no stack.
        ParsedReport issue;
        CHECK(parseReportText("kind: issue\n"
                              "reason: issue: viewport - the graphics driver refused a second window\n"
                              "signature: 0123456789ABCDEF\n--- context ---\nversion: 0.99.100\n"
                              "--- log (last 1 of 1 lines) ---\nwindow: GLFW error 65543\n",
                              issue));
        CHECK(issue.kind == "issue");
        CHECK(issue.signature == "0123456789ABCDEF");
        CHECK(issue.reason.rfind("issue: viewport - ", 0) == 0);
        CHECK(issue.threads.empty() && issue.module.empty());
        CHECK(issue.log.size() == 1);
        // A report truncated by a handler that died mid-write still has the
        // identifying half, and that half is worth sending.
        ParsedReport half;
        CHECK(parseReportText("kind: crash\nreason: access violation\ncode: 0xC0000005\n"
                              "address: cascade.exe+0x1A2B\nsignature: AAAA\nthread: 1\n",
                              half));
        CHECK(half.signature == "AAAA");
        CHECK(half.threads.empty());
    }

    // --- THE PAYLOAD INVENTORY, BOTH DIRECTIONS ----------------------------
    //
    // PRIVACY.md documents the uploaded payload field by field. A field added
    // to the payload must fail here, and so must a field the document claims
    // that the payload stopped emitting.
    {
        ParsedReport r;
        CHECK(parseReportText(crashReportText(), r));
        const std::string js = uploadJson(r, "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5");
        CHECK(!js.empty());
        const nlohmann::json j = parseOrEmpty(js);

        std::set<std::string> actual;
        for (auto it = j.begin(); it != j.end(); ++it) { actual.insert(it.key()); }
        const std::set<std::string> declared(uploadFieldNames().begin(),
                                             uploadFieldNames().end());
        CHECK(!declared.empty());
        CHECK(actual == declared);

        std::set<std::string> ctxActual;
        if (j.contains("context") && j["context"].is_object()) {
            for (auto it = j["context"].begin(); it != j["context"].end(); ++it) {
                ctxActual.insert(it.key());
            }
        }
        const std::set<std::string> ctxDeclared(uploadContextFieldNames().begin(),
                                                uploadContextFieldNames().end());
        CHECK(!ctxDeclared.empty());
        CHECK(ctxActual == ctxDeclared);

        // The contract, checked value by value rather than by shape alone.
        CHECK(j.value("schema", 0) == 1);
        CHECK(j.value("kind", std::string()) == "crash");
        CHECK(j.value("version", std::string()) == "0.62.0");
        CHECK(j.value("commit", std::string()) == "abc123def456");
        CHECK(j.value("buildId", std::string()) == "651FD5EB776649E7B91461B1EB1EB8C525");
        CHECK(j.value("module", std::string()) == "cascade.exe");
        CHECK(j.value("offset", 0ull) == 0x1A2Bull);
        CHECK(j.value("signature", std::string()) == "0123456789ABCDEF");
        CHECK(j.value("os", std::string()) == "Windows 10.0.22631");
        CHECK(j.value("arch", std::string()) == "x64");
        // The reason and code lines the report file has carried since 0.62.0,
        // now forwarded instead of dropped: they are what lets the dashboard
        // tell an ABSORBED vendor fault (the guard filed evidence and the
        // process continued) from a process death at the same address —
        // without them the two are the same row. Verbatim from the file.
        CHECK(j.value("reason", std::string()) == "access violation");
        CHECK(j.value("code", std::string()) == "0xC0000005");
        CHECK(j.value("installId", std::string()) == "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5");
        CHECK(arrayAt(j, "plugins").size() == 2);
        CHECK(jsonStr(arrayAt(j, "plugins"), 0, "name") == "ADS-B");
        CHECK(jsonStr(arrayAt(j, "plugins"), 0, "version") == "1.1.0");
        CHECK(arrayAt(j, "log").size() == 2);
        CHECK(arrayAt(j, "threads").size() == 1);
        const nlohmann::json thread0 =
            arrayAt(j, "threads").empty() ? nlohmann::json::object() : arrayAt(j, "threads")[0];
        CHECK(arrayAt(thread0, "frames").size() == 3);
        CHECK(jsonNum(arrayAt(thread0, "frames"), 0, "offset") == 0x1A2Bull);

        // NEVER a tuned frequency, and never anything decoded. The same
        // absence tests/test_diagnostics.cpp makes of the local report, made
        // of the thing that actually leaves the machine.
        CHECK(js.find("frequency") == std::string::npos);
        CHECK(js.find("centerHz") == std::string::npos);
        CHECK(js.find("bookmark") == std::string::npos);

        // ...AND THE SAME COMPARISON AGAINST PRIVACY.md ITSELF, both ways. The
        // code inventory and the payload can be wrong together - rename a field
        // in both and the document quietly describes something the application
        // no longer sends. The document is the promise a user reads, so it is a
        // third party to the comparison rather than a copy nobody checks.
        {
            std::set<std::string> docTop;
            std::set<std::string> docContext;
            documentedUploadFields(docTop, docContext);
            CHECK(!docTop.empty());
            CHECK(!docContext.empty());
            for (const std::string& f : docTop) { std::printf("privacy field: %s\n", f.c_str()); }
            CHECK(docTop == actual);
            CHECK(docContext == ctxActual);
        }

        // An install id that does not exist is sent EMPTY, not minted: usage
        // reporting being off is exactly the state in which there is no id,
        // and a crash report must not be what creates one.
        const nlohmann::json anon = parseOrEmpty(uploadJson(r, std::string()));
        CHECK(anon.value("installId", std::string("x")).empty());
    }

    // --- THE OTHER SOFTWARE'S DLLs (0.99.69): the report's `foreign-modules:` line is sent as
    // context.foreignModules - FILE NAMES, nothing else - and only what passes the one
    // validator. Every other value is sent as an empty string, and the key is always there.
    {
        auto withLine = [](const std::string& value) {
            std::string t = crashReportText();
            const std::size_t at = t.find("plugin: ADS-B");
            t.insert(at, "foreign-modules: " + value + "\n");
            return t;
        };
        auto sentValue = [](const ParsedReport& r) {
            const nlohmann::json j = nlohmann::json::parse(uploadJson(r, std::string()), nullptr, false);
            if (!j.is_object() || !j.contains("context") || !j["context"].contains("foreignModules")) {
                return std::string("(missing)");
            }
            return j["context"]["foreignModules"].get<std::string>();
        };

        ParsedReport r;
        CHECK(parseReportText(withLine("NahimicOSD.dll, RTSSHooks64.dll"), r));
        CHECK(sentValue(r) == "NahimicOSD.dll, RTSSHooks64.dll");
        // A report from before 0.99.69 has no such line: sent, empty.
        ParsedReport old;
        CHECK(parseReportText(crashReportText(), old));
        CHECK(sentValue(old).empty());
        // The sentences that say nothing about the modules are sent as nothing; "none" is
        // the one that says something.
        ParsedReport none;
        CHECK(parseReportText(withLine("(none)"), none));
        CHECK(sentValue(none) == "(none)");
        for (const char* v : {"(not recorded)", "(not scanned yet)", "(not applicable)", ""}) {
            ParsedReport q;
            CHECK(parseReportText(withLine(v), q));
            CHECK(sentValue(q).empty());
        }
        // A path, a folder, a control character in a name, an overlong name: dropped, at
        // the parse and again where the request is built.
        ParsedReport edited;
        CHECK(parseReportText(
            withLine("C:\\Users\\steve\\Overwolf\\evil.dll, good.dll, /etc/passwd, a\tb.dll, " +
                     std::string(80, 'x') + ".dll"),
            edited));
        CHECK(sentValue(edited) == "good.dll");
        // The parse alone, whatever the request builder would do after it: the parsed report
        // already holds only what passed (ParsedReport::foreignModules).
        CHECK(edited.foreignModules == "good.dll");
        CHECK(r.foreignModules == "NahimicOSD.dll, RTSSHooks64.dll");
        CHECK(old.foreignModules.empty());
        CHECK(none.foreignModules == "(none)");
        edited.foreignModules = "C:\\Users\\steve\\evil.dll, kept.dll";  // set after the parse
        CHECK(sentValue(edited) == "kept.dll");
        // The list's own "+K more" is carried.
        ParsedReport more;
        CHECK(parseReportText(withLine("a.dll, b.dll, +7 more"), more));
        CHECK(sentValue(more) == "a.dll, b.dll, +7 more");
        // And the bytes that leave the machine carry no folder of the machine's.
        const std::string body = uploadJson(edited, std::string());
        CHECK(body.find("Users") == std::string::npos);
        CHECK(body.find("steve") == std::string::npos);
    }

    // --- The payload is capped locally, not by making the server say 413 ---
    {
        ParsedReport r;
        CHECK(parseReportText(crashReportText(), r));
        // A pathological report: a log ring of long lines and a deep stack.
        r.log.clear();
        for (int i = 0; i < 400; ++i) { r.log.push_back(std::string(400, 'x')); }
        ReportThread t;
        t.id = 7;
        for (int i = 0; i < 400; ++i) {
            ReportFrame f;
            f.module = "cascade.exe";
            f.buildId = "651FD5EB776649E7B91461B1EB1EB8C525";
            f.offset = static_cast<std::uint64_t>(i) * 16u;
            t.frames.push_back(f);
        }
        r.threads.assign(24, t);
        const std::string js = uploadJson(r, "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5");
        CHECK(js.size() <= kMaxUploadBytes);
        // ...and the identifying half survives the trimming. A capped payload
        // that dropped the signature would group nothing.
        const nlohmann::json j = parseOrEmpty(js);
        CHECK(j.value("signature", std::string()) == "0123456789ABCDEF");
        CHECK(j.value("buildId", std::string()) == "651FD5EB776649E7B91461B1EB1EB8C525");
    }

    // --- Client-side dedup: the same fault twice is sent once ---------------
    {
        UploadPolicyState st;
        const std::uint64_t t0 = 1'700'000'000ull;
        CHECK(decideUpload(st, true, "AAAA", t0) == UploadDecision::Send);
        noteSent(st, "AAAA", t0);
        // The identical fault, one second later - a crash loop.
        CHECK(decideUpload(st, true, "AAAA", t0 + 1) == UploadDecision::Duplicate);
        CHECK(decideUpload(st, true, "AAAA", t0 + kDedupSeconds - 1) ==
              UploadDecision::Duplicate);
        // A DIFFERENT fault is not a duplicate.
        CHECK(decideUpload(st, true, "BBBB", t0 + 1) == UploadDecision::Send);
        // ...and after the dedup window the same one is worth having again:
        // "still crashing a day later" is new information.
        CHECK(decideUpload(st, true, "AAAA", t0 + kDedupSeconds + 1) == UploadDecision::Send);
    }

    // --- Client-side rate limit: distinct faults are capped too -------------
    {
        UploadPolicyState st;
        const std::uint64_t t0 = 1'700'000'000ull;
        for (int i = 0; i < kMaxPerWindow; ++i) {
            const std::string sig = "SIG" + std::to_string(i);
            CHECK(decideUpload(st, true, sig, t0 + static_cast<std::uint64_t>(i)) ==
                  UploadDecision::Send);
            noteSent(st, sig, t0 + static_cast<std::uint64_t>(i));
        }
        CHECK(decideUpload(st, true, "SIGX", t0 + 10) == UploadDecision::RateLimited);
        // The window rolls.
        CHECK(decideUpload(st, true, "SIGX", t0 + kWindowSeconds + 1) == UploadDecision::Send);
    }

    // --- A 429 is honoured ---------------------------------------------------
    {
        UploadPolicyState st;
        const std::uint64_t t0 = 1'700'000'000ull;
        noteRateLimited(st, t0, 120);
        CHECK(st.blockedUntil == t0 + 120);
        CHECK(decideUpload(st, true, "AAAA", t0 + 1) == UploadDecision::Backoff);
        CHECK(decideUpload(st, true, "AAAA", t0 + 121) == UploadDecision::Send);

        // No Retry-After: a default, not "immediately".
        UploadPolicyState st2;
        noteRateLimited(st2, t0, 0);
        CHECK(st2.blockedUntil == t0 + kDefaultBackoffSeconds);
        // A hostile header can neither disable the limit nor mute the client
        // for a year.
        UploadPolicyState st3;
        noteRateLimited(st3, t0, 10ull * 365ull * 24ull * 3600ull);
        CHECK(st3.blockedUntil == t0 + kMaxBackoffSeconds);
    }

    // --- Off means off, in the decision itself ------------------------------
    {
        UploadPolicyState st;
        CHECK(decideUpload(st, false, "AAAA", 1'700'000'000ull) == UploadDecision::Disabled);
    }

    // --- The policy state survives a restart, and is bounded on the way in --
    {
        UploadPolicyState st;
        const std::uint64_t t0 = 1'700'000'000ull;
        noteSent(st, "AAAA", t0);
        const std::vector<std::string> enc = encodePolicyRecent(st);
        CHECK(enc.size() == 1);
        const UploadPolicyState back =
            decodePolicyState(enc, st.windowStart, st.windowCount, st.blockedUntil);
        CHECK(decideUpload(back, true, "AAAA", t0 + 1) == UploadDecision::Duplicate);

        // Hand-edited rubbish in the config cannot make the limiter forget.
        std::vector<std::string> junk = {"", "no-timestamp", "AAAA notanumber",
                                         std::string(500, 'z')};
        const UploadPolicyState j = decodePolicyState(junk, 0, 0, 0);
        CHECK(j.recent.size() <= kMaxRecentSignatures);

        // ...and an over-long list is truncated rather than loaded whole.
        std::vector<std::string> many;
        for (int i = 0; i < 400; ++i) {
            many.push_back("SIG" + std::to_string(i) + " " + std::to_string(t0));
        }
        const UploadPolicyState m = decodePolicyState(many, 0, 0, 0);
        CHECK(m.recent.size() <= kMaxRecentSignatures);
    }

#if defined(_WIN32)
    // --- A real POST to a real socket, and a real 204 ----------------------
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
        CHECK(res.attempted);
        CHECK(res.accepted);
        CHECK(res.status == 204);
        CHECK(srv.connections() == 1);
        CHECK(at(srv.bodies(), 0) == "{\"schema\":1}");
        srv.stop();
    }

    // --- A 429 is read, not ignored ----------------------------------------
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::RateLimit429));
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
        CHECK(res.attempted);
        CHECK(!res.accepted);
        CHECK(res.status == 429);
        CHECK(res.rateLimited);
        CHECK(res.retryAfterSeconds == 120);
        srv.stop();
    }

    // --- A hanging endpoint is abandoned, not waited out --------------------
    //
    // The server accepts the connection, reads the body and never answers.
    // Cancelling must return the caller in milliseconds, not at the receive
    // timeout - that difference IS the shutdown promise.
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Hang));
        auto cancel = std::make_shared<UploadCancel>();
        const auto t0 = std::chrono::steady_clock::now();
        std::thread worker([&] {
            const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
            CHECK(!res.accepted);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel->cancel();
        worker.join();
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        std::printf("cancel returned after %.0f ms\n", ms);
        CHECK(ms < 2000.0);
        srv.stop();
    }

    // --- Plain http off the loopback is refused ----------------------------
    {
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport("http://example.com/api/crash", "{}", cancel);
        CHECK(!res.attempted);
    }

    // --- THE SWEEP: off means off ------------------------------------------
    {
        const fs::path dir = scratchDir("off");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));

        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = false;  // the Settings switch
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);

        CHECK(out.considered == 0);
        CHECK(out.sent == 0);
        // Not a single connection, and NOT A SINGLE FILE either: a sidecar
        // saying "declined" would still be this feature writing to a machine
        // whose owner switched it off.
        CHECK(srv.connections() == 0);
        int files = 0;
        for (const auto& e : fs::directory_iterator(dir)) {
            (void)e;
            ++files;
        }
        CHECK(files == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a minidump is never uploaded ---------------------------
    {
        const fs::path dir = scratchDir("dump");
        const fs::path report = dir / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText());
        // A dump with bytes nothing else could produce, so its presence in a
        // request body would be unmistakable.
        writeFile(dir / "crash-20260825-120000-1234-1.dmp",
                  "MDMP\x93\xa7SECRET-IQ-AND-FILE-PATHS-SECRET");

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);

        CHECK(out.sent == 1);
        CHECK(srv.connections() == 1);
        const std::vector<std::string> bodies = srv.bodies();
        CHECK(bodies.size() == 1);
        for (const std::string& b : bodies) {
            CHECK(b.find("SECRET-IQ-AND-FILE-PATHS-SECRET") == std::string::npos);
            CHECK(b.find("MDMP") == std::string::npos);
        }
        // The dump is still exactly where the user can find it.
        CHECK(fs::exists(dir / "crash-20260825-120000-1234-1.dmp"));
        // ...and no sidecar was written for it: the sweep never looked at it.
        CHECK(!fs::exists(dir / "crash-20260825-120000-1234-1.dmp.upload"));
        // The report's own sidecar records what happened, in words.
        const std::string side = readFile(uploadSidecarPath(report.string()));
        CHECK(side.find("status: sent") != std::string::npos);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a report is swept once, not on every start -------------
    {
        const fs::path dir = scratchDir("once");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome first = sweepCrashDir(p, cancel);
        CHECK(first.sent == 1);
        // The next start: the same directory, the same report, the state the
        // first sweep produced.
        p.state = first.state;
        const SweepOutcome second = sweepCrashDir(p, cancel);
        CHECK(second.sent == 0);
        CHECK(second.considered == 0);
        CHECK(srv.connections() == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a crash loop stops itself ------------------------------
    //
    // Twelve restarts, each finding one more report with the SAME signature -
    // which is what a machine that crashes on start actually produces. The
    // client must stop sending on its own; the server never has to say 429.
    {
        const fs::path dir = scratchDir("loop");
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        auto cancel = std::make_shared<UploadCancel>();
        int duplicates = 0;
        for (int i = 0; i < 12; ++i) {
            writeFile(dir / ("crash-20260825-1200" + std::to_string(i) + "-1234-1.txt"),
                      crashReportText());
            p.nowEpoch = 1'700'000'000ull + static_cast<std::uint64_t>(i) * 30ull;
            const SweepOutcome out = sweepCrashDir(p, cancel);
            p.state = out.state;
            duplicates += out.duplicate;
        }
        CHECK(srv.connections() == 1);
        CHECK(duplicates == 11);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a 429 stops the rest of the sweep and is remembered ----
    {
        const fs::path dir = scratchDir("429");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText("AAAA0000AAAA0000"));
        writeFile(dir / "crash-20260825-120001-1234-1.txt", crashReportText("BBBB0000BBBB0000"));
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::RateLimit429));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);
        CHECK(out.sent == 0);
        // One attempt, then stop: carrying on through the directory after a
        // 429 is exactly the behaviour the header exists to prevent.
        CHECK(srv.connections() == 1);
        CHECK(out.state.blockedUntil == 1'700'000'000ull + 120ull);
        // ...and the next start honours it without opening a socket at all.
        SweepParams p2 = p;
        p2.state = out.state;
        p2.nowEpoch = 1'700'000'000ull + 60ull;
        const SweepOutcome out2 = sweepCrashDir(p2, cancel);
        CHECK(out2.sent == 0);
        CHECK(srv.connections() == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a report that cannot be sent is neither lost nor -------
    // --- retried for ever --------------------------------------------------
    {
        const fs::path dir = scratchDir("dead");
        const fs::path report = dir / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Refuse));  // nothing is listening
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        auto cancel = std::make_shared<UploadCancel>();
        for (int i = 0; i < kMaxAttempts + 2; ++i) {
            p.nowEpoch = 1'700'000'000ull + static_cast<std::uint64_t>(i) * 3600ull;
            const SweepOutcome out = sweepCrashDir(p, cancel);
            p.state = out.state;
        }
        const std::string side = readFile(uploadSidecarPath(report.string()));
        CHECK(side.find("status: abandoned") != std::string::npos);
        CHECK(side.find("attempts: " + std::to_string(kMaxAttempts)) != std::string::npos);
        // THE REPORT ITSELF IS UNTOUCHED. "Open reports folder" and "Copy
        // diagnostics" still work; the user can still send it by hand.
        CHECK(fs::exists(report));
        CHECK(readFile(report) == crashReportText());
        // And a further start does not attempt it again.
        p.nowEpoch = 1'700'000'000ull + 100'000ull;
        const SweepOutcome out = sweepCrashDir(p, cancel);
        CHECK(out.considered == 0);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE REAL BINARY: nothing is sent with the switch off ---------------
    //
    // A unit test cannot prove this. main() decides whether diagnostics are
    // armed BEFORE AppWindow exists, and the question is whether the shipped
    // ordering honours the stored switch - so the shipped binary is what is
    // run, with a socket listening that must never be connected to.
    {
        const fs::path root = scratchDir("app-off");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";
        writeConfig(cfg, false);  // diagnostics OFF
        fs::create_directories(diagDir / "crashes");
        writeFile(diagDir / "crashes" / "crash-20260825-120000-1234-1.txt", crashReportText());

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        runAppMs(diagDir, cfg, srv.url(), 3);
        CHECK(srv.connections() == 0);
        CHECK(srv.bodies().empty());
        srv.stop();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // --- THE REAL BINARY: with the switch on, the report goes ---------------
    {
        const fs::path root = scratchDir("app-on");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";
        writeConfig(cfg, true);
        fs::create_directories(diagDir / "crashes");
        const fs::path report = diagDir / "crashes" / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText("CAFEBABECAFEBABE"));

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        runAppMs(diagDir, cfg, srv.url(), 240);
        CHECK(srv.connections() == 1);
        const std::vector<std::string> bodies = srv.bodies();
        CHECK(bodies.size() == 1);
        CHECK(at(bodies, 0).find("CAFEBABECAFEBABE") != std::string::npos);
        CHECK(fs::exists(uploadSidecarPath(report.string())));
        srv.stop();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // --- THE REAL BINARY: a hanging endpoint does not delay shutdown -------
    //
    // THE ONE THAT MATTERS MOST, and the one no unit test can make. The server
    // accepts the connection and never answers; the application must close in
    // the same time it closes with nothing to send. Measured, not asserted.
    {
        const fs::path root = scratchDir("app-hang");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";

        // Control: identical run, no pending report, no endpoint.
        writeConfig(cfg, true);
        fs::create_directories(diagDir / "crashes");
        const double control = runAppMs(diagDir, cfg, std::string(), 20);

        // The same run with a report waiting and a server that never answers.
        const fs::path root2 = scratchDir("app-hang2");
        const fs::path diagDir2 = root2 / "diag";
        const fs::path cfg2 = root2 / "config.json";
        writeConfig(cfg2, true);
        fs::create_directories(diagDir2 / "crashes");
        writeFile(diagDir2 / "crashes" / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Hang));
        const double hung = runAppMs(diagDir2, cfg2, srv.url(), 20);
        CHECK(srv.connections() == 1);  // it really did try
        srv.stop();

        std::printf("app run: control %.0f ms, hanging endpoint %.0f ms\n", control, hung);
        // A second of slack for process-start jitter. A client that waited out
        // its receive timeout would be several seconds over, and one that
        // waited for the server would never return at all.
        CHECK(hung - control < 1500.0);

        std::error_code ec;
        fs::remove_all(root, ec);
        fs::remove_all(root2, ec);
    }
#else  // !_WIN32
    // --- crashUploadEndpoint() actually reads the two seams on POSIX -------
    //
    // Before this change the POSIX branch of crashUploadEndpoint() did not
    // exist: the whole override block was compiled only under _WIN32, so
    // FOXSDR_CRASH_URL and FOXSDR_DIAG_DIR were silently ignored here and
    // every ctest run on Linux would have posted to the live endpoint the
    // moment sweepCrashDir() found a report. Asserted directly rather than
    // only through the app-level tests below, because a unit test that fails
    // here names the exact function; one that only fails at the app level
    // would look like a shutdown-timing regression instead.
    {
        ::unsetenv("FOXSDR_CRASH_URL");
        ::unsetenv("FOXSDR_DIAG_DIR");
        CHECK(crashUploadEndpoint() == "https://foxsdr.com/api/crash");

        ::setenv("FOXSDR_CRASH_URL", "http://127.0.0.1:9", 1);
        CHECK(crashUploadEndpoint() == "http://127.0.0.1:9");
        ::unsetenv("FOXSDR_CRASH_URL");

        // FOXSDR_DIAG_DIR alone (no URL override) means "this is a test tree,
        // not a user's machine" - nowhere to send, on purpose.
        ::setenv("FOXSDR_DIAG_DIR", "/tmp/does-not-matter", 1);
        CHECK(crashUploadEndpoint().empty());
        ::unsetenv("FOXSDR_DIAG_DIR");
        CHECK(crashUploadEndpoint() == "https://foxsdr.com/api/crash");
    }

    // --- A real POST to a real socket, and a real 204 ----------------------
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
        CHECK(res.attempted);
        CHECK(res.accepted);
        CHECK(res.status == 204);
        CHECK(srv.connections() == 1);
        CHECK(at(srv.bodies(), 0) == "{\"schema\":1}");
        // ...and the content type actually sent, since the server can see it
        // where postCrashReport() cannot check its own request.
        srv.stop();
    }

    // --- A 429 is read, not ignored ----------------------------------------
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::RateLimit429));
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
        CHECK(res.attempted);
        CHECK(!res.accepted);
        CHECK(res.status == 429);
        CHECK(res.rateLimited);
        CHECK(res.retryAfterSeconds == 120);
        srv.stop();
    }

    // --- A hanging endpoint is abandoned, not waited out --------------------
    //
    // The server accepts the connection, reads the body and never answers.
    // Cancelling must return the caller in milliseconds, not at the receive
    // timeout - that difference IS the shutdown promise, and it is what
    // httplib::Client::stop() buys on this platform the way closing the
    // WinHTTP handle does on Windows.
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Hang));
        auto cancel = std::make_shared<UploadCancel>();
        const auto t0 = std::chrono::steady_clock::now();
        std::thread worker([&] {
            const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
            CHECK(!res.accepted);
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        cancel->cancel();
        worker.join();
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        std::printf("cancel returned after %.0f ms\n", ms);
        CHECK(ms < 2000.0);
        srv.stop();
    }

    // --- Plain http off the loopback is refused ----------------------------
    {
        auto cancel = std::make_shared<UploadCancel>();
        const UploadResult res = postCrashReport("http://example.com/api/crash", "{}", cancel);
        CHECK(!res.attempted);
    }

    // --- A server that is simply not listening fails closed, promptly ------
    //
    // The "black hole" override (FOXSDR_CRASH_URL=http://127.0.0.1:9,
    // documented in installer/msix/README.md) relies on this: the loopback
    // exception lets the connection attempt actually happen, and it must fail
    // fast rather than retry or hang.
    {
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Refuse));  // nothing is listening
        auto cancel = std::make_shared<UploadCancel>();
        const auto t0 = std::chrono::steady_clock::now();
        const UploadResult res = postCrashReport(srv.url(), "{\"schema\":1}", cancel);
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        std::printf("connection-refused black hole: %.0f ms\n", ms);
        CHECK(res.attempted);
        CHECK(!res.accepted);
        CHECK(!res.rateLimited);
        // Bounded by the 3 s connection timeout, not by any retry loop - a
        // refused connection is answered by the kernel in microseconds on
        // loopback, so this is nowhere near that ceiling in practice.
        CHECK(ms < 3500.0);
    }

    // --- THE SWEEP: off means off ------------------------------------------
    {
        const fs::path dir = scratchDir("off");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));

        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = false;  // the Settings switch
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);

        CHECK(out.considered == 0);
        CHECK(out.sent == 0);
        // Not a single connection, and NOT A SINGLE FILE either: a sidecar
        // saying "declined" would still be this feature writing to a machine
        // whose owner switched it off.
        CHECK(srv.connections() == 0);
        int files = 0;
        for (const auto& e : fs::directory_iterator(dir)) {
            (void)e;
            ++files;
        }
        CHECK(files == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a minidump is never uploaded ---------------------------
    {
        const fs::path dir = scratchDir("dump");
        const fs::path report = dir / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText());
        // A dump with bytes nothing else could produce, so its presence in a
        // request body would be unmistakable.
        writeFile(dir / "crash-20260825-120000-1234-1.dmp",
                  "MDMP\x93\xa7SECRET-IQ-AND-FILE-PATHS-SECRET");

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.installId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);

        CHECK(out.sent == 1);
        CHECK(srv.connections() == 1);
        const std::vector<std::string> bodies = srv.bodies();
        CHECK(bodies.size() == 1);
        for (const std::string& b : bodies) {
            CHECK(b.find("SECRET-IQ-AND-FILE-PATHS-SECRET") == std::string::npos);
            CHECK(b.find("MDMP") == std::string::npos);
        }
        // The dump is still exactly where the user can find it.
        CHECK(fs::exists(dir / "crash-20260825-120000-1234-1.dmp"));
        // ...and no sidecar was written for it: the sweep never looked at it.
        CHECK(!fs::exists(dir / "crash-20260825-120000-1234-1.dmp.upload"));
        // The report's own sidecar records what happened, in words.
        const std::string side = readFile(uploadSidecarPath(report.string()));
        CHECK(side.find("status: sent") != std::string::npos);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a report is swept once, not on every start -------------
    {
        const fs::path dir = scratchDir("once");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome first = sweepCrashDir(p, cancel);
        CHECK(first.sent == 1);
        // The next start: the same directory, the same report, the state the
        // first sweep produced.
        p.state = first.state;
        const SweepOutcome second = sweepCrashDir(p, cancel);
        CHECK(second.sent == 0);
        CHECK(second.considered == 0);
        CHECK(srv.connections() == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a crash loop stops itself ------------------------------
    {
        const fs::path dir = scratchDir("loop");
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        auto cancel = std::make_shared<UploadCancel>();
        int duplicates = 0;
        for (int i = 0; i < 12; ++i) {
            writeFile(dir / ("crash-20260825-1200" + std::to_string(i) + "-1234-1.txt"),
                      crashReportText());
            p.nowEpoch = 1'700'000'000ull + static_cast<std::uint64_t>(i) * 30ull;
            const SweepOutcome out = sweepCrashDir(p, cancel);
            p.state = out.state;
            duplicates += out.duplicate;
        }
        CHECK(srv.connections() == 1);
        CHECK(duplicates == 11);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a 429 stops the rest of the sweep and is remembered ----
    {
        const fs::path dir = scratchDir("429");
        writeFile(dir / "crash-20260825-120000-1234-1.txt", crashReportText("AAAA0000AAAA0000"));
        writeFile(dir / "crash-20260825-120001-1234-1.txt", crashReportText("BBBB0000BBBB0000"));
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::RateLimit429));
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        p.nowEpoch = 1'700'000'000ull;
        auto cancel = std::make_shared<UploadCancel>();
        const SweepOutcome out = sweepCrashDir(p, cancel);
        CHECK(out.sent == 0);
        CHECK(srv.connections() == 1);
        CHECK(out.state.blockedUntil == 1'700'000'000ull + 120ull);
        SweepParams p2 = p;
        p2.state = out.state;
        p2.nowEpoch = 1'700'000'000ull + 60ull;
        const SweepOutcome out2 = sweepCrashDir(p2, cancel);
        CHECK(out2.sent == 0);
        CHECK(srv.connections() == 1);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE SWEEP: a report that cannot be sent is neither lost nor -------
    // --- retried for ever --------------------------------------------------
    {
        const fs::path dir = scratchDir("dead");
        const fs::path report = dir / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Refuse));  // nothing is listening
        SweepParams p;
        p.crashDir = dir.string();
        p.url = srv.url();
        p.enabled = true;
        auto cancel = std::make_shared<UploadCancel>();
        for (int i = 0; i < kMaxAttempts + 2; ++i) {
            p.nowEpoch = 1'700'000'000ull + static_cast<std::uint64_t>(i) * 3600ull;
            const SweepOutcome out = sweepCrashDir(p, cancel);
            p.state = out.state;
        }
        const std::string side = readFile(uploadSidecarPath(report.string()));
        CHECK(side.find("status: abandoned") != std::string::npos);
        CHECK(side.find("attempts: " + std::to_string(kMaxAttempts)) != std::string::npos);
        CHECK(fs::exists(report));
        CHECK(readFile(report) == crashReportText());
        p.nowEpoch = 1'700'000'000ull + 100'000ull;
        const SweepOutcome out = sweepCrashDir(p, cancel);
        CHECK(out.considered == 0);
        srv.stop();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- THE REAL BINARY: nothing is sent with the switch off ---------------
    {
        const fs::path root = scratchDir("app-off");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";
        writeConfig(cfg, false);  // diagnostics OFF
        fs::create_directories(diagDir / "crashes");
        writeFile(diagDir / "crashes" / "crash-20260825-120000-1234-1.txt", crashReportText());

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        runAppMs(diagDir, cfg, srv.url(), 3);
        CHECK(srv.connections() == 0);
        CHECK(srv.bodies().empty());
        srv.stop();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // --- THE REAL BINARY: with the switch on, the report goes ---------------
    {
        const fs::path root = scratchDir("app-on");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";
        writeConfig(cfg, true);
        fs::create_directories(diagDir / "crashes");
        const fs::path report = diagDir / "crashes" / "crash-20260825-120000-1234-1.txt";
        writeFile(report, crashReportText("CAFEBABECAFEBABE"));

        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Accept204));
        runAppMs(diagDir, cfg, srv.url(), 240);
        CHECK(srv.connections() == 1);
        const std::vector<std::string> bodies = srv.bodies();
        CHECK(bodies.size() == 1);
        CHECK(at(bodies, 0).find("CAFEBABECAFEBABE") != std::string::npos);
        CHECK(fs::exists(uploadSidecarPath(report.string())));
        srv.stop();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    // --- THE REAL BINARY: a hanging endpoint does not delay shutdown -------
    {
        const fs::path root = scratchDir("app-hang");
        const fs::path diagDir = root / "diag";
        const fs::path cfg = root / "config.json";

        writeConfig(cfg, true);
        fs::create_directories(diagDir / "crashes");
        const double control = runAppMs(diagDir, cfg, std::string(), 20);

        const fs::path root2 = scratchDir("app-hang2");
        const fs::path diagDir2 = root2 / "diag";
        const fs::path cfg2 = root2 / "config.json";
        writeConfig(cfg2, true);
        fs::create_directories(diagDir2 / "crashes");
        writeFile(diagDir2 / "crashes" / "crash-20260825-120000-1234-1.txt", crashReportText());
        StubServer srv;
        CHECK(srv.start(StubServer::Mode::Hang));
        const double hung = runAppMs(diagDir2, cfg2, srv.url(), 20);
        CHECK(srv.connections() == 1);  // it really did try
        srv.stop();

        std::printf("app run: control %.0f ms, hanging endpoint %.0f ms\n", control, hung);
        CHECK(hung - control < 1500.0);

        std::error_code ec;
        fs::remove_all(root, ec);
        fs::remove_all(root2, ec);
    }
#endif  // _WIN32

    // --- THE REAL BINARY: THE FIRST SWEEP CARRIES THE INSTALL ID THE USAGE SWITCH NAMES (window port group 14, part e) ------------
    //
    // The sweep is armed by run() and started by the first frame's look, which reads the usage switch and the install id as the
    // engine's FACTS - and a fact answers nothing before the engine's first publish. Started where it used to be (before the frame
    // loop) it would have read "no answer" as "reporting is off" and sent an EMPTY id for a user who had switched reporting on.
    // The unit cases above build the sweep's parameters themselves, so none of them could see this: the shipped binary is run, with a
    // config that has reporting on and an id, and then one that has it off while an id is still on file.
    {
        const std::string kId = "4f9c1d2e3a4b5c6d7e8f90a1b2c3d4e5";
        struct Case {
            const char* tag;
            bool usageOn;
            std::string expected;
        };
        const Case cases[] = {{"app-id-on", true, kId}, {"app-id-off", false, std::string()}};
        for (const Case& c : cases) {
            const fs::path root = scratchDir(c.tag);
            const fs::path diagDir = root / "diag";
            const fs::path cfg = root / "config.json";
            writeConfigWithUsage(cfg, c.usageOn, kId);
            fs::create_directories(diagDir / "crashes");
            writeFile(diagDir / "crashes" / "crash-20260825-120000-1234-1.txt", crashReportText("1D1D1D1D1D1D1D1D"));

            StubServer srv;
            CHECK(srv.start(StubServer::Mode::Accept204));
            // Nothing here may reach the live usage endpoint, whatever the config says.
            setEnvVar("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9/");
            runAppMs(diagDir, cfg, srv.url(), 240);
            setEnvVar("FOXSDR_TELEMETRY_URL", std::string());
            const std::vector<std::string> bodies = srv.bodies();
            std::printf("%s: %zu upload(s), installId \"%s\" (expected \"%s\")\n", c.tag,
                        bodies.size(),
                        bodies.empty() ? "" : parseOrEmpty(at(bodies, 0)).value("installId", std::string("?")).c_str(),
                        c.expected.c_str());
            CHECK(bodies.size() == 1);
            if (bodies.size() == 1) {
                const nlohmann::json j = parseOrEmpty(at(bodies, 0));
                CHECK(j.value("signature", std::string()) == "1D1D1D1D1D1D1D1D");
                CHECK(j.contains("installId"));
                CHECK(j.value("installId", std::string("?")) == c.expected);
            }
            srv.stop();
            std::error_code ec;
            fs::remove_all(root, ec);
        }
    }

    // --- THE OFFER DIALOG SAYS ONLY WHAT ACTUALLY HAPPENS -------------------
    //
    // The dialog shown after an unclean exit is the ONE piece of disclosure a
    // user reads at the moment a report is being handled, and it is the one
    // sentence in the product that can be falsified by the sweep's own
    // decisions. A sweep that answers Duplicate, RateLimited, Backoff, refused
    // or too-large sends NOTHING, and all five are ordinary outcomes on the
    // machine most likely to see this dialog - one that has just crashed
    // twice. A dialog that says a report "is being sent now" is therefore
    // wrong on exactly the machines it appears on most.
    //
    // The copy is checked as SOURCE TEXT because it lives in an ImGui call
    // that cannot be rendered headlessly here, which is the same reason
    // PRIVACY.md is read as text above. The extraction is asserted to have
    // found something first: a "does not contain" check against an empty
    // string passes vacuously, which would make this whole section a test that
    // cannot fail.
    {
        std::ifstream in(fs::path(CASCADE_SOURCE_DIR) / "src" / "gui" / "app_window.cpp",
                         std::ios::binary);
        const std::string src((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
        const std::size_t fn = src.find("void AppWindow::drawDiagnosticsOffer()");
        CHECK(fn != std::string::npos);
        const std::size_t end = src.find("\nvoid AppWindow::", fn + 20);
        const std::string offer =
            (fn == std::string::npos)
                ? std::string()
                : src.substr(fn, (end == std::string::npos) ? std::string::npos : end - fn);
        CHECK(offer.size() > 200);
        CHECK(offer.find("ImGui::TextWrapped") != std::string::npos);

        // THE SENTENCE THE USER READS, not the source that produces it.
        // Matching the raw function text had two faults, both found in review.
        // It matched COMMENTS: `find("ever")` was satisfied by the word
        // "never" in the rationale above, so it still passed with the promise
        // "No memory dump is sent, ever" deleted outright - an assertion that
        // could not fail. And it matched across LITERAL BOUNDARIES: adjacent
        // "..." chunks are joined by the compiler but not by a substring
        // search, so re-wrapping a line broke phrases that were still on
        // screen unchanged. Both disappear once the literals are concatenated
        // the way the compiler concatenates them: what is asserted is then the
        // text, and where the author happened to press return cannot affect it.
        const std::string dialog = [&offer]() {
            const std::size_t call = offer.find("ImGui::TextWrapped(");
            if (call == std::string::npos) { return std::string(); }
            std::string out;
            bool inLiteral = false;
            for (std::size_t i = call; i < offer.size(); ++i) {
                const char c = offer[i];
                if (!inLiteral && c == ')') { break; }   // end of the call
                if (c == '"' && (i == 0 || offer[i - 1] != '\\')) {
                    inLiteral = !inLiteral;
                    continue;
                }
                if (inLiteral) { out += c; }
            }
            return out;
        }();
        // Non-empty, or every assertion below would pass vacuously - the same
        // trap this block already guards against for `offer`.
        CHECK(dialog.size() > 100);
        CHECK(dialog.find("//") == std::string::npos);  // no comment leaked in

        // The claim that fails whenever the sweep declines to send.
        CHECK(dialog.find("is being sent") == std::string::npos);
        CHECK(dialog.find("being sent now") == std::string::npos);
        // ...replaced by a statement of the ATTEMPT rather than the outcome.
        // "is sent unless X or Y" still promises delivery whenever neither
        // exception applies, and the commonest reason of all was missing from
        // that list: the machine cannot reach the site. Reproduced against the
        // real binary with a blackholed endpoint - nothing sent, neither named
        // exception true. So the copy must say it TRIES, and must name
        // unreachability alongside the other two.
        CHECK(dialog.find("TRY to send") != std::string::npos);
        CHECK(dialog.find("It is not sent if") != std::string::npos);
        CHECK(dialog.find("repeats one already sent") != std::string::npos);
        CHECK(dialog.find("over its send limit") != std::string::npos);
        CHECK(dialog.find("cannot be reached") != std::string::npos);
        // NOTHING IS SILENTLY LOST: the dialog must say where the report is
        // when it is not sent. Matched on the sentence rather than on the
        // words "reports folder", which the button label already satisfies -
        // an assertion a button can pass is not an assertion about the copy.
        CHECK(dialog.find("stays in the reports folder") != std::string::npos);
        // The two promises that were already right and must stay: no dump,
        // ever, and the switch that turns the whole thing off.
        // THE WHOLE PHRASE, not the bare word "ever". The extraction covers
        // this function's comment block too, and the comments contain "never",
        // so `find("ever")` matched even with the promise deleted outright -
        // an assertion that could not fail, dressed as one that could.
        CHECK(dialog.find("No memory dump is sent, ever") != std::string::npos);
        CHECK(dialog.find("Settings > Diagnostics") != std::string::npos);
    }

    sentinelSweepBlock();
    issueSweepBlock();
    pluginReportNeedsUsageBlock();
    pendingFreezeSweepBlock();
    pendingFilesDoNotUseTheCapBlock();
    uploaderRestartBlock();

    return testSummary("test_crash_upload");
}
