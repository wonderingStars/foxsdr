// Tests for the local diagnostics capture: the log ring, the rotating file,
// the module table that makes a captured stack symbolisable, the crash
// signature that groups reports, and the "copy diagnostics" bundle.
//
// The load-bearing ones are easy to get subtly wrong and impossible to notice
// in the field:
//
//   - A ring that keeps the FIRST N lines instead of the LAST N looks
//     perfectly healthy in a report and carries the least useful part of the
//     session. It is asserted by content, not by size.
//   - A build id read from the running image that does not match the build id
//     read from the file on disk would make the whole symbol archive useless
//     while every individual piece still looked correct. Both are read and
//     compared.
//   - A bundle that quietly grows a field breaks the privacy promise in
//     PRIVACY.md. The inventory is compared in BOTH directions, so an added
//     field fails just as loudly as a removed one.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "core/crash_handler.hpp"
#include "core/diag_evidence.hpp"
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/foreign_modules.hpp"
#include "core/frame_timing.hpp"
#include "core/version.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace cascade::core;

namespace {

// PRIVACY.md, parsed - the "A report contains these fields and no others"
// table under "Crash and freeze reports — what they contain", the same
// bundle buildDiagnosticsBundle() writes and the report page's "Attach the
// diagnostics log" checkbox attaches. Unlike the flat single-field-per-row
// tables test_problem_report.cpp and test_feature_request.cpp read, two rows
// here name MORE THAN ONE field at once ("`log-path`, `crash-dir`",
// "`launches`, `crashes`"), and every field name in this table has a hyphen
// in it (`sample-rate`, `device-open`...) - backtickedIdents-style helpers
// elsewhere in this suite reject anything but plain alphanumerics, so this
// one accepts '-' too.
std::vector<std::string> backtickedFieldNames(const std::string& cell) {
    std::vector<std::string> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t a = cell.find('`', pos);
        if (a == std::string::npos) { break; }
        const std::size_t b = cell.find('`', a + 1);
        if (b == std::string::npos) { break; }
        const std::string tok = cell.substr(a + 1, b - a - 1);
        bool ident = !tok.empty();
        for (char c : tok) {
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-') { ident = false; }
        }
        if (ident) { out.push_back(tok); }
        pos = b + 1;
    }
    return out;
}

