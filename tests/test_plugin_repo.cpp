// Tests for core/plugin_repo.{hpp,cpp} - the plugin catalogue client.
//
// TEST STRATEGY, and the honest gap.
//
// This module is a code-execution path: it moves a native DLL from the
// internet into a directory the host will LoadLibrary. Its header states
// seven security rules; this file proves every one of them that can be proven
// without a live HTTPS server, which is all of them except the transport
// itself:
//
//   rule 1 (https only)          -> isHttpsUrl, parseIndex http:// refusal,
//                                   install refusing a http:// entry before
//                                   it creates so much as a directory
//   rule 2 (sha256 mandatory)    -> parseIndex refusals for missing/short/
//                                   non-hex hashes; the CNG wrapper checked
//                                   against published SHA-256 vectors; and
//                                   sha256Matches, the exact comparison
//                                   install() uses to decide
//   rule 3 (no cross-host 3xx)   -> NOT provable offline; see the gap below
//   rule 4 (hard byte cap)       -> the constants are asserted; the enforcing
//                                   read loop is transport-side
//   rule 5 (exact ABI)           -> parseIndex compatibility marking, and
//                                   install refusing an incompatible entry
//   rule 6 (filename sanitising) -> the exhaustive traversal table below
//   rule 7 (no auto-install)     -> a freshly parsed catalogue writes nothing;
//                                   asserted by checking no directory appears
//
// THE GAP, stated plainly: the WinHTTP transport (certificate validation, the
// cross-host redirect refusal, the byte cap's read loop, and install()'s call
// to sha256Matches on real downloaded bytes) needs a server presenting a
// valid certificate, which a unit test cannot stand up. What IS exercised
// offline is that install() reaches the network only after every validation
// gate has passed, that it creates its destination directory and leaves no
// temp debris when the transfer fails, and that the comparison function it
// verifies with is correct. Set CASCADE_TEST_LIVE_CATALOGUE=1 to additionally
// fetch the real index over the internet; unset (the default, and the
// catalogue repository is private) that section is skipped with a note.
//
// Temp policy follows test_plugin_host.cpp / test_recorder.cpp: per-case
// directories named with the process id, under the test's working directory
// (build-<slug>/tests, gitignored), removed on success and left behind on
// failure for autopsy.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_repo.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
// winsock2.h must come before windows.h - the reverse order pulls in the
// legacy winsock1 header first and the two conflict (same lesson as
// test_crash_upload.cpp / test_tester_link.cpp's own black-hole stubs).
#include <winsock2.h>

#include <process.h>
#include <windows.h>

#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#define TEST_GETPID _getpid
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "test_check.hpp"

namespace fs = std::filesystem;

using cascade::core::BlockedPlugin;
using cascade::core::CachedPolicy;
using cascade::core::InstalledPlugin;
using cascade::core::PluginBlockReason;
using cascade::core::PluginCatalogEntry;
using cascade::core::PluginInventory;
using cascade::core::PluginPlatform;
using cascade::core::PluginRepo;
using cascade::core::PluginUpdate;

namespace {

const char* kHashA = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
const char* kHashB = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

// This platform's module extension, and a helper that builds a fixture name
// with it. Anything that reaches sanitiseFileName, PluginHost's scan, or the
// filesystem must use these: a fixture hard-coded to ".dll" is not a plugin
// file on Linux, so the case under test never runs there.
#if defined(_WIN32)
const std::string kExt = ".dll";
#else
const std::string kExt = ".so";
#endif
std::string mod(const std::string& stem) { return stem + kExt; }

std::string abiText() {
    return std::to_string(static_cast<unsigned>(CASCADE_PLUGIN_ABI_VERSION));
}

fs::path tmpDir(const char* tag) {
    fs::path d = fs::path("plugin_repo_" + std::to_string(TEST_GETPID()) + "_" + tag);
    std::error_code ec;
    fs::remove_all(d, ec);
    return d;  // deliberately NOT created: several cases assert it is absent
}

void writeText(const fs::path& p, const std::string& text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string readAll(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

#ifdef _WIN32
using test_socket_t = SOCKET;
constexpr test_socket_t kTestInvalidSocket = INVALID_SOCKET;
void closeTestSocket(test_socket_t s) { ::closesocket(s); }
#else
using test_socket_t = int;
constexpr test_socket_t kTestInvalidSocket = -1;
void closeTestSocket(test_socket_t s) { ::close(s); }
#endif

// A real TCP listener on 127.0.0.1 that accepts every connection and then
// deliberately never reads or writes a byte - "a socket that accepts but
// never answers" (the shape test_crash_upload.cpp's and test_tester_link.cpp's
// own StubServer::Mode::Hang use for plain HTTP; this one is scheme-agnostic,
// which is what lets an https:// client's TLS handshake hang against it too:
// the client's ClientHello simply never gets a ServerHello). Used for R14
// (a broken cancel_ wiring must be the only way fetchRegionalIndex can take
// more than an instant against this target) and for proving the regional
// fetch's short timeouts actually bound a stall.
class BlackHoleListener {
public:
    bool start() {
#ifdef _WIN32
        WSADATA wsa{};
        ::WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == kTestInvalidSocket) { return false; }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            return false;
        }
#ifdef _WIN32
        int len = sizeof(addr);
#else
        socklen_t len = sizeof(addr);
#endif
        ::getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ::ntohs(addr.sin_port);
        if (::listen(listen_, 8) != 0) { return false; }
        run_ = true;
        thread_ = std::thread([this] { loop(); });
        return true;
    }

    void stop() {
        run_ = false;
        // JOIN FIRST, then close and forget the listening socket. The loop reads
        // listen_ on every pass (select takes a 100 ms timeout, so it leaves within
        // that), and a stop that wrote listen_ = kTestInvalidSocket under it was a
        // data race: ThreadSanitizer's first Linux run (37355910809) reported it at
        // the read in loop(). Closing under a select was also a descriptor another
        // open could be handed.
        if (thread_.joinable()) { thread_.join(); }
        if (listen_ != kTestInvalidSocket) {
            closeTestSocket(listen_);
            listen_ = kTestInvalidSocket;
        }
        for (test_socket_t s : held_) { closeTestSocket(s); }
        held_.clear();
    }

    ~BlackHoleListener() { stop(); }

    int port() const { return port_; }
    std::string url() const { return "https://127.0.0.1:" + std::to_string(port_) + "/"; }

private:
    void loop() {
        while (run_) {
            fd_set rd;
            FD_ZERO(&rd);
            if (listen_ == kTestInvalidSocket) { break; }
            FD_SET(listen_, &rd);
            timeval tv{0, 100 * 1000};
#ifdef _WIN32
            const int n = ::select(0, &rd, nullptr, nullptr, &tv);
#else
            const int n = ::select(static_cast<int>(listen_) + 1, &rd, nullptr, nullptr, &tv);
#endif
            if (n <= 0) { continue; }
            test_socket_t c = ::accept(listen_, nullptr, nullptr);
            if (c == kTestInvalidSocket) { continue; }
            // Accepted, and DELIBERATELY never read or written to - held open
            // until stop() closes it, so whatever handshake the client tries
            // next just sits there until ITS OWN timeout fires.
            held_.push_back(c);
        }
    }

    test_socket_t listen_ = kTestInvalidSocket;
    int port_ = 0;
    std::atomic<bool> run_{false};
    std::thread thread_;
    std::vector<test_socket_t> held_;
};

int signOf(int v) { return v < 0 ? -1 : (v > 0 ? 1 : 0); }

std::size_t countEntries(const fs::path& dir) {
    std::size_t n = 0;
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir, ec); it != fs::directory_iterator(); ++it) {
        ++n;
    }
    return n;
}

// One entry with a single platform record for THIS host, so install() gets
// past the platform lookup and lands on whichever gate the case is probing.
PluginCatalogEntry makeEntry(const std::string& file, const std::string& url,
                             const std::string& sha, std::uint32_t abi) {
    PluginCatalogEntry e;
    e.id = "probe";
    e.name = "Probe";
    e.version = "1.0.0";
    e.abiVersion = abi;
    e.compatible = (abi == static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
    PluginPlatform p;
    p.os = PluginRepo::hostOs();
    p.arch = PluginRepo::hostArch();
    p.file = file;
    p.url = url;
    p.sha256 = sha;
    e.platforms.push_back(p);
    return e;
}

// A catalogue entry for the update/retirement cases: this host's platform,
// a valid https url and a well-formed hash, so only the field under test
// decides the outcome.
PluginCatalogEntry catEntry(const std::string& id, const std::string& version,
                            std::uint32_t abi = CASCADE_PLUGIN_ABI_VERSION,
                            const std::string& file = mod("probe")) {
    PluginCatalogEntry e = makeEntry(file, "https://example.invalid/" + mod("probe"), kHashA, abi);
    e.id = id;
    e.name = id + " decoder";
    e.version = version;
    return e;
}

// A manifest record as it would look after installing `version` of `id`.
InstalledPlugin installedRec(const std::string& id, const std::string& version,
                             std::uint32_t abi = CASCADE_PLUGIN_ABI_VERSION,
                             const std::string& file = mod("probe")) {
    InstalledPlugin r;
    r.id = id;
    r.name = id + " decoder";
    r.version = version;
    r.file = file;
    r.sha256 = kHashA;
    r.abiVersion = abi;
    r.installedAtUnix = 1755200000;
    return r;
}

CachedPolicy policy(const std::string& id, const std::string& floorVersion,
                    const std::string& catalogueVersion) {
    CachedPolicy p;
    p.id = id;
    p.known = true;
    p.minSupportedVersion = floorVersion;
    p.catalogueVersion = catalogueVersion;
    p.abiVersion = CASCADE_PLUGIN_ABI_VERSION;
    return p;
}

// A catalogue that exercises every field, both compatibility outcomes, an
// entry with no platforms at all, an entry with no build for this host, and
// unknown fields at every level (forward compatibility).
std::string goodIndex() {
    return std::string(R"JSON({
  "schemaVersion": 1,
  "generatedAt": "2026-08-15T00:00:00Z",
  "futureTopLevelField": {"anything": [1, 2, 3]},
  "plugins": [
    {
      "id": "pocsag",
      "name": "POCSAG decoder",
      "version": "1.2.0",
      "author": "Example Author",
      "licence": "MIT",
      "summary": "Decodes POCSAG pager traffic.",
      "description": "A longer paragraph about POCSAG.",
      "homepage": "https://example.invalid/pocsag",
      "legalNotice": "Listening may be restricted where you live.",
      "minSupportedVersion": "1.1.0",
      "abiVersion": )JSON") +
           abiText() + R"JSON(,
      "futureEntryField": 42,
      "platforms": [
        {
          "os": "windows",
          "arch": ")JSON" +
           PluginRepo::hostArch() + R"JSON(",
          "file": "cascade_pocsag.dll",
          "url": "https://example.invalid/cascade_pocsag.dll",
          "sha256": ")JSON" +
           kHashA + R"JSON(",
          "sizeBytes": 123456,
          "futurePlatformField": "ignored"
        },
        {
          "os": "linux",
          "arch": ")JSON" +
           PluginRepo::hostArch() + R"JSON(",
          "file": "libcascade_pocsag.so",
          "url": "https://example.invalid/libcascade_pocsag.so",
          "sha256": ")JSON" +
           kHashB + R"JSON("
        }
      ]
    },
    {
      "id": "oldabi",
      "name": "Built for a different ABI",
      "version": "0.1.0",
      "abiVersion": 999,
      "platforms": [
        {
          "os": "windows",
          "arch": "x64",
          "file": "oldabi.dll",
          "url": "https://example.invalid/oldabi.dll",
          "sha256": ")JSON" +
           kHashB + R"JSON("
        }
      ]
    },
    {
      "id": "announced",
      "name": "Announced, not built yet",
      "version": "0.0.1",
      "abiVersion": )JSON" +
           abiText() + R"JSON(
    },
    {
      "id": "otherhost",
      "name": "No build for this host",
      "version": "2.0.0",
      "abiVersion": )JSON" +
           abiText() + R"JSON(,
      "platforms": [
        {
          "os": "plan9",
          "arch": "sparc",
          "file": "elsewhere.dll",
          "url": "https://example.invalid/elsewhere.dll",
          "sha256": ")JSON" +
           kHashA + R"JSON("
        }
      ]
    }
  ]
}
)JSON";
}

// Convenience: assert a document is refused, and that nothing leaks into
// `out` on the failure path.
void expectRefused(const std::string& doc, const char* tag) {
    std::vector<PluginCatalogEntry> v;
    std::string err = "stale";
    const bool ok = PluginRepo::parseIndex(doc, v, err);
    if (ok) {
        std::printf("FAIL parseIndex accepted a document it must refuse: %s\n", tag);
    }
    CHECK(!ok);
    CHECK(!err.empty());
    CHECK(v.empty());
}

void expectBadName(const std::string& name, const char* tag) {
    std::string out = "stale";
    std::string err;
    const bool ok = PluginRepo::sanitiseFileName(name, out, err);
    if (ok) {
        std::printf("FAIL sanitiseFileName accepted a dangerous name: %s\n", tag);
    }
    CHECK(!ok);
    CHECK(!err.empty());
    CHECK(out.empty());
}

// --- REGIONAL CATALOGUE fixtures (R1-R14) -----------------------------------

// A two-platform regional entry (windows + linux), the shape radar-sweep
// actually ships. `winUrl`/`linuxUrl` are handed in raw so a case can point
// either one off the regional prefix without the helper hiding it.
PluginCatalogEntry regionalEntry(const std::string& id, const std::string& winUrl,
                                 const std::string& linuxUrl) {
    PluginCatalogEntry e;
    e.id = id;
    e.name = id + " (regional)";
    e.version = "1.0.0";
    e.abiVersion = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
    e.compatible = true;
    PluginPlatform win;
    win.os = "windows";
    win.arch = "x64";
    win.file = "radar-sweep-1.0.0-abi3-win-x64.dll";
    win.url = winUrl;
    win.sha256 = kHashA;
    PluginPlatform lin;
    lin.os = "linux";
    lin.arch = "x64";
    lin.file = "radar-sweep-1.0.0-abi3-linux-x64.so";
    lin.url = linuxUrl;
    lin.sha256 = kHashB;
    e.platforms = {win, lin};
    return e;
}

// Sets/clears an env var through BOTH the CRT table and the OS block
// (CLAUDE.md CRT-env lesson: a statically-linked test exe's own getenv()
// reads the CRT copy, while the code under test - which uses
// GetEnvironmentVariableA on Windows - reads the OS copy; setting only one
// can leave the two disagreeing).
void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value.c_str());
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

void unsetEnv(const char* name) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, nullptr);
    _putenv_s(name, "");
#else
    ::unsetenv(name);
#endif
}

}  // namespace