std::set<std::string> documentedDiagnosticsBundleFields() {
    std::set<std::string> fields;
    std::ifstream in(fs::path(CASCADE_SOURCE_DIR) / "PRIVACY.md", std::ios::binary);
    const std::string doc((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t start = doc.find("A report contains these fields and no others");
    if (start == std::string::npos) { return fields; }
    // Bounded at the prose that follows the table, not the next "## "
    // heading: the SAME section also holds the crash- and hang-report header
    // tables ("A crash report:", "A hang or freeze report:"), a different
    // inventory (crashReportFieldNames()/hangReportFieldNames()) that would
    // otherwise be swept in here too.
    const std::size_t end =
        doc.find("A crash or freeze report written by the application itself", start);
    if (end == std::string::npos) { return fields; }
    const std::string section = doc.substr(start, end - start);

    std::size_t pos = 0;
    while (pos < section.size()) {
        const std::size_t nl = section.find('\n', pos);
        const std::string line =
            section.substr(pos, (nl == std::string::npos) ? std::string::npos : nl - pos);
        pos = (nl == std::string::npos) ? section.size() : nl + 1;
        if (line.rfind("| `", 0) != 0) { continue; }
        const std::size_t bar = line.find('|', 1);
        if (bar == std::string::npos) { continue; }
        for (const std::string& n : backtickedFieldNames(line.substr(1, bar - 1))) {
            fields.insert(n);
        }
    }
    return fields;
}

// A private directory per run. The pid keeps two concurrent test executables
// (ctest runs them in parallel) from colliding on the same fixture, which is
// a failure mode this project has hit before.
fs::path scratchDir(const char* tag) {
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    const fs::path dir =
        base / (std::string("cascade-diag-") + tag + "-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(dir, ec);
    return dir;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// This executable's own path, used as a PE (Windows) or ELF (Linux) whose
// build id must be readable both from the loaded image and from the file on
// disk.
std::string selfExePath() {
#if defined(_WIN32)
    char buf[MAX_PATH] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    return std::string(buf, buf + n);
#else
    char buf[4096] = {};
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    return (n > 0) ? std::string(buf, buf + n) : std::string();
#endif
}

// Something with a known address inside this module, so resolveAddress has a
// target whose module identity the test already knows.
void addressAnchor() { std::printf(""); }

// BOUNDS-SAFE INDEXING, and it is not tidiness. CHECK records and continues,
// so `v.front()` guarded only by a preceding size CHECK is an out-of-bounds
// read in exactly the run that has something to report: the ring comes back
// empty, the size check goes red, and then front() reads past the end and the
// process dies at 0xC0000005 instead of naming the broken expectation. This
// project has already lost a red-phase run to that pattern twice. Returning a
// default-constructed element keeps every assertion below live and failing on
// its own terms.
std::string at(const std::vector<std::string>& v, std::size_t i) {
    return (i < v.size()) ? v[i] : std::string();
}

#if defined(_WIN32)

// A minimal config the REAL binary will load under CASCADE_CONFIG_TEST. Only
// the fields these tests turn on are written; everything else defaults, which
// is what a first-run config looks like anyway.
void writeConfig(const fs::path& p, bool diagnostics, const std::string& iqPath) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << "{\n";
    out << "  \"schemaVersion\": 1,\n";
    out << "  \"diagnosticsEnabled\": " << (diagnostics ? "true" : "false") << ",\n";
    out << "  \"diagnosticsMinidump\": false";
    if (!iqPath.empty()) {
        out << ",\n";
        out << "  \"sourceKind\": \"file\",\n";
        out << "  \"iqFilePath\": \"" << iqPath << "\"";
    }
    out << "\n}\n";
}

// Runs the shipped binary as a bounded run with BOTH the diagnostics tree and
// the config redirected into caller-owned scratch directories, and returns its
// combined output. This is the only way to see main()'s ORDERING: every unit
// test in this file calls configure()/installCrashHandlers() directly and so
// cannot tell whether the application consulted the user's switch before or
// after it created the directories.
std::string runApp(const fs::path& diagDir, const fs::path& cfgPath, int frames) {
    ::SetEnvironmentVariableA("FOXSDR_DIAG_DIR", diagDir.string().c_str());
    ::SetEnvironmentVariableA("CASCADE_CONFIG_TEST", cfgPath.string().c_str());
    const std::string exe = std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
    const std::string cmd = "\"\"" + exe + "\" --frames " + std::to_string(frames) + " 2>&1\"";
    std::string out;
    FILE* p = _popen(cmd.c_str(), "r");
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
    if (p != nullptr) { _pclose(p); }
    ::SetEnvironmentVariableA("FOXSDR_DIAG_DIR", nullptr);
    ::SetEnvironmentVariableA("CASCADE_CONFIG_TEST", nullptr);
    return out;
}

// `git rev-parse --short=12 HEAD` in a given tree, or empty.
std::string gitHeadShort(const std::string& tree) {
    const std::string cmd = "\"\"" + std::string(CASCADE_GIT_EXECUTABLE) + "\" -C \"" + tree +
                            "\" rev-parse --short=12 HEAD 2>nul\"";
    std::string out;
    FILE* p = _popen(cmd.c_str(), "r");
    char buf[256];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
    if (p != nullptr) { _pclose(p); }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) { out.pop_back(); }
    return out;
}

// Is this tree the commit it names? A modified OR untracked-source tree is
// not, which is the whole point of the dirty marker: an engineer told to
// "check out this commit" gets a tree that does not contain the code the
// offsets came from. Same question the generator asks, asked the same way.
std::string gitRead(const std::string& tree, const std::string& args) {
    const std::string cmd = "\"\"" + std::string(CASCADE_GIT_EXECUTABLE) + "\" -C \"" + tree +
                            "\" " + args + " 2>nul\"";
    std::string out;
    FILE* p = _popen(cmd.c_str(), "r");
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
    if (p != nullptr) { _pclose(p); }
    return out;
}

// THE SAME TWO-HALF RULE cmake/git-commit.cmake applies, deliberately spelled
// out here rather than shelling out to the generator: a test that asked the
// implementation what it thinks would agree with it however wrong it was.
//
// Half one is any modified tracked file. Half two is untracked files, but ONLY
// under the paths a build compiles from - because this repository permanently
// carries untracked files that are nobody's mistake (docs/LICENSING.md,
// third_party/tweetnacl/), and counting those marked EVERY build from a
// spotless release commit as dirty. A marker that is always on says nothing.
bool gitTreeDirty(const std::string& tree) {
    if (!gitRead(tree, "status --porcelain --untracked-files=no").empty()) { return true; }
    return !gitRead(tree, "ls-files --others --exclude-standard -- src tests cmake CMakeLists.txt")
                .empty();
}

int runQuiet(const std::string& cmd) {
    const std::string wrapped = "\"" + cmd + " >nul 2>nul\"";
    return std::system(wrapped.c_str());
}

#endif  // _WIN32

}  // namespace

int main() {
    // --- The ring keeps the LAST N lines, not the first N -------------------
    //
    // Written with the file disabled so this block is a pure memory test: the
    // ring's contract does not depend on anything being on disk.
    {
        DiagLog& log = DiagLog::instance();
        log.resetForTest();
        log.configure(std::string(), false);

        const int total = 1000;
        for (int i = 0; i < total; ++i) {
            log.writef("info", "line %d", i);
        }

        const std::vector<std::string> ring = log.ringSnapshot();
        CHECK(ring.size() == static_cast<std::size_t>(DiagLog::kRingLines));
        CHECK(log.linesWritten() == static_cast<std::uint64_t>(total));

        // The decisive pair. A first-N ring passes the size check above and
        // fails both of these.
        const std::size_t n = ring.size();
        const int firstKept = total - DiagLog::kRingLines;
        CHECK(at(ring, 0).find("line " + std::to_string(firstKept)) != std::string::npos);
        CHECK(at(ring, n - 1).find("line " + std::to_string(total - 1)) != std::string::npos);
        CHECK(n >= 2);
        CHECK(at(ring, 0).find("line 0 ") == std::string::npos);

        // ...and the same property through the allocation-free reader the
        // crash path actually uses, because that is a separate piece of code
        // and could keep a different end of the ring.
        std::vector<char> raw(DiagLog::kRingLines * DiagLog::kLineBytes + 1);
        const std::size_t used = log.copyRingRaw(raw.data(), raw.size());
        CHECK(used > 0);
        const std::string flat(raw.data());
        CHECK(flat.find("line 999") != std::string::npos);
        CHECK(flat.find("line 743") == std::string::npos);
        CHECK(flat.find("line 744") != std::string::npos);
    }

    // --- Nothing is written when the feature is off -------------------------
    {
        const fs::path dir = scratchDir("off");
        DiagLog& log = DiagLog::instance();
        log.resetForTest();
        log.configure(dir.string(), false);

        for (int i = 0; i < 200; ++i) { log.writef("info", "should not reach disk %d", i); }

        CHECK(!log.fileEnabled());
        CHECK(log.filePath().empty());
        // Not "the file is empty" - the DIRECTORY must not even exist. A
        // feature that is off leaves no trace it was ever considered.
        CHECK(!fs::exists(dir));
        // The ring still runs: it never leaves the process, and a user who
        // turns diagnostics on mid-session should not have to reproduce the
        // fault before there is anything to look at.
        CHECK(log.ringSnapshot().size() == 200u);
    }

#if defined(_WIN32)
    // --- ...and off means off THROUGH THE REAL BINARY'S START-UP ORDERING ---
    //
    // The block above proves DiagLog obeys its switch. It cannot prove the
    // APPLICATION does, because it calls configure() itself and so says nothing
    // about WHEN main() calls it. That distinction is not academic: arming the
    // on-disk half before the config has been read means a user who opted out
    // gets a log file and an armed crash handler for the whole of start-up -
    // the config load, the GL context, and the LoadLibrary of every third-party
    // plugin, which is the most fault-prone part of the run.
    //
    // So this launches the shipped binary twice with the same poisoned config
    // and only the switch different. The ON run is the positive control:
    // without it, an OFF run that failed to start at all would pass.
    {
        const fs::path root = scratchDir("offapp");
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);

        // A file name that is unmistakably the user's own data, and that
        // contains a number that would read as a frequency in a report.
        const std::string iq = "C:/Users/steve/Recordings/marine-vhf-156800-private.wav";

        // ON: the tree appears, and the log records the session.
        const fs::path onDir = root / "on";
        const fs::path onCfg = root / "on-config.json";
        fs::create_directories(onDir, ec);
        writeConfig(onCfg, true, iq);
        const std::string onOut = runApp(onDir, onCfg, 3);
        std::printf("%s", onOut.c_str());
        CHECK(onOut.find("rendered 3 frames") != std::string::npos);
        const fs::path onLog = onDir / "logs" / "foxsdr.log";
        CHECK(fs::exists(onLog));
        const std::string onText = readFile(onLog);
        CHECK(onText.find("starting") != std::string::npos);

        // THE PRIVACY HALF, on the REAL ring rather than on log lines a test
        // supplied itself. Opening an I/Q file and then moving it is the most
        // ordinary trigger there is, and the failure branch used to log the
        // source's error string - which is "cannot open file: <full path>".
        // Everything that carries the ring carries it: every crash report,
        // every hang report, and the Copy diagnostics bundle.
        CHECK(onText.find("the saved I/Q file did not reopen") !=
              std::string::npos);  // the branch really ran
        CHECK(onText.find("marine-vhf") == std::string::npos);
        CHECK(onText.find("156800") == std::string::npos);
        CHECK(onText.find("Recordings") == std::string::npos);
        CHECK(onText.find(".wav") == std::string::npos);

        // OFF: nothing. Not a log, not an empty directory, not the crashes
        // folder the crash handler creates when it arms.
        const fs::path offDir = root / "off";
        const fs::path offCfg = root / "off-config.json";
        fs::create_directories(offDir, ec);
        writeConfig(offCfg, false, iq);
        const std::string offOut = runApp(offDir, offCfg, 3);
        std::printf("%s", offOut.c_str());
        CHECK(offOut.find("rendered 3 frames") != std::string::npos);
        CHECK(!fs::exists(offDir / "logs"));
        CHECK(!fs::exists(offDir / "crashes"));
        CHECK(fs::is_empty(offDir));

        if (g_checksFailed == 0) { fs::remove_all(root, ec); }
    }
#endif  // _WIN32

    // --- The file, and rotation --------------------------------------------
    {
        const fs::path dir = scratchDir("rotate");
        DiagLog& log = DiagLog::instance();
        log.resetForTest();
        log.configure(dir.string(), true);
        CHECK(log.fileEnabled());
        CHECK(!log.filePath().empty());

        log.write("info", "first line on disk");
        CHECK(log.flushFile(10000));   // (0.99.118: the file is written by the log's own thread; a reader of it asks for the queue to be empty first)
        CHECK(fs::exists(fs::path(log.filePath())));
        CHECK(readFile(fs::path(log.filePath())).find("first line on disk") !=
              std::string::npos);

        // Push past the rotation bound. Each line is padded so the byte count
        // is predictable rather than a function of the loop counter's width.
        const std::string pad(150, 'x');
        const std::size_t needed = DiagLog::kRotateBytes / 150u + 64u;
        for (std::size_t i = 0; i < needed; ++i) {
            log.writef("info", "%s", pad.c_str());
            if (i % 500u == 499u) { CHECK(log.flushFile(60000)); }   // 0.99.118: paced, so the queue (1024 lines) never drops a line this test counts
        }
        CHECK(log.flushFile(60000));

        const fs::path rotated = dir / "foxsdr.1.log";
        CHECK(fs::exists(rotated));
        // The live file must have been TRUNCATED by the rotation, not merely
        // joined by a sibling.
        CHECK(fs::file_size(fs::path(log.filePath())) < DiagLog::kRotateBytes);
        // And the oldest content went to the rotated file, so the history is
        // still there to be read.
        CHECK(readFile(rotated).find("first line on disk") != std::string::npos);

        // HOW MANY FILES ARE KEPT, which is a number the header states and
        // nothing checked. kKeptFiles counts the live file, so three means
        // foxsdr.log, .1 and .2 - about 3 MiB of a user's profile. An
        // off-by-one in the shift loop keeps one more file than promised, and
        // it only appears from the THIRD rotation onwards: the first two leave
        // three files either way.
        for (int rotation = 0; rotation < 2; ++rotation) {
            for (std::size_t i = 0; i < needed; ++i) {
            log.writef("info", "%s", pad.c_str());
            if (i % 500u == 499u) { CHECK(log.flushFile(60000)); }   // 0.99.118: paced, so the queue (1024 lines) never drops a line this test counts
        }
        }
        CHECK(log.flushFile(60000));
        int logFiles = 0;
        std::error_code cec;
        for (const auto& e : fs::directory_iterator(dir, cec)) {
            const std::string leaf = e.path().filename().string();
            if (leaf.rfind("foxsdr", 0) == 0 && e.path().extension() == ".log") { ++logFiles; }
        }
        std::printf("log files kept after three rotations: %d (kKeptFiles %d)\n", logFiles,
                    DiagLog::kKeptFiles);
        CHECK(logFiles == DiagLog::kKeptFiles);
        CHECK(fs::exists(dir / "foxsdr.log"));
        // Derived from the constant rather than spelled out, so raising the
        // bound stays a one-line change instead of a red test that is wrong.
        for (int i = 1; i <= DiagLog::kKeptFiles - 1; ++i) {
            CHECK(fs::exists(dir / ("foxsdr." + std::to_string(i) + ".log")));
        }
        CHECK(!fs::exists(dir / ("foxsdr." + std::to_string(DiagLog::kKeptFiles) + ".log")));

        std::error_code ec;
        fs::remove_all(dir, ec);
    }

    // --- The module table, and the build id that makes it symbolisable ------
    //
    // peBuildId() itself stays Windows-only below: it parses a PE's CodeView
    // RSDS record (see diag_report.hpp's own comment), and there is no such
    // record in an ELF file to parse - this is the one part of the block that
    // really is PE-only, not a gap. Everything else - refreshModuleTable()
    // populating the shared table, resolveAddress() finding this module by an
    // address inside it, and the running image's build id matching an
    // independent read of the same file on disk - has a real Linux
    // implementation now (diag_report.cpp's dl_iterate_phdr +
    // NT_GNU_BUILD_ID path) and is asserted the same way, reading the file
    // independently with `readelf -n` (the same tool
    // tools/archive-symbols-linux.sh and a human both reach for) rather than
    // through a C++ peBuildId() equivalent this header does not expose.
#if defined(_WIN32)
    {
        const int n = refreshModuleTable();
        CHECK(n > 0);
        CHECK(moduleCount() == n);

        DiagModule m;
        std::uintptr_t offset = 0;
        const auto anchor = reinterpret_cast<std::uintptr_t>(&addressAnchor);
        CHECK(resolveAddress(anchor, m, offset));
        const std::string name(m.name);
        CHECK(name.find(".exe") != std::string::npos);
        CHECK(offset < m.size);
        CHECK(m.base != 0);

        // The whole point: the running image's key must be exactly the key
        // the archiver read from the file on disk, or the archive indexes
        // symbols by something no report will ever quote.
        std::string fileId;
        std::string filePdb;
        CHECK(peBuildId(selfExePath(), fileId, filePdb));
        CHECK(!fileId.empty());
        CHECK(fileId == std::string(m.buildId));
        CHECK(filePdb == std::string(m.pdb));
        CHECK(filePdb.size() > 4);
        CHECK(filePdb.find(".pdb") != std::string::npos);
        // 32 GUID hex digits plus an age of at least one digit.
        CHECK(fileId.size() >= 33);
        for (char c : fileId) {
            CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'));
        }

        // A nonsense address belongs to no module and must say so rather than
        // resolving to whichever record happens to be first.
        DiagModule junk;
        std::uintptr_t junkOffset = 0;
        CHECK(!resolveAddress(static_cast<std::uintptr_t>(1), junk, junkOffset));
    }
#else
    {
        const int n = refreshModuleTable();
        CHECK(n > 0);
        CHECK(moduleCount() == n);

        DiagModule m;
        std::uintptr_t offset = 0;
        const auto anchor = reinterpret_cast<std::uintptr_t>(&addressAnchor);
        CHECK(resolveAddress(anchor, m, offset));
        // No ".exe" here - the module is named after this executable's own
        // file name, whatever ELF calls it (dl_iterate_phdr's own main-
        // program entry has an empty dlpi_name, so diag_report.cpp resolves
        // it via /proc/self/exe; a name is asserted, not a suffix that only
        // ever existed on the other platform).
        CHECK(!std::string(m.name).empty());
        CHECK(offset < m.size);
        CHECK(m.base != 0);

        // THE SAME PROPERTY peBuildId() proves on Windows: the running
        // image's key must be exactly the key an independent read of the
        // file on disk produces. `readelf -n` prints the NT_GNU_BUILD_ID
        // note as "Build ID: <hex>".
        std::string fileId;
        {
            const std::string cmd = "readelf -n \"" + selfExePath() + "\" 2>/dev/null";
            FILE* p = popen(cmd.c_str(), "r");
            std::string out;
            if (p != nullptr) {
                char buf[512];
                while (std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
                pclose(p);
            }
            const std::size_t at = out.find("Build ID: ");
            if (at != std::string::npos) {
                std::size_t end = at + 10;
                while (end < out.size() &&
                       std::isxdigit(static_cast<unsigned char>(out[end])) != 0) {
                    ++end;
                }
                fileId = out.substr(at + 10, end - (at + 10));
            }
        }
        CHECK(!fileId.empty());
        CHECK(fileId == std::string(m.buildId));
        // 40 (SHA-1) or 32 (MD5) lowercase hex digits - the two lengths
        // report_reader.hpp's isElfBuildId() accepts, which is what picks the
        // addr2line resolver over dbghelp for a frame carrying this id.
        CHECK(fileId.size() == 40 || fileId.size() == 32);
        for (char c : fileId) {
            CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        }

        DiagModule junk;
        std::uintptr_t junkOffset = 0;
        CHECK(!resolveAddress(static_cast<std::uintptr_t>(1), junk, junkOffset));
    }
#endif

    // --- ...and it is rebuilt when a DEVICE OPEN loads the vendor module ----
    //
    // refreshModuleTable's own header says to call it "after anything that
    // loaded code into this process ... after a device is opened", and for
    // three releases it was called at start-up and when the loaded plugin
    // count changed, and nowhere else. SoapySDR::Device::make() maps the
    // vendor module and its dependencies into THIS process on the open
    // worker, so a radio opened after start-up left rtlsdrSupport.dll,
    // rtlsdr.dll and libusb resolving to nothing: a field report whose device
    // was opened 102 seconds in printed all three as bare addresses, and the
    // one frame that identified the fault had to be recovered by hand.
    //
    // Held statically, against the source that ships. The dynamic version of
    // this test needs a radio plugged into the machine running ctest, which
    // no CI has and most developers do not; what CAN be pinned is that the
    // call is present on the completion path and reached BEFORE
    // finishSoapyOpen, which returns early on a failed open and on one the
    // user has moved on from - both of which loaded the module just the same.
    {
        // In the Engine since stage 3a (pollSourceAsync moved verbatim from
        // app_window.cpp).
        const fs::path src = fs::path(CASCADE_SOURCE_DIR) / "src" / "engine" / "engine.cpp";
        const std::string text = readFile(src);
        CHECK(!text.empty());

        // The open-completion branch, anchored on the wait that resolves it.
        // Named deviceOpenFuture_/finishDeviceOpen since 0.91.0, when the
        // Source section started opening native drivers through the same
        // async path - the branch and the rule it carries are unchanged, and
        // a module refresh matters just as much for a native open (the
        // WinUSB transport and its own code are mapped in on that worker).
        const std::size_t branch = text.find("deviceOpenFuture_.wait_for(kNoWait)");
        const std::size_t finish =
            (branch == std::string::npos) ? std::string::npos
                                          : text.find("finishDeviceOpen(", branch);
        const std::size_t refresh =
            (branch == std::string::npos)
                ? std::string::npos
                : text.find("cascade::core::refreshModuleTable();", branch);
        std::printf("device-open module refresh: branch@%zu refresh@%zu finish@%zu\n", branch,
                    refresh, finish);
        CHECK(branch != std::string::npos);
        CHECK(finish != std::string::npos);
        CHECK(refresh != std::string::npos);
        CHECK(refresh != std::string::npos && finish != std::string::npos && refresh < finish);
    }

    // --- The release binary's symbols are archived under its build id -------
    //
    // This is the one that is fatal if missed: without the PDB that matches
    // this exact link, every offset in every report ever filed against this
    // build is unreadable forever. The archive layout is the symbol-server
    // one, <pdb name>/<build id>/<pdb name>, so the same store can be handed
    // straight to a debugger.
    //
    // peBuildId() and tools/archive-symbols.ps1's PDB layout stay Windows-
    // only below for the reason given at the module-table block above; the
    // Linux half exercises the real equivalent pipeline instead -
    // tools/archive-symbols-linux.sh's POST_BUILD step (CMakeLists.txt),
    // which splits the DWARF with objcopy into
    // symbols/<module>.debug/<build-id>/<module>.debug (the layout
    // report_reader.hpp's SymbolArchive::elfSymbolPath() already looks for)
    // and archives the stripped module itself under
    // symbols/<module>/<build-id>/<module>, plus tools/elf_symmap.py's map
    // beside the split-debug file.
#if defined(_WIN32)
    {
        const fs::path exe = fs::path(CASCADE_APP_BINDIR) / "cascade.exe";
        CHECK(fs::exists(exe));
        std::string id;
        std::string pdb;
        CHECK(peBuildId(exe.string(), id, pdb));
        CHECK(!id.empty());
        const fs::path archived = fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / pdb / id / pdb;
        std::printf("symbol archive lookup: %s\n", archived.string().c_str());
        CHECK(fs::exists(archived));
        // The non-throwing overload, for the same reason as the plugin-style
        // block below: a missing archived PDB is exactly what a regression
        // here looks like, and the throwing overload turns it into a
        // 0xC0000409 fail-fast that names nothing instead of a red check that
        // names the property.
        std::error_code exeSizeEc;
        const std::uintmax_t exeArchivedSize = fs::file_size(archived, exeSizeEc);
        CHECK(!exeSizeEc && exeArchivedSize > 0);

        // ...and the RVA->name map beside it, which is what the crash
        // dashboard's symbolic grouping runs on. A build whose PDB is
        // archived but whose map is not produces reports the server can only
        // group by raw offset - the exact instability (Windows updates moving
        // ntdll, unrelated faults colliding) the map exists to end. The
        // archive script warns-and-continues on export failure, so THIS is
        // where that regression goes red.
        const fs::path symmap = fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / pdb / id / "symmap.json.gz";
        std::printf("symbol map lookup: %s\n", symmap.string().c_str());
        std::error_code mapSizeEc;
        const std::uintmax_t mapSize = fs::file_size(symmap, mapSizeEc);
        CHECK(!mapSizeEc && mapSize > 0);
    }
#else
    {
        const fs::path exe = fs::path(CASCADE_APP_BINDIR) / "cascade";
        CHECK(fs::exists(exe));

        // The build id an INDEPENDENT readelf run reads off the shipped
        // binary - not a value this test could get from trusting its own
        // build's idea of the id, which is exactly the failure mode this
        // whole check exists to catch.
        std::string id;
        {
            const std::string cmd = "readelf -n \"" + exe.string() + "\" 2>/dev/null";
            FILE* p = popen(cmd.c_str(), "r");
            std::string out;
            if (p != nullptr) {
                char buf[512];
                while (std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
                pclose(p);
            }
            const std::size_t at = out.find("Build ID: ");
            if (at != std::string::npos) {
                std::size_t end = at + 10;
                while (end < out.size() &&
                       std::isxdigit(static_cast<unsigned char>(out[end])) != 0) {
                    ++end;
                }
                id = out.substr(at + 10, end - (at + 10));
            }
        }
        CHECK(!id.empty());

        const fs::path archivedModule =
            fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / "cascade" / id / "cascade";
        std::printf("symbol archive lookup: %s\n", archivedModule.string().c_str());
        CHECK(fs::exists(archivedModule));
        std::error_code modSizeEc;
        const std::uintmax_t modSize = fs::file_size(archivedModule, modSizeEc);
        CHECK(!modSizeEc && modSize > 0);

        // The split-debug file - the one with the line tables, and the one
        // report_reader.hpp's elfSymbolPath() prefers.
        const fs::path splitDebug =
            fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / "cascade.debug" / id / "cascade.debug";
        std::printf("split-debug lookup: %s\n", splitDebug.string().c_str());
        std::error_code dbgSizeEc;
        const std::uintmax_t dbgSize = fs::file_size(splitDebug, dbgSizeEc);
        CHECK(!dbgSizeEc && dbgSize > 0);

        // ...and the RVA->name map beside it, same role as the Windows
        // symmap.json.gz above. Checked for MORE than existing and non-empty:
        // it is unzipped and asked to actually resolve a function this build
        // is guaranteed to carry (installCrashHandlers is exported and
        // called across translation units, so no compiler can inline it
        // away) - the property the Windows block above only checks by file
        // size, this can check outright with one interpreter call.
        const fs::path symmap =
            fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / "cascade.debug" / id / "symmap.json.gz";
        std::printf("symbol map lookup: %s\n", symmap.string().c_str());
        std::error_code mapSizeEc;
        const std::uintmax_t mapSize = fs::file_size(symmap, mapSizeEc);
        CHECK(!mapSizeEc && mapSize > 0);

        const std::string resolveCmd =
            "python3 -c \"import gzip,json,sys\n"
            "d = json.load(gzip.open('" +
            symmap.string() +
            "'))\n"
            "sys.exit(0 if any('installCrashHandlers' in f[2] for f in d['functions']) else 1)\"";
        const int resolveRc = std::system(resolveCmd.c_str());
        std::printf("symbol map resolves installCrashHandlers: %s\n",
                    resolveRc == 0 ? "yes" : "no");
        CHECK(resolveRc == 0);
    }
#endif

#if defined(_WIN32)
    // --- The archiver works for a module that is NOT cascade.exe ------------
    //
    // A report's --- modules --- block carries a build id for every loaded
    // plugin DLL, and plugins are third-party code running in-process: they
    // are the module class MOST likely to be the faulting one. The POST_BUILD
    // step in CMakeLists.txt runs for the `cascade` target only, and no plugin
    // is built in this tree, so nothing here can archive one - the plugin
    // repository has to call this script itself. That is only worth
    // documenting if it actually works, so it is run here against a PE that is
    // not cascade.exe (this test binary), into a scratch archive root.
    //
    // The index is asserted at the same time, because it is the file
    // docs/DIAGNOSTICS.md names as the way to map a build id to a release and
    // it was being written with a UTF-8 BOM: row 1 began EF BB BF instead of a
    // date, so every anchored parse silently skipped the oldest entry - the
    // one row that can never be re-derived from a later build.
    {
        const fs::path root = scratchDir("plugarchive");
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root, ec);

        const std::string self = selfExePath();
        std::string id;
        std::string pdb;
        CHECK(peBuildId(self, id, pdb));
        CHECK(!id.empty());

        const std::string script = std::string(CASCADE_SOURCE_DIR) + "/tools/archive-symbols.ps1";
        const std::string cmd = "powershell -NoProfile -ExecutionPolicy Bypass -File \"" +
                                script + "\" -Binary \"" + self + "\" -ArchiveRoot \"" +
                                root.string() + "\" -Version \"0.61.0\" -Commit \"" +
                                std::string(cascade::gitCommit()) + "\"";
        CHECK(runQuiet(cmd) == 0);

        const fs::path archived = root / pdb / id / pdb;
        std::printf("plugin-style archive lookup: %s\n", archived.string().c_str());
        CHECK(fs::exists(archived));
        // The non-throwing overload deliberately: the throwing one turns a
        // missing file - which is exactly what a regression here looks like -
        // into a 0xC0000409 fail-fast that names nothing, instead of a red
        // check that names the property. Found doing the break-it pass on this
        // very test.
        std::error_code sizeEc;
        const std::uintmax_t archivedSize = fs::file_size(archived, sizeEc);
        CHECK(!sizeEc && archivedSize > 0);

        // The exporter must work for a module that is not cascade.exe too -
        // a faulting PLUGIN frame is exactly as much in need of a name as one
        // of ours. Same non-throwing pattern: a missing map is the regression
        // this red check names.
        const fs::path symmap = root / pdb / id / "symmap.json.gz";
        std::error_code mapEc;
        const std::uintmax_t mapSize = fs::file_size(symmap, mapEc);
        CHECK(!mapEc && mapSize > 0);

        // THE INDEX, BYTE BY BYTE AT THE FRONT. A BOM here is invisible in
        // every editor and fatal to `grep "^2026"`.
        const fs::path index = root / "index.txt";
        CHECK(fs::exists(index));
        const std::string text = readFile(index);
        CHECK(text.size() > 40);
        // Bounds-safe, for the same reason: an empty index must fail the
        // checks below rather than read past the end of the string.
        const auto byteAt = [&text](std::size_t i) -> unsigned char {
            return (i < text.size()) ? static_cast<unsigned char>(text[i]) : 0u;
        };
        std::printf("index first bytes: %02X %02X %02X\n", byteAt(0), byteAt(1), byteAt(2));
        CHECK(byteAt(0) != 0xEFu);
        CHECK(byteAt(0) >= '0' && byteAt(0) <= '9');

        // ...and the row is usable: six tab-separated columns, none of them
        // empty. Four rows in the real index carried an empty or placeholder
        // commit column, which is the difference between "this build id is
        // release X" and a dead end.
        std::vector<std::string> cols;
        std::size_t at = 0;
        const std::size_t eol = text.find('\n');
        const std::string row = text.substr(0, (eol == std::string::npos) ? text.size() : eol);
        while (at <= row.size()) {
            const std::size_t tab = row.find('\t', at);
            const std::size_t end = (tab == std::string::npos) ? row.size() : tab;
            std::string col = row.substr(at, end - at);
            while (!col.empty() && (col.back() == '\r')) { col.pop_back(); }
            cols.push_back(col);
            if (tab == std::string::npos) { break; }
            at = tab + 1;
        }
        std::printf("index row has %zu columns\n", cols.size());
        CHECK(cols.size() == 6u);
        for (const std::string& c : cols) { CHECK(!c.empty()); }
        // The module archived is this test binary, not the application: the
        // point of the exercise.
        CHECK(cols.size() == 6u && cols[1].find("test_diagnostics") != std::string::npos);
        CHECK(cols.size() == 6u && cols[3] == std::string(cascade::gitCommit()));
        CHECK(cols.size() == 6u && cols[4] == id);

        if (g_checksFailed == 0) { fs::remove_all(root, ec); }
    }

    // --- THE LIVE INDEX, not a scratch one the script just created ----------
    //
    // The block above proves the script WRITES a good index into an empty
    // archive root. That is structurally blind to the defect it was written
    // for: the file that was actually broken is the accumulated one in
    // symbols\, and the copy on nas:/volume1/foxsdr-symbols that
    // docs/DIAGNOSTICS.md calls the copy which must outlive this machine. A
    // freshly created index cannot carry a historical bad row, so both real
    // files could be BOM-ed and stuffed with empty commit columns with this
    // suite entirely green - and one of them was, for the whole time the
    // scratch-root check existed.
    //
    // So every row of the real archive index is read here. It is skipped, with
    // a printed reason rather than silently, when the archive does not exist
    // (a fresh clone that has not built yet, or a build whose POST_BUILD step
    // was not run) - a missing archive is a different fault, asserted by the
    // cascade.exe block above.
    {
        const fs::path liveIndex = fs::path(CASCADE_SYMBOL_ARCHIVE_DIR) / "index.txt";
        std::printf("live symbol index: %s\n", liveIndex.string().c_str());
        std::error_code liveEc;
        if (!fs::exists(liveIndex, liveEc)) {
            std::printf("live index absent - nothing archived on this machine yet\n");
        } else {
            const std::string text = readFile(liveIndex);
            CHECK(text.size() > 40);
            const auto byteAt = [&text](std::size_t i) -> unsigned char {
                return (i < text.size()) ? static_cast<unsigned char>(text[i]) : 0u;
            };
            std::printf("live index first bytes: %02X %02X %02X\n",
                        byteAt(0), byteAt(1), byteAt(2));
            // EF BB BF is the UTF-8 BOM. It is invisible in every editor and
            // it makes `grep "^2026"` skip row 1 - the one row that can never
            // be re-derived from a later build.
            CHECK(byteAt(0) != 0xEFu);
            CHECK(byteAt(0) >= '0' && byteAt(0) <= '9');

            // ...and every row is usable: six tab-separated columns, none of
            // them empty, each starting with a date. Four rows in this file
            // carried an empty or `test123` commit column, which is the
            // difference between "this build id is release X" and a dead end.
            std::size_t rows = 0;
            std::size_t badRows = 0;
            std::size_t pos = 0;
            while (pos < text.size()) {
                std::size_t eol = text.find('\n', pos);
                std::string row = text.substr(pos, (eol == std::string::npos)
                                                       ? std::string::npos
                                                       : (eol - pos));
                pos = (eol == std::string::npos) ? text.size() : (eol + 1);
                while (!row.empty() && (row.back() == '\r')) { row.pop_back(); }
                if (row.empty()) { continue; }
                ++rows;

                std::vector<std::string> cols;
                std::size_t at = 0;
                while (true) {
                    const std::size_t tab = row.find('\t', at);
                    const std::size_t end = (tab == std::string::npos) ? row.size() : tab;
                    cols.push_back(row.substr(at, end - at));
                    if (tab == std::string::npos) { break; }
                    at = tab + 1;
                }

                bool ok = (cols.size() == 6u);
                if (ok) {
                    for (const std::string& c : cols) {
                        if (c.empty()) { ok = false; }
                    }
                }
                // An anchored parse is how the docs tell a reader to use this
                // file, so a row that such a parse would drop is a bad row
                // whatever else is right about it.
                if (ok && !(row[0] >= '0' && row[0] <= '9')) { ok = false; }
                if (!ok) {
                    ++badRows;
                    std::printf("live index bad row %zu (%zu columns): %s\n",
                                rows, cols.size(), row.c_str());
                }
            }
            std::printf("live index: %zu rows, %zu bad\n", rows, badRows);
            CHECK(rows > 0);
            CHECK(badRows == 0);
        }
    }

    // --- The commit a report quotes is THIS build's, not an older one --------
    //
    // A version names a release; only the commit names a build, and the whole
    // point of carrying it is that an engineer can check out the exact tree the
    // offsets were produced from. A commit read once at CMake CONFIGURE time
    // does not do that: CMake re-configures when CMakeLists.txt changes, not
    // when HEAD moves, so every build after the next commit quotes the PREVIOUS
    // one. That is worse than "unknown", because it sends the reader to a tree
    // that exists and is wrong.
    {
        const std::string head = gitHeadShort(CASCADE_SOURCE_DIR);
        std::printf("git HEAD now: %s, binary says: %s\n", head.c_str(), cascade::gitCommit());
        // Only meaningful in a git checkout; a source tarball legitimately
        // reports "unknown", and that is stated rather than asserted away.
        if (!head.empty()) {
            // AND THE TREE, not just the commit. A bare SHA from a modified
            // tree is the same failure as a stale SHA: it names a tree that
            // exists and is not the one the offsets came from. Measured on
            // this repository - the binary said 5ba13f6d0c86 while `git
            // status` listed 32 entries including the entire diagnostics
            // feature. The expected value is derived from the tree's ACTUAL
            // state, so this asserts the marker appears when it should and,
            // just as importantly, does not appear when it should not.
            const bool dirty = gitTreeDirty(CASCADE_SOURCE_DIR);
            const std::string expect = dirty ? (head + "-dirty") : head;
            std::printf("tree is %s, so the commit field must read %s\n",
                        dirty ? "MODIFIED" : "clean", expect.c_str());
            CHECK(std::string(cascade::gitCommit()) == expect);
        } else {
            std::printf("not a git checkout: commit freshness not asserted\n");
            CHECK(std::string(cascade::gitCommit()) == std::string("unknown"));
        }

        // THE MECHANISM, tested where it can actually be made to fail: the
        // generator is run twice against a scratch repository whose HEAD moves
        // between the runs, with no configure step in between. A generator that
        // caches, or that is only ever run at configure time, produces the same
        // answer twice.
        const fs::path repo = scratchDir("gitrepo");
        std::error_code ec;
        fs::remove_all(repo, ec);
        fs::create_directories(repo, ec);
        const std::string q = "\"" + repo.string() + "\"";
        const std::string git = "\"" + std::string(CASCADE_GIT_EXECUTABLE) + "\"";
        const std::string id = " -c user.email=t@example.invalid -c user.name=t ";
        CHECK(runQuiet(git + " init -q " + q) == 0);
        CHECK(runQuiet(git + " -C " + q + id + "commit -q --allow-empty -m one") == 0);

        // The generated headers go OUTSIDE the repository. They used to be
        // written into it, which made the tree untracked-dirty from the first
        // run onwards - harmless while only the SHA was asserted, and fatal to
        // the dirty-marker assertions below, which need a genuinely clean tree
        // to prove the marker is ABSENT when it should be.
        const fs::path outDir = scratchDir("gitgen");
        fs::remove_all(outDir, ec);
        fs::create_directories(outDir, ec);
        const fs::path out1 = outDir / "one.h";
        const fs::path out2 = outDir / "two.h";
        const std::string script = std::string(CASCADE_SOURCE_DIR) + "/cmake/git-commit.cmake";
        const std::string gen = "\"" + std::string(CASCADE_CMAKE_COMMAND) + "\" -DGIT=" + git +
                                " -DTREE=" + q + " -DOUT=";
        CHECK(runQuiet(gen + "\"" + out1.string() + "\" -P \"" + script + "\"") == 0);
        const std::string first = gitHeadShort(repo.string());
        CHECK(!first.empty());
        CHECK(readFile(out1).find(first) != std::string::npos);

        // HEAD moves. Nothing else does.
        CHECK(runQuiet(git + " -C " + q + id + "commit -q --allow-empty -m two") == 0);
        const std::string second = gitHeadShort(repo.string());
        CHECK(!second.empty());
        CHECK(second != first);

        CHECK(runQuiet(gen + "\"" + out2.string() + "\" -P \"" + script + "\"") == 0);
        const std::string text2 = readFile(out2);
        std::printf("generator: %s then %s\n", first.c_str(), second.c_str());
        CHECK(text2.find(second) != std::string::npos);
        CHECK(text2.find(first) == std::string::npos);

        // THE DIRTY MARKER. "commit: names the exact tree to check out" is a
        // sentence in docs/DIAGNOSTICS.md and it was false: a bare SHA from a
        // modified tree sends the reader to a tree that exists and does not
        // contain the code the offsets came from - the same failure as the
        // stale SHA above, and worse than "unknown" for the same reason.
        // build-nightly.ps1 appends ".dirty" to the VERSION, but a
        // hand-compiled installer never goes near that script.
        //
        // Both arms, because a marker that is always on is no marker at all:
        // the two runs above were made against a CLEAN tree and must carry no
        // marker.
        const std::string text1 = readFile(out1);
        CHECK(text1.find("-dirty") == std::string::npos);
        CHECK(text2.find("-dirty") == std::string::npos);

        // An UNTRACKED source file. It is exactly as absent from the
        // checked-out tree as a modified one, and on this project most of the
        // diagnostics feature was untracked at the moment the binary was
        // reporting a bare SHA - so `git diff --quiet` would have missed it.
        // It must sit where a build COMPILES FROM. That is the whole rule: an
        // untracked .cpp under src/ enters the binary, so the SHA no longer
        // describes what was built.
        const fs::path out3 = outDir / "three.h";
        fs::create_directories(repo / "src" / "core");
        {
            std::ofstream extra(repo / "src" / "core" / "extra.cpp",
                                std::ios::binary | std::ios::trunc);
            extra << "// not committed\n";
        }
        CHECK(runQuiet(gen + "\"" + out3.string() + "\" -P \"" + script + "\"") == 0);
        const std::string text3 = readFile(out3);
        std::printf("untracked source present, generator says: %s", text3.c_str());
        CHECK(text3.find(second + "-dirty") != std::string::npos);

        // ...AND THE OTHER HALF OF THAT RULE, which is the one a spotless
        // release build depends on: an untracked file OUTSIDE those paths must
        // NOT mark the tree. This repository permanently carries
        // docs/LICENSING.md and third_party/tweetnacl/, and when every
        // untracked path counted, every release build recorded "-dirty" - a
        // marker that is always on, which a reader correctly learns to ignore.
        const fs::path out3b = outDir / "three_b.h";
        fs::remove(repo / "src" / "core" / "extra.cpp");
        fs::create_directories(repo / "docs");
        {
            std::ofstream note(repo / "docs" / "NOTE.md", std::ios::binary | std::ios::trunc);
            note << "not committed, and not compiled\n";
        }
        CHECK(runQuiet(gen + "\"" + out3b.string() + "\" -P \"" + script + "\"") == 0);
        const std::string text3b = readFile(out3b);
        std::printf("untracked NON-source present, generator says: %s", text3b.c_str());
        CHECK(text3b.find("-dirty") == std::string::npos);
        CHECK(text3b.find(second) != std::string::npos);
        fs::remove(repo / "docs" / "NOTE.md");
        {
            std::ofstream extra(repo / "src" / "core" / "extra.cpp",
                                std::ios::binary | std::ios::trunc);
            extra << "// not committed\n";
        }

        // ...and a TRACKED modification, once that file is committed. HEAD
        // moves again here, so the SHA is re-read as well.
        const fs::path out4 = outDir / "four.h";
        CHECK(runQuiet(git + " -C " + q + id + "add src/core/extra.cpp") == 0);
        CHECK(runQuiet(git + " -C " + q + id + "commit -q -m three") == 0);
        const std::string third = gitHeadShort(repo.string());
        CHECK(!third.empty());
        CHECK(third != second);
        {
            std::ofstream extra(repo / "src" / "core" / "extra.cpp",
                                std::ios::binary | std::ios::trunc);
            extra << "// committed, then edited\n";
        }
        CHECK(runQuiet(gen + "\"" + out4.string() + "\" -P \"" + script + "\"") == 0);
        const std::string text4 = readFile(out4);
        std::printf("tracked edit present, generator says: %s", text4.c_str());
        CHECK(text4.find(third + "-dirty") != std::string::npos);

        if (g_checksFailed == 0) {
            fs::remove_all(repo, ec);
            fs::remove_all(outDir, ec);
        }
    }
#endif  // _WIN32

    // --- The crash signature groups by fault, not by run --------------------
    {
        const std::string a = crashSignature(0xC0000005ul, "SoapyUHD.dll", 0x1a2b);
        const std::string b = crashSignature(0xC0000005ul, "SoapyUHD.dll", 0x1a2b);
        const std::string c = crashSignature(0xC0000005ul, "SoapyUHD.dll", 0x1a2c);
        const std::string d = crashSignature(0xC0000094ul, "SoapyUHD.dll", 0x1a2b);
        const std::string e = crashSignature(0xC0000005ul, "cascade.exe", 0x1a2b);
        CHECK(!a.empty());
        CHECK(a == b);   // two runs of the same fault group together
        CHECK(a != c);   // a different offset is a different bug
        CHECK(a != d);   // a different exception kind is a different bug
        CHECK(a != e);   // a different module is a different bug
    }

    // --- The bundle carries exactly the fields PRIVACY.md documents ---------
    {
        DiagContext ctx;
        ctx.version = "0.61.0";
        ctx.commit = "abcdef123456";
        ctx.os = "Windows 10.0.22631";
        ctx.arch = "x64";
        ctx.mode = "WFM";
        ctx.sourceKind = "soapy";
        ctx.sampleRateHz = 2400000.0;
        ctx.deviceOpen = true;
        ctx.sdrModel = "uhd b200";
        ctx.ppm = "+1.5 by retuning";
        // THE OTHER SOFTWARE'S DLLs (0.99.69): file names, as the watch hands them over.
        ctx.foreignModules = "NahimicOSD.dll, RTSSHooks64.dll";
        ctx.plugins.push_back("ADS-B 1.1.0");
        ctx.plugins.push_back("AIS 1.0.0");
        // THE SOUND PATH (0.99.61): the four facts a "no audio from my
        // speakers" report turned on and the bundle did not carry.
        ctx.audio.known = true;
        ctx.audio.everOpened = true;
        ctx.audio.alive = true;
        ctx.audio.channels = 2;
        ctx.audio.hostApi = "MME";
        ctx.audio.volumePercent = 80;
        ctx.audio.mutedByUser = true;
        ctx.audio.squelchDb = -50.0;
        ctx.audio.squelchOpen = false;
        ctx.audio.signalDb = -63.4;

        DiagBundleInput in;
        in.contextBlock = renderDiagContext(ctx);
        in.logLines.push_back("2026-08-24 10:00:00 info source opened");
        in.logLines.push_back("2026-08-24 10:00:01 warn audio stream reopened");
        in.logPath = "C:/Users/x/AppData/Local/FoxSDR/logs/foxsdr.log";
        in.crashDir = "C:/Users/x/AppData/Local/FoxSDR/crashes";
        in.lastRunUnclean = true;
        in.launches = 12;
        in.crashes = 1;
        in.logLinesTotal = 4011;
        in.sdrPlayService = "stopped, manual start (SDRplayAPIService)";
        in.ringDroppedSamples = 324608;
        in.sourceSamplesRead = 2400000000ULL;
        in.ringCapacitySamples = 1048576;
        in.ringCapacityMs = 262.144;
        in.ringHighWaterSamples = 645000;   // 61.5 % of the ring: printed whole, 61
        in.dspBlockLongestMs = 4.04;

        // THE BUNDLE AS THE WINDOW MAKES IT (0.99.64): the builder's text with the
        // slow-frame line added by the function AppWindow::currentDiagnosticsBundle
        // calls (core/frame_timing.hpp). Its field is inventoried by
        // frameBundleFieldNames(), not by bundleFieldNames() - the report format
        // that owns the latter was being changed elsewhere - and the comparisons
        // below take the UNION of the two lists.
        SlowFrameCounts slowFrames;
        slowFrames.count[static_cast<int>(FrameScope::Recorder)][0] = 2;
        slowFrames.count[static_cast<int>(FrameScope::PluginsReload)][1] = 1;
        const std::string builderBundle = buildDiagnosticsBundle(in);
        // AND THE TWO EVIDENCE LINES (stub campaign B14, core/diag_evidence.hpp), added after the slow-frame line by the same function-after-the-builder arrangement and
        // inventoried by evidenceBundleFieldNames() - the union below takes it too.
        const std::string bundle =
            withEvidenceFields(withSlowFramesField(builderBundle, slowFramesText(slowFrames)), "FEDCBA9876543210 hang, 0123456789ABCDEF stall", "audio 1, ringdrop 3");
        CHECK(!bundle.empty());
        CHECK(bundle.find("\nrecent-faults: FEDCBA9876543210 hang, 0123456789ABCDEF stall\n") != std::string::npos);
        CHECK(bundle.find("\nrecovered: audio 1, ringdrop 3\n") != std::string::npos);
        // Inside the header block, before the log, and after the slow-frame line: the order the function documents.
        CHECK(bundle.find("\nrecent-faults: ") < bundle.find("--- log ---"));
        CHECK(bundle.find("\nslow-frames: ") < bundle.find("\nrecent-faults: "));
        CHECK(bundle.find("\nrecent-faults: ") < bundle.find("\nrecovered: "));
        // The builder itself knows nothing of them.
        CHECK(builderBundle.find("recent-faults") == std::string::npos && builderBundle.find("recovered") == std::string::npos);
        // The line, by value, in the exact form the inventory parses, and inside
        // the header block - before the log, where the other lines are.
        CHECK(bundle.find("\nslow-frames: recorder 2/0/0, plugins-reload 0/1/0\n") !=
              std::string::npos);
        CHECK(bundle.find("\nslow-frames: ") < bundle.find("--- log ---"));
        // A session with none says so rather than leaving the line out.
        CHECK(withSlowFramesField(builderBundle, slowFramesText(SlowFrameCounts{}))
                  .find("\nslow-frames: none\n") != std::string::npos);
        // The builder itself knows nothing of it: the line is not in the context
        // block a crash report is written from.
        CHECK(builderBundle.find("slow-frames") == std::string::npos);
        // THE SDRPLAY SERVICE LINE (0.99.55), by value: the one fact a
        // "my RSP will not open" report needs first, pinned in the exact
        // "name: value" form the inventory below parses.
        CHECK(bundle.find("\nsdrplay-service: stopped, manual start (SDRplayAPIService)\n") !=
              std::string::npos);
        // THE PIPELINE RING'S SESSION (0.99.86, GitHub issue 6), by value: what the
        // ring had no room for, of what the source read, and the share.
        CHECK(bundle.find("\ndsp-dropped: 324608 of 2400000000 samples (0.01%)\n") !=
              std::string::npos);
        // A session that read nothing has no share to give, and says the counts.
        CHECK(buildDiagnosticsBundle(DiagBundleInput{}).find("\ndsp-dropped: 0 of 0 samples\n") !=
              std::string::npos);
        // THE RING ITSELF (GitHub issue 6, the 0.99.90 report), by value: depth in
        // samples and milliseconds, the high water as a whole share, the longest DSP
        // block to a tenth of a millisecond - and "(none)" before a ring exists.
        CHECK(bundle.find("\ndsp-ring: 1048576 samples (262 ms), high water 61%, longest DSP block 4.0 ms\n") !=
              std::string::npos);
        CHECK(buildDiagnosticsBundle(DiagBundleInput{}).find("\ndsp-ring: (none)\n") != std::string::npos);

        // THE OTHER SOFTWARE'S DLLs (0.99.69), by value, in the exact "name: value" form the
        // inventory parses, inside the header block and BEFORE the plugin list (the one part
        // of the block that is cut when it overruns its buffer).
        CHECK(bundle.find("\nforeign-modules: NahimicOSD.dll, RTSSHooks64.dll\n") != std::string::npos);
        CHECK(bundle.find("\nforeign-modules: ") < bundle.find("\nplugin: "));
        CHECK(bundle.find("\nforeign-modules: ") < bundle.find("--- log ---"));

        // Everything the docs promise is present, by value not just by label.
        CHECK(bundle.find("version: 0.61.0") != std::string::npos);
        CHECK(bundle.find("commit: abcdef123456") != std::string::npos);
        CHECK(bundle.find("plugin: ADS-B 1.1.0") != std::string::npos);
        CHECK(bundle.find("plugin: AIS 1.0.0") != std::string::npos);
        CHECK(bundle.find("sdr-model: uhd b200") != std::string::npos);
        CHECK(bundle.find("ppm: +1.5 by retuning") != std::string::npos);
        CHECK(bundle.find("last-run-unclean: yes") != std::string::npos);
        CHECK(bundle.find("audio stream reopened") != std::string::npos);
        CHECK(bundle.find("log-lines-total: 4011") != std::string::npos);
        // The sound path, by value, in the exact "name: value" form the
        // inventory below parses. None of these is a frequency, a device's
        // name or anything the person listened to: a driver model, a count, a
        // percentage, who muted it, and a threshold against a level.
        CHECK(bundle.find("\naudio-output: open, MME, 2 channels\n") != std::string::npos);
        CHECK(bundle.find("\nvolume: 80%\n") != std::string::npos);
        CHECK(bundle.find("\naudio-muted: you\n") != std::string::npos);
        CHECK(bundle.find("\nsquelch: -50 dB, closed (signal -63 dB)\n") != std::string::npos);

        // THE INVENTORY, both directions. Collect every "name: " label in the
        // header block and compare it with the declared list as a set: an
        // added field fails here, and so does a field the documentation
        // claims but the bundle stopped emitting.
        std::set<std::string> declared(bundleFieldNames().begin(), bundleFieldNames().end());
        CHECK(!declared.empty());
        for (const std::string& n : frameBundleFieldNames()) { declared.insert(n); }
        for (const std::string& n : evidenceBundleFieldNames()) { declared.insert(n); }
        CHECK(declared.count("slow-frames") == 1);
        CHECK(declared.count("recent-faults") == 1 && declared.count("recovered") == 1);
        std::set<std::string> emitted;
        std::size_t pos = 0;
        const std::size_t logStart = bundle.find("--- log ---");
        CHECK(logStart != std::string::npos);
        while (pos < logStart) {
            const std::size_t eol = bundle.find('\n', pos);
            const std::size_t end = (eol == std::string::npos) ? bundle.size() : eol;
            const std::string line = bundle.substr(pos, end - pos);
            const std::size_t colon = line.find(": ");
            const bool isField = colon != std::string::npos && colon > 0 &&
                                 line.compare(0, 3, "---") != 0;
            emitted.insert(isField ? line.substr(0, colon) : std::string("(header)"));
            pos = end + 1;
        }
        emitted.erase("(header)");
        CHECK(emitted == declared);

        // ...and PRIVACY.md's "A report contains these fields and no others"
        // table names exactly the same set - the documentation-level half of
        // the inventory the code-level check above does not touch.
        const std::set<std::string> documented = documentedDiagnosticsBundleFields();
        CHECK(!documented.empty());
        CHECK(documented == declared);

        // The negative half of the privacy promise: a bundle is a support
        // artefact, not a listening record.
        CHECK(bundle.find("Hz\n") == std::string::npos);
        CHECK(bundle.find("centre") == std::string::npos);
        CHECK(bundle.find("center") == std::string::npos);
        CHECK(bundle.find("bookmark") == std::string::npos);
    }

    // --- The update channel is one of two words, or says it is not recorded -----------
    // (field-early-warning) `stable` or `beta`, as the Updates section's setting names them: a
    // report from a beta copy is read against the beta copies' own crash rate. A process that
    // never filled it in says `(not recorded)`, and so does any other value - a path, a
    // sentence, a different spelling is never carried.
    {
        auto block = [](const std::string& v) {
            DiagContext ctx;
            ctx.updateChannel = v;
            setDiagContext(ctx);
            return diagContextBlock();
        };
        auto has = [](const std::string& b, const char* line) {
            return b.find(std::string("\n") + line + "\n") != std::string::npos;
        };
        {
            DiagContext fresh;
            setDiagContext(fresh);
            CHECK(has("\n" + diagContextBlock(), "update-channel: (not recorded)"));
        }
        CHECK(has("\n" + block("stable"), "update-channel: stable"));
        CHECK(has("\n" + block("beta"), "update-channel: beta"));
        for (const char* bad : {"Beta", "BETA", "nightly", "beta ", "", "C:\\Users\\steve\\x",
                                "beta; tuned to 145.500 MHz", "stable\nvolume: 100"}) {
            const std::string b = block(bad);
            if (!has("\n" + b, "update-channel: (not recorded)")) {
                std::printf("FAIL update channel \"%s\" was carried\n", bad);
            }
            CHECK(has("\n" + b, "update-channel: (not recorded)"));
            CHECK(b.find("tuned") == std::string::npos);
        }
        // Ahead of the plugin list, which is the part a full buffer cuts.
        const std::string b = block("beta");
        CHECK(b.find("\nupdate-channel: ") < b.find("\nplugin: "));
        setDiagContext(DiagContext{});
    }

    // --- The other software's DLLs say every state they can be in (0.99.69) -------
    // A process that never looked says `(not recorded)`, the first moments of a run say
    // `(not scanned yet)`, Linux says `(not applicable)`, none foreign is `(none)`, and
    // a value that is not a list of plain file names - a path, a sentence - is never
    // carried: the line says `(not recorded)` in its place.
    {
        auto block = [](const std::string& v) {
            DiagContext ctx;
            ctx.foreignModules = v;
            setDiagContext(ctx);
            return diagContextBlock();
        };
        auto has = [](const std::string& b, const char* line) {
            return b.find(std::string("\n") + line + "\n") != std::string::npos;
        };
        {
            DiagContext fresh;  // the default: nothing filled it in
            setDiagContext(fresh);
            CHECK(has("\n" + diagContextBlock(), "foreign-modules: (not recorded)"));
        }
        CHECK(has("\n" + block("(not scanned yet)"), "foreign-modules: (not scanned yet)"));
        CHECK(has("\n" + block("(not applicable)"), "foreign-modules: (not applicable)"));
        CHECK(has("\n" + block("(none)"), "foreign-modules: (none)"));
        CHECK(has("\n" + block("a.dll, b.dll, +3 more"), "foreign-modules: a.dll, b.dll, +3 more"));
        CHECK(has("\n" + block("C:\\Users\\steve\\evil.dll"), "foreign-modules: (not recorded)"));
        CHECK(has("\n" + block("this is not a list: at all"), "foreign-modules: (not recorded)"));
        CHECK(block("C:\\Users\\steve\\evil.dll").find("evil") == std::string::npos);
        // A list with one bad name keeps the good one, and only that.
        CHECK(has("\n" + block("C:\\x\\evil.dll, good.dll"), "foreign-modules: good.dll"));
        // The line is in the block ahead of the plugin list, which is what a full buffer cuts.
        {
            DiagContext c;
            c.foreignModules = "a.dll";
            for (int i = 0; i < 32; ++i) { c.plugins.push_back("A plugin with a fairly long name " + std::to_string(i) + " 1.0.0"); }
            setDiagContext(c);
            const std::string b = diagContextBlock();
            CHECK(b.find("foreign-modules: a.dll") != std::string::npos);
            CHECK(b.find("foreign-modules: ") < b.find("plugin: "));
        }
        // The widest the list gets, with the plugin list at its longest: still whole.
        {
            std::vector<std::string> names;
            for (int i = 0; i < 60; ++i) { names.push_back("Overlay" + std::to_string(100 + i) + "xxxxxxxxxxxxxxxxxx.dll"); }
            DiagContext c;
            c.foreignModules = foreignFieldText(names);
            for (int i = 0; i < 32; ++i) { c.plugins.push_back("A plugin with a fairly long name " + std::to_string(i) + " 1.0.0"); }
            setDiagContext(c);
            const std::string b = diagContextBlock();
            CHECK(b.find("foreign-modules: " + c.foreignModules + "\n") != std::string::npos);
            CHECK(b.find("plugin: A plugin with a fairly long name 0 1.0.0") != std::string::npos);
        }
    }

    // --- The sound path says every state a "no audio" report can be in ------
    // The field report (0.99.58, an NESDR SMArt v5) had five minutes of log and
    // nothing that told a closed squelch, the Mute key, a muting decoder plugin,
    // a volume of nothing, a stream that never opened and a stream that opened
    // and died apart - all of them are silence with a healthy-looking radio.
    {
        auto block = [](const DiagAudio& a) {
            DiagContext ctx;
            ctx.audio = a;
            setDiagContext(ctx);
            return diagContextBlock();
        };
        auto has = [](const std::string& b, const char* line) {
            return b.find(std::string("\n") + line + "\n") != std::string::npos;
        };

        // A context nothing filled in says so, rather than reading as "fine".
        {
            const std::string b = block(DiagAudio{});
            CHECK(has(b, "audio-output: (unknown)"));
            CHECK(has(b, "volume: (unknown)"));
            CHECK(has(b, "audio-muted: (unknown)"));
            CHECK(has(b, "squelch: (unknown)"));
        }

        DiagAudio a;
        a.known = true;
        a.everOpened = true;
        a.alive = true;
        a.channels = 1;
        a.hostApi = "Windows WASAPI";
        a.volumePercent = 100;
        a.squelchDb = -120.0;
        a.squelchOpen = true;
        a.signalDb = -200.0;  // nothing measured yet

        // The healthy state, and a mono layout.
        {
            const std::string b = block(a);
            CHECK(has(b, "audio-output: open, Windows WASAPI, 1 channel"));
            CHECK(has(b, "volume: 100%"));
            CHECK(has(b, "audio-muted: no"));
            CHECK(has(b, "squelch: -120 dB, open"));  // no level to quote: not invented
        }
        // A stream that was restarted by the watchdog says how often.
        {
            DiagAudio r = a;
            r.restarts = 1;
            CHECK(has(block(r), "audio-output: open, Windows WASAPI, 1 channel, restarted 1 time"));
            r.restarts = 3;
            CHECK(has(block(r), "audio-output: open, Windows WASAPI, 1 channel, restarted 3 times"));
        }
        // Never opened: the one case the starvation digest cannot even run.
        {
            DiagAudio n = a;
            n.everOpened = false;
            n.alive = false;
            CHECK(has(block(n), "audio-output: none - no output device has opened"));
        }
        // Opened and then died: the watchdog is reopening it.
        {
            DiagAudio d = a;
            d.alive = false;
            CHECK(has(block(d), "audio-output: stopped - the stream died and is being reopened"));
        }
        // A worker is inside the driver's open right now.
        {
            DiagAudio o = a;
            o.opening = true;
            CHECK(has(block(o), "audio-output: opening"));
        }
        // Volume.
        {
            DiagAudio v = a;
            v.volumePercent = 0;
            CHECK(has(block(v), "volume: 0%"));
            v.volumePercent = 37;
            CHECK(has(block(v), "volume: 37%"));
        }
        // WHO muted it, because "muted" alone sends the reporter to the wrong
        // control: the Mute key, a decoder plugin parked on its preset (the
        // Sinks panel names it; the bundle must not, because that would say
        // which band the receiver was on), the transmit key, or several.
        {
            DiagAudio m = a;
            m.mutedByUser = true;
            CHECK(has(block(m), "audio-muted: you"));
            m = a;
            m.mutedByPlugin = true;
            CHECK(has(block(m), "audio-muted: a decoder plugin"));
            m = a;
            m.mutedByTransmit = true;
            CHECK(has(block(m), "audio-muted: transmit key"));
            m = a;
            m.mutedByUser = true;
            m.mutedByPlugin = true;
            CHECK(has(block(m), "audio-muted: you + a decoder plugin"));
        }
        // The squelch: the threshold, the gate, and the level it is judging.
        {
            DiagAudio s = a;
            s.squelchDb = -40.0;
            s.squelchOpen = false;
            s.signalDb = -57.6;
            CHECK(has(block(s), "squelch: -40 dB, closed (signal -58 dB)"));
            s.squelchOpen = true;
            s.signalDb = -22.0;
            CHECK(has(block(s), "squelch: -40 dB, open (signal -22 dB)"));
        }
        // None of it is a frequency, and the device is never named.
        {
            DiagAudio p = a;
            p.mutedByPlugin = true;
            p.squelchOpen = false;
            p.signalDb = -63.0;
            const std::string b = block(p);
            CHECK(b.find("Hz") == std::string::npos);
            CHECK(b.find("MHz") == std::string::npos);
        }
    }

    // --- The context block is rendered on the healthy path ------------------
    {
        DiagContext ctx;
        ctx.version = "0.61.0";
        ctx.commit = "deadbeef";
        ctx.mode = "NFM";
        ctx.sourceKind = "iqfile";
        ctx.sampleRateHz = 1000000.0;
        ctx.plugins.push_back("POCSAG 1.0.0");
        setDiagContext(ctx);
        const std::string block = diagContextBlock();
        CHECK(block.find("0.61.0") != std::string::npos);
        CHECK(block.find("deadbeef") != std::string::npos);
        CHECK(block.find("NFM") != std::string::npos);
        CHECK(block.find("POCSAG 1.0.0") != std::string::npos);
        // The crystal correction, off unless the application says otherwise.
        CHECK(block.find("ppm: off") != std::string::npos);
    }

    // --- The patch page's radios: driver kinds, and nothing else ------------
    // 0.99.62. `source` describes the receiver, whose radio the patch page may
    // have been handed, so a fault on a patch radio's thread read as a fault
    // with no radio at all. The line is a count and KINDS - never a serial, a
    // path, a label or a frequency.
    {
        auto patch = [](std::vector<std::string> kinds) {
            DiagContext ctx;
            ctx.patchRadioKinds = std::move(kinds);
            setDiagContext(ctx);
            const std::string t = "\n" + diagContextBlock();
            const std::string key = "\npatch-radios: ";
            const std::size_t at = t.find(key);
            if (at == std::string::npos) { return std::string("(missing)"); }
            const std::size_t from = at + key.size();
            return t.substr(from, t.find('\n', from) - from);
        };
        CHECK(patch({}) == "none");
        CHECK(patch({"rtlsdr"}) == "1 (rtlsdr)");
        CHECK(patch({"rtlsdr", "soapy"}) == "2 (rtlsdr, soapy)");
        CHECK(patch({"soapy", "soapy", "siggen", "iqfile"}) == "4 (soapy, soapy, siggen, iqfile)");
        // A whole device key, a serial, a capital, an empty string, a path: each
        // is cut to the leading run of lower-case letters and digits, and what
        // that leaves nothing of reads "other".
        const std::string odd =
            patch({"rtlsdr|serial=0000000A", "Serial0000000A", "", "C:\\Users\\Alice\\rec.iq",
                   "iqfile|path=C:\\Users\\Alice\\rec.iq", "a-very-long-driver-name-indeed"});
        CHECK(odd == "6 (rtlsdr, other, other, other, iqfile, a)");
        CHECK(patch({"abcdefghijklmnopqrstuvwxyz0123456789"}) == "1 (abcdefghijklmnop)");
        // At most eight are listed; the count always says how many there are.
        CHECK(patch({"a", "b", "c", "d", "e", "f", "g", "h", "i", "j"}) ==
              "10 (a, b, c, d, e, f, g, h, ...)");
        // The block never carries the pieces of the keys above.
        DiagContext ctx;
        ctx.patchRadioKinds = {"rtlsdr|serial=0000000A", "iqfile|path=C:\\Users\\Alice\\rec.iq"};
        setDiagContext(ctx);
        const std::string b = diagContextBlock();
        CHECK(b.find("0000000A") == std::string::npos);
        CHECK(b.find("Alice") == std::string::npos);
        CHECK(b.find("serial") == std::string::npos);
        CHECK(b.find("rec.iq") == std::string::npos);
    }

    // --- An unchanged block writes nothing (0.99.62) ------------------------
    // AppWindow renders the context every frame now, so the common call has
    // nothing new to say, and a rewrite of the buffer is sixty chances a second
    // for a fault handler on another thread to read it half written. The proof is
    // the byte after the block's end - the terminator, which a rewrite puts
    // back and a skipped call leaves alone.
    {
        DiagContext ctx;
        ctx.mode = "USB";
        setDiagContext(ctx);
        int len = 0;
        char* raw = const_cast<char*>(diagContextRaw(len));
        CHECK(len > 0);
        const std::string before = diagContextBlock();
        raw[len] = 'Z';
        setDiagContext(ctx);  // the same block
        CHECK(raw[len] == 'Z');
        CHECK(diagContextBlock() == before);
        ctx.mode = "AM";  // a changed block IS written, terminator included
        setDiagContext(ctx);
        CHECK(diagContextBlock().find("mode: AM") != std::string::npos);
        int len2 = 0;
        const char* raw2 = diagContextRaw(len2);
        CHECK(raw2[len2] == '\0');
    }

    // --- BUILDING A BUNDLE DOES NOT REWRITE THE CRASH HANDLER'S CONTEXT (window port group 14, part c) ---------------
    // The context block is process-global: it is what a crash or a hang report prints, rendered on the healthy path by
    // the engine. buildDiagnosticsBundle used to call setDiagContext(in.context) itself, so pressing "Copy diagnostics"
    // replaced the crash handler's copy with whatever context the bundle's caller had put together - the window's own
    // re-derivation of the engine's. (They are the same code today, so nothing visible went wrong; the defect is that a
    // bundle is a READ of the application and it WROTE the one structure a fault report trusts.)
    {
        DiagContext crashCopy;
        crashCopy.version = "9.9.9";
        crashCopy.commit = "c0ffee";
        crashCopy.mode = "WFM";
        crashCopy.sourceKind = "generator";
        crashCopy.sampleRateHz = 2400000.0;
        crashCopy.plugins.push_back("Held 1.0.0");
        setDiagContext(crashCopy);
        const std::string held = diagContextBlock();
        CHECK(held.find("version: 9.9.9") != std::string::npos);

        DiagContext other;
        other.version = "1.2.3";
        other.commit = "feedface";
        other.mode = "NFM";
        other.sourceKind = "soapy";
        other.sampleRateHz = 1000000.0;
        other.plugins.push_back("Other 2.0.0");
        DiagBundleInput in;
        in.contextBlock = renderDiagContext(other);
        const std::string bundle = buildDiagnosticsBundle(in);
        CHECK(!bundle.empty());
        const std::string after = diagContextBlock();
        std::printf("  the crash handler's context after a bundle was built: %s\n",
                    after == held ? "unchanged" : "REPLACED by the bundle's");
        CHECK(after == held);
        // The bundle carries the block it was given, whole and once, and none of the other.
        CHECK(bundle.find(in.contextBlock) != std::string::npos);
        CHECK(bundle.find("version: 1.2.3") != std::string::npos);
        CHECK(bundle.find("Held 1.0.0") == std::string::npos);
        // Rendering is pure: it gives the text setDiagContext stores, and stores nothing itself.
        CHECK(renderDiagContext(crashCopy) == held);
        CHECK(diagContextBlock() == held);
        // A bundle built before the engine rendered a context has no context lines (and is still a bundle).
        DiagBundleInput bare;
        const std::string none = buildDiagnosticsBundle(bare);
        CHECK(none.find("version: ") == std::string::npos);
        CHECK(none.find("launches: 0") != std::string::npos);
        CHECK(diagContextBlock() == held);
    }

    return testSummary("test_diagnostics");
}