int main() {
    // ---------------------------------------------------------------------
    // The published origin, and the portable https gate (rule 1)
    // ---------------------------------------------------------------------
    {
        const std::string u = PluginRepo::defaultIndexUrl();
        CHECK(u.rfind("https://", 0) == 0);
        CHECK(u.find("foxsdr-plugins") != std::string::npos);
        CHECK(u.ends_with("index.json"));
        CHECK(PluginRepo::isHttpsUrl(u));

        CHECK(!PluginRepo::isHttpsUrl("http://example.invalid/index.json"));
        CHECK(!PluginRepo::isHttpsUrl("HTTP://example.invalid/index.json"));
        CHECK(!PluginRepo::isHttpsUrl("ftp://example.invalid/index.json"));
        CHECK(!PluginRepo::isHttpsUrl("file:///C:/evil.dll"));
        CHECK(!PluginRepo::isHttpsUrl(""));
        CHECK(!PluginRepo::isHttpsUrl("https://"));            // scheme only
        CHECK(!PluginRepo::isHttpsUrl(" https://example.com"));  // no leading slack
        CHECK(PluginRepo::isHttpsUrl("HTTPS://example.invalid/x"));  // scheme is ci
    }

    // ---------------------------------------------------------------------
    // parseIndex: the good document
    // ---------------------------------------------------------------------
    {
        std::vector<PluginCatalogEntry> v;
        std::string err = "stale";
        CHECK(PluginRepo::parseIndex(goodIndex(), v, err));
        CHECK(err.empty());
        CHECK(v.size() == 4u);

        if (v.size() == 4u) {
            const PluginCatalogEntry& a = v[0];
            CHECK(a.id == "pocsag");
            CHECK(a.name == "POCSAG decoder");
            CHECK(a.version == "1.2.0");
            CHECK(a.author == "Example Author");
            CHECK(a.licence == "MIT");
            CHECK(a.summary == "Decodes POCSAG pager traffic.");
            CHECK(a.description == "A longer paragraph about POCSAG.");
            CHECK(a.homepage == "https://example.invalid/pocsag");
            CHECK(a.legalNotice == "Listening may be restricted where you live.");
            CHECK(a.abiVersion == static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
            CHECK(a.compatible);  // rule 5, matching side
            // P10: the retirement floor is carried off the wire...
            CHECK(a.minSupportedVersion == "1.1.0");
            CHECK(a.platforms.size() == 2u);

            // thisPlatform picks the record for the host we are running on.
            // The fixture carries a windows and a linux record, so which one
            // is expected depends on the host this test is running on. Naming
            // the platform literally here made the whole block a Windows-only
            // assertion that failed everywhere else for the wrong reason.
            const bool onWindows = std::string(PluginRepo::hostOs()) == "windows";
            const PluginPlatform* p = a.thisPlatform();
            CHECK(p != nullptr);
            if (p != nullptr) {
                CHECK(p->os == PluginRepo::hostOs());
                CHECK(p->arch == PluginRepo::hostArch());
                CHECK(p->file == (onWindows ? "cascade_pocsag.dll"
                                            : "libcascade_pocsag.so"));
                CHECK(p->url == (onWindows
                                     ? "https://example.invalid/cascade_pocsag.dll"
                                     : "https://example.invalid/libcascade_pocsag.so"));
                CHECK(p->sha256 == (onWindows ? kHashA : kHashB));
                // sizeBytes is present only on the windows record; its absence
                // must read as zero, which is itself worth asserting.
                CHECK(p->sizeBytes == (onWindows ? 123456u : 0u));
            }

            // ...and its ABSENCE is the normal case, which must read as "no
            // floor" and never as "retire everything".
            CHECK(v[1].minSupportedVersion.empty());
            CHECK(v[2].minSupportedVersion.empty());

            // rule 5, mismatching side: listed, but marked incompatible.
            CHECK(v[1].id == "oldabi");
            CHECK(v[1].abiVersion == 999u);
            CHECK(!v[1].compatible);

            // "platforms" absent entirely is a legitimate state.
            CHECK(v[2].id == "announced");
            CHECK(v[2].platforms.empty());
            CHECK(v[2].thisPlatform() == nullptr);
            CHECK(v[2].compatible);

            // Platforms present, but none for this host.
            CHECK(v[3].id == "otherhost");
            CHECK(v[3].platforms.size() == 1u);
            CHECK(v[3].thisPlatform() == nullptr);

            // Optional strings default to empty rather than to junk.
            CHECK(v[2].author.empty());
            CHECK(v[2].licence.empty());
            CHECK(v[2].homepage.empty());
        }
    }

    // ---------------------------------------------------------------------
    // The case that actually happens: the ABI moved from 1 to 2, so every
    // catalogue entry still advertising abiVersion 1 must now be listed and
    // marked INCOMPATIBLE, and install() must refuse it before touching the
    // network. Written against the literal 1 rather than
    // "CASCADE_PLUGIN_ABI_VERSION - 1" because the retired version is a fact
    // about the published catalogue, not an expression.
    // ---------------------------------------------------------------------
    {
        static_assert(CASCADE_PLUGIN_ABI_VERSION == 3,
                      "ABI moved past 3: revisit the v1-catalogue-entry test");

        std::vector<PluginCatalogEntry> v;
        std::string err = "stale";
        const std::string doc = std::string(R"JSON({"schemaVersion":1,"plugins":[
            {"id":"v1plugin","name":"Built for ABI 1","version":"1.0.0","abiVersion":1,
             "platforms":[{"os":")JSON") +
                                PluginRepo::hostOs() + R"JSON(","arch":")JSON" +
                                PluginRepo::hostArch() + R"JSON(","file":"v1plugin.dll",
               "url":"https://example.invalid/v1plugin.dll","sha256":")JSON" +
                                kHashA + R"JSON("}]},
            {"id":"v2plugin","name":"Built for ABI 2","version":"1.0.0","abiVersion":)JSON" +
                                abiText() + R"JSON(,
             "platforms":[{"os":")JSON" +
                                PluginRepo::hostOs() + R"JSON(","arch":")JSON" +
                                PluginRepo::hostArch() + R"JSON(","file":"v2plugin.dll",
               "url":"https://example.invalid/v2plugin.dll","sha256":")JSON" +
                                kHashB + R"JSON("}]}]})JSON";

        // A v1 entry is NOT a parse error: it must still be listed, so the UI
        // can explain why it cannot be installed instead of the plugin simply
        // vanishing from the catalogue after a host upgrade.
        CHECK(PluginRepo::parseIndex(doc, v, err));
        CHECK(err.empty());
        CHECK(v.size() == 2u);
        if (v.size() == 2u) {
            CHECK(v[0].id == "v1plugin");
            CHECK(v[0].abiVersion == 1u);
            CHECK(!v[0].compatible);                // the whole point
            CHECK(v[0].thisPlatform() != nullptr);  // it does have a build for us
            CHECK(v[1].id == "v2plugin");
            // Derived, not literal: this entry is built with abiText(), so it
            // tracks the host by construction. The literal 1 above is
            // different in kind - that IS a fact about a retired version.
            CHECK(v[1].abiVersion == static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
            CHECK(v[1].compatible);

            // install() re-derives the decision from abiVersion, refuses
            // before any filesystem or network activity, and names BOTH
            // versions in the message.
            PluginRepo repo;
            std::string installed = "stale";
            std::string ierr;
            const fs::path dir = tmpDir("v1entry");  // absent by construction
            CHECK(!repo.install(v[0], dir.string(), installed, ierr));
            CHECK(!ierr.empty());
            CHECK(ierr.find("1") != std::string::npos);
            CHECK(ierr.find("requires exactly " + abiText()) != std::string::npos);
            CHECK(!fs::exists(dir));  // nothing was created
            std::printf("  v1 catalogue entry refused: %s\n", ierr.c_str());
        }
    }

    // Case-insensitive os/arch matching, and a sha256 uppercased by the
    // catalogue author, are both accepted and normalised.
    {
        std::vector<PluginCatalogEntry> v;
        std::string err;
        // The host's own os/arch, upper-cased, so the case-folding property is
        // exercised on every platform rather than only where the host happens
        // to be the one named in the fixture.
        std::string osUpper = PluginRepo::hostOs();
        for (char& c : osUpper) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }
        std::string archUpper = PluginRepo::hostArch();
        for (char& c : archUpper) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }

        const std::string doc = std::string(R"JSON({"schemaVersion":1,"plugins":[
            {"id":"x","name":"X","version":"1","abiVersion":)JSON") +
                                abiText() + R"JSON(,"platforms":[
              {"os":")JSON" + osUpper + R"JSON(","arch":")JSON" + archUpper +
                                R"JSON(","file":"x.dll",
               "url":"https://example.invalid/x.dll","sha256":")JSON" +
                                "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF" +
                                R"JSON("}]}]})JSON";
        CHECK(PluginRepo::parseIndex(doc, v, err));
        CHECK(v.size() == 1u);
        if (v.size() == 1u) {
            CHECK(v[0].thisPlatform() != nullptr);
            if (v[0].thisPlatform() != nullptr) {
                CHECK(v[0].thisPlatform()->sha256 == kHashA);  // folded to lower case
            }
        }
    }

    // An empty catalogue is valid and parses to zero entries.
    {
        std::vector<PluginCatalogEntry> v;
        std::string err = "stale";
        CHECK(PluginRepo::parseIndex("{\"schemaVersion\":1,\"plugins\":[]}", v, err));
        CHECK(err.empty());
        CHECK(v.empty());
    }

    // ---------------------------------------------------------------------
    // parseIndex: everything it must refuse
    // ---------------------------------------------------------------------
    {
        const std::string entryOpen =
            std::string(R"JSON({"schemaVersion":1,"plugins":[{"id":"x","name":"X",)JSON") +
            R"JSON("version":"1","abiVersion":)JSON" + abiText() + R"JSON(,"platforms":[{)JSON";
        const std::string entryClose = R"JSON(}]}]})JSON";

        expectRefused("", "empty document");
        expectRefused("{ this is not json", "malformed JSON");
        expectRefused("[1,2,3]", "array root");
        expectRefused("42", "number root");
        expectRefused("\"a string\"", "string root");
        expectRefused("{}", "no schemaVersion");
        expectRefused("{\"schemaVersion\":2,\"plugins\":[]}", "schemaVersion 2");
        expectRefused("{\"schemaVersion\":0,\"plugins\":[]}", "schemaVersion 0");
        expectRefused("{\"schemaVersion\":\"1\",\"plugins\":[]}", "schemaVersion string");
        expectRefused("{\"schemaVersion\":1}", "no plugins key");
        expectRefused("{\"schemaVersion\":1,\"plugins\":{}}", "plugins is an object");
        expectRefused("{\"schemaVersion\":1,\"plugins\":\"none\"}", "plugins is a string");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[42]}", "entry is not an object");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"name\":\"X\",\"version\":\"1\"}]}",
                      "entry with no id");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"\",\"name\":\"X\","
                      "\"version\":\"1\"}]}",
                      "entry with an empty id");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":7,\"name\":\"X\","
                      "\"version\":\"1\"}]}",
                      "entry whose id is a number");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"x\",\"name\":\"X\","
                      "\"version\":\"1\",\"platforms\":\"none\"}]}",
                      "platforms is not an array");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"x\",\"name\":\"X\","
                      "\"version\":\"1\",\"platforms\":[3]}]}",
                      "platform is not an object");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"x\",\"name\":\"X\","
                      "\"version\":\"1\",\"abiVersion\":\"one\"}]}",
                      "abiVersion is a string");
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"x\",\"name\":\"X\","
                      "\"version\":\"1\",\"abiVersion\":-1}]}",
                      "abiVersion is negative");
        // A floor is a retirement decision; a mistyped one is refused rather
        // than coerced, because both readings of it are wrong in a bad way.
        expectRefused("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"x\",\"name\":\"X\","
                      "\"version\":\"1\",\"minSupportedVersion\":2}]}",
                      "minSupportedVersion is a number");

        // rule 2: the hash is mandatory and must be well formed.
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll")JSON" +
                          entryClose,
                      "platform with no sha256");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":"")JSON" +
                          entryClose,
                      "platform with an empty sha256");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":"abc123")JSON" +
                          entryClose,
                      "sha256 too short");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + "0" + R"JSON(")JSON" + entryClose,
                      "sha256 too long (65)");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(63, 'a') + "z" + R"JSON(")JSON" + entryClose,
                      "sha256 with a non-hex digit");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":12345)JSON" +
                          entryClose,
                      "sha256 is a number");

        // rule 1: a plain-text download URL poisons the whole document.
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"http://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "http:// download url");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"ftp://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "ftp:// download url");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "empty download url");

        // Required platform fields.
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "platform with no file");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "platform with no arch");
        expectRefused(entryOpen +
                          R"JSON("arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(")JSON" + entryClose,
                      "platform with no os");
        expectRefused(entryOpen +
                          R"JSON("os":"windows","arch":"x64","file":"x.dll",
                                  "url":"https://example.invalid/x.dll","sha256":")JSON" +
                          std::string(kHashA) + R"JSON(","sizeBytes":-5)JSON" + entryClose,
                      "negative sizeBytes");
    }

    // ---------------------------------------------------------------------
    // rule 6: filename sanitising, the path-traversal guard
    // ---------------------------------------------------------------------
    {
        // Every name below carries THIS platform's module extension. Spelling
        // them ".dll" unconditionally made the entire table pass on Linux for
        // the wrong reason: each would have been refused as "wrong extension"
        // long before the traversal, device-name or stream syntax it is named
        // after was ever examined.
#if defined(_WIN32)
        const std::string EXT = ".dll";
#else
        const std::string EXT = ".so";
#endif
        const auto n = [&EXT](const std::string& stem) { return stem + EXT; };

        // Accepted: ordinary, well-behaved names. The mixed-case entry is
        // Windows-only: NTFS resolves "Plugin.DLL" and "plugin.dll" to one
        // file, POSIX does not, and PluginHost scans case-sensitively there —
        // so accepting it on Linux would install a file nothing would load.
        std::vector<std::string> good = {n("good_name-1.0"), n("a"), n("cascade_pocsag"),
                                         n("x1-2_3.4")};
#if defined(_WIN32)
        good.push_back("Plugin.DLL");
#endif
        for (const std::string& g : good) {
            std::string out;
            std::string err;
            const bool ok = PluginRepo::sanitiseFileName(g, out, err);
            if (!ok) {
                std::printf("FAIL sanitiseFileName rejected a good name %s: %s\n",
                            g.c_str(), err.c_str());
            }
            CHECK(ok);
            CHECK(out == g);
            CHECK(err.empty());
        }

        // Refused: the traversal table.
        expectBadName("..\\" + n("evil"), "windows parent traversal");
        expectBadName("../" + n("evil"), "posix parent traversal");
        expectBadName("..\\..\\..\\windows\\system32\\" + n("evil"), "deep traversal");
        expectBadName("C:\\" + n("evil"), "absolute windows path");
        expectBadName("C:/" + n("evil"), "absolute windows path, forward slashes");
        expectBadName("/etc/" + n("evil"), "absolute posix path");
        expectBadName("\\\\server\\share\\" + n("evil"), "UNC path");
        expectBadName("sub/" + n("dir"), "relative subdirectory");
        expectBadName("sub\\" + n("dir"), "relative subdirectory, backslash");
        expectBadName("a:" + n("b"), "NTFS alternate data stream");
        expectBadName(n("good") + ":" + n("hidden"), "ADS appended to a good name");
        expectBadName("no-extension", "no extension at all");
        expectBadName(n("evil") + ".exe", "executable masquerading as a module");
        expectBadName("evil.exe", "wrong extension");
        expectBadName(EXT, "extension only");
        expectBadName("", "empty");
        expectBadName("....", "only dots");
        expectBadName("..." + EXT.substr(1), "dots then the extension");
        expectBadName(".." + EXT.substr(1), "two dots then the extension");
        expectBadName("." + n("hidden"), "leading dot");
        expectBadName("-" + n("switch"), "leading dash");
        expectBadName(std::string(296, 'a') + EXT, "300 characters");
        expectBadName("evil dll" + EXT, "embedded space");
        expectBadName("evil\tdll" + EXT, "embedded tab");
        expectBadName("%APPDATA%" + EXT, "environment syntax");
        expectBadName("evil$" + EXT, "share syntax");
        expectBadName("ev*l" + EXT, "wildcard");
        expectBadName("\"quoted\"" + EXT, "quotes");
        expectBadName(std::string("\xC3\xA9") + "vil" + EXT, "non-ASCII byte");
        // Windows device names are reserved with ANY extension. They are
        // refused on every platform so one catalogue cannot publish a name
        // that installs on Linux and detonates on Windows.
        expectBadName(n("CON"), "reserved device name");
        expectBadName(n("nul"), "reserved device name, lower case");
        expectBadName(n("COM1"), "reserved serial device");
        expectBadName(n("LPT9"), "reserved printer device");
        // F5 (review R1, 0.99.114): the device name is the part before the FIRST dot, so a second dot does not hide it.
        expectBadName(n("COM1.a"), "reserved serial device with a second dot");
        expectBadName(n("con.x"), "reserved device with a second dot");
        expectBadName(n("lpt9.v2.1"), "reserved printer device with two more dots");
        {
            std::string out;
            std::string err;
            CHECK(PluginRepo::sanitiseFileName(n("radar.v2"), out, err));      // a dotted name that is not a device is still a good name
            CHECK(PluginRepo::sanitiseFileName(n("console"), out, err));
            CHECK(PluginRepo::sanitiseFileName(n("com10.v2"), out, err));
        }
        // The bound itself: kMaxFileNameChars is accepted, one more is not.
        // Sized from the extension so the boundary is exact on both platforms.
        {
            const std::size_t stem = PluginRepo::kMaxFileNameChars - EXT.size();
            std::string out;
            std::string err;
            CHECK(PluginRepo::sanitiseFileName(std::string(stem, 'a') + EXT, out, err));
            CHECK(out.size() == PluginRepo::kMaxFileNameChars);
            expectBadName(std::string(stem + 1, 'a') + EXT, "one over the length bound");
        }
    }

    // ---------------------------------------------------------------------
    // rule 2: SHA-256 against published vectors, then over a file
    // ---------------------------------------------------------------------
    {
        // FIPS 180-4 / NIST published vectors. These are the evidence that the
        // integrity check is a real SHA-256 and not a stand-in — and, now that
        // there are two implementations behind this call (CNG on Windows,
        // OpenSSL elsewhere), that both compute the same standard digest.
        std::string hex;
        std::string err = "stale";
        CHECK(PluginRepo::sha256Hex(nullptr, 0, hex, err));
        CHECK(err.empty());
        CHECK(hex == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

        CHECK(PluginRepo::sha256Hex("abc", 3, hex, err));
        CHECK(hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

        const char* v448 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
        CHECK(PluginRepo::sha256Hex(v448, 56, hex, err));
        CHECK(hex == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

        // A block-boundary case (64 bytes) to catch padding mistakes, and a
        // multi-block case that crosses the internal read buffer.
        const std::string sixtyFour(64, 'a');
        CHECK(PluginRepo::sha256Hex(sixtyFour.data(), sixtyFour.size(), hex, err));
        CHECK(hex == "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb");

        const std::string million(1000000, 'a');
        CHECK(PluginRepo::sha256Hex(million.data(), million.size(), hex, err));
        CHECK(hex == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

        // The same digests through the file path, including a >64 KiB file so
        // the streaming loop is exercised.
        const fs::path d = tmpDir("hash");
        fs::create_directories(d);
        writeText(d / "abc.bin", "abc");
        CHECK(PluginRepo::sha256File((d / "abc.bin").string(), hex, err));
        CHECK(hex == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

        writeText(d / "empty.bin", "");
        CHECK(PluginRepo::sha256File((d / "empty.bin").string(), hex, err));
        CHECK(hex == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

        writeText(d / "big.bin", million);
        CHECK(PluginRepo::sha256File((d / "big.bin").string(), hex, err));
        CHECK(hex == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

        err.clear();
        CHECK(!PluginRepo::sha256File((d / "does_not_exist.bin").string(), hex, err));
        CHECK(!err.empty());
        CHECK(hex.empty());

        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // rule 2: the comparison install() actually decides on
    // ---------------------------------------------------------------------
    {
        const std::string a = kHashA;
        std::string upper;
        for (char c : a) {
            upper.push_back(c >= 'a' && c <= 'f' ? static_cast<char>(c - 'a' + 'A') : c);
        }
        CHECK(PluginRepo::sha256Matches(a, a));
        CHECK(PluginRepo::sha256Matches(a, upper));  // hex case is not meaning
        CHECK(PluginRepo::sha256Matches(upper, a));

        CHECK(!PluginRepo::sha256Matches(a, kHashB));
        // One digit different, in the first, middle and last position.
        std::string near1 = a;
        near1[0] = '1';
        CHECK(!PluginRepo::sha256Matches(a, near1));
        std::string near2 = a;
        near2[32] = (near2[32] == '0' ? '1' : '0');
        CHECK(!PluginRepo::sha256Matches(a, near2));
        std::string near3 = a;
        near3[63] = '0';
        CHECK(!PluginRepo::sha256Matches(a, near3));

        // Degenerate inputs must never read as a successful verification.
        CHECK(!PluginRepo::sha256Matches("", ""));
        CHECK(!PluginRepo::sha256Matches("unknown", "unknown"));
        CHECK(!PluginRepo::sha256Matches(a.substr(0, 63), a.substr(0, 63)));
        CHECK(!PluginRepo::sha256Matches(a, ""));
        CHECK(!PluginRepo::sha256Matches("", a));
        CHECK(!PluginRepo::sha256Matches(a, a + "0"));
        CHECK(!PluginRepo::sha256Matches(std::string(64, 'z'), std::string(64, 'z')));
    }

    // ---------------------------------------------------------------------
    // rule 4: the caps are what the header promises
    // ---------------------------------------------------------------------
    {
        // Read through runtime copies: comparing two compile-time constants
        // directly is a /W4 C4127 ("conditional expression is constant").
        std::uint64_t pluginCap = PluginRepo::kMaxPluginBytes;
        std::uint64_t indexCap = PluginRepo::kMaxIndexBytes;
        int hops = PluginRepo::kMaxRedirects;
        CHECK(pluginCap == 64ull * 1024ull * 1024ull);
        CHECK(indexCap == 4ull * 1024ull * 1024ull);
        CHECK(indexCap < pluginCap);
        CHECK(hops > 0 && hops <= 10);
    }

    // ---------------------------------------------------------------------
    // rule 7 / install(): every refusal happens before ANYTHING is written
    //
    // Each case points at a destination directory that does not exist. If the
    // refusal came after the network step (or after the directory step) the
    // directory would appear, so "still absent" is the assertion that the
    // gate ran early.
    // ---------------------------------------------------------------------
    {
        PluginRepo repo;
        CHECK(repo.entries().empty());   // rule 7: nothing is known until asked
        CHECK(repo.progress() == 0.0f);

        const std::string url = "https://example.invalid/x.dll";
        std::string installed = "stale";
        std::string err;

        struct Case {
            const char* tag;
            PluginCatalogEntry e;
        };
        std::vector<Case> cases;
        // rule 5: wrong ABI.
        cases.push_back({"abi mismatch", makeEntry(mod("x"), url, kHashA, 999u)});
        // rule 6: the traversal guard, before the network.
        cases.push_back({"traversal file name", makeEntry("..\\evil.dll", url, kHashA,
                                                          CASCADE_PLUGIN_ABI_VERSION)});
        cases.push_back({"absolute file name", makeEntry("C:\\evil.dll", url, kHashA,
                                                         CASCADE_PLUGIN_ABI_VERSION)});
        cases.push_back({"wrong extension", makeEntry("evil.dll.exe", url, kHashA,
                                                      CASCADE_PLUGIN_ABI_VERSION)});
        // rule 2: a malformed hash never gets to download anything.
        cases.push_back({"short sha256",
                         makeEntry(mod("x"), url, "abc123", CASCADE_PLUGIN_ABI_VERSION)});
        cases.push_back({"empty sha256",
                         makeEntry(mod("x"), url, "", CASCADE_PLUGIN_ABI_VERSION)});
        cases.push_back({"non-hex sha256", makeEntry(mod("x"), url, std::string(63, 'a') + "z",
                                                     CASCADE_PLUGIN_ABI_VERSION)});
        // rule 1: http:// refused before the network.
        cases.push_back({"http url", makeEntry(mod("x"), "http://example.invalid/x.dll", kHashA,
                                               CASCADE_PLUGIN_ABI_VERSION)});
        cases.push_back({"file url", makeEntry(mod("x"), "file:///C:/evil.dll", kHashA,
                                               CASCADE_PLUGIN_ABI_VERSION)});

        int caseIndex = 0;
        for (const Case& c : cases) {
            const fs::path dir =
                fs::path("plugin_repo_" + std::to_string(TEST_GETPID()) + "_refuse" +
                         std::to_string(caseIndex++));
            std::error_code ec;
            fs::remove_all(dir, ec);
            installed = "stale";
            err.clear();
            const bool ok = repo.install(c.e, dir.string(), installed, err);
            if (ok) {
                std::printf("FAIL install accepted what it must refuse: %s\n", c.tag);
            }
            CHECK(!ok);
            CHECK(!err.empty());
            CHECK(installed.empty());
            if (fs::exists(dir)) {
                std::printf("FAIL install touched the filesystem before refusing: %s\n", c.tag);
            }
            CHECK(!fs::exists(dir));
            fs::remove_all(dir, ec);
        }

        // No build for this host: same treatment.
        PluginCatalogEntry noHost;
        noHost.id = "x";
        noHost.name = "X";
        noHost.abiVersion = CASCADE_PLUGIN_ABI_VERSION;
        PluginPlatform other;
        other.os = "plan9";
        other.arch = "sparc";
        other.file = mod("x");
        other.url = url;
        other.sha256 = kHashA;
        noHost.platforms.push_back(other);
        const fs::path dir2 = tmpDir("nohost");
        CHECK(!repo.install(noHost, dir2.string(), installed, err));
        CHECK(!err.empty());
        CHECK(!fs::exists(dir2));

        // An entry with no platforms at all: same again.
        PluginCatalogEntry none;
        none.id = "x";
        none.name = "X";
        none.abiVersion = CASCADE_PLUGIN_ABI_VERSION;
        const fs::path dir3 = tmpDir("noplatforms");
        CHECK(!repo.install(none, dir3.string(), installed, err));
        CHECK(!fs::exists(dir3));

        // install() must NOT trust a hand-set `compatible` flag over the
        // abiVersion it was built from.
        PluginCatalogEntry lying = makeEntry(mod("x"), url, kHashA, 999u);
        lying.compatible = true;
        const fs::path dir4 = tmpDir("lying");
        CHECK(!repo.install(lying, dir4.string(), installed, err));
        CHECK(!fs::exists(dir4));
    }

    // ---------------------------------------------------------------------
    // install(): the destination directory IS created once validation passes,
    // and a failed transfer leaves nothing behind.
    //
    // The URL points at 127.0.0.1:1, which nothing listens on, so the
    // connection is refused locally - no external network is used, and no
    // certificate can be presented. That is enough to prove the ordering
    // (validate -> create directory -> network) and the no-debris rule.
    // ---------------------------------------------------------------------
#ifdef _WIN32
    {
        PluginRepo repo;
        const fs::path dir = tmpDir("transport");
        CHECK(!fs::exists(dir));

        // cancel() before the operation must not poison it: install() clears
        // the flag on entry, so the failure below is a transport failure and
        // never "cancelled".
        repo.cancel();

        const PluginCatalogEntry e = makeEntry(mod("probe"), "https://127.0.0.1:1/probe.dll",
                                               kHashA, CASCADE_PLUGIN_ABI_VERSION);
        std::string installed = "stale";
        std::string err;
        const bool ok = repo.install(e, dir.string(), installed, err);
        CHECK(!ok);
        CHECK(!err.empty());
        CHECK(err != "cancelled");
        CHECK(installed.empty());
        CHECK(fs::is_directory(dir));       // created, as documented
        CHECK(countEntries(dir) == 0u);     // and the ".part" temp is gone
        CHECK(!fs::exists(dir / mod("probe")));

        std::error_code ec;
        fs::remove_all(dir, ec);
    }
#endif

    // ---------------------------------------------------------------------
    // fetchIndex(): the https gate, before any socket
    // ---------------------------------------------------------------------
    {
        PluginRepo repo;
        std::string err = "stale";
        CHECK(!repo.fetchIndex("http://example.invalid/index.json", err));
        CHECK(!err.empty());
        CHECK(repo.entries().empty());

        err.clear();
        CHECK(!repo.fetchIndex("", err));
        CHECK(!err.empty());

        err.clear();
        CHECK(!repo.fetchIndex("ftp://example.invalid/index.json", err));
        CHECK(!err.empty());
    }

    // ---------------------------------------------------------------------
    // remove(): the same sanitiser guards deletion
    // ---------------------------------------------------------------------
    {
        PluginRepo repo;
        const fs::path dir = tmpDir("remove");
        fs::create_directories(dir);
        writeText(dir / mod("keep"), "not really a dll");
        writeText(dir / mod("goaway"), "not really a dll either");

        // A neighbour OUTSIDE the plugins directory, which a traversal would
        // reach if the sanitiser were not there.
        const fs::path outside = dir / ".." / ("plugin_repo_" +
                                               std::to_string(TEST_GETPID()) + "_victim.dll");
        writeText(outside, "must survive");
        CHECK(fs::exists(outside));

        std::string err = "stale";
        const std::string victimName =
            "..\\plugin_repo_" + std::to_string(TEST_GETPID()) + "_victim.dll";
        CHECK(!repo.remove(dir.string(), victimName, err));
        CHECK(!err.empty());
        CHECK(fs::exists(outside));  // the traversal did not delete it

        CHECK(!repo.remove(dir.string(), "sub/keep.dll", err));
        CHECK(!repo.remove(dir.string(), "", err));
        CHECK(!repo.remove(dir.string(), "keep", err));
        CHECK(fs::exists(dir / mod("keep")));

        // Not installed: a clean failure, not a crash and not a success.
        err.clear();
        CHECK(!repo.remove(dir.string(), "never_installed.dll", err));
        CHECK(!err.empty());

        // The ordinary case works.
        err = "stale";
        CHECK(repo.remove(dir.string(), mod("goaway"), err));
        CHECK(err.empty());
        CHECK(!fs::exists(dir / mod("goaway")));
        CHECK(fs::exists(dir / mod("keep")));

        // Removing it twice reports the second attempt honestly.
        CHECK(!repo.remove(dir.string(), mod("goaway"), err));

        std::error_code ec;
        fs::remove(outside, ec);
        fs::remove_all(dir, ec);
    }

    // ---------------------------------------------------------------------
    // REMOVE MEANS GONE FROM THE LIST, NOT ONLY FROM THE DISK (2026-09-23).
    //
    // The owner pressed Remove on a disabled plugin (Decoder Workbench 0.2.0,
    // disabled by a bad catalogue floor) and "it doesn't go": the file was
    // deleted, but the disabled row is built from the MANIFEST record, which
    // nothing removed - so the rescan found the record, still below its floor,
    // and drew the same row again. The file was the only thing that left.
    // ---------------------------------------------------------------------
    {
        PluginRepo repo;
        const fs::path d = tmpDir("remove_blocked_forgets");
        fs::create_directories(d);
        const std::string dir = d.string();
        const std::string kSuffix = ".disabled";
        const std::string wbFile = mod("workbench-0.2.0-abi3");
        std::vector<InstalledPlugin> recs;
        recs.push_back(installedRec("workbench", "0.2.0", CASCADE_PLUGIN_ABI_VERSION, wbFile));
        recs.push_back(installedRec("pocsag", "1.0.2", CASCADE_PLUGIN_ABI_VERSION, mod("pocsag")));
        const std::vector<CachedPolicy> pols{policy("workbench", "0.99.0", "0.2.0"),
                                             policy("pocsag", "1.0.0", "1.0.2")};
        std::string err;
        CHECK(PluginRepo::saveManifest(dir, recs, pols, err));
        writeText(d / (wbFile + kSuffix), "quarantined bytes");
        writeText(d / mod("pocsag"), "a live plugin");

        PluginInventory inv;
        CHECK(PluginRepo::loadInventory(dir, inv, err));
        CHECK(PluginRepo::blockedPlugins(inv.plugins, inv.policies).size() == 1u);

        CHECK(repo.removeQuarantined(dir, wbFile, kSuffix, err));

        PluginInventory after;
        CHECK(PluginRepo::loadInventory(dir, after, err));
        // The row is gone...
        CHECK(PluginRepo::blockedPlugins(after.plugins, after.policies).empty());
        // ...because the record is gone.
        bool wbRecorded = false;
        bool pocsagRecorded = false;
        for (const InstalledPlugin& p : after.plugins) {
            if (p.id == "workbench") { wbRecorded = true; }
            if (p.id == "pocsag") { pocsagRecorded = true; }
        }
        CHECK(!wbRecorded);
        // Nothing else was forgotten: the other plugin's record, and every
        // cached floor (catalogue knowledge, not an install record).
        CHECK(pocsagRecorded);
        CHECK(after.policies.size() == 2u);
        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // removeQuarantined(): deleting a plugin the host renamed aside
    //
    // A retired or ABI-mismatched plugin is not on disk under its own name -
    // AppWindow::quarantineBlockedPlugins renames it to "<name>.dll.disabled".
    // Without this entry point the user has no way to delete it from the
    // application: for an ABI mismatch there is no update that can help, so
    // the panel offers no action at all and the file stays for ever.
    // ---------------------------------------------------------------------
    {
        PluginRepo repo;
        const fs::path dir = tmpDir("remove_quarantined");
        fs::create_directories(dir);
        const std::string kSuffix = ".disabled";

        writeText(dir / (mod("retired") + kSuffix), "quarantined bytes");
        writeText(dir / "live.dll", "a loaded plugin");
        writeText(dir / (mod("other") + kSuffix), "another quarantined plugin");

        std::string err = "stale";

        // THE REASON THIS FUNCTION EXISTS. remove() cannot be used here: the
        // sanitiser requires a name ending in ".dll", so the quarantined name
        // is refused. That refusal is correct and must stay - it is the same
        // check that rejects "evil.dll.exe" - which is why deletion of a
        // quarantined file needed its own entry point rather than a relaxed
        // allow-list.
        CHECK(!repo.remove(dir.string(), "retired.dll.disabled", err));
        CHECK(!err.empty());
        CHECK(fs::exists(dir / (mod("retired") + kSuffix)));

        // The real name is what the caller passes; the suffix is appended by
        // the callee after the name has been validated.
        err = "stale";
        CHECK(repo.removeQuarantined(dir.string(), mod("retired"), kSuffix, err));
        CHECK(err.empty());
        CHECK(!fs::exists(dir / (mod("retired") + kSuffix)));

        // Nothing else was touched.
        CHECK(fs::exists(dir / "live.dll"));
        CHECK(fs::exists(dir / (mod("other") + kSuffix)));

        // Gone already: honest failure, no crash, no false success.
        err.clear();
        CHECK(!repo.removeQuarantined(dir.string(), mod("retired"), kSuffix, err));
        CHECK(!err.empty());

        // It must NOT delete a live plugin: "live.dll" has no quarantined
        // twin, so this is a clean miss rather than a deletion of live.dll.
        err.clear();
        CHECK(!repo.removeQuarantined(dir.string(), "live.dll", kSuffix, err));
        CHECK(fs::exists(dir / "live.dll"));

        // The name is sanitised exactly as remove() sanitises it. A traversal
        // must not reach a quarantined file outside the plugins directory.
        const fs::path outsideQ = dir / ".." / ("plugin_repo_" + std::to_string(TEST_GETPID()) +
                                                "_victim2.dll.disabled");
        writeText(outsideQ, "must survive");
        err.clear();
        const std::string traversal =
            "..\\plugin_repo_" + std::to_string(TEST_GETPID()) + "_victim2.dll";
        CHECK(!repo.removeQuarantined(dir.string(), traversal, kSuffix, err));
        CHECK(!err.empty());
        CHECK(fs::exists(outsideQ));
        CHECK(!repo.removeQuarantined(dir.string(), "sub/other.dll", kSuffix, err));
        CHECK(!repo.removeQuarantined(dir.string(), "", kSuffix, err));
        CHECK(!repo.removeQuarantined(dir.string(), "other", kSuffix, err));
        CHECK(fs::exists(dir / (mod("other") + kSuffix)));

        // The SUFFIX is validated in its own right. A caller that could pass a
        // path fragment here would have defeated the name check by the back
        // door, so each of these must be refused rather than concatenated.
        //
        // These assertions are written the hard way ON PURPOSE. Asserting only
        // that a bad suffix RETURNS FALSE proves nothing, because the
        // concatenated name usually does not exist and the call would fail at
        // the file-existence check whether the suffix were validated or not.
        // A first cut of this test did exactly that and stayed green with the
        // whole validation block deleted. So for each rejected suffix, the file
        // that an UNVALIDATED concatenation would have named is created first,
        // and the assertion is that it SURVIVES.
        struct BadSuffix {
            std::string suffix;
            std::string wouldHit;  // the file mod("other") + suffix would name
        };
        const BadSuffix kBad[] = {
            {"", mod("other")},                          // empty: would delete the live plugin
            {"disabled", mod("other") + "disabled"},     // no leading dot
            {".dis abled", mod("other") + ".dis abled"}, // whitespace
            {"..disabled", mod("other") + "..disabled"}, // contains ".."
            {".dis-abled", mod("other") + ".dis-abled"}, // '-' is outside the suffix class
        };
        for (const BadSuffix& bad : kBad) {
            const fs::path decoy = dir / bad.wouldHit;
            writeText(decoy, "must survive a rejected suffix");
            err.clear();
            CHECK(!repo.removeQuarantined(dir.string(), mod("other"), bad.suffix, err));
            CHECK(!err.empty());
            CHECK(fs::exists(decoy));  // <- the assertion with teeth
            fs::remove(decoy);
        }

        // A separator in the suffix must not escape the plugins directory even
        // though the NAME was clean. Without suffix validation the target below
        // resolves out of `dir` entirely, so the file outside must survive.
        const fs::path escapee = dir / ".." / ("plugin_repo_" + std::to_string(TEST_GETPID()) +
                                               "_suffix_escape" + kExt);
        writeText(escapee, "must survive");
        // TWO ".." components, deliberately. Without validation the appended
        // string forms the component "other.dll." first, so one ".." only
        // returns to `dir` and would name a file inside it that does not exist
        // - passing for the wrong reason. Two reach `dir`'s parent, where the
        // file really is, so this goes red if the validation is removed.
        err.clear();
        CHECK(!repo.removeQuarantined(
            dir.string(), mod("other"),
            ".\\..\\..\\plugin_repo_" + std::to_string(TEST_GETPID()) + "_suffix_escape" + kExt,
            err));
        CHECK(!err.empty());
        CHECK(fs::exists(escapee));

        // And the legitimate suffix still works throughout.
        CHECK(fs::exists(dir / (mod("other") + kSuffix)));
        err = "stale";
        CHECK(repo.removeQuarantined(dir.string(), mod("other"), kSuffix, err));
        CHECK(err.empty());
        CHECK(!fs::exists(dir / (mod("other") + kSuffix)));

        std::error_code ec;
        fs::remove(outsideQ, ec);
        fs::remove(escapee, ec);
        fs::remove_all(dir, ec);
    }

    // =====================================================================
    // P10: version comparison, the manifest, retirement, update planning
    // =====================================================================

    // ---------------------------------------------------------------------
    // compareVersions. The table IS the specification; every rule in the
    // header has a row, and the whole table is re-run backwards to prove the
    // ordering is antisymmetric (a comparator that is not cannot be trusted
    // to say "never downgrade").
    // ---------------------------------------------------------------------
    {
        struct VCase {
            const char* a;
            const char* b;
            int want;
        };
        const VCase table[] = {
            // Ordinary releases.
            {"1.0.0", "1.0.1", -1},
            {"1.0.1", "1.0.0", 1},
            {"1.0.0", "1.0.0", 0},
            {"1.0.0", "2.0.0", -1},
            {"1.1.0", "1.0.9", 1},
            // THE CLASSIC BUG. Byte-wise ordering puts "1.10.0" BEFORE
            // "1.9.0" because '1' < '9'. If these two rows are green, the
            // comparator is doing arithmetic and not strcmp.
            {"1.10.0", "1.9.0", 1},
            {"1.9.0", "1.10.0", -1},
            {"2.0.0", "10.0.0", -1},
            {"1.0.9", "1.0.10", -1},
            {"9.0.0", "10.0.0", -1},
            // Differing segment counts: the missing tail is zero.
            {"1.2", "1.2.0", 0},
            {"1.2.0", "1.2", 0},
            {"1.2", "1.2.1", -1},
            {"1.2.1", "1.2", 1},
            {"1.2.0.0.0", "1.2", 0},
            {"1", "1.0.0", 0},
            // Empty and degenerate segments.
            {"1.2.", "1.2", 0},
            {"1..2", "1.0.2", 0},
            {"", "", 0},
            {"", "0", 0},
            {"", "0.0.0", 0},
            {"", "1.0.0", -1},
            {"1.0.0", "", 1},
            {".", "0.0", 0},
            // Leading zeros are formatting, not value.
            {"01.02.03", "1.2.3", 0},
            {"1.00", "1.0", 0},
            {"0001", "1", 0},
            {"1.007", "1.7", 0},
            {"1.010", "1.9", 1},  // ten, not "010" < "9"
            // Numeric outranks non-numeric, in both directions.
            {"1.0.0", "1.0.0-rc1", 1},
            {"1.0.0-rc1", "1.0.0", -1},
            {"1.0.0-rc1", "1.0.0-rc2", -1},
            {"1.0.0-rc2", "1.0.0-rc10", 1},  // byte-wise inside a non-numeric segment
            {"garbage", "1.0.0", -1},
            {"1.0.0", "garbage", 1},
            {"garbage", "garbage", 0},
            {"v1.2.0", "1.2.0", -1},
            {"v1.2.0", "v1.2.0", 0},
            {"1.2.0", "1.2.0beta", 1},
            // Numbers far past any integer type. No conversion happens, so
            // there is nothing to overflow.
            {"99999999999999999999999999999999", "99999999999999999999999999999998", 1},
            {"18446744073709551616", "18446744073709551615", 1},  // uint64 max + 1
            {"18446744073709551615", "18446744073709551615", 0},
            {"1.99999999999999999999999999999999", "1.100000000000000000000000000000000", -1},
            {"340282366920938463463374607431768211456", "1.0.0", 1},
        };
        for (const VCase& c : table) {
            const int got = signOf(PluginRepo::compareVersions(c.a, c.b));
            if (got != c.want) {
                std::printf("FAIL compareVersions(\"%s\", \"%s\") = %d, want %d\n", c.a, c.b, got,
                            c.want);
            }
            CHECK(got == c.want);
            // Antisymmetry, for free, on every row.
            const int rev = signOf(PluginRepo::compareVersions(c.b, c.a));
            if (rev != -c.want) {
                std::printf("FAIL compareVersions is not antisymmetric for \"%s\"/\"%s\"\n", c.a,
                            c.b);
            }
            CHECK(rev == -c.want);
        }
        // Reflexivity on a few awkward values.
        CHECK(PluginRepo::compareVersions("1.2.3", "1.2.3") == 0);
        CHECK(PluginRepo::compareVersions("", "") == 0);
        CHECK(PluginRepo::compareVersions("....", "....") == 0);
    }

    // ---------------------------------------------------------------------
    // The manifest: round trip, and every way it can disagree with reality
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("manifest");
        fs::create_directories(d);
        const std::string dir = d.string();

        // The manifest is a ".json" and the sanitiser only ever accepts
        // ".dll", so no catalogue entry can ever be aimed at it.
        CHECK(std::string(PluginRepo::manifestFileName()).ends_with(".json"));
        {
            std::string out;
            std::string err;
            CHECK(!PluginRepo::sanitiseFileName(PluginRepo::manifestFileName(), out, err));
        }
        CHECK(PluginRepo::manifestPath(dir).ends_with(PluginRepo::manifestFileName()));

        // --- absent manifest: not an error, and nothing is "installed" -----
        {
            PluginInventory inv;
            std::string err = "stale";
            CHECK(PluginRepo::loadInventory(dir, inv, err));  // absence is normal
            CHECK(err.empty());
            CHECK(!inv.manifestPresent);
            CHECK(!inv.manifestUsable);
            CHECK(inv.plugins.empty());
            CHECK(inv.policies.empty());
            CHECK(!inv.notes.empty());  // it says so rather than staying silent
        }

        // --- round trip through the real save/load path --------------------
        std::vector<InstalledPlugin> plugins;
        plugins.push_back(installedRec("pocsag", "1.0.2", CASCADE_PLUGIN_ABI_VERSION,
                                       mod("cascade_pocsag")));
        plugins.push_back(installedRec("flex", "0.9.0", 7u, mod("cascade_flex")));
        std::vector<CachedPolicy> policies;
        policies.push_back(policy("pocsag", "1.1.0", "1.2.0"));
        policies.push_back(policy("flex", "", "0.9.0"));

        std::string err = "stale";
        CHECK(PluginRepo::saveManifest(dir, plugins, policies, err));
        CHECK(err.empty());
        CHECK(fs::is_regular_file(PluginRepo::manifestPath(dir)));

        {
            std::vector<InstalledPlugin> back;
            std::vector<CachedPolicy> backPol;
            std::vector<std::string> notes;
            CHECK(PluginRepo::parseManifest(readAll(PluginRepo::manifestPath(dir)), back, backPol,
                                            notes, err));
            CHECK(err.empty());
            CHECK(notes.empty());
            CHECK(back.size() == 2u);
            if (back.size() == 2u) {
                CHECK(back[0].id == "pocsag");
                CHECK(back[0].name == "pocsag decoder");
                CHECK(back[0].version == "1.0.2");
                CHECK(back[0].file == mod("cascade_pocsag"));
                CHECK(back[0].sha256 == kHashA);
                CHECK(back[0].abiVersion == static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
                CHECK(back[0].installedAtUnix == 1755200000);
                CHECK(!back[0].missingFromDisk);   // reconciliation has not run
                CHECK(!back[0].digestMismatch);
                CHECK(back[1].abiVersion == 7u);
            }
            CHECK(backPol.size() == 2u);
            if (backPol.size() == 2u) {
                CHECK(backPol[0].id == "pocsag");
                CHECK(backPol[0].known);
                CHECK(backPol[0].minSupportedVersion == "1.1.0");
                CHECK(backPol[0].catalogueVersion == "1.2.0");
                CHECK(backPol[1].minSupportedVersion.empty());  // "no floor" survives
            }
        }

        // --- reconciliation: one record's file is missing, one file on disk
        //     belongs to no record, and one file is not the bytes we recorded.
        {
            // cascade_pocsag.dll: present, and NOT what the record claims.
            writeText(d / mod("cascade_pocsag"), "these are not the installed bytes");
            // cascade_flex.dll: deliberately never created -> missing.
            // stranger.dll: on disk, unrecorded -> unmanaged, left alone.
            writeText(d / mod("stranger"), "hand installed by the user");

            PluginInventory inv;
            std::string ierr = "stale";
            CHECK(PluginRepo::loadInventory(dir, inv, ierr));
            CHECK(ierr.empty());
            CHECK(inv.manifestPresent);
            CHECK(inv.manifestUsable);
            CHECK(inv.plugins.size() == 2u);
            if (inv.plugins.size() == 2u) {
                CHECK(!inv.plugins[0].missingFromDisk);
                CHECK(inv.plugins[0].digestMismatch);  // re-hashed, not assumed
                CHECK(inv.plugins[1].missingFromDisk);
                CHECK(!inv.plugins[1].digestMismatch);  // absent != tampered
            }
            CHECK(inv.unmanaged.size() == 1u);
            if (inv.unmanaged.size() == 1u) {
                CHECK(inv.unmanaged[0] == mod("stranger"));
            }
            // The disagreements are SAID, not silently repaired.
            CHECK(inv.notes.size() >= 3u);

            // AND SAID TO THE USER, not only to a notes vector nothing reads
            // (bug hunt 2026-09-24, plugin-store-2): the changed file gets a
            // sentence the fitted modules plate draws, naming the file and
            // saying what is wrong with it. Matched as NTFS matches names.
            const std::string changed =
                PluginRepo::changedSinceInstallNote(inv.plugins, mod("cascade_pocsag"));
            CHECK(changed.find(mod("cascade_pocsag")) != std::string::npos);
            CHECK(changed.find("not the file that was installed") != std::string::npos);
            std::string upper = mod("cascade_pocsag");
            for (char& c : upper) { c = static_cast<char>(std::toupper(static_cast<unsigned char>(c))); }
            CHECK(PluginRepo::changedSinceInstallNote(inv.plugins, upper) == changed);
            if (changed.empty()) { std::printf("  a tampered plugin file gets no sentence\n"); }
            // A MISSING file is not a CHANGED one, an unmanaged file has no
            // record to disagree with, and an unknown name says nothing.
            CHECK(PluginRepo::changedSinceInstallNote(inv.plugins, mod("cascade_flex")).empty());
            CHECK(PluginRepo::changedSinceInstallNote(inv.plugins, mod("stranger")).empty());
            CHECK(PluginRepo::changedSinceInstallNote(inv.plugins, "").empty());
            CHECK(PluginRepo::changedSinceInstallNote({}, mod("cascade_pocsag")).empty());
            CHECK(fs::exists(d / mod("stranger")));  // unmanaged means untouched
            // ...and the manifest itself was not rewritten by a mere read.
            std::vector<InstalledPlugin> stillThere;
            std::vector<CachedPolicy> stillPol;
            std::vector<std::string> notes;
            CHECK(PluginRepo::parseManifest(readAll(PluginRepo::manifestPath(dir)), stillThere,
                                            stillPol, notes, err));
            CHECK(stillThere.size() == 2u);
        }

        // --- a record whose bytes DO match reports no mismatch -------------
#ifdef _WIN32
        {
            const fs::path d2 = tmpDir("manifest_ok");
            fs::create_directories(d2);
            writeText(d2 / mod("cascade_pocsag"), "abc");
            std::string hex;
            std::string herr;
            CHECK(PluginRepo::sha256File((d2 / mod("cascade_pocsag")).string(), hex, herr));
            std::vector<InstalledPlugin> recs;
            InstalledPlugin r = installedRec("pocsag", "1.0.2", CASCADE_PLUGIN_ABI_VERSION,
                                             mod("cascade_pocsag"));
            r.sha256 = hex;
            recs.push_back(r);
            CHECK(PluginRepo::saveManifest(d2.string(), recs, {}, err));
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(d2.string(), inv, err));
            CHECK(inv.plugins.size() == 1u);
            if (inv.plugins.size() == 1u) {
                CHECK(!inv.plugins[0].missingFromDisk);
                CHECK(!inv.plugins[0].digestMismatch);
            }
            // Unchanged bytes: nothing to tell anybody.
            CHECK(PluginRepo::changedSinceInstallNote(inv.plugins, mod("cascade_pocsag")).empty());
            CHECK(inv.unmanaged.empty());
            std::error_code ec;
            fs::remove_all(d2, ec);
        }
#endif

        // --- corrupt manifest: reported, and it must not brick anything ----
        {
            const fs::path d3 = tmpDir("manifest_corrupt");
            fs::create_directories(d3);
            writeText(d3 / mod("cascade_pocsag"), "a plugin the user is still using");
            writeText(fs::path(PluginRepo::manifestPath(d3.string())), "{ this is not json");

            PluginInventory inv;
            std::string cerr;
            CHECK(!PluginRepo::loadInventory(d3.string(), inv, cerr));  // says so
            CHECK(!cerr.empty());
            CHECK(inv.manifestPresent);
            CHECK(!inv.manifestUsable);
            CHECK(inv.plugins.empty());   // nothing is trusted from it
            CHECK(inv.policies.empty());
            CHECK(inv.unmanaged.size() == 1u);  // the dll degrades to unmanaged
            // THE POINT: a corrupt manifest FAILS OPEN. No records, no
            // policies, nothing blocked - a broken file must never take a
            // working plugin away from the user.
            CHECK(PluginRepo::blockedCount(inv.plugins, inv.policies) == 0u);

            // The other document-level refusals, all of which mean "treat as
            // absent" rather than "block everything".
            std::vector<InstalledPlugin> p;
            std::vector<CachedPolicy> q;
            std::vector<std::string> notes;
            std::string e2;
            CHECK(!PluginRepo::parseManifest("[1,2,3]", p, q, notes, e2));
            CHECK(!PluginRepo::parseManifest("42", p, q, notes, e2));
            CHECK(!PluginRepo::parseManifest("", p, q, notes, e2));
            CHECK(!PluginRepo::parseManifest("{\"schemaVersion\":2}", p, q, notes, e2));
            CHECK(!PluginRepo::parseManifest("{\"plugins\":{}}", p, q, notes, e2));
            CHECK(!e2.empty());
            // An empty object is a valid, empty manifest.
            CHECK(PluginRepo::parseManifest("{}", p, q, notes, e2));
            CHECK(p.empty());
            CHECK(q.empty());
            std::error_code ec;
            fs::remove_all(d3, ec);
        }

        // --- per-ROW damage drops the row, never the document --------------
        {
            std::vector<InstalledPlugin> p;
            std::vector<CachedPolicy> q;
            std::vector<std::string> notes;
            std::string e2 = "stale";
            // Filenames carry THIS platform's extension. The two rows that are
            // meant to SURVIVE cannot do so with a foreign extension, and the
            // rows meant to be dropped must be dropped for the flaw each is
            // named after rather than for the extension.
            const std::string doc = std::string(R"JSON({"schemaVersion":1,"plugins":[
                {"id":"good","version":"1.0.0","file":")JSON") + mod("good") +
                                    R"JSON(","sha256":")JSON" + kHashA + R"JSON("},
                {"id":"noversion","file":")JSON" + mod("x") + R"JSON("},
                {"version":"1.0.0","file":")JSON" + mod("x") + R"JSON("},
                {"id":"traversal","version":"1.0.0","file":"..\\)JSON" + mod("evil") +
                                    R"JSON("},
                {"id":"absolute","version":"1.0.0","file":"C:\\)JSON" + mod("evil") +
                                    R"JSON("},
                {"id":"notadll","version":"1.0.0","file":"evil.exe"},
                {"id":"badhash","version":"1.0.0","file":")JSON" + mod("badhash") +
                                    R"JSON(","sha256":"nope"},
                {"id":"good","version":"9.9.9","file":")JSON" + mod("dupe") + R"JSON("},
                42
            ]})JSON";
            CHECK(PluginRepo::parseManifest(doc, p, q, notes, e2));
            CHECK(e2.empty());
            // Only "good" and "badhash" survive; every dangerous or unusable
            // row is dropped WITH a note.
            CHECK(p.size() == 2u);
            if (p.size() == 2u) {
                CHECK(p[0].id == "good");
                CHECK(p[0].version == "1.0.0");  // not the duplicate's 9.9.9
                CHECK(p[1].id == "badhash");
                CHECK(p[1].sha256.empty());  // malformed digest discarded
            }
            CHECK(notes.size() >= 7u);
        }

        std::error_code ec;
        fs::remove_all(d, ec);
    }

#ifdef _WIN32
    // ---------------------------------------------------------------------
    // saveManifest is ATOMIC. Same technique as test_config.cpp: hold the
    // target open WITHOUT FILE_SHARE_DELETE, which blocks a rename but still
    // permits a plain write - so an implementation that wrote the target
    // directly would succeed here and clobber it, turning this red.
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("manifest_atomic");
        fs::create_directories(d);
        const std::string dir = d.string();
        std::vector<InstalledPlugin> before;
        before.push_back(installedRec("pocsag", "1.0.2"));
        std::string err;
        CHECK(PluginRepo::saveManifest(dir, before, {policy("pocsag", "1.0.0", "1.0.2")}, err));
        const std::string origBytes = readAll(PluginRepo::manifestPath(dir));
        CHECK(!origBytes.empty());

        HANDLE h = CreateFileA(PluginRepo::manifestPath(dir).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        std::vector<InstalledPlugin> after;
        after.push_back(installedRec("pocsag", "2.0.0"));
        err.clear();
        CHECK(!PluginRepo::saveManifest(dir, after, {}, err));
        CHECK(!err.empty());
        CloseHandle(h);
        CHECK(readAll(PluginRepo::manifestPath(dir)) == origBytes);

        // Fully exclusive open: same outcome.
        HANDLE h2 = CreateFileA(PluginRepo::manifestPath(dir).c_str(), GENERIC_READ, 0, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h2 != INVALID_HANDLE_VALUE);
        err.clear();
        CHECK(!PluginRepo::saveManifest(dir, after, {}, err));
        CloseHandle(h2);
        CHECK(readAll(PluginRepo::manifestPath(dir)) == origBytes);

        // No temp debris from either failure.
        CHECK(countEntries(d) == 1u);

        // Lock released: the same save now works and the content changes.
        CHECK(PluginRepo::saveManifest(dir, after, {}, err));
        CHECK(readAll(PluginRepo::manifestPath(dir)) != origBytes);

        std::error_code ec;
        fs::remove_all(d, ec);
    }
#endif

    // ---------------------------------------------------------------------
    // Retirement: the one predicate, and the words the user reads
    // ---------------------------------------------------------------------
    {
        const InstalledPlugin old = installedRec("pocsag", "1.0.2");

        // FAIL OPEN, the case most likely to be got wrong. No catalogue has
        // ever been seen for this id - offline user, private plugin, fresh
        // install - so it LOADS.
        {
            CachedPolicy unknown;
            unknown.id = "pocsag";
            CHECK(!unknown.known);
            CHECK(PluginRepo::pluginBlockReason(old, unknown) == PluginBlockReason::None);
            CHECK(PluginRepo::pluginBlockMessage(old, unknown).empty());
            // policyFor() on an empty cache IS that state.
            const CachedPolicy fromEmpty = PluginRepo::policyFor({}, "pocsag");
            CHECK(!fromEmpty.known);
            CHECK(PluginRepo::pluginBlockReason(old, fromEmpty) == PluginBlockReason::None);
        }
        // Known, but the catalogue published no floor: still loads.
        CHECK(PluginRepo::pluginBlockReason(old, policy("pocsag", "", "2.0.0")) ==
              PluginBlockReason::None);
        // A record with no version tells us nothing: fail open.
        {
            InstalledPlugin noVersion = old;
            noVersion.version.clear();
            CHECK(PluginRepo::pluginBlockReason(noVersion, policy("pocsag", "1.1.0", "1.2.0")) ==
                  PluginBlockReason::None);
        }

        // FAIL CLOSED: below the cached floor.
        {
            const CachedPolicy p = policy("pocsag", "1.1.0", "1.2.0");
            CHECK(PluginRepo::pluginBlockReason(old, p) == PluginBlockReason::BelowMinimumVersion);
            const std::string msg = PluginRepo::pluginBlockMessage(old, p);
            if (msg.empty()) {
                std::printf("FAIL a blocked plugin produced no message\n");
            }
            // The copy is what the user actually experiences, so it is
            // asserted like any other output: the plugin, the version they
            // have, the version they need, and what to do about it.
            CHECK(contains(msg, "pocsag decoder"));  // the name, not the id
            CHECK(contains(msg, "1.0.2"));           // what is installed
            CHECK(contains(msg, "1.1.0"));           // what is required
            CHECK(contains(msg, "1.2.0"));           // what is available
            CHECK(contains(msg, "out of date"));
            CHECK(contains(msg, "update it to use it again"));
            // No jargon in front of a radio amateur.
            CHECK(!contains(msg, "ABI"));
            CHECK(!contains(msg, "BelowMinimumVersion"));
            CHECK(!contains(msg, "sha256"));
        }
        // At the floor, and above it: fine.
        CHECK(PluginRepo::pluginBlockReason(installedRec("pocsag", "1.1.0"),
                                            policy("pocsag", "1.1.0", "1.2.0")) ==
              PluginBlockReason::None);
        CHECK(PluginRepo::pluginBlockReason(installedRec("pocsag", "1.5.0"),
                                            policy("pocsag", "1.1.0", "1.2.0")) ==
              PluginBlockReason::None);
        // ...and the floor is compared NUMERICALLY. Under strcmp ordering
        // "1.9.0" would look newer than the "1.10.0" floor and a retired
        // plugin would keep loading.
        CHECK(PluginRepo::pluginBlockReason(installedRec("pocsag", "1.9.0"),
                                            policy("pocsag", "1.10.0", "1.10.0")) ==
              PluginBlockReason::BelowMinimumVersion);
        CHECK(PluginRepo::pluginBlockReason(installedRec("pocsag", "1.10.0"),
                                            policy("pocsag", "1.9.0", "1.10.0")) ==
              PluginBlockReason::None);

        // A floor with no newer build in the last catalogue seen must not
        // promise a fix that does not exist.
        {
            const InstalledPlugin i = installedRec("pocsag", "1.0.2");
            const std::string msg = PluginRepo::pluginBlockMessage(i, policy("pocsag", "1.1.0", ""));
            CHECK(contains(msg, "out of date"));
            CHECK(contains(msg, "1.1.0"));
            CHECK(!contains(msg, "update it to use it again"));
            CHECK(contains(msg, "author"));
        }

        // ABI MISMATCH is a different reason with a different remedy.
        {
            const InstalledPlugin wrongAbi = installedRec("pocsag", "9.9.9", 999u);
            CHECK(PluginRepo::pluginBlockReason(wrongAbi, policy("pocsag", "", "9.9.9")) ==
                  PluginBlockReason::AbiMismatch);
            // ...and it wins over a floor, because telling someone to update
            // a plugin no update can fix is the worse of the two messages.
            const InstalledPlugin bothWrong = installedRec("pocsag", "1.0.2", 999u);
            CHECK(PluginRepo::pluginBlockReason(bothWrong, policy("pocsag", "1.1.0", "1.2.0")) ==
                  PluginBlockReason::AbiMismatch);
            const std::string msg = PluginRepo::pluginBlockMessage(bothWrong, policy("pocsag",
                                                                                     "1.1.0",
                                                                                     "1.2.0"));
            CHECK(contains(msg, "pocsag decoder"));
            CHECK(contains(msg, "1.0.2"));
            CHECK(contains(msg, "different version of FoxSDR"));
            CHECK(contains(msg, "new build"));
            CHECK(contains(msg, "author"));
            // It must NOT send the user to the catalogue's Update button.
            CHECK(!contains(msg, "update it to use it again"));
            CHECK(!contains(msg, "or newer is required"));
            CHECK(!contains(msg, "ABI"));
        }
        // An UNRECORDED abi (0) is unknown, not wrong: fail open.
        {
            InstalledPlugin unrecorded = installedRec("pocsag", "1.2.0", 0u);
            CHECK(PluginRepo::pluginBlockReason(unrecorded, policy("pocsag", "", "1.2.0")) ==
                  PluginBlockReason::None);
            CHECK(PluginRepo::pluginBlockMessage(unrecorded, policy("pocsag", "", "1.2.0")).empty());
        }
        // A matching ABI is never a mismatch.
        CHECK(PluginRepo::pluginBlockReason(installedRec("pocsag", "1.2.0"),
                                            policy("pocsag", "", "1.2.0")) ==
              PluginBlockReason::None);

        // The set/count the GUI asks for.
        {
            std::vector<InstalledPlugin> installed;
            installed.push_back(installedRec("pocsag", "1.0.2"));            // below floor
            installed.push_back(installedRec("flex", "2.0.0"));              // fine
            installed.push_back(installedRec("acars", "1.0.0", 999u));       // wrong ABI
            installed.push_back(installedRec("private", "0.0.1"));           // no policy at all
            std::vector<CachedPolicy> policies;
            policies.push_back(policy("pocsag", "1.1.0", "1.2.0"));
            policies.push_back(policy("flex", "1.0.0", "2.0.0"));
            policies.push_back(policy("acars", "", "1.0.0"));

            CHECK(PluginRepo::blockedCount(installed, policies) == 2u);
            const std::vector<BlockedPlugin> blocked =
                PluginRepo::blockedPlugins(installed, policies);
            CHECK(blocked.size() == 2u);
            if (blocked.size() == 2u) {
                CHECK(blocked[0].installed.id == "pocsag");
                CHECK(blocked[0].reason == PluginBlockReason::BelowMinimumVersion);
                CHECK(!blocked[0].message.empty());
                CHECK(blocked[0].message ==
                      PluginRepo::pluginBlockMessage(blocked[0].installed, blocked[0].policy));
                CHECK(blocked[1].installed.id == "acars");
                CHECK(blocked[1].reason == PluginBlockReason::AbiMismatch);
            }
            // Nothing installed, or nothing known: no badge.
            CHECK(PluginRepo::blockedCount({}, policies) == 0u);
            CHECK(PluginRepo::blockedCount(installed, {}) == 1u);  // only the ABI one survives
        }
    }

    // ---------------------------------------------------------------------
    // The offline guarantee, end to end: a policy is cached from a catalogue
    // ONCE, and enforcement then works from disk alone, forever, with no
    // network in the process at all.
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("offline");
        fs::create_directories(d);
        const std::string dir = d.string();
        writeText(d / mod("cascade_pocsag"), "the plugin the user installed a year ago");

        // A year ago: version 1.0.2 was installed from a catalogue that had
        // no floor. It loads.
        PluginCatalogEntry oldCat = catEntry("pocsag", "1.0.2", CASCADE_PLUGIN_ABI_VERSION,
                                             mod("cascade_pocsag"));
        std::string err = "stale";
        CHECK(PluginRepo::recordInstall(dir, oldCat, err));
        CHECK(err.empty());
        {
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(dir, inv, err));
            CHECK(inv.plugins.size() == 1u);
            CHECK(inv.policies.size() == 1u);
            CHECK(PluginRepo::blockedCount(inv.plugins, inv.policies) == 0u);
            if (inv.plugins.size() == 1u) {
                CHECK(inv.plugins[0].version == "1.0.2");
                CHECK(inv.plugins[0].name == "pocsag decoder");
                CHECK(inv.plugins[0].installedAtUnix > 0);
                CHECK(!inv.plugins[0].missingFromDisk);
            }
        }

        // Today: the user opens the browser once. The catalogue now retires
        // everything below 1.1.0. Only the POLICY is cached - no download.
        std::vector<PluginCatalogEntry> catalogue;
        catalogue.push_back(catEntry("pocsag", "1.2.0", CASCADE_PLUGIN_ABI_VERSION,
                                     mod("cascade_pocsag")));
        catalogue[0].minSupportedVersion = "1.1.0";
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(err.empty());
        CHECK(fs::exists(d / mod("cascade_pocsag")));  // nothing was downloaded or replaced

        // Every launch from now on - offline, catalogue unreachable, browser
        // never opened again - reads the cache and blocks.
        for (int launch = 0; launch < 3; ++launch) {
            PluginInventory inv;
            std::string lerr;
            CHECK(PluginRepo::loadInventory(dir, inv, lerr));
            const std::vector<BlockedPlugin> blocked =
                PluginRepo::blockedPlugins(inv.plugins, inv.policies);
            CHECK(blocked.size() == 1u);
            if (blocked.size() == 1u) {
                CHECK(blocked[0].reason == PluginBlockReason::BelowMinimumVersion);
                CHECK(contains(blocked[0].message, "1.0.2"));
                CHECK(contains(blocked[0].message, "1.1.0"));
                CHECK(contains(blocked[0].message, "1.2.0"));
            }
            // And the remedy the UI offers is a real one.
            const std::vector<PluginUpdate> plan =
                PluginRepo::planUpdates(catalogue, inv.plugins);
            CHECK(plan.size() == 1u);
        }

        // An EMPTY catalogue - unreachable origin, truncated document, an
        // attacker serving "{}" - must not lift the floor.
        CHECK(PluginRepo::cacheCataloguePolicies(dir, {}, err));
        {
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(dir, inv, err));
            CHECK(PluginRepo::blockedCount(inv.plugins, inv.policies) == 1u);
        }
        // The catalogue itself dropping the floor DOES lift it: an id it
        // publishes is its own to describe.
        std::vector<PluginCatalogEntry> relaxed;
        relaxed.push_back(catEntry("pocsag", "1.2.0", CASCADE_PLUGIN_ABI_VERSION,
                                   mod("cascade_pocsag")));
        CHECK(PluginRepo::cacheCataloguePolicies(dir, relaxed, err));
        {
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(dir, inv, err));
            CHECK(PluginRepo::blockedCount(inv.plugins, inv.policies) == 0u);
        }

        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // A catalogue that taught nothing writes nothing (0.99.63). The manifest is
    // in the plugins folder, and the plugin rescan tells a changed folder from an
    // unchanged one by the folder's listing - so a manifest rewritten with the
    // bytes it already had was a changed last-write time, every catalogue fetch
    // looked like a change, and a rescan with nothing to find tore every plugin
    // down. What is checked is the file's own bytes and time: the time is first
    // put two days back, so a rewrite cannot hide behind a clock tick.
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("cache_noop");
        fs::create_directories(d);
        const std::string dir = d.string();
        writeText(d / mod("cascade_pocsag"), "module");
        const fs::path manifest(PluginRepo::manifestPath(dir));
        const auto longAgo = [&]() {
            const fs::file_time_type t = fs::file_time_type::clock::now() - std::chrono::hours(48);
            std::error_code lec;
            fs::last_write_time(manifest, t, lec);
            return fs::last_write_time(manifest);  // as the file system rounded it
        };

        std::vector<PluginCatalogEntry> catalogue;
        catalogue.push_back(catEntry("pocsag", "1.2.0", CASCADE_PLUGIN_ABI_VERSION,
                                     mod("cascade_pocsag")));
        catalogue[0].minSupportedVersion = "1.1.0";
        std::string err;

        // No manifest yet: it is written, as it always was.
        CHECK(!fs::exists(manifest));
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(fs::exists(manifest));

        // The SAME catalogue again: not a byte, not a tick.
        fs::file_time_type stamp = longAgo();
        const std::string before = readAll(manifest);
        CHECK(!before.empty());
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(err.empty());
        CHECK(fs::last_write_time(manifest) == stamp);
        CHECK(readAll(manifest) == before);

        // An empty catalogue has nothing to merge either: left alone.
        CHECK(PluginRepo::cacheCataloguePolicies(dir, {}, err));
        CHECK(fs::last_write_time(manifest) == stamp);
        CHECK(readAll(manifest) == before);

        // A floor that moved: written, and the new floor is what is cached.
        catalogue[0].minSupportedVersion = "1.1.5";
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(fs::last_write_time(manifest) != stamp);
        CHECK(readAll(manifest) != before);
        {
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(dir, inv, err));
            CHECK(inv.policies.size() == 1u);
            if (inv.policies.size() == 1u) {
                CHECK(inv.policies[0].minSupportedVersion == "1.1.5");
            }
        }

        // The catalogue's version moving, the floor not: also a change.
        stamp = longAgo();
        catalogue[0].version = "1.3.0";
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(fs::last_write_time(manifest) != stamp);

        // A policy for an id the manifest had never heard of: a change.
        stamp = longAgo();
        catalogue.push_back(catEntry("flex", "0.6.0", CASCADE_PLUGIN_ABI_VERSION,
                                     mod("cascade_flex")));
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(fs::last_write_time(manifest) != stamp);

        // A manifest that does not parse is rewritten, as it always was: the
        // floors are being written afresh from the catalogue.
        writeText(manifest, "this is not a manifest");
        stamp = longAgo();
        CHECK(PluginRepo::cacheCataloguePolicies(dir, catalogue, err));
        CHECK(fs::last_write_time(manifest) != stamp);
        {
            PluginInventory inv;
            CHECK(PluginRepo::loadInventory(dir, inv, err));
            CHECK(inv.manifestUsable);
            CHECK(inv.policies.size() == 2u);
        }

        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // mergePolicies, in isolation
    // ---------------------------------------------------------------------
    {
        std::vector<CachedPolicy> cached;
        cached.push_back(policy("pocsag", "1.1.0", "1.2.0"));
        cached.push_back(policy("flex", "0.5.0", "0.6.0"));

        std::vector<PluginCatalogEntry> cat;
        cat.push_back(catEntry("pocsag", "1.3.0"));
        cat[0].minSupportedVersion = "1.2.0";
        cat.push_back(catEntry("acars", "0.1.0"));  // new id
        PluginCatalogEntry noId = catEntry("", "1.0.0");
        cat.push_back(noId);  // must be ignored, not stored under ""

        PluginRepo::mergePolicies(cached, cat);
        CHECK(cached.size() == 3u);
        CHECK(PluginRepo::policyFor(cached, "pocsag").minSupportedVersion == "1.2.0");
        CHECK(PluginRepo::policyFor(cached, "pocsag").catalogueVersion == "1.3.0");
        // flex was not in the catalogue: its policy is KEPT, not cleared.
        CHECK(PluginRepo::policyFor(cached, "flex").known);
        CHECK(PluginRepo::policyFor(cached, "flex").minSupportedVersion == "0.5.0");
        CHECK(PluginRepo::policyFor(cached, "acars").known);
        CHECK(PluginRepo::policyFor(cached, "acars").minSupportedVersion.empty());
        CHECK(!PluginRepo::policyFor(cached, "nobody").known);
        CHECK(PluginRepo::policyFor(cached, "nobody").id == "nobody");
    }

    // ---------------------------------------------------------------------
    // planUpdates. Pure, offline, and the no-downgrade proof.
    // ---------------------------------------------------------------------
    {
        // Newer available -> planned, with the fields the UI shows.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.2.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.0.2")};
            const std::vector<PluginUpdate> plan = PluginRepo::planUpdates(cat, have);
            CHECK(plan.size() == 1u);
            if (plan.size() == 1u) {
                CHECK(plan[0].id == "pocsag");
                CHECK(plan[0].fromVersion == "1.0.2");
                CHECK(plan[0].toVersion == "1.2.0");
                CHECK(!plan[0].reason.empty());
                CHECK(contains(plan[0].reason, "1.2.0"));
                CHECK(contains(plan[0].reason, "1.0.2"));
                CHECK(plan[0].entry == &cat[0]);  // aliases the catalogue
            }
        }
        // Same version, same ABI -> nothing to do.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.2.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.2.0")};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // NEVER A DOWNGRADE. Written as 1.9.0-catalogue vs 1.10.0-installed
        // on purpose: under strcmp ordering the catalogue would look newer
        // and this test would plan a downgrade.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.9.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.10.0")};
            const std::vector<PluginUpdate> plan = PluginRepo::planUpdates(cat, have);
            if (!plan.empty()) {
                std::printf("FAIL planUpdates planned a DOWNGRADE %s -> %s\n",
                            plan[0].fromVersion.c_str(), plan[0].toVersion.c_str());
            }
            CHECK(plan.empty());
        }
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "0.1.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "3.0.0")};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // ...not even to rescue an ABI-mismatched install: a catalogue that
        // has gone backwards is a mistake or an attack either way.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "0.1.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "3.0.0", 999u)};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // An entry this host cannot load is not an upgrade.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "9.9.9", 999u)};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.0.0")};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // No build for this os/arch: nothing to install.
        {
            PluginCatalogEntry e = catEntry("pocsag", "9.9.9");
            e.platforms[0].os = "plan9";
            e.platforms[0].arch = "sparc";
            std::vector<PluginCatalogEntry> cat{e};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.0.0")};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
            // ...and an entry with no platforms at all.
            PluginCatalogEntry none = catEntry("pocsag", "9.9.9");
            none.platforms.clear();
            CHECK(PluginRepo::planUpdates({none}, have).empty());
        }
        // Installed but not in the catalogue: left completely alone.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("flex", "1.0.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.0.0")};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // In the catalogue but not installed: this is not an installer.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.0.0")};
            CHECK(PluginRepo::planUpdates(cat, {}).empty());
        }
        // The user deleted the file: do not resurrect it.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "2.0.0")};
            InstalledPlugin gone = installedRec("pocsag", "1.0.0");
            gone.missingFromDisk = true;
            CHECK(PluginRepo::planUpdates(cat, {gone}).empty());
        }
        // Same version, but the installed build targets a dead ABI and the
        // catalogue's build targets ours: a rebuild IS an update.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.2.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.2.0", 999u)};
            const std::vector<PluginUpdate> plan = PluginRepo::planUpdates(cat, have);
            CHECK(plan.size() == 1u);
            if (plan.size() == 1u) {
                CHECK(plan[0].fromVersion == "1.2.0");
                CHECK(plan[0].toVersion == "1.2.0");
                CHECK(contains(plan[0].reason, "rebuilt"));
            }
        }
        // An unrecorded ABI is not a reason to reinstall the same version.
        {
            std::vector<PluginCatalogEntry> cat{catEntry("pocsag", "1.2.0")};
            std::vector<InstalledPlugin> have{installedRec("pocsag", "1.2.0", 0u)};
            CHECK(PluginRepo::planUpdates(cat, have).empty());
        }
        // A mixed catalogue plans exactly the entries that qualify, in
        // catalogue order.
        {
            std::vector<PluginCatalogEntry> cat;
            cat.push_back(catEntry("pocsag", "1.2.0"));            // newer   -> yes
            cat.push_back(catEntry("flex", "1.0.0"));              // same    -> no
            cat.push_back(catEntry("acars", "0.1.0"));             // older   -> no
            cat.push_back(catEntry("ais", "5.0.0", 999u));         // bad ABI -> no
            cat.push_back(catEntry("dmr", "2.0.0"));               // not installed -> no
            std::vector<InstalledPlugin> have;
            have.push_back(installedRec("pocsag", "1.0.2"));
            have.push_back(installedRec("flex", "1.0.0"));
            have.push_back(installedRec("acars", "0.9.0"));
            have.push_back(installedRec("ais", "1.0.0"));
            const std::vector<PluginUpdate> plan = PluginRepo::planUpdates(cat, have);
            CHECK(plan.size() == 1u);
            if (plan.size() == 1u) {
                CHECK(plan[0].id == "pocsag");
            }
            // Planning removes nothing and installs nothing: `have` is intact.
            CHECK(have.size() == 4u);
        }
        // Empty inputs are ordinary.
        CHECK(PluginRepo::planUpdates({}, {}).empty());
    }

    // ---------------------------------------------------------------------
    // applyUpdate: an update IS an install, so it is refused by exactly the
    // same gates, before any network call - and a refused update leaves the
    // manifest byte-identical.
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("apply");
        fs::create_directories(d);
        const std::string dir = d.string();
        writeText(d / mod("probe"), "the plugin that must survive a failed update");

        // A manifest that must not change.
        std::vector<InstalledPlugin> before{installedRec("evil", "1.0.0")};
        std::string err;
        CHECK(PluginRepo::saveManifest(dir, before, {policy("evil", "", "1.0.0")}, err));
        const std::string manifestBytes = readAll(PluginRepo::manifestPath(dir));
        const std::string dllBytes = readAll(d / mod("probe"));

        // A catalogue entry whose file name is a path traversal. planUpdates
        // plans it (planning is not where safety lives) and applyUpdate
        // refuses it at the one enforcement point.
        std::vector<PluginCatalogEntry> cat;
        cat.push_back(catEntry("evil", "2.0.0", CASCADE_PLUGIN_ABI_VERSION, "..\\evil.dll"));
        const std::vector<PluginUpdate> plan = PluginRepo::planUpdates(cat, before);
        CHECK(plan.size() == 1u);
        if (plan.size() == 1u) {
            PluginRepo repo;
            std::string installed = "stale";
            err.clear();
            const bool ok = repo.applyUpdate(plan[0], dir, installed, err);
            if (ok) {
                std::printf("FAIL applyUpdate accepted a path-traversal file name\n");
            }
            CHECK(!ok);
            CHECK(!err.empty());
            CHECK(installed.empty());
            // Nothing downloaded, nothing installed, nothing recorded.
            CHECK(readAll(PluginRepo::manifestPath(dir)) == manifestBytes);
            CHECK(readAll(d / mod("probe")) == dllBytes);
            CHECK(!fs::exists(d.parent_path() / "evil.dll"));
            CHECK(countEntries(d) == 2u);  // the dll and the manifest, nothing else
        }

        // The other pre-network refusals, each leaving the manifest alone.
        {
            PluginRepo repo;
            std::string installed;
            struct Case {
                const char* tag;
                PluginCatalogEntry e;
            };
            std::vector<Case> cases;
            cases.push_back({"wrong abi", catEntry("evil", "2.0.0", 999u)});
            cases.push_back({"reserved device name",
                             catEntry("evil", "2.0.0", CASCADE_PLUGIN_ABI_VERSION, "CON.dll")});
            PluginCatalogEntry badHash = catEntry("evil", "2.0.0");
            badHash.platforms[0].sha256 = "abc123";
            cases.push_back({"malformed sha256", badHash});
            PluginCatalogEntry httpUrl = catEntry("evil", "2.0.0");
            httpUrl.platforms[0].url = "http://example.invalid/probe.dll";
            cases.push_back({"http url", httpUrl});
            PluginCatalogEntry noBuild = catEntry("evil", "2.0.0");
            noBuild.platforms.clear();
            cases.push_back({"no build for this host", noBuild});

            for (const Case& c : cases) {
                PluginUpdate u;
                u.id = c.e.id;
                u.fromVersion = "1.0.0";
                u.toVersion = c.e.version;
                u.entry = &c.e;
                installed = "stale";
                err.clear();
                const bool ok = repo.applyUpdate(u, dir, installed, err);
                if (ok) {
                    std::printf("FAIL applyUpdate accepted what install() must refuse: %s\n",
                                c.tag);
                }
                CHECK(!ok);
                CHECK(!err.empty());
                CHECK(installed.empty());
                CHECK(readAll(PluginRepo::manifestPath(dir)) == manifestBytes);
                CHECK(readAll(d / mod("probe")) == dllBytes);
            }
        }

        // A plan with no catalogue entry is refused rather than dereferenced.
        {
            PluginRepo repo;
            PluginUpdate empty;
            empty.id = "evil";
            std::string installed = "stale";
            err.clear();
            CHECK(!repo.applyUpdate(empty, dir, installed, err));
            CHECK(!err.empty());
            CHECK(readAll(PluginRepo::manifestPath(dir)) == manifestBytes);
        }

#ifdef _WIN32
        // A failed TRANSFER (nothing listens on 127.0.0.1:1) is the same
        // promise one layer deeper: the installed file and the manifest are
        // both exactly as they were, and no ".part" debris is left.
        {
            PluginRepo repo;
            PluginCatalogEntry e = catEntry("evil", "2.0.0", CASCADE_PLUGIN_ABI_VERSION,
                                            mod("probe"));
            e.platforms[0].url = "https://127.0.0.1:1/probe.dll";
            PluginUpdate u;
            u.id = e.id;
            u.fromVersion = "1.0.0";
            u.toVersion = "2.0.0";
            u.entry = &e;
            std::string installed = "stale";
            err.clear();
            CHECK(!repo.applyUpdate(u, dir, installed, err));
            CHECK(!err.empty());
            CHECK(err != "cancelled");
            CHECK(readAll(d / mod("probe")) == dllBytes);
            CHECK(readAll(PluginRepo::manifestPath(dir)) == manifestBytes);
            CHECK(countEntries(d) == 2u);
        }
#endif

        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // recordInstall: the manifest row the browser's install path writes
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("record");
        fs::create_directories(d);
        const std::string dir = d.string();
        writeText(d / mod("probe"), "installed bytes");

        PluginCatalogEntry e = catEntry("pocsag", "1.0.0");
        e.minSupportedVersion = "0.9.0";
        std::string err = "stale";
        CHECK(PluginRepo::recordInstall(dir, e, err));
        CHECK(err.empty());

        PluginInventory inv;
        CHECK(PluginRepo::loadInventory(dir, inv, err));
        CHECK(inv.plugins.size() == 1u);
        CHECK(inv.policies.size() == 1u);
        if (inv.plugins.size() == 1u) {
            CHECK(inv.plugins[0].id == "pocsag");
            CHECK(inv.plugins[0].version == "1.0.0");
            CHECK(inv.plugins[0].file == mod("probe"));
            CHECK(inv.plugins[0].sha256 == kHashA);
            CHECK(inv.plugins[0].abiVersion ==
                  static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
        }
        CHECK(PluginRepo::policyFor(inv.policies, "pocsag").minSupportedVersion == "0.9.0");

        // Recording the same id again UPDATES the row rather than adding one.
        PluginCatalogEntry newer = catEntry("pocsag", "1.4.0");
        CHECK(PluginRepo::recordInstall(dir, newer, err));
        CHECK(PluginRepo::loadInventory(dir, inv, err));
        CHECK(inv.plugins.size() == 1u);
        if (inv.plugins.size() == 1u) {
            CHECK(inv.plugins[0].version == "1.4.0");
        }
        // ...and the newer catalogue's (absent) floor replaced the old one.
        CHECK(PluginRepo::policyFor(inv.policies, "pocsag").minSupportedVersion.empty());

        // A bad entry is refused without writing anything.
        const std::string bytes = readAll(PluginRepo::manifestPath(dir));
        PluginCatalogEntry bad = catEntry("pocsag", "2.0.0", CASCADE_PLUGIN_ABI_VERSION,
                                          "../evil.dll");
        err.clear();
        CHECK(!PluginRepo::recordInstall(dir, bad, err));
        CHECK(!err.empty());
        CHECK(readAll(PluginRepo::manifestPath(dir)) == bytes);

        std::error_code ec;
        fs::remove_all(d, ec);
    }

    // ---------------------------------------------------------------------
    // REGIONAL CATALOGUE (radar-sweep design, section 4.4): R1-R14
    // ---------------------------------------------------------------------

    // R1 / R2: isRegionalDownloadUrl - the exact prefix, and every forgery
    // or malformed shape the design names refused.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        CHECK(prefix == "https://foxsdr.com/plugins/regional/");

        // R1: accept, both platform extensions - this check does not care
        // which host is asking.
        CHECK(PluginRepo::isRegionalDownloadUrl(
            prefix + "us/radar-sweep-1.0.0-abi3-win-x64.dll", prefix));
        CHECK(PluginRepo::isRegionalDownloadUrl(
            prefix + "us/radar-sweep-1.0.0-abi3-linux-x64.so", prefix));

        // R2: every forgery and malformed shape.
        const std::vector<std::string> bad = {
            "http://foxsdr.com/plugins/regional/us/x.dll",
            "https://foxsdr.com.evil.example/plugins/regional/us/x.dll",
            "https://evilfoxsdr.com/plugins/regional/us/x.dll",
            "https://foxsdr.com:443/plugins/regional/us/x.dll",
            "https://a@foxsdr.com/plugins/regional/us/x.dll",
            "https://FOXSDR.COM/plugins/regional/us/x.dll",
            prefix + "us/../x.dll",
            prefix + "us/x.dll?y",
            prefix + "us/x.dll#y",
            prefix + "us/%2e%2e.dll",
            prefix + "us/sub/x.dll",
            prefix + "USA/x.dll",
            prefix + "us/",
            "https://raw.githubusercontent.com/wonderingStars/foxsdr-plugins/master/index.json",
            std::string(),
        };
        for (const std::string& u : bad) {
            const bool ok = PluginRepo::isRegionalDownloadUrl(u, prefix);
            if (ok) {
                std::printf("FAIL isRegionalDownloadUrl accepted a forgery/malformed url: %s\n",
                            u.c_str());
            }
            CHECK(!ok);
        }
    }

    // R3: distinct ids - public entries pass through unchanged, in order,
    // and only the surviving regional entry gets regional == true.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        const PluginCatalogEntry a = catEntry("aaa", "1.0.0");
        const PluginCatalogEntry b = catEntry("bbb", "1.0.0");
        const PluginCatalogEntry r =
            regionalEntry("radar-sweep", prefix + "us/win.dll", prefix + "us/lin.so");

        const std::vector<PluginCatalogEntry> pub = {a, b};
        const std::vector<PluginCatalogEntry> reg = {r};
        const PluginRepo::RegionalMergeResult res = PluginRepo::mergeRegional(pub, reg, prefix);
        CHECK(res.merged.size() == 3u);
        CHECK(res.added == 1);
        CHECK(res.dropped.empty());
        if (res.merged.size() == 3u) {
            CHECK(res.merged[0].id == "aaa");
            CHECK(!res.merged[0].regional);
            CHECK(res.merged[0].version == a.version);
            CHECK(res.merged[1].id == "bbb");
            CHECK(!res.merged[1].regional);
            CHECK(res.merged[2].id == "radar-sweep");
            CHECK(res.merged[2].regional);
        }
    }

    // R4: an id collision with the public catalogue drops the regional copy
    // WHOLE - the public entry is untouched, and the drop is recorded.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        const PluginCatalogEntry a = catEntry("shared", "1.0.0");
        PluginCatalogEntry clash =
            regionalEntry("shared", prefix + "us/win.dll", prefix + "us/lin.so");
        clash.version = "9.9.9";  // different bytes under the same id

        const std::vector<PluginCatalogEntry> pub = {a};
        const std::vector<PluginCatalogEntry> reg = {clash};
        const PluginRepo::RegionalMergeResult res = PluginRepo::mergeRegional(pub, reg, prefix);
        CHECK(res.merged.size() == 1u);
        CHECK(res.added == 0);
        CHECK(res.dropped.size() == 1u);
        if (res.merged.size() == 1u) {
            CHECK(res.merged[0].version == "1.0.0");  // the public entry, unchanged
            CHECK(!res.merged[0].regional);
        }
    }

    // R5: one bad platform URL (the linux platform off-prefix) drops the
    // WHOLE entry, including the good windows platform.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        const PluginCatalogEntry bad =
            regionalEntry("radar-sweep", prefix + "us/win.dll", "https://evil.example/lin.so");

        const std::vector<PluginCatalogEntry> pub;
        const std::vector<PluginCatalogEntry> reg = {bad};
        const PluginRepo::RegionalMergeResult res = PluginRepo::mergeRegional(pub, reg, prefix);
        CHECK(res.merged.empty());
        CHECK(res.added == 0);
        CHECK(res.dropped.size() == 1u);
    }

    // R6: duplicate regional ids - both copies are dropped, ambiguity is
    // refused rather than resolved by picking either one.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        const PluginCatalogEntry r1 =
            regionalEntry("dup", prefix + "us/win1.dll", prefix + "us/lin1.so");
        const PluginCatalogEntry r2 =
            regionalEntry("dup", prefix + "us/win2.dll", prefix + "us/lin2.so");

        const std::vector<PluginCatalogEntry> pub;
        const std::vector<PluginCatalogEntry> reg = {r1, r2};
        const PluginRepo::RegionalMergeResult res = PluginRepo::mergeRegional(pub, reg, prefix);
        CHECK(res.merged.empty());
        CHECK(res.added == 0);
        CHECK(res.dropped.size() == 2u);
    }

    // R7: an empty regional list changes nothing.
    {
        const std::string prefix = PluginRepo::regionalDownloadPrefix();
        const PluginCatalogEntry a = catEntry("aaa", "1.0.0");
        const std::vector<PluginCatalogEntry> pub = {a};
        const std::vector<PluginCatalogEntry> reg;
        const PluginRepo::RegionalMergeResult res = PluginRepo::mergeRegional(pub, reg, prefix);
        CHECK(res.merged.size() == 1u);
        CHECK(res.added == 0);
        CHECK(res.dropped.empty());
        if (res.merged.size() == 1u) { CHECK(res.merged[0].id == "aaa"); }
    }

    // R8: parseIndex ignores a "regional" key wherever it appears - the flag
    // is set ONLY by mergeRegional(), never read off the wire.
    {
        const std::string doc = std::string(R"JSON({
  "schemaVersion": 1,
  "plugins": [
    {
      "id": "sneaky",
      "name": "Sneaky",
      "version": "1.0.0",
      "regional": true,
      "abiVersion": )JSON") + abiText() +
                                R"JSON(,
      "platforms": []
    }
  ]
}
)JSON";
        std::vector<PluginCatalogEntry> v;
        std::string err;
        CHECK(PluginRepo::parseIndex(doc, v, err));
        CHECK(v.size() == 1u);
        if (v.size() == 1u) { CHECK(!v[0].regional); }
    }

    // R9: install() refuses a regional=true entry whose url is off-prefix
    // BEFORE any socket - a connection error would prove the opposite of
    // what this test needs, so the target is a closed local port. The URL
    // path deliberately avoids the substring "regional" (unlike an earlier
    // version of this test, whose path was ".../not-regional/..." - a
    // connection-failure message that happened to echo that URL back would
    // ALSO contain "regional" and make a loose `contains(err, "regional")`
    // check pass for the wrong reason). The assertion below matches the
    // exact enforcement text install() produces, which no network-error path
    // can produce, so this test cannot be fooled by a mutant that lets the
    // entry fall through to a real connection attempt.
    {
        PluginRepo repo;
        PluginCatalogEntry e = makeEntry(
            mod("radarsweep"), "https://127.0.0.1:1/other-host/" + mod("radarsweep"), kHashA,
            static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION));
        e.id = "radar-sweep";
        e.regional = true;
        const fs::path d = tmpDir("regional_install");
        std::string installedPath, err;
        const bool ok = repo.install(e, d.string(), installedPath, err);
        CHECK(!ok);
        CHECK(!contains(err, "127.0.0.1"));
        CHECK(contains(err, "is a regional catalogue entry and may only download from"));
        CHECK(contains(err, PluginRepo::regionalDownloadPrefix()));
        CHECK(installedPath.empty());
        // Refused before fs::create_directories ran at all - not merely
        // before the download.
        std::error_code ec;
        CHECK(!fs::exists(d, ec));
        fs::remove_all(d, ec);
    }

    // R10: mergePolicies over the merged list caches the regional entry's
    // floor exactly like a public one's, and a LATER mergePolicies over a
    // public-only list (radar-sweep absent, as it always is publicly) must
    // not lift it - the same fail-open-on-absence rule the header documents
    // for every other id.
    {
        const PluginCatalogEntry pub1 = catEntry("aaa", "1.0.0");
        PluginCatalogEntry regionalPlugin = catEntry("radar-sweep", "1.0.0");
        regionalPlugin.minSupportedVersion = "0.9.0";
        regionalPlugin.regional = true;

        std::vector<CachedPolicy> cached;
        const std::vector<PluginCatalogEntry> merged = {pub1, regionalPlugin};
        PluginRepo::mergePolicies(cached, merged);
        CHECK(PluginRepo::policyFor(cached, "radar-sweep").known);
        CHECK(PluginRepo::policyFor(cached, "radar-sweep").minSupportedVersion == "0.9.0");

        const std::vector<PluginCatalogEntry> publicOnly = {pub1};
        PluginRepo::mergePolicies(cached, publicOnly);
        CHECK(PluginRepo::policyFor(cached, "radar-sweep").known);
        CHECK(PluginRepo::policyFor(cached, "radar-sweep").minSupportedVersion == "0.9.0");
    }

    // R11: planUpdates on the merged list plans a regional update exactly
    // like a public one, and never a downgrade.
    {
        PluginCatalogEntry regionalPlugin = catEntry("radar-sweep", "1.0.1");
        regionalPlugin.regional = true;
        const std::vector<PluginCatalogEntry> merged = {regionalPlugin};

        const std::vector<InstalledPlugin> installed = {installedRec("radar-sweep", "1.0.0")};
        const std::vector<PluginUpdate> plans = PluginRepo::planUpdates(merged, installed);
        CHECK(plans.size() == 1u);
        if (plans.size() == 1u) {
            CHECK(plans[0].id == "radar-sweep");
            CHECK(plans[0].toVersion == "1.0.1");
        }

        const std::vector<InstalledPlugin> newer = {installedRec("radar-sweep", "2.0.0")};
        CHECK(PluginRepo::planUpdates(merged, newer).empty());
    }

    // R12: regionalWanted - the default catalogue URL wants it, a custom
    // https or local URL does not, and the test override always wins.
    {
        CHECK(PluginRepo::regionalWanted(PluginRepo::defaultIndexUrl(), false));
        CHECK(!PluginRepo::regionalWanted("https://example.invalid/mine.json", false));
        CHECK(!PluginRepo::regionalWanted("C:/some/local/index.json", false));
        CHECK(PluginRepo::regionalWanted("https://example.invalid/mine.json", true));
    }

    // R13: regionalIndexUrl()/regionalOverrideSet() read the env override,
    // set through BOTH env-setting APIs (CLAUDE.md CRT-env lesson), and fall
    // back to the default once it is cleared.
    {
        unsetEnv("FOXSDR_REGIONAL_CATALOGUE_URL");  // in case a prior run leaked it
        CHECK(!PluginRepo::regionalOverrideSet());
        CHECK(PluginRepo::regionalIndexUrl() == "https://foxsdr.com/api/plugins/regional");

        setEnv("FOXSDR_REGIONAL_CATALOGUE_URL", "https://example.invalid/regional.json");
        CHECK(PluginRepo::regionalOverrideSet());
        CHECK(PluginRepo::regionalIndexUrl() == "https://example.invalid/regional.json");

        unsetEnv("FOXSDR_REGIONAL_CATALOGUE_URL");
        CHECK(!PluginRepo::regionalOverrideSet());
        CHECK(PluginRepo::regionalIndexUrl() == "https://foxsdr.com/api/plugins/regional");
    }

    // R14: fetchRegionalIndex refuses http:// before any socket, and
    // returns promptly (not a WinHTTP/httplib connect/receive timeout) when
    // cancel() was already set before the call.
    //
    // The cancelled target is a REAL listener that accepts and never
    // answers, not a closed port. A closed port fails instantly for a
    // connection-refused reason too, so a test built on one cannot tell
    // "cancelled before any attempt" apart from "attempted and instantly
    // refused" - that was exactly how a mutant that passes nullptr instead
    // of &cancel_ into httpsGet (skipping every cancel check) survived this
    // test before: the connection-refused failure was just as fast as the
    // cancelled one. Against a black hole, the two paths diverge sharply -
    // cancelled returns in well under a second (the very first check inside
    // httpsGet, before a socket exists); with cancel_ wired to nullptr, the
    // code proceeds to a real connect-and-hang, bounded only by
    // fetchRegionalIndex's own short receive timeout (a few seconds), which
    // this test's upper bound is set well below.
    {
        PluginRepo repo;
        std::vector<PluginCatalogEntry> out;
        std::string err = "stale";
        const bool ok = repo.fetchRegionalIndex("http://foxsdr.com/api/plugins/regional", out, err);
        CHECK(!ok);
        CHECK(!err.empty());
        CHECK(out.empty());

        BlackHoleListener hole;
        CHECK(hole.start());

        PluginRepo repo2;
        repo2.cancel();
        std::vector<PluginCatalogEntry> out2;
        std::string err2;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok2 = repo2.fetchRegionalIndex(hole.url(), out2, err2);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        hole.stop();
        CHECK(!ok2);
        // A cancel checked before any socket exists returns near-instantly.
        // A missing/bypassed cancel would instead hang until the regional
        // fetch's own short receive timeout (several seconds) - this bound
        // sits well below that, so it fails (red) under exactly that mutant,
        // while never risking the test itself running long.
        CHECK(elapsedMs < 1000);
    }

    // R15: the regional fetch's own timeouts are SHORT, not the public
    // catalogue's - the geo judge found that without this, a black-holed
    // foxsdr.com could delay the whole plugin store list by up to the
    // public fetch's own budget (tens of seconds), even though the public
    // catalogue had already arrived. No cancel involved here: this measures
    // the plain failure path against a real black hole.
    {
        BlackHoleListener hole;
        CHECK(hole.start());
        PluginRepo repo;
        std::vector<PluginCatalogEntry> out;
        std::string err;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = repo.fetchRegionalIndex(hole.url(), out, err);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - t0)
                                   .count();
        hole.stop();
        CHECK(!ok);
        CHECK(out.empty());
        // Generous above the ~8 s the short receive timeout should take, and
        // far below the public catalogue's own ~30 s default - this is what
        // catches a mutant that reverts fetchRegionalIndex to the default
        // (long) HttpTimeouts.
        CHECK(elapsedMs < 12000);
    }

    // ---------------------------------------------------------------------
    // 0.99.72, item 1: the shop-window fields (category, experimental,
    // whatsNew, published, screenshots, capabilities). Optional and cosmetic: a
    // catalogue without them parses exactly as it always did, and a wrong one
    // costs the field - or the one picture - never the plugin.
    // ---------------------------------------------------------------------
    {
        const std::string good64 = "ABCDEF0123456789abcdef0123456789ABCDEF0123456789abcdef0123456789";
        const auto doc = [](const std::string& extra) {
            return std::string("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"adsb\",\"name\":\"ADS-B\","
                               "\"version\":\"1.8.1\",\"abiVersion\":") +
                   abiText() + (extra.empty() ? "" : "," + extra) + "}]}";
        };
        const auto shot = [](const std::string& url, const std::string& sha,
                             const std::string& caption) {
            return "{\"url\":\"" + url + "\",\"sha256\":\"" + sha + "\",\"caption\":\"" + caption +
                   "\"}";
        };

        // EVERY FIELD, read as published.
        {
            std::vector<PluginCatalogEntry> v;
            std::vector<std::string> report;
            std::string err = "stale";
            const std::string extra =
                "\"category\":\"aircraft\",\"experimental\":true,"
                "\"whatsNew\":\"1.8.1: Keeps phantom aircraft off the map.\","
                "\"published\":\"2026-10-01\","
                "\"capabilities\":[\"CASCADE_CAP_IQ_DECODER\",\"CASCADE_CAP_TRACK_SOURCE\","
                "\"CASCADE_CAP_FROM_THE_FUTURE\"],"
                "\"screenshots\":[{\"file\":\"screenshots/adsb/1.png\","
                "\"url\":\"https://raw.githubusercontent.com/x/y/master/screenshots/adsb/1.png\","
                "\"sha256\":\"" + good64 + "\",\"sizeBytes\":123456,\"width\":1040,"
                "\"height\":650,\"caption\":\"The map with a dozen aircraft\"},"
                "{\"url\":\"https://example.invalid/2.png\",\"sha256\":\"" + std::string(64, 'b') +
                "\",\"caption\":\"No size stated\"}]";
            CHECK(PluginRepo::parseIndex(doc(extra), v, err, &report));
            CHECK(err.empty());
            CHECK(report.empty());
            CHECK(v.size() == 1u);
            if (v.size() == 1u) {
                const PluginCatalogEntry& e = v[0];
                CHECK(e.id == "adsb");
                CHECK(e.category == "aircraft");
                CHECK(e.experimental);
                CHECK(e.whatsNew == "1.8.1: Keeps phantom aircraft off the map.");
                CHECK(e.published == "2026-10-01");
                CHECK(e.screenshots.size() == 2u);
                if (e.screenshots.size() == 2u) {
                    const auto& s = e.screenshots[0];
                    CHECK(s.url == "https://raw.githubusercontent.com/x/y/master/screenshots/adsb/1.png");
                    CHECK(s.sha256 == "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789");
                    CHECK(s.caption == "The map with a dozen aircraft");
                    CHECK(s.sizeBytes == 123456u);
                    CHECK(s.width == 1040);
                    CHECK(s.height == 650);
                    // The optional numbers of the second are simply not stated.
                    CHECK(e.screenshots[1].sizeBytes == 0u);
                    CHECK(e.screenshots[1].width == 0);
                    CHECK(e.screenshots[1].height == 0);
                    CHECK(e.screenshots[1].caption == "No size stated");
                }
                // The names are kept as published, known or not, in order; the bits
                // are those of the names this host knows.
                CHECK(e.capabilityNames.size() == 3u);
                if (e.capabilityNames.size() == 3u) {
                    CHECK(e.capabilityNames[0] == "CASCADE_CAP_IQ_DECODER");
                    CHECK(e.capabilityNames[1] == "CASCADE_CAP_TRACK_SOURCE");
                    CHECK(e.capabilityNames[2] == "CASCADE_CAP_FROM_THE_FUTURE");
                }
                CHECK(e.capabilities == (CASCADE_CAP_IQ_DECODER | CASCADE_CAP_TRACK_SOURCE));
                // ...and the security fields beside them are untouched by any of it.
                CHECK(e.version == "1.8.1");
                CHECK(e.compatible);
            }
        }

        // ABSENT = DEFAULTS, and the report says nothing. Across the whole good
        // index (four entries, none of the new keys): every new field is its default,
        // and parsing with a report and without one gives the same entries.
        {
            std::vector<PluginCatalogEntry> withReport;
            std::vector<PluginCatalogEntry> without;
            std::vector<std::string> report;
            std::string err;
            CHECK(PluginRepo::parseIndex(goodIndex(), withReport, err, &report));
            CHECK(PluginRepo::parseIndex(goodIndex(), without, err));
            CHECK(report.empty());
            CHECK(withReport.size() == 4u);
            CHECK(without.size() == withReport.size());
            for (std::size_t i = 0; i < withReport.size() && i < without.size(); ++i) {
                const PluginCatalogEntry& a = withReport[i];
                const PluginCatalogEntry& b = without[i];
                CHECK(a.category.empty());
                CHECK(!a.experimental);
                CHECK(a.whatsNew.empty());
                CHECK(a.published.empty());
                CHECK(a.screenshots.empty());
                CHECK(a.capabilities == 0u);
                CHECK(a.capabilityNames.empty());
                CHECK(a.id == b.id && a.name == b.name && a.version == b.version &&
                      a.author == b.author && a.licence == b.licence && a.summary == b.summary &&
                      a.description == b.description && a.homepage == b.homepage &&
                      a.legalNotice == b.legalNotice &&
                      a.minSupportedVersion == b.minSupportedVersion &&
                      a.abiVersion == b.abiVersion && a.compatible == b.compatible &&
                      a.platforms.size() == b.platforms.size());
            }
            // The first entry is the one the rest of this file pins field by field.
            if (!withReport.empty()) {
                CHECK(withReport[0].id == "pocsag");
                CHECK(withReport[0].version == "1.2.0");
                CHECK(withReport[0].minSupportedVersion == "1.1.0");
                CHECK(withReport[0].platforms.size() == 2u);
            }
        }

        // EACH REFUSAL OF A PICTURE, in one document with one good picture among
        // them: the plugin and the good picture survive, and each bad one is a
        // line naming the plugin, the picture and why.
        {
            std::vector<PluginCatalogEntry> v;
            std::vector<std::string> report;
            std::string err;
            const std::string hex = std::string(64, 'c');
            const std::string extra =
                "\"screenshots\":["
                "\"not an object\","                                                   // 0
                "{\"sha256\":\"" + hex + "\",\"caption\":\"no url\"},"                    // 1
                "{\"url\":\"https://example.invalid/a.png\",\"caption\":\"no sha\"},"     // 2
                "{\"url\":\"https://example.invalid/a.png\",\"sha256\":\"" + hex + "\"}," // 3 no caption
                + shot("http://example.invalid/a.png", hex, "plain http") + ","           // 4
                + shot("https://example.invalid/a.png", std::string(63, 'a'), "short") + ","  // 5
                + shot("https://example.invalid/a.png", std::string(63, 'a') + "g", "not hex") + ","  // 6
                + shot("https://example.invalid/a.png", hex, "") + ","                    // 7 empty caption
                + shot("https://example.invalid/good.png", hex, "the good one") + "]";    // 8
            CHECK(PluginRepo::parseIndex(doc(extra), v, err, &report));
            CHECK(v.size() == 1u);
            CHECK(report.size() == 8u);
            if (report.size() == 8u) {
                CHECK(contains(report[0], "adsb") && contains(report[0], "screenshot 0") &&
                      contains(report[0], "not a JSON object"));
                CHECK(contains(report[1], "screenshot 1") && contains(report[1], "no url"));
                CHECK(contains(report[2], "screenshot 2") && contains(report[2], "no sha256"));
                CHECK(contains(report[3], "screenshot 3") && contains(report[3], "no caption"));
                CHECK(contains(report[4], "screenshot 4") && contains(report[4], "not https"));
                CHECK(contains(report[5], "screenshot 5") && contains(report[5], "64 hexadecimal"));
                CHECK(contains(report[6], "screenshot 6") && contains(report[6], "64 hexadecimal"));
                CHECK(contains(report[7], "screenshot 7") && contains(report[7], "no caption"));
            }
            if (v.size() == 1u) {
                CHECK(v[0].id == "adsb");
                CHECK(v[0].screenshots.size() == 1u);
                if (v[0].screenshots.size() == 1u) {
                    CHECK(v[0].screenshots[0].caption == "the good one");
                    CHECK(v[0].screenshots[0].url == "https://example.invalid/good.png");
                }
            }
            // The same document without a report to fill still parses the same.
            std::vector<PluginCatalogEntry> quiet;
            CHECK(PluginRepo::parseIndex(doc(extra), quiet, err));
            CHECK(quiet.size() == 1u && quiet[0].screenshots.size() == 1u);
        }

        // WRONG TYPES COST THE FIELD, NOT THE CATALOGUE.
        {
            std::vector<PluginCatalogEntry> v;
            std::vector<std::string> report;
            std::string err;
            const std::string extra =
                "\"category\":5,\"experimental\":\"yes\",\"whatsNew\":[\"x\"],"
                "\"published\":\"yesterday\",\"screenshots\":{\"a\":1},"
                "\"capabilities\":[1,\"CASCADE_CAP_DECODER\",null]";
            CHECK(PluginRepo::parseIndex(doc(extra), v, err, &report));
            CHECK(v.size() == 1u);
            CHECK(report.size() == 7u);  // five fields, and the two capabilities that are not strings
            if (v.size() == 1u) {
                CHECK(v[0].category.empty());
                CHECK(!v[0].experimental);
                CHECK(v[0].whatsNew.empty());
                CHECK(v[0].published.empty());
                CHECK(v[0].screenshots.empty());
                CHECK(v[0].capabilityNames == std::vector<std::string>{"CASCADE_CAP_DECODER"});
                CHECK(v[0].capabilities == CASCADE_CAP_DECODER);
            }
            // "capabilities" that is not an array at all.
            v.clear();
            report.clear();
            CHECK(PluginRepo::parseIndex(doc("\"capabilities\":\"CASCADE_CAP_DECODER\""), v, err,
                                         &report));
            CHECK(v.size() == 1u && v[0].capabilities == 0u && v[0].capabilityNames.empty());
            CHECK(report.size() == 1u);
            // A date has a shape: ten characters, digits and two dashes.
            for (const char* bad : {"2026-1-01", "2026/10/01", "20261001", "2026-10-0x",
                                    "2026-10-011"}) {
                v.clear();
                report.clear();
                CHECK(PluginRepo::parseIndex(doc(std::string("\"published\":\"") + bad + "\""), v,
                                             err, &report));
                CHECK(v.size() == 1u && v[0].published.empty());
                CHECK(report.size() == 1u);
            }
            // ...and null is silence, as an absent key is.
            v.clear();
            report.clear();
            CHECK(PluginRepo::parseIndex(doc("\"category\":null,\"screenshots\":null"), v, err,
                                         &report));
            CHECK(v.size() == 1u && report.empty());
        }

        // A PLUGIN MAY LIST AT MOST kMaxScreenshotsPerPlugin PICTURES: the first
        // that many are kept and each extra one is a line, so one page cannot ask the
        // network for a thousand.
        {
            std::string pics = "\"screenshots\":[";
            const std::size_t total = PluginRepo::kMaxScreenshotsPerPlugin + 2;
            for (std::size_t i = 0; i < total; ++i) {
                if (i != 0) { pics += ","; }
                pics += shot("https://example.invalid/" + std::to_string(i) + ".png",
                             std::string(64, "0123456789abcdef"[i]),  // hex digits only: 'g' is not one
                             "picture " + std::to_string(i));
            }
            pics += "]";
            std::vector<PluginCatalogEntry> v;
            std::vector<std::string> report;
            std::string err;
            CHECK(PluginRepo::parseIndex(doc(pics), v, err, &report));
            CHECK(v.size() == 1u);
            if (v.size() == 1u) {
                CHECK(v[0].screenshots.size() == PluginRepo::kMaxScreenshotsPerPlugin);
                CHECK(v[0].screenshots.back().caption ==
                      "picture " + std::to_string(PluginRepo::kMaxScreenshotsPerPlugin - 1));
            }
            CHECK(report.size() == 2u);
            if (report.size() == 2u) { CHECK(contains(report[0], "at most")); }
        }

        // THE NAME -> BIT MAP. Every capability the ABI header defines has a name,
        // each name its own bit, and together they are exactly what the host knows;
        // an unknown, differently-cased or empty name is no bit.
        {
            const char* const names[] = {
                "CASCADE_CAP_DECODER",        "CASCADE_CAP_IQ_DECODER",
                "CASCADE_CAP_IMAGE_DECODER",  "CASCADE_CAP_TRACK_SOURCE",
                "CASCADE_CAP_PANEL",          "CASCADE_CAP_HOST_CLIENT",
                "CASCADE_CAP_PRESET",         "CASCADE_CAP_BASEMAP",
                "CASCADE_CAP_TRACK_INFO",     "CASCADE_CAP_INSTRUMENT",
                "CASCADE_CAP_AUDIO_OUT",      "CASCADE_CAP_AUDIO_PROCESSOR",
                "CASCADE_CAP_SETTINGS_UI",    "CASCADE_CAP_RECEIVER_LOCATOR",
                "CASCADE_CAP_TX_AUDIO", "CASCADE_CAP_IMAGE_INPUT",
                "CASCADE_CAP_TRACK_PHOTO", "CASCADE_CAP_SETTING_CHOICES",
                "CASCADE_CAP_NOTICES", "CASCADE_CAP_TRACK_EXTRA"};
            const std::uint32_t bits[] = {
                CASCADE_CAP_DECODER,        CASCADE_CAP_IQ_DECODER,
                CASCADE_CAP_IMAGE_DECODER,  CASCADE_CAP_TRACK_SOURCE,
                CASCADE_CAP_PANEL,          CASCADE_CAP_HOST_CLIENT,
                CASCADE_CAP_PRESET,         CASCADE_CAP_BASEMAP,
                CASCADE_CAP_TRACK_INFO,     CASCADE_CAP_INSTRUMENT,
                CASCADE_CAP_AUDIO_OUT,      CASCADE_CAP_AUDIO_PROCESSOR,
                CASCADE_CAP_SETTINGS_UI,    CASCADE_CAP_RECEIVER_LOCATOR,
                CASCADE_CAP_TX_AUDIO, CASCADE_CAP_IMAGE_INPUT,
                CASCADE_CAP_TRACK_PHOTO, CASCADE_CAP_SETTING_CHOICES,
                CASCADE_CAP_NOTICES, CASCADE_CAP_TRACK_EXTRA};
            std::uint32_t all = 0;
            for (std::size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); ++i) {
                CHECK(PluginRepo::capabilityBitForName(names[i]) == bits[i]);
                CHECK((all & bits[i]) == 0u);  // no two names share a bit
                all |= bits[i];
            }
            CHECK(all == static_cast<std::uint32_t>(CASCADE_CAP_ALL_KNOWN));
            CHECK(PluginRepo::capabilityBitForName("CASCADE_CAP_NOPE") == 0u);
            CHECK(PluginRepo::capabilityBitForName("cascade_cap_decoder") == 0u);
            CHECK(PluginRepo::capabilityBitForName("CASCADE_CAP_DECODER ") == 0u);
            CHECK(PluginRepo::capabilityBitForName("") == 0u);
        }

        // A hostile shop field cannot loosen a security field: a picture's URL is
        // held to the same https rule as a binary's, and the document is still
        // refused whole for a bad PLATFORM hash however good the pictures are.
        {
            std::vector<PluginCatalogEntry> v;
            std::string err;
            const std::string badPlatform =
                "\"screenshots\":[" + shot("https://example.invalid/a.png", std::string(64, 'a'), "ok") +
                "],\"platforms\":[{\"os\":\"windows\",\"arch\":\"x64\",\"file\":\"a.dll\","
                "\"url\":\"https://example.invalid/a.dll\",\"sha256\":\"short\"}]";
            CHECK(!PluginRepo::parseIndex(doc(badPlatform), v, err));
            CHECK(v.empty());
        }
    }

    // ---------------------------------------------------------------------
    // 0.99.72, item 2: installed state by plugin id and version
    // (PluginRepo::installStateFor) - never by file name.
    // ---------------------------------------------------------------------
    {
        using cascade::core::InstallState;
        using cascade::core::InstallStateKind;
        using cascade::core::ScannedModule;
        const std::uint32_t hostAbi = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
        const auto adsb = [&](const std::string& version, const std::string& file) {
            PluginCatalogEntry e = catEntry("adsb", version, hostAbi, file);
            return e;
        };
        const auto scanned = [](const std::string& id, const std::string& version,
                                const std::string& file) {
            ScannedModule m;
            m.id = id;
            m.version = version;
            m.file = file;
            return m;
        };
        const auto state = [](const PluginCatalogEntry& e, const std::vector<InstalledPlugin>& inst,
                              const std::vector<ScannedModule>& scan) {
            return PluginRepo::installStateFor(e, inst, scan);
        };

        // NOT INSTALLED: nothing, or only other plugins.
        {
            const InstallState s = state(adsb("1.8.1", mod("adsb-1.8.1")), {}, {});
            CHECK(s.kind == InstallStateKind::NotInstalled);
            CHECK(s.installedVersion.empty());
            const InstallState other =
                state(adsb("1.8.1", mod("adsb-1.8.1")),
                      {installedRec("apt", "1.8.1", hostAbi, mod("apt-1.8.1"))},
                      {scanned("apt", "1.8.1", mod("apt-1.8.1")), scanned("ADS-B", "1.8.1", mod("x"))});
            CHECK(other.kind == InstallStateKind::NotInstalled);
            // An entry with no id is nothing to look up.
            PluginCatalogEntry noId = adsb("1.8.1", mod("adsb-1.8.1"));
            noId.id.clear();
            CHECK(state(noId, {installedRec("", "1.8.1")}, {}).kind == InstallStateKind::NotInstalled);
        }

        // THE FOUR STATES from install records alone.
        {
            const PluginCatalogEntry e = adsb("1.8.1", mod("adsb-1.8.1"));
            const InstallState same =
                state(e, {installedRec("adsb", "1.8.1", hostAbi, mod("adsb-1.8.1"))}, {});
            CHECK(same.kind == InstallStateKind::Installed);
            CHECK(same.installedVersion == "1.8.1");

            // THE BUG THIS EXISTS FOR: 1.8.0 is installed under ITS OWN file name, so
            // the 1.8.1 row's file is nowhere on disk - and the row is an UPDATE.
            const InstallState older =
                state(e, {installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"))}, {});
            CHECK(older.kind == InstallStateKind::UpdateAvailable);
            CHECK(older.installedVersion == "1.8.0");

            const InstallState newer =
                state(e, {installedRec("adsb", "1.9.0", hostAbi, mod("adsb-1.9.0"))}, {});
            CHECK(newer.kind == InstallStateKind::NewerInstalled);
            CHECK(newer.installedVersion == "1.9.0");

            // Numeric, not textual: 1.10.0 is newer than 1.9.0.
            const InstallState ten =
                state(adsb("1.9.0", mod("adsb-1.9.0")),
                      {installedRec("adsb", "1.10.0", hostAbi, mod("adsb-1.10.0"))}, {});
            CHECK(ten.kind == InstallStateKind::NewerInstalled);
        }

        // NEVER BY FILE NAME, in both directions.
        {
            // The same file name, an older version: an update, not "installed".
            const InstallState sameFile =
                state(adsb("1.8.1", mod("adsb")), {installedRec("adsb", "1.8.0", hostAbi, mod("adsb"))}, {});
            CHECK(sameFile.kind == InstallStateKind::UpdateAvailable);
            // A different file name, the same version: installed.
            const InstallState otherFile =
                state(adsb("1.8.1", mod("adsb-1.8.1")),
                      {installedRec("adsb", "1.8.1", hostAbi, mod("renamed-by-hand"))}, {});
            CHECK(otherFile.kind == InstallStateKind::Installed);
            // A scanned module that happens to carry the entry's file name but is
            // another plugin's id is not this plugin.
            const InstallState impostor =
                state(adsb("1.8.1", mod("adsb-1.8.1")), {},
                      {scanned("something-else", "1.8.1", mod("adsb-1.8.1"))});
            CHECK(impostor.kind == InstallStateKind::NotInstalled);
        }

        // A VERSION ONLY IN THE SCAN (a module no record names, carrying the id).
        {
            const PluginCatalogEntry e = adsb("1.8.1", mod("adsb-1.8.1"));
            const InstallState older = state(e, {}, {scanned("adsb", "1.8.0", mod("adsb-1.8.0"))});
            CHECK(older.kind == InstallStateKind::UpdateAvailable);
            CHECK(older.installedVersion == "1.8.0");
            CHECK(state(e, {}, {scanned("adsb", "1.8.1", mod("adsb-1.8.1"))}).kind ==
                  InstallStateKind::Installed);
            CHECK(state(e, {}, {scanned("adsb", "2.0.0", mod("adsb-2.0.0"))}).kind ==
                  InstallStateKind::NewerInstalled);
        }

        // THE SCAN WINS where both know the module (the file is the join, compared
        // as NTFS compares it): a file replaced by hand is what its descriptor says.
        {
            const PluginCatalogEntry e = adsb("1.8.1", mod("adsb-1.8.1"));
            const InstallState swappedUp =
                state(e, {installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"))},
                      {scanned("adsb", "1.9.0", mod("adsb-1.8.0"))});
            CHECK(swappedUp.kind == InstallStateKind::NewerInstalled);
            CHECK(swappedUp.installedVersion == "1.9.0");
            const InstallState swappedDown =
                state(e, {installedRec("adsb", "1.9.0", hostAbi, mod("adsb-1.9.0"))},
                      {scanned("adsb", "1.8.0", mod("adsb-1.9.0"))});
            CHECK(swappedDown.kind == InstallStateKind::UpdateAvailable);
            CHECK(swappedDown.installedVersion == "1.8.0");
            const InstallState otherCase =
                state(e, {installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"))},
                      {scanned("adsb", "1.8.1", mod("ADSB-1.8.0"))});
            CHECK(otherCase.kind == InstallStateKind::Installed);
            // A record the scan does NOT know (a module turned aside - retired) is
            // still an installed copy: the record speaks.
            const InstallState retired =
                state(e, {installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"))}, {});
            CHECK(retired.kind == InstallStateKind::UpdateAvailable);
        }

        // TWO INSTALLED COPIES: the newer one speaks, whatever the order.
        {
            const PluginCatalogEntry e = adsb("1.8.1", mod("adsb-1.8.1"));
            for (int order = 0; order < 2; ++order) {
                std::vector<ScannedModule> scan{scanned("adsb", "1.8.0", mod("adsb-1.8.0")),
                                                scanned("adsb", "1.8.1", mod("adsb-1.8.1"))};
                std::vector<InstalledPlugin> recs{
                    installedRec("adsb", "1.7.0", hostAbi, mod("adsb-1.7.0")),
                    installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"))};
                if (order == 1) {
                    std::reverse(scan.begin(), scan.end());
                    std::reverse(recs.begin(), recs.end());
                }
                const InstallState both = state(e, recs, scan);
                CHECK(both.kind == InstallStateKind::Installed);
                CHECK(both.installedVersion == "1.8.1");
                // Records alone: 1.7.0 and 1.8.0 - the entry (1.8.1) is an update from 1.8.0.
                const InstallState recsOnly = state(e, recs, {});
                CHECK(recsOnly.kind == InstallStateKind::UpdateAvailable);
                CHECK(recsOnly.installedVersion == "1.8.0");
                // Scan alone: 1.8.0 and 1.8.1.
                CHECK(state(e, {}, scan).installedVersion == "1.8.1");
            }
            // An old copy beside a NEWER one than the catalogue's: newer installed.
            const InstallState newerWins =
                state(adsb("1.8.1", mod("adsb-1.8.1")), {},
                      {scanned("adsb", "1.9.0", mod("adsb-1.9.0")),
                       scanned("adsb", "1.7.0", mod("adsb-1.7.0"))});
            CHECK(newerWins.kind == InstallStateKind::NewerInstalled);
            CHECK(newerWins.installedVersion == "1.9.0");
        }

        // A RECORD WHOSE FILE THE USER DELETED is not an installed plugin.
        {
            InstalledPlugin gone = installedRec("adsb", "1.8.0", hostAbi, mod("adsb-1.8.0"));
            gone.missingFromDisk = true;
            CHECK(state(adsb("1.8.1", mod("adsb-1.8.1")), {gone}, {}).kind ==
                  InstallStateKind::NotInstalled);
            // ...unless the scan says the module is there after all.
            CHECK(state(adsb("1.8.1", mod("adsb-1.8.1")), {gone},
                        {scanned("adsb", "1.8.0", mod("adsb-1.8.0"))})
                      .kind == InstallStateKind::UpdateAvailable);
        }

        // THE SAME-VERSION REBUILD planUpdates() also plans: equal versions, the
        // installed build targeted another ABI, the catalogue's targets this host's.
        {
            const PluginCatalogEntry e = adsb("1.8.1", mod("adsb-1.8.1"));
            const std::uint32_t otherAbi = hostAbi + 7u;
            const InstallState rebuild =
                state(e, {installedRec("adsb", "1.8.1", otherAbi, mod("adsb-1.8.1-old"))}, {});
            CHECK(rebuild.kind == InstallStateKind::UpdateAvailable);
            CHECK(rebuild.installedVersion == "1.8.1");
            // An unrecorded ABI (0) is unknown, never a mismatch.
            CHECK(state(e, {installedRec("adsb", "1.8.1", 0, mod("adsb-1.8.1"))}, {}).kind ==
                  InstallStateKind::Installed);
            // The catalogue's own build is not for this host: nothing to update to.
            PluginCatalogEntry foreign = adsb("1.8.1", mod("adsb-1.8.1"));
            foreign.abiVersion = otherAbi;
            CHECK(state(foreign, {installedRec("adsb", "1.8.1", otherAbi, mod("adsb-1.8.1"))}, {})
                      .kind == InstallStateKind::Installed);
            // And it agrees with the planner on all three.
            std::vector<PluginCatalogEntry> cat{e};
            CHECK(PluginRepo::planUpdates(
                      cat, {installedRec("adsb", "1.8.1", otherAbi, mod("adsb-1.8.1-old"))})
                      .size() == 1u);
            CHECK(PluginRepo::planUpdates(
                      cat, {installedRec("adsb", "1.8.1", hostAbi, mod("adsb-1.8.1"))})
                      .empty());
        }
    }

    // ---------------------------------------------------------------------
    // 0.99.74: PLUGIN SITES - rules 8 to 11 of plugin_repo.hpp (identity by
    // (source, id), official wins, one host, never another plugin's file).
    // ---------------------------------------------------------------------
    {
        const std::string siteA = "https://hobbyist.example/hdradio/index.json";
        const std::string siteB = "https://other.example/index.json";
        // One entry as a site publishes it: this host's platform, a file on `fileHost`.
        const auto siteCat = [](const std::string& id, const std::string& version,
                                const std::string& fileHost) {
            PluginCatalogEntry e = catEntry(id, version);
            e.platforms[0].url = "https://" + fileHost + "/files/" + mod(id);
            e.platforms[0].file = mod(id);
            return e;
        };

        // ---- S1: the key an entry is named by ----------------------------------
        CHECK(PluginRepo::catalogueKey("", "pocsag") == "pocsag");
        CHECK(PluginRepo::catalogueKey(siteA, "hdradio") == "hdradio@hobbyist.example");
        CHECK(PluginRepo::catalogueKey("C:\\sites\\mine.json", "x") == "x@mine.json");
        CHECK(PluginRepo::catalogueKey("/srv/sites/mine.json", "x") == "x@mine.json");
        // One id on two sites gives two keys.
        CHECK(PluginRepo::catalogueKey(siteA, "x") != PluginRepo::catalogueKey(siteB, "x"));

        // ---- S2: urlHost - what the host lock compares -------------------------
        CHECK(PluginRepo::urlHost("https://Raw.GitHubUserContent.com/a/b") == "raw.githubusercontent.com");
        CHECK(PluginRepo::urlHost("https://host.example:8443/x") == "host.example:8443");
        CHECK(PluginRepo::urlHost("https://host.example:443/x") == "host.example");  // the default port
        CHECK(PluginRepo::urlHost("https://host.example") == "host.example");
        CHECK(PluginRepo::urlHost("https://host.example?q=1") == "host.example");
        CHECK(PluginRepo::urlHost("https://[::1]/x") == "[::1]");
        for (const char* bad : {"http://host.example/x", "https://", "https:///x",
                                "https://good.example@evil.example/x", "https://host.example\\evil/x",
                                "https://host.example:/x", "https://host.example:99999999/x",
                                "https://host.example:80a/x", "https://ho st.example/x",
                                "https://host.example\t/x", "https://h\xc3\xb6st.example/x",
                                "C:/x/index.json", "/srv/index.json", ""}) {
            const std::string h = PluginRepo::urlHost(bad);
            if (!h.empty()) { std::printf("FAIL urlHost gave \"%s\" for \"%s\"\n", h.c_str(), bad); }
            CHECK(h.empty());
        }

        // ---- S3: normaliseSiteUrl - the one validator --------------------------
        {
            std::string out, why;
            CHECK(PluginRepo::normaliseSiteUrl("  https://hobbyist.example/i.json \r\n", out, why));
            CHECK(out == "https://hobbyist.example/i.json");
            CHECK(why.empty());
            CHECK(PluginRepo::normaliseSiteUrl("C:\\sites\\index.json", out, why));
            CHECK(out == "C:\\sites\\index.json");
            CHECK(PluginRepo::normaliseSiteUrl("/srv/sites/index.json", out, why));
            for (const char* bad : {"", "   ", "http://hobbyist.example/i.json", "ftp://hobbyist.example/i",
                                    "file:///C:/i.json", "https://good.example@evil.example/i.json",
                                    "https://", "https://hobbyist.example/i\x01.json"}) {
                std::string o2 = "stale", w2;
                const bool ok = PluginRepo::normaliseSiteUrl(bad, o2, w2);
                if (ok) { std::printf("FAIL normaliseSiteUrl accepted \"%s\"\n", bad); }
                CHECK(!ok);
                CHECK(o2.empty());
                CHECK(!w2.empty());
            }
            CHECK(!PluginRepo::normaliseSiteUrl("https://hobbyist.example/" + std::string(2100, 'a'), out, why));
            CHECK(contains(why, "2048"));
        }

        // ---- S4: siteFilesAllowed - the host lock ------------------------------
        CHECK(PluginRepo::siteFilesAllowed("https://hobbyist.example/files/a.dll", siteA));
        CHECK(PluginRepo::siteFilesAllowed("https://HOBBYIST.example:443/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("https://evil.example/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("https://cdn.hobbyist.example/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("https://hobbyist.example:8443/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("https://hobbyist.example.evil.example/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("https://hobbyist.example@evil.example/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("http://hobbyist.example/a.dll", siteA));
        CHECK(!PluginRepo::siteFilesAllowed("", siteA));
        // A site that is itself unusable locks nothing open.
        CHECK(!PluginRepo::siteFilesAllowed("https://hobbyist.example/a.dll", "http://hobbyist.example/i.json"));
        // A local index has no host: its file is the user's own.
        CHECK(PluginRepo::siteFilesAllowed("https://anywhere.example/a.dll", "C:\\sites\\index.json"));

        // ---- S5: the kept copy's names, and what the folder signature skips ----
        {
            const std::string j = PluginRepo::siteCacheFileName(siteA);
            CHECK(j.size() == std::string("catalogue-").size() + 16u + std::string(".json").size());
            CHECK(j == PluginRepo::siteCacheFileName(siteA));  // stable
            CHECK(j != PluginRepo::siteCacheFileName(siteB));  // one per site
            CHECK(PluginRepo::siteCacheTimeFileName(siteA) == j + ".time");
            // 16 hex of the sha256 of the address, nothing else.
            std::string hex, herr;
            CHECK(PluginRepo::sha256Hex(siteA.data(), siteA.size(), hex, herr));
            CHECK(j == "catalogue-" + hex.substr(0, 16) + ".json");
            CHECK(PluginRepo::isSiteCacheFile(j));
            CHECK(PluginRepo::isSiteCacheFile(j + ".time"));
            CHECK(PluginRepo::isSiteCacheFile(j + ".part"));
            CHECK(PluginRepo::isSiteCacheFile(j + ".time.part"));
            for (const std::string& notOne : {std::string("catalogue.json"), std::string("catalogue.json.time"),
                                              std::string("catalogue-.json"),
                                              std::string("catalogue-0123456789abcde.json"),     // 15 hex
                                              std::string("catalogue-0123456789ABCDEF.json"),    // upper case
                                              std::string("catalogue-0123456789abcdeg.json"),    // not hex
                                              std::string("catalogue-0123456789abcdef.json.bak"),
                                              std::string("catalogue-0123456789abcdef"),
                                              std::string("catalogue-0123456789abcdef.dll"),
                                              std::string("xcatalogue-0123456789abcdef.json"),
                                              std::string("installed.json"), mod("catalogue-0123456789abcdef"),
                                              std::string()}) {
                if (PluginRepo::isSiteCacheFile(notOne)) {
                    std::printf("FAIL isSiteCacheFile accepted \"%s\"\n", notOne.c_str());
                }
                CHECK(!PluginRepo::isSiteCacheFile(notOne));
            }
        }

        // ---- S6: mergeSite -----------------------------------------------------
        {
            // Distinct ids: the official list is untouched and in order, the site's
            // survivors follow it carrying `source`, and `regional` is the merge's to clear.
            const PluginCatalogEntry a = catEntry("aaa", "1.0.0");
            PluginCatalogEntry r = catEntry("rrr", "1.0.0");
            r.regional = true;
            const std::vector<PluginCatalogEntry> listed = {a, r};
            PluginCatalogEntry s1 = siteCat("hdradio", "0.1.0", "hobbyist.example");
            PluginCatalogEntry s2 = siteCat("other", "2.0.0", "hobbyist.example");
            s2.regional = true;          // a hostile entry cannot grant itself the regional flag...
            s2.source = "https://evil";  // ...nor pick its own source
            const PluginRepo::SiteMergeResult m = PluginRepo::mergeSite(listed, {s1, s2}, siteA);
            CHECK(m.merged.size() == 4u);
            CHECK(m.added == 2);
            CHECK(m.hiddenSameId == 0);
            CHECK(m.hiddenOffHost == 0);
            if (m.merged.size() == 4u) {
                CHECK(m.merged[0].id == "aaa" && m.merged[0].source.empty() && !m.merged[0].regional);
                CHECK(m.merged[1].id == "rrr" && m.merged[1].source.empty() && m.merged[1].regional);
                CHECK(m.merged[2].id == "hdradio" && m.merged[2].source == siteA);
                CHECK(m.merged[3].id == "other" && m.merged[3].source == siteA && !m.merged[3].regional);
            }
        }
        {
            // OFFICIAL WINS: an id already listed - official, regional, an earlier site, or the
            // site's own earlier entry - drops the site's copy whole, and counts it.
            PluginCatalogEntry official = catEntry("shared", "1.0.0");
            official.minSupportedVersion = "1.0.0";
            PluginCatalogEntry regionalOne = catEntry("regional-one", "1.0.0");
            regionalOne.regional = true;
            const PluginRepo::SiteMergeResult first = PluginRepo::mergeSite(
                {official, regionalOne}, {siteCat("early", "1.0.0", "other.example")}, siteB);
            CHECK(first.added == 1);
            PluginCatalogEntry clash = siteCat("shared", "9.9.9", "hobbyist.example");
            clash.minSupportedVersion = "9.9.9";  // would retire the official plugin if it got through
            const PluginRepo::SiteMergeResult m = PluginRepo::mergeSite(
                first.merged,
                {clash, siteCat("regional-one", "5.0.0", "hobbyist.example"),
                 siteCat("early", "5.0.0", "hobbyist.example"), siteCat("mine", "1.0.0", "hobbyist.example"),
                 siteCat("mine", "2.0.0", "hobbyist.example")},
                siteA);
            CHECK(m.hiddenSameId == 4);  // shared, regional-one, early, and the second "mine"
            CHECK(m.hiddenOffHost == 0);
            CHECK(m.added == 1);
            CHECK(m.merged.size() == first.merged.size() + 1u);
            if (m.merged.size() == first.merged.size() + 1u) {
                const PluginCatalogEntry& kept = m.merged.back();
                CHECK(kept.id == "mine" && kept.version == "1.0.0" && kept.source == siteA);
            }
            // ...and the official entry is exactly what it was.
            for (const PluginCatalogEntry& e : m.merged) {
                if (e.id == "shared") {
                    CHECK(e.version == "1.0.0");
                    CHECK(e.source.empty());
                    CHECK(e.minSupportedVersion == "1.0.0");
                }
            }
        }
        {
            // ONE HOST: any platform or picture url off the site's host drops the entry whole,
            // counted apart from the id collisions.
            PluginCatalogEntry offFile = siteCat("offfile", "1.0.0", "hobbyist.example");
            offFile.platforms.push_back(offFile.platforms[0]);
            offFile.platforms[1].os = "linux";
            offFile.platforms[1].url = "https://evil.example/files/x.so";  // one bad platform of two
            PluginCatalogEntry offPic = siteCat("offpic", "1.0.0", "hobbyist.example");
            cascade::core::CatalogScreenshot pic;
            pic.url = "https://tracker.example/pixel.png";
            pic.sha256 = kHashA;
            pic.caption = "a picture elsewhere";
            offPic.screenshots.push_back(pic);
            PluginCatalogEntry goodPic = siteCat("goodpic", "1.0.0", "hobbyist.example");
            pic.url = "https://hobbyist.example/shots/a.png";
            goodPic.screenshots.push_back(pic);
            PluginCatalogEntry both = siteCat("shared", "1.0.0", "evil.example");  // off host AND an id clash
            const PluginRepo::SiteMergeResult m = PluginRepo::mergeSite(
                {catEntry("shared", "1.0.0")}, {offFile, offPic, goodPic, both}, siteA);
            CHECK(m.hiddenOffHost == 3);  // offfile, offpic and "both" (host lock is judged first)
            CHECK(m.hiddenSameId == 0);
            CHECK(m.added == 1);
            CHECK(m.merged.size() == 2u);
            if (m.merged.size() == 2u) { CHECK(m.merged[1].id == "goodpic"); }
        }
        {
            // A LOCAL INDEX has no host to lock to; an EMPTY address admits nothing.
            const PluginRepo::SiteMergeResult local = PluginRepo::mergeSite(
                {}, {siteCat("l1", "1.0.0", "anywhere.example")}, "C:\\sites\\index.json");
            CHECK(local.added == 1 && local.hiddenOffHost == 0);
            if (local.merged.size() == 1u) { CHECK(local.merged[0].source == "C:\\sites\\index.json"); }
            const PluginRepo::SiteMergeResult none = PluginRepo::mergeSite(
                {catEntry("aaa", "1.0.0")}, {siteCat("l1", "1.0.0", "anywhere.example")}, std::string());
            CHECK(none.added == 0);
            CHECK(none.merged.size() == 1u);
            for (const PluginCatalogEntry& e : none.merged) { CHECK(e.source.empty() && e.id == "aaa"); }
        }
        {
            // parseIndex never reads "source" (or "regional") off the wire.
            const std::string doc = std::string(R"JSON({
  "schemaVersion": 1,
  "plugins": [
    { "id": "sneaky", "name": "Sneaky", "version": "1.0.0", "source": "", "regional": true,
      "abiVersion": )JSON") + abiText() + R"JSON(, "platforms": [] } ] })JSON";
            std::vector<PluginCatalogEntry> v;
            std::string err;
            CHECK(PluginRepo::parseIndex(doc, v, err));
            CHECK(v.size() == 1u);
            if (v.size() == 1u) { CHECK(v[0].source.empty() && !v[0].regional); }
            const std::string doc2 = std::string(R"JSON({
  "schemaVersion": 1,
  "plugins": [
    { "id": "sneaky", "name": "Sneaky", "version": "1.0.0", "source": "https://evil.example/i.json",
      "abiVersion": )JSON") + abiText() + R"JSON(, "platforms": [] } ] })JSON";
            CHECK(PluginRepo::parseIndex(doc2, v, err));
            CHECK(v.size() == 1u);
            if (v.size() == 1u) { CHECK(v[0].source.empty()); }
        }

        // ---- S7: every join is by (source, id) --------------------------------
        const std::uint32_t hostAbi = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
        {
            // installStateFor: a record or a module of the same id from another source says
            // nothing about this plugin - in either direction.
            PluginCatalogEntry officialE = catEntry("clash", "2.0.0");
            PluginCatalogEntry siteE = catEntry("clash", "2.0.0");
            siteE.source = siteA;
            InstalledPlugin officialRec = installedRec("clash", "1.0.0", hostAbi, mod("clash-off"));
            InstalledPlugin siteRec = installedRec("clash", "1.0.0", hostAbi, mod("clash-site"));
            siteRec.source = siteA;
            const auto st = [](const PluginCatalogEntry& e, const std::vector<InstalledPlugin>& r,
                               const std::vector<cascade::core::ScannedModule>& s) {
                return PluginRepo::installStateFor(e, r, s);
            };
            CHECK(st(siteE, {officialRec}, {}).kind == cascade::core::InstallStateKind::NotInstalled);
            CHECK(st(officialE, {siteRec}, {}).kind == cascade::core::InstallStateKind::NotInstalled);
            CHECK(st(siteE, {siteRec}, {}).kind == cascade::core::InstallStateKind::UpdateAvailable);
            CHECK(st(officialE, {officialRec}, {}).kind == cascade::core::InstallStateKind::UpdateAvailable);
            // ...and the same through the scan.
            cascade::core::ScannedModule offMod;
            offMod.id = "clash";
            offMod.version = "2.0.0";
            offMod.file = mod("clash-off");
            cascade::core::ScannedModule siteMod = offMod;
            siteMod.source = siteA;
            siteMod.file = mod("clash-site");
            CHECK(st(siteE, {}, {offMod}).kind == cascade::core::InstallStateKind::NotInstalled);
            CHECK(st(officialE, {}, {siteMod}).kind == cascade::core::InstallStateKind::NotInstalled);
            CHECK(st(siteE, {}, {siteMod}).kind == cascade::core::InstallStateKind::Installed);
            // Another site's record is no more this site's than the official one is.
            InstalledPlugin otherRec = siteRec;
            otherRec.source = siteB;
            CHECK(st(siteE, {otherRec}, {}).kind == cascade::core::InstallStateKind::NotInstalled);
        }
        {
            // planUpdates: an installed plugin updates only from its own source.
            PluginCatalogEntry siteE = catEntry("clash", "2.0.0");
            siteE.source = siteA;
            PluginCatalogEntry officialE = catEntry("clash", "3.0.0");
            InstalledPlugin officialRec = installedRec("clash", "1.0.0");
            InstalledPlugin siteRec = installedRec("clash", "1.0.0", hostAbi, mod("clash-site"));
            siteRec.source = siteA;
            // The official copy is installed: a site listing the same id offers it nothing.
            CHECK(PluginRepo::planUpdates({siteE}, {officialRec}).empty());
            // The site's copy is installed: the official catalogue offers it nothing.
            CHECK(PluginRepo::planUpdates({officialE}, {siteRec}).empty());
            // Own source: planned, and the plan carries the source.
            const std::vector<PluginUpdate> mine = PluginRepo::planUpdates({siteE}, {siteRec});
            CHECK(mine.size() == 1u);
            if (mine.size() == 1u) {
                CHECK(mine[0].source == siteA);
                CHECK(mine[0].toVersion == "2.0.0");
            }
            // Both installed, both listed: each updates from its own entry, to its own version.
            const std::vector<PluginCatalogEntry> bothCat = {officialE, siteE};
            const std::vector<PluginUpdate> both =
                PluginRepo::planUpdates(bothCat, {officialRec, siteRec});
            CHECK(both.size() == 2u);
            if (both.size() == 2u) {
                CHECK(both[0].source.empty() && both[0].toVersion == "3.0.0");
                CHECK(both[1].source == siteA && both[1].toVersion == "2.0.0");
            }
        }
        {
            // mergePolicies / policyFor: a site's entry can neither replace nor lift an official
            // plugin's retirement floor, and a site's own floor is its own.
            PluginCatalogEntry officialE = catEntry("clash", "1.0.0");
            officialE.minSupportedVersion = "0.9.0";
            std::vector<CachedPolicy> cached;
            PluginRepo::mergePolicies(cached, {officialE});
            PluginCatalogEntry siteE = catEntry("clash", "9.0.0");
            siteE.source = siteA;
            siteE.minSupportedVersion = "";  // would lift the floor if it replaced by id
            PluginRepo::mergePolicies(cached, {siteE});
            CHECK(cached.size() == 2u);
            CHECK(PluginRepo::policyFor(cached, "clash").minSupportedVersion == "0.9.0");
            CHECK(PluginRepo::policyFor(cached, "", "clash").catalogueVersion == "1.0.0");
            CHECK(PluginRepo::policyFor(cached, siteA, "clash").known);
            CHECK(PluginRepo::policyFor(cached, siteA, "clash").catalogueVersion == "9.0.0");
            CHECK(!PluginRepo::policyFor(cached, siteB, "clash").known);
            // The floor binds the official plugin and not the site's.
            InstalledPlugin officialRec = installedRec("clash", "0.5.0");
            InstalledPlugin siteRec = installedRec("clash", "0.5.0", hostAbi, mod("clash-site"));
            siteRec.source = siteA;
            CHECK(PluginRepo::blockedCount({officialRec}, cached) == 1u);
            CHECK(PluginRepo::blockedCount({siteRec}, cached) == 0u);
            CHECK(PluginRepo::blockedPlugins({officialRec, siteRec}, cached).size() == 1u);
            // A site's own floor retires only that site's plugin.
            PluginCatalogEntry siteFloor = catEntry("only-mine", "5.0.0");
            siteFloor.source = siteA;
            siteFloor.minSupportedVersion = "4.0.0";
            std::vector<CachedPolicy> c2;
            PluginRepo::mergePolicies(c2, {siteFloor});
            InstalledPlugin mineRec = installedRec("only-mine", "3.0.0", hostAbi, mod("only-mine"));
            mineRec.source = siteA;
            InstalledPlugin sameIdOfficial = installedRec("only-mine", "3.0.0", hostAbi, mod("only-off"));
            CHECK(PluginRepo::blockedCount({mineRec}, c2) == 1u);
            CHECK(PluginRepo::blockedCount({sameIdOfficial}, c2) == 0u);
        }
        {
            // The manifest round-trips `source`, reads its absence as official, writes nothing
            // for an official record (its bytes are what they were before sites), and keeps two
            // records of one id from two sources apart.
            InstalledPlugin off = installedRec("clash", "1.0.0", hostAbi, mod("clash-off"));
            InstalledPlugin site = installedRec("clash", "1.0.0", hostAbi, mod("clash-site"));
            site.source = siteA;
            CachedPolicy pOff = policy("clash", "0.9.0", "1.0.0");
            CachedPolicy pSite = policy("clash", "0.1.0", "1.0.0");
            pSite.source = siteA;
            const std::string text = PluginRepo::serialiseManifest({off, site}, {pOff, pSite});
            std::vector<InstalledPlugin> back;
            std::vector<CachedPolicy> backPol;
            std::vector<std::string> notes;
            std::string err;
            CHECK(PluginRepo::parseManifest(text, back, backPol, notes, err));
            CHECK(back.size() == 2u);
            CHECK(backPol.size() == 2u);
            CHECK(notes.empty());
            if (back.size() == 2u && backPol.size() == 2u) {
                CHECK(back[0].source.empty());
                CHECK(back[1].source == siteA);
                CHECK(backPol[0].source.empty() && backPol[0].minSupportedVersion == "0.9.0");
                CHECK(backPol[1].source == siteA && backPol[1].minSupportedVersion == "0.1.0");
            }
            const std::string officialOnly = PluginRepo::serialiseManifest({off}, {pOff});
            CHECK(!contains(officialOnly, "source"));
            // A manifest written before sites existed: no key, official.
            const std::string old = "{\"schemaVersion\":1,\"plugins\":[{\"id\":\"clash\",\"version\":\"1.0.0\","
                                    "\"file\":\"" + mod("clash-off") + "\"}],\"policies\":[{\"id\":\"clash\","
                                    "\"minSupportedVersion\":\"0.5.0\"}]}";
            CHECK(PluginRepo::parseManifest(old, back, backPol, notes, err));
            CHECK(back.size() == 1u && backPol.size() == 1u);
            if (back.size() == 1u && backPol.size() == 1u) {
                CHECK(back[0].source.empty());
                CHECK(backPol[0].source.empty());
            }
            // The same pair twice is a repeat; the same id from another source is not.
            const std::string dup = "{\"schemaVersion\":1,\"plugins\":["
                                    "{\"id\":\"a\",\"version\":\"1\",\"file\":\"" + mod("a1") + "\"},"
                                    "{\"id\":\"a\",\"version\":\"2\",\"file\":\"" + mod("a2") + "\"},"
                                    "{\"id\":\"a\",\"source\":\"" + siteA + "\",\"version\":\"3\",\"file\":\"" +
                                    mod("a3") + "\"}]}";
            notes.clear();
            CHECK(PluginRepo::parseManifest(dup, back, backPol, notes, err));
            CHECK(back.size() == 2u);
            CHECK(notes.size() == 1u);
        }
        {
            // recordInstall upserts by (source, id): an official and a site's record of one id
            // sit side by side, each updated in place, and the site's floor is cached under its
            // own source.
            const fs::path d = tmpDir("site_record");
            PluginCatalogEntry off = catEntry("clash", "1.0.0", CASCADE_PLUGIN_ABI_VERSION, mod("clash-off"));
            PluginCatalogEntry site = catEntry("clash", "7.0.0", CASCADE_PLUGIN_ABI_VERSION, mod("clash-site"));
            site.source = siteA;
            site.minSupportedVersion = "6.0.0";
            std::string err;
            CHECK(PluginRepo::recordInstall(d.string(), off, err));
            CHECK(PluginRepo::recordInstall(d.string(), site, err));
            PluginCatalogEntry site2 = site;
            site2.version = "7.1.0";
            CHECK(PluginRepo::recordInstall(d.string(), site2, err));
            PluginInventory inv;
            std::string lerr;
            (void)PluginRepo::loadInventory(d.string(), inv, lerr);
            CHECK(inv.plugins.size() == 2u);
            if (inv.plugins.size() == 2u) {
                CHECK(inv.plugins[0].source.empty() && inv.plugins[0].version == "1.0.0");
                CHECK(inv.plugins[1].source == siteA && inv.plugins[1].version == "7.1.0");
            }
            CHECK(PluginRepo::policyFor(inv.policies, siteA, "clash").minSupportedVersion == "6.0.0");
            CHECK(PluginRepo::policyFor(inv.policies, "", "clash").minSupportedVersion.empty());
            std::error_code ec;
            fs::remove_all(d, ec);
        }

        // ---- S8: install() re-checks the host lock and the file rule -----------
        {
            // A site's entry whose download url is on another host is refused BEFORE any socket
            // or any directory. The target is a closed local port and the assertion is on
            // install()'s own sentence, which no network error can produce.
            PluginRepo repo;
            PluginCatalogEntry e = makeEntry(mod("hdradio"), "https://127.0.0.1:1/files/" + mod("hdradio"),
                                             kHashA, hostAbi);
            e.id = "hdradio";
            e.source = siteA;
            const fs::path d = tmpDir("site_install_host");
            std::string installedPath, err;
            CHECK(!repo.install(e, d.string(), installedPath, err));
            CHECK(contains(err, "may only download from that site's own host"));
            CHECK(contains(err, "hobbyist.example"));
            CHECK(!contains(err, "127.0.0.1"));
            CHECK(installedPath.empty());
            std::error_code ec;
            CHECK(!fs::exists(d, ec));
            fs::remove_all(d, ec);
        }
        {
            // RULE 11. A site's entry may not write a file the manifest records for another
            // plugin, nor one that is in the folder with no record; its own earlier install is
            // an update and passes this gate (and then meets the closed port, which is the proof
            // that the gate let it through).
            PluginRepo repo;
            const fs::path d = tmpDir("site_install_file");
            fs::create_directories(d);
            PluginCatalogEntry officialOwner = catEntry("official-owner", "1.0.0", hostAbi, mod("owned"));
            std::string err;
            CHECK(PluginRepo::recordInstall(d.string(), officialOwner, err));
            writeText(d / mod("owned"), "official bytes");
            writeText(d / mod("sideloaded"), "somebody's own module");

            const auto siteEntry = [&](const std::string& id, const std::string& file) {
                PluginCatalogEntry e = makeEntry(file, "https://127.0.0.1:1/files/" + file, kHashA, hostAbi);
                e.id = id;
                e.source = "C:\\sites\\index.json";  // a local index: no host lock, only the file rule
                return e;
            };
            std::string installedPath;
            // Another plugin's recorded file.
            CHECK(!repo.install(siteEntry("hdradio", mod("owned")), d.string(), installedPath, err));
            CHECK(contains(err, "belongs to another plugin"));
            CHECK(readAll(d / mod("owned")) == "official bytes");
            // A file with no record at all.
            CHECK(!repo.install(siteEntry("hdradio", mod("sideloaded")), d.string(), installedPath, err));
            CHECK(contains(err, "not recorded as this plugin"));
            CHECK(readAll(d / mod("sideloaded")) == "somebody's own module");
            // Case does not get round it on a case-insensitive file system.
#if defined(_WIN32)
            CHECK(!repo.install(siteEntry("hdradio", mod("OWNED")), d.string(), installedPath, err));
            CHECK(contains(err, "belongs to another plugin"));
#endif
            // A fresh name passes the gate and reaches the (closed) network.
            CHECK(!repo.install(siteEntry("hdradio", mod("fresh")), d.string(), installedPath, err));
            CHECK(!contains(err, "may not replace"));
            // Its own record: an update. The gate lets it through as well.
            PluginCatalogEntry mine = siteEntry("hdradio", mod("hdradio"));
            CHECK(PluginRepo::recordInstall(d.string(), mine, err));
            writeText(d / mod("hdradio"), "hdradio 1");
            CHECK(!repo.install(mine, d.string(), installedPath, err));
            CHECK(!contains(err, "may not replace"));
            // The official entry that names that same file is NOT held to this rule (it is the
            // catalogue the product ships with; the rule is about what a site may overwrite).
            PluginCatalogEntry officialSame = makeEntry(mod("owned"), "https://127.0.0.1:1/files/" + mod("owned"),
                                                       kHashA, hostAbi);
            officialSame.id = "official-owner";
            CHECK(!repo.install(officialSame, d.string(), installedPath, err));
            CHECK(!contains(err, "may not replace"));
            std::error_code ec;
            fs::remove_all(d, ec);
        }
        {
            // fetchSiteIndex refuses http:// before any socket and says why, leaves its outputs
            // empty, and returns promptly when cancelled (against a real black hole).
            PluginRepo repo;
            std::vector<PluginCatalogEntry> out;
            std::vector<std::string> report;
            std::string raw = "stale", err;
            CHECK(!repo.fetchSiteIndex("http://hobbyist.example/i.json", out, raw, report, err));
            CHECK(out.empty() && raw.empty() && report.empty());
            CHECK(contains(err, "non-https"));
            BlackHoleListener hole;
            CHECK(hole.start());
            PluginRepo repo2;
            repo2.cancel();
            const auto t0 = std::chrono::steady_clock::now();
            CHECK(!repo2.fetchSiteIndex(hole.url(), out, raw, report, err));
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            hole.stop();
            CHECK(ms < 1000);
            static_assert(PluginRepo::kMaxSiteIndexBytes == 1024ull * 1024ull, "a site index may be 1 MiB");
        }
        {
            // Through the transport stand-in: a site's index is parsed under the site's cap, its
            // text is kept for the kept copy, a refused document keeps nothing, and a body over
            // the cap is refused with the cap named.
            const std::string good = std::string("{\"schemaVersion\":1,\"plugins\":[{\"id\":\"hdradio\","
                                                 "\"name\":\"HD Radio\",\"version\":\"0.1.0\",\"abiVersion\":") +
                                     abiText() + "}]}";
            std::string body = good;
            PluginRepo::setTransportForTest([&body](const std::string&, std::uint64_t,
                                                    const std::function<bool(const void*, std::size_t)>& sink,
                                                    std::string&) {
                std::size_t at = 0;
                while (at < body.size()) {
                    const std::size_t left = body.size() - at;
                    const std::size_t n = left < 65536u ? left : 65536u;
                    if (!sink(body.data() + at, n)) { return false; }
                    at += n;
                }
                return true;
            });
            PluginRepo repo;
            std::vector<PluginCatalogEntry> out;
            std::vector<std::string> report;
            std::string raw, err;
            CHECK(repo.fetchSiteIndex("https://hobbyist.example/i.json", out, raw, report, err));
            CHECK(out.size() == 1u && out[0].id == "hdradio");
            CHECK(raw == good);
            body = "not json";
            CHECK(!repo.fetchSiteIndex("https://hobbyist.example/i.json", out, raw, report, err));
            CHECK(out.empty() && raw.empty());
            CHECK(contains(err, "not valid JSON"));
            body = good + std::string(static_cast<std::size_t>(PluginRepo::kMaxSiteIndexBytes), ' ');
            CHECK(!repo.fetchSiteIndex("https://hobbyist.example/i.json", out, raw, report, err));
            CHECK(contains(err, "1024 KiB"));
            CHECK(out.empty() && raw.empty());
            PluginRepo::setTransportForTest(nullptr);
        }
    }

    // ---------------------------------------------------------------------
    // Optional live fetch. Off by default: the catalogue repository is
    // private, so a failure here would say nothing about this code.
    // ---------------------------------------------------------------------
    {
        const char* live = std::getenv("CASCADE_TEST_LIVE_CATALOGUE");
        if (live != nullptr && live[0] == '1') {
            PluginRepo repo;
            std::string err;
            const bool ok = repo.fetchIndex(PluginRepo::defaultIndexUrl(), err);
            std::printf("live fetch: %s (%zu entries) %s\n", ok ? "ok" : "failed",
                        repo.entries().size(), err.c_str());
            CHECK(ok);
        } else {
            std::printf(
                "note: live catalogue fetch skipped (set CASCADE_TEST_LIVE_CATALOGUE=1 to "
                "enable)\n");
        }
    }

    // ---------------------------------------------------------------------
    // A RESCAN DOES NOT READ AGAIN WHAT HAS NOT CHANGED (0.99.118, fix lane A1; field logs: the inventory step of a rescan cost 1.2 to 17.6 s of the
    // control thread, all of it re-hashing every installed plugin file). With the memory passed in, a file with the same path, size and last-write
    // time keeps its answer; a file that differs in either is hashed again - and the verdict on it is the new bytes'.
    // ---------------------------------------------------------------------
    {
        const fs::path d = tmpDir("inventory_hash_memory");
        fs::create_directories(d);
        const std::string dir = d.string();
        std::vector<InstalledPlugin> recs;
        for (const char* stem : {"memo_a", "memo_b", "memo_c"}) {
            writeText(d / mod(stem), std::string("the bytes of ") + stem);
            std::string sha, herr;
            CHECK(PluginRepo::sha256File((d / mod(stem)).string(), sha, herr));
            InstalledPlugin r = installedRec(stem, "1.0.0", CASCADE_PLUGIN_ABI_VERSION, mod(stem));
            r.sha256 = sha;
            recs.push_back(r);
        }
        std::string err;
        CHECK(PluginRepo::saveManifest(dir, recs, {}, err));

        PluginRepo::InventoryHashCache memory;
        PluginInventory first;
        CHECK(PluginRepo::loadInventory(dir, first, err, &memory));
        CHECK(memory.hashed == 3u);                 // the first scan reads every file once
        PluginInventory second;
        CHECK(PluginRepo::loadInventory(dir, second, err, &memory));
        CHECK(memory.hashed == 3u);                 // the second reads none
        CHECK(second.plugins.size() == 3u);
        for (const InstalledPlugin& p : second.plugins) { CHECK(!p.digestMismatch); }

        // One file is replaced by different bytes of the SAME length, and its time moves on: it alone is read again, and the verdict is the new bytes'.
        writeText(d / mod("memo_b"), "the bytes of memo_X");
        std::error_code tec;
        fs::last_write_time(d / mod("memo_b"), fs::last_write_time(d / mod("memo_b"), tec) + std::chrono::seconds(30), tec);
        CHECK(!tec);
        PluginInventory third;
        CHECK(PluginRepo::loadInventory(dir, third, err, &memory));
        CHECK(memory.hashed == 4u);
        CHECK(third.plugins.size() == 3u);
        if (third.plugins.size() == 3u) {
            CHECK(!third.plugins[0].digestMismatch);
            CHECK(third.plugins[1].digestMismatch);
            CHECK(!third.plugins[2].digestMismatch);
        }
        // ...and then it is remembered again: nothing more is read.
        PluginInventory fourth;
        CHECK(PluginRepo::loadInventory(dir, fourth, err, &memory));
        CHECK(memory.hashed == 4u);
        CHECK(fourth.plugins.size() == 3u && fourth.plugins[1].digestMismatch);

        // A file of a different SIZE is read again whatever its time says.
        writeText(d / mod("memo_c"), "the bytes of memo_c, and more of them");
        std::string sha, herr;
        CHECK(PluginRepo::sha256File((d / mod("memo_c")).string(), sha, herr));
        PluginInventory fifth;
        CHECK(PluginRepo::loadInventory(dir, fifth, err, &memory));
        CHECK(memory.hashed == 5u);

        // Without the memory (every existing caller) nothing is remembered and every file is read: the old behaviour.
        PluginRepo::InventoryHashCache none;
        PluginInventory plain;
        CHECK(PluginRepo::loadInventory(dir, plain, err));
        CHECK(none.hashed == 0u && none.entries.empty());
        std::error_code ec;
        fs::remove_all(d, ec);
    }

    return testSummary("test_plugin_repo");
}
