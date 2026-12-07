// The crash handler catches a REAL crash, in a child process, and the report
// it leaves behind is enough to act on.
//
// A crash handler that has never caught a crash is a hypothesis. Everything
// about it - the filter registration, the allocation-free writer, the module
// lookup, the ring flush - is exercised only by an actual fault, and every
// one of those pieces is the kind that works in review and fails at 3am. So
// this test forks a copy of itself, makes it die four different ways, and
// reads what each one left on disk.
//
// Four ways, because they are four separate registrations that fail
// independently: a structured exception (the filter), an exception escaping a
// thread (std::terminate), a virtual call on a dead object (purecall), and
// the CRT's own fail-fast (invalid parameter). A test that only staged an
// access violation would prove one quarter of the feature and imply all of it.
//
// The child re-executes THIS binary with --fault, which keeps the fixture in
// one file and means the faulting process is built from the same code as the
// assertions about it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/crash_handler.hpp"
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/event_trail.hpp"
#include "core/relaunch_marker.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace cascade::core;

namespace {

fs::path scratchDir(const std::string& tag) {
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
#if defined(_WIN32)
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    return base / (std::string("cascade-crash-") + tag + "-" + std::to_string(pid));
}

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

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::vector<fs::path> filesIn(const fs::path& dir) {
    std::vector<fs::path> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) { out.push_back(e.path()); }
    return out;
}

// Runs this binary as `--fault <kind> <dir> <enabled>` and returns its exit
// code. A child that is still alive after the deadline is killed and reported
// as such, so a handler that hangs fails the suite instead of stalling it.
unsigned long runFaultChild(int kind, const fs::path& dir, bool enabled, bool& timedOut, const std::string& extra = std::string()) {
    timedOut = false;
#if defined(_WIN32)
    std::string cmd = "\"" + selfExePath() + "\" --fault " + std::to_string(kind) + " \"" +
                      dir.string() + "\" " + (enabled ? "1" : "0");
    if (!extra.empty()) { cmd += " \"" + extra + "\""; }
    std::vector<char> mutableCmd(cmd.begin(), cmd.end());
    mutableCmd.push_back('\0');

    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (::CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                         CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) == 0) {
        return 0xFFFFFFFFul;
    }
    const DWORD wait = ::WaitForSingleObject(pi.hProcess, 30000);
    if (wait != WAIT_OBJECT_0) {
        timedOut = true;
        ::TerminateProcess(pi.hProcess, 1);
        ::WaitForSingleObject(pi.hProcess, 5000);
    }
    DWORD code = 0;
    ::GetExitCodeProcess(pi.hProcess, &code);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return code;
#else
    timedOut = false;
    const pid_t pid = ::fork();
    if (pid < 0) { return 0xFFFFFFFFul; }
    if (pid == 0) {
        // The child. execv REPLACES this process image with the same binary
        // re-invoked as `--fault <kind> <dir> <enabled>` - the same "one file,
        // one fixture" shape the Windows CreateProcessA branch uses.
        const std::string exe = selfExePath();
        const std::string kindStr = std::to_string(kind);
        const std::string dirStr = dir.string();
        const std::string enabledStr = enabled ? "1" : "0";
        // argv[0] is the program name, exactly as the shell would set it - the
        // "--fault" flag main() looks for is argv[1]. Getting this wrong once
        // shifted every argument down by one, which made the re-exec'd process
        // silently fail the `argv[1] == "--fault"` test in main() and fall
        // through to the NORMAL test body - which forks AGAIN, and again,
        // and again: this is what a fork bomb from a one-character argv bug
        // looks like, and is why this comment is not shy about naming it.
        std::vector<char*> argv = {
            const_cast<char*>(exe.c_str()), const_cast<char*>("--fault"),
            const_cast<char*>(kindStr.c_str()), const_cast<char*>(dirStr.c_str()),
            const_cast<char*>(enabledStr.c_str()), nullptr};
        ::execv(exe.c_str(), argv.data());
        ::_exit(0x7F);  // execv itself failed
    }

    // A 30 s deadline, polled with WNOHANG rather than a blocking waitpid, so
    // a handler that wedges fails the suite instead of hanging it forever -
    // the same contract the Windows WaitForSingleObject(..., 30000) branch
    // gives.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    int status = 0;
    for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) { break; }
        if (std::chrono::steady_clock::now() >= deadline) {
            timedOut = true;
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (WIFEXITED(status)) { return static_cast<unsigned long>(WEXITSTATUS(status)); }
    if (WIFSIGNALED(status)) {
        // A crash caught by our own handler re-raises the signal with its
        // default disposition once cfg.exitAfterReport lets it (see
        // finish() in crash_handler_posix.cpp) - but this test always sets
        // exitAfterReport=true, so the child actually exits via _exit() with
        // a plain nonzero code, and this branch is the fallback for a fault
        // kind that somehow was not caught at all.
        return 128ul + static_cast<unsigned long>(WTERMSIG(status));
    }
    return 0xFFFFFFFFul;
#endif
}

// The child. Sets up exactly what a real session would have set up by the
// time it faults - a context block and a few log lines - so the assertions
// about report CONTENT are assertions about the real pipeline, not about a
// synthetic string.
// ---- fault kinds of this test's own (the library's TestFaultKind has four) ----------------------------------------------------------------
// 100, 101: std::abort() called from a named function of this executable (two different functions: two different causes).
// 110: an access violation inside a DLL that is named like an Intel graphics driver (ig11icd64.dll), loaded after the handlers are armed.
constexpr int kAbortFromA = 100;
constexpr int kAbortFromB = 101;
constexpr int kDriverFault = 110;

// Never inlined, never folded together (the bodies differ): the report must name THESE functions, not the crash reporter's frames and not the C
// runtime's abort.
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void abortFromNamedFunctionA(volatile int* sink) {
    *sink = 1;
    std::abort();
}
#if defined(_MSC_VER)
__declspec(noinline)
#endif
void abortFromNamedFunctionB(volatile int* sink) {
    *sink = 2;
    *sink += 3;
    std::abort();
}

#if defined(_WIN32)
// This executable's own image base, for turning a function's address into the module+offset form a report prints.
std::uintptr_t ownImageBase() { return reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr)); }
#endif

int faultChild(int kind, const std::string& dir, bool enabled, const std::string& extra = std::string()) {
#if defined(_WIN32)
    // No Windows Error Reporting dialog: an unattended run must not sit on a
    // modal box waiting for a click.
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    DiagLog::instance().configure(std::string(), false);
    DiagLog::instance().writef("info", "child started, kind %d", kind);
    for (int i = 0; i < 400; ++i) { DiagLog::instance().writef("info", "step %d", i); }
    DiagLog::instance().write("warn", "about to fault on purpose");

    DiagContext ctx;
    ctx.version = "0.61.0-childtest";
    ctx.commit = "cafebabe1234";
    ctx.os = "test";
    ctx.arch = "x64";
    ctx.mode = "WFM";
    ctx.sourceKind = "generator";
    ctx.sampleRateHz = 2400000.0;
    ctx.deviceOpen = true;
    ctx.sdrModel = "uhd b200";
    ctx.plugins.push_back("ADS-B 1.1.0");
    setDiagContext(ctx);
    // What the frame loop publishes each frame (core/diag_report.hpp): a crash report
    // carries the window's last-known state beside the context, as a freeze report does.
    publishWindowState(false, true, false);
    setWindowSystem("wayland");
    refreshModuleTable();

    // WHAT LED UP TO IT (field-early-warning, core/event_trail.hpp): three state transitions the
    // application would have noted, which the fault handler must write down in the process block.
    cascade::core::trail::noteSource(true, "rtlsdr");
    cascade::core::trail::noteMode(1);
    cascade::core::trail::note(cascade::core::trail::Event::RecStart);

    CrashHandlerConfig cfg;
    cfg.crashDir = dir;
    cfg.enabled = enabled;
    cfg.minidump = false;
    cfg.exitAfterReport = true;
    installCrashHandlers(cfg);

#if defined(_WIN32)
    if (kind == kAbortFromA || kind == kAbortFromB) {
        // Where the function the report must name is, as an offset in this image, for the parent to compare (beside the report folder, never in it).
        const std::uintptr_t fn = kind == kAbortFromA ? reinterpret_cast<std::uintptr_t>(&abortFromNamedFunctionA)
                                                      : reinterpret_cast<std::uintptr_t>(&abortFromNamedFunctionB);
        std::ofstream(dir + ".expect") << std::hex << (fn - ownImageBase()) << "\n";
        volatile int sink = 0;
        if (kind == kAbortFromA) { abortFromNamedFunctionA(&sink); } else { abortFromNamedFunctionB(&sink); }
        return 7;
    }
    if (kind == kDriverFault) {
        const HMODULE dll = ::LoadLibraryA(extra.c_str());
        if (dll == nullptr) { return 8; }
        using Fault = void (*)();
        const Fault fault = reinterpret_cast<Fault>(reinterpret_cast<void*>(::GetProcAddress(dll, "lateFixtureFault")));
        if (fault == nullptr) { return 9; }
        fault();
        return 7;
    }
#else
    (void)extra;
#endif
    raiseTestFault(static_cast<TestFaultKind>(kind));
    return 7;  // never reached; a 7 exit code means the fault did not happen
}

// The value of a header line "key: value" (before the first "---" marker); empty when absent.
std::string headerValue(const std::string& text, const std::string& key) {
    const std::string needle = key + ": ";
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t eol = text.find('\n', pos);
        const std::size_t end = (eol == std::string::npos) ? text.size() : eol;
        std::string line = text.substr(pos, end - pos);
        if (line.compare(0, 3, "---") == 0) { break; }
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        if (line.compare(0, needle.size(), needle) == 0) { return line.substr(needle.size()); }
        pos = end + 1;
    }
    return std::string();
}

// "name.exe+0x1A2B" -> module "name.exe", offset 0x1A2B; false for anything else (a bare address).
bool splitModuleOffset(const std::string& s, std::string& module, unsigned long long& offset) {
    const std::size_t plus = s.find("+0x");
    if (plus == std::string::npos) { return false; }
    module = s.substr(0, plus);
    offset = std::strtoull(s.c_str() + plus + 3, nullptr, 16);
    return true;
}

// The first frame line of the stack section ("  name.exe+0x1A2B"), trimmed.
std::string firstStackFrame(const std::string& text) {
    const std::size_t at = text.find("--- stack");
    if (at == std::string::npos) { return std::string(); }
    const std::size_t eol = text.find('\n', at);
    if (eol == std::string::npos) { return std::string(); }
    const std::size_t end = text.find('\n', eol + 1);
    std::string line = text.substr(eol + 1, end == std::string::npos ? std::string::npos : end - eol - 1);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
    while (!line.empty() && line.front() == ' ') { line.erase(line.begin()); }
    return line;
}

struct CaughtReport {
    bool wroteExactlyOne = false;
    std::string text;
    unsigned long exitCode = 0;
    bool timedOut = false;
};

CaughtReport catchOne(int kind, const std::string& tag) {
    CaughtReport out;
    const fs::path dir = scratchDir(tag);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    out.exitCode = runFaultChild(kind, dir, true, out.timedOut);
    const std::vector<fs::path> files = filesIn(dir);
    out.wroteExactlyOne = files.size() == 1u;
    out.text = files.empty() ? std::string() : readFile(files.front());
    return out;
}

// Every property a report must carry for an engineer who was not there. Kept
// as one function so all four fault kinds are held to the same bar - a
// handler that produced a rich report for an access violation and a stub for
// a purecall would otherwise pass.
void checkReportContent(const CaughtReport& r, const char* what) {
    std::printf("--- %s: %zu bytes, exit 0x%08lX ---\n", what, r.text.size(), r.exitCode);
    CHECK(!r.timedOut);
    CHECK(r.wroteExactlyOne);
    CHECK(r.exitCode != 0);   // the child must have died, not returned
    CHECK(r.exitCode != 7u);  // ...and specifically not by falling through
    CHECK(r.text.size() > 400);

    // Identity: version and commit, because "0.61.0" is not one binary.
    CHECK(r.text.find("version: 0.61.0-childtest") != std::string::npos);
    CHECK(r.text.find("commit: cafebabe1234") != std::string::npos);

    // Grouping.
    CHECK(r.text.find("signature: ") != std::string::npos);

    // The stack, as module+offset. Anything that only recorded an absolute
    // address would be unreadable the moment the process exited.
    CHECK(r.text.find("--- stack") != std::string::npos);
#if defined(_WIN32)
    CHECK(r.text.find(".exe+0x") != std::string::npos ||
          r.text.find(".dll+0x") != std::string::npos);
#else
    // ELF modules carry no file extension ("cascade", "test_crash_capture"),
    // so the property this checks for - a frame resolved to a NAMED module,
    // not a bare address - is asserted the platform-neutral way instead.
    CHECK(r.text.find("+0x") != std::string::npos);
#endif

    // The key that finds the symbols. Without this the offsets above are hex
    // forever - this single line is the difference between a diagnosable
    // report and a souvenir.
    CHECK(r.text.find("--- modules ---") != std::string::npos);
    CHECK(r.text.find("build=") != std::string::npos);
    CHECK(r.text.find("pdb=") != std::string::npos);

    // The process block, after the stack: the session's age, and whether the
    // faulting thread was one of ours. The child faulted from this test's own
    // code (raiseTestFault, linked into this executable), so the walked stack
    // has a frame in the main image and the answer is yes.
    const std::size_t processAt = r.text.find("--- process ---");
    const std::size_t stackAt = r.text.find("--- stack");
    CHECK(processAt != std::string::npos);
    CHECK(stackAt != std::string::npos && processAt > stackAt);
    CHECK(r.text.find("uptime-sec: ") != std::string::npos);
    CHECK(r.text.find("fault-thread-own: yes") != std::string::npos);
    // THE TRAIL, written on the fault path with no allocation: the three transitions the child
    // noted, oldest first, in the process block, each a whole entry of the closed tables, and
    // the line survives the uploader's own check unchanged.
    {
        const std::size_t at = r.text.find("\ntrail: ", processAt);
        CHECK(at != std::string::npos);
        if (at != std::string::npos) {
            const std::size_t eol = r.text.find('\n', at + 1);
            std::string line = r.text.substr(at + 8, eol - at - 8);
            while (!line.empty() && line.back() == '\r') { line.pop_back(); }
            std::printf("crash trail: %s\n", line.c_str());
            const std::size_t a1 = line.find(":src-open.rtlsdr;");
            const std::size_t a2 = line.find(":mode.wfm;");
            const std::size_t a3 = line.find(":rec-start");
            CHECK(a1 != std::string::npos && a2 != std::string::npos && a3 != std::string::npos);
            CHECK(a1 < a2 && a2 < a3);
            CHECK(cascade::core::trail::sanitise(line) == line);
        }
    }

    // Application context: which plugin was loaded has already been the
    // answer to real faults in this product.
    CHECK(r.text.find("plugin: ADS-B 1.1.0") != std::string::npos);
    CHECK(r.text.find("mode: WFM") != std::string::npos);
    CHECK(r.text.find("sdr-model: uhd b200") != std::string::npos);
    // The window's last-known state, rendered on the fault path with no allocation, in the
    // context section: hidden, minimised, unfocused, as the child published it.
    {
        const std::size_t ws =
            r.text.find("\nwindow-state: hidden, minimised, not focused, updated ");
        CHECK(ws != std::string::npos);
        CHECK(ws > r.text.find("--- context ---"));
        CHECK(ws < r.text.find("--- modules ---"));
        CHECK(r.text.find(" s before this report\nwindow-system: wayland\n", ws) !=
              std::string::npos);
    }

    // The ring, flushed WITH the report, and the LAST lines of it: the state
    // leading up to a fault is usually what identifies it.
    // 402 lines were written and the ring holds 256, so "step 300" and the
    // warning must be there and "step 100" and the very first line must not.
    // Both halves matter: a ring that kept the FIRST 256 lines would satisfy
    // a size check and carry none of the run-up to the fault.
    CHECK(r.text.find("about to fault on purpose") != std::string::npos);
    CHECK(r.text.find("step 399") != std::string::npos);
    CHECK(r.text.find("step 300") != std::string::npos);
    CHECK(r.text.find("step 100") == std::string::npos);
    CHECK(r.text.find("child started") == std::string::npos);

    // THE INVENTORY, BOTH DIRECTIONS, and applied to all four fault kinds.
    //
    // Everything above asserts fields are PRESENT. None of it asserts the list
    // is EXHAUSTIVE, and PRIVACY.md claims - in those words - that a report's
    // fields are asserted "in both directions". They were not: the set
    // comparison covered the copy-diagnostics bundle only, so a line added to
    // writeReport() (a command line, a tuned frequency) would have shipped
    // undocumented with every test green. A crash report is written without
    // anyone watching and is the more revealing of the two documents this
    // product produces, so it gets the stricter check.
    //
    // Header fields only: everything after the first "--- " marker is the
    // shared context block, which tests/test_diagnostics.cpp inventories
    // through bundleFieldNames(), or free-form program addresses.
    const std::set<std::string> declared(crashReportFieldNames().begin(),
                                         crashReportFieldNames().end());
    CHECK(!declared.empty());
    std::set<std::string> emitted;
    std::size_t pos = 0;
    while (pos < r.text.size()) {
        const std::size_t eol = r.text.find('\n', pos);
        const std::size_t end = (eol == std::string::npos) ? r.text.size() : eol;
        const std::string line = r.text.substr(pos, end - pos);
        if (line.compare(0, 3, "---") == 0) { break; }
        const std::size_t colon = line.find(": ");
        if (colon != std::string::npos && colon > 0) { emitted.insert(line.substr(0, colon)); }
        pos = end + 1;
    }
    for (const std::string& f : emitted) { std::printf("crash field: %s\n", f.c_str()); }
    CHECK(emitted == declared);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 5 && std::strcmp(argv[1], "--fault") == 0) {
        return faultChild(std::atoi(argv[2]), argv[3], std::atoi(argv[4]) != 0, argc >= 6 ? argv[5] : "");
    }
    // The parent's one argument (Windows): the full path of the stand-in graphics driver DLL (tests/CMakeLists.txt).
    const std::string fakeDriverDll = argc >= 2 ? argv[1] : std::string();

    // runFaultChild() re-executes this binary with `--fault` and reads back
    // what installCrashHandlers()'s filters wrote - core/crash_handler.cpp's
    // Windows filters (~741-901) or core/crash_handler_posix.cpp's sigaction
    // handlers, forwarded through the same `#elif defined(__linux__)`
    // branches. Both platforms are exercised by the fixture below unchanged;
    // only the two spots that ever needed a platform difference (the module
    // extension in the stack check, and the NTSTATUS-vs-SIGSEGV identifying
    // fact for kind 0) branch internally.
    // --- A real access violation, caught, reported --------------------------
    {
        const CaughtReport r = catchOne(0, "av");
        checkReportContent(r, "access violation");
        CHECK(r.text.find("kind: crash") != std::string::npos);
#if defined(_WIN32)
        CHECK(r.text.find("0xC0000005") != std::string::npos);
#else
        // There is no NTSTATUS on this platform; the equivalent identifying
        // fact is the signal SIGSEGV was delivered as, and the reason text
        // crash_handler_posix.cpp writes for it.
        CHECK(r.text.find("access violation") != std::string::npos);
        CHECK(r.text.find("SIGSEGV") != std::string::npos);
#endif
    }

    // --- An exception escaping a thread (std::terminate) --------------------
    {
        const CaughtReport r = catchOne(1, "terminate");
        checkReportContent(r, "terminate");
        CHECK(r.text.find("terminate") != std::string::npos);
    }

    // --- A pure virtual call ------------------------------------------------
    {
        const CaughtReport r = catchOne(2, "purecall");
        checkReportContent(r, "purecall");
        CHECK(r.text.find("purecall") != std::string::npos);
    }

    // --- The CRT's invalid-parameter fail-fast ------------------------------
    {
        const CaughtReport r = catchOne(3, "invalidparam");
        checkReportContent(r, "invalid parameter");
        CHECK(r.text.find("invalid parameter") != std::string::npos);
    }

#if defined(_WIN32)
    // --- An abort is named after the code that aborted, not after the reporter (fix lane E, cause 6) -----------------------------------------
    // Three field reports all read "captureFramesGuarded", because the walk began inside the reporter and the signature used the C runtime's abort
    // address. The child aborts from a NAMED function of this executable: the report's address line, its signature and the first frame of its stack must
    // name that function (a return address inside it), two different functions must be two different groups, and the same one the same group.
    {
        const auto abortReport = [](int kind, const char* tag, std::uintptr_t& fnOffset) {
            CaughtReport r = catchOne(kind, tag);
            std::ifstream in(scratchDir(tag).string() + ".expect");
            unsigned long long fn = 0;
            in >> std::hex >> fn;
            fnOffset = static_cast<std::uintptr_t>(fn);
            return r;
        };
        std::uintptr_t fnA = 0, fnB = 0, fnA2 = 0;
        const CaughtReport a = abortReport(kAbortFromA, "abortA", fnA);
        const CaughtReport b = abortReport(kAbortFromB, "abortB", fnB);
        const CaughtReport a2 = abortReport(kAbortFromA, "abortA2", fnA2);
        for (const CaughtReport* r : {&a, &b, &a2}) {
            CHECK(!r->timedOut);
            CHECK(r->wroteExactlyOne);
            CHECK(r->exitCode != 7u);
            CHECK(r->text.find("abort (std::terminate on a thread with no handler, or a direct abort)") != std::string::npos);
        }
        CHECK(fnA != 0 && fnB != 0 && fnA != fnB);
        const auto within = [](const CaughtReport& r, std::uintptr_t fn) {
            std::string module;
            unsigned long long off = 0;
            const std::string address = headerValue(r.text, "address");
            std::printf("abort address: %s (function at +0x%llx)\n", address.c_str(), static_cast<unsigned long long>(fn));
            return splitModuleOffset(address, module, off) && module == "test_crash_capture.exe" && off >= fn && off < fn + 0x80;
        };
        CHECK(within(a, fnA));
        CHECK(within(b, fnB));
        CHECK(within(a2, fnA2));
        // The stack section starts at the same frame, not at the reporter or the runtime.
        CHECK(firstStackFrame(a.text) == headerValue(a.text, "address"));
        CHECK(firstStackFrame(b.text) == headerValue(b.text, "address"));
        // Groups: A and B are different causes; A twice is one cause.
        const std::string sigA = headerValue(a.text, "signature");
        const std::string sigB = headerValue(b.text, "signature");
        const std::string sigA2 = headerValue(a2.text, "signature");
        CHECK(sigA.size() == 16 && sigB.size() == 16);
        CHECK(sigA != sigB);
        CHECK(sigA == sigA2);
        std::printf("abort signatures: A %s, B %s, A again %s\n", sigA.c_str(), sigB.c_str(), sigA2.c_str());
    }

    // --- A crash in a graphics driver is remembered; a crash anywhere else is not (fix lane E, cause 4) --------------------------------------
    // The child loads a DLL named like an Intel OpenGL driver (ig11icd64.dll, the stand-in in tests/CMakeLists.txt) after the handlers are armed and
    // faults inside it. The handler leaves graphics-fault.txt in the per-machine folder (FOXSDR_DIAG_DIR here): the module's file name, a count, the
    // module's PE stamp and image size. A second such crash raises the count. An access violation in this executable leaves nothing. And the marker is
    // written with diagnostics switched OFF too (it is the program's own memory, not a report).
    if (!fakeDriverDll.empty()) {
        const fs::path diagDir = scratchDir("gfxdiag");
        std::error_code ec;
        fs::remove_all(diagDir, ec);
        fs::create_directories(diagDir, ec);
#if defined(_WIN32)
        _putenv_s("FOXSDR_DIAG_DIR", diagDir.string().c_str());
#endif
        const std::string markerPath = cascade::core::graphicsFaultMarkerPath();
        CHECK(!markerPath.empty());
        CHECK(fs::path(markerPath).parent_path() == diagDir);

        // (1) A fault in this executable: no marker.
        {
            const CaughtReport r = catchOne(0, "gfx-other");
            CHECK(r.wroteExactlyOne);
            CHECK(!fs::exists(markerPath));
        }
        // (2) A fault in the stand-in driver: the marker, with the module's name.
        {
            const fs::path dir = scratchDir("gfx-driver");
            fs::remove_all(dir, ec);
            fs::create_directories(dir, ec);
            bool timedOut = false;
            const unsigned long code = runFaultChild(kDriverFault, dir, true, timedOut, fakeDriverDll);
            CHECK(!timedOut);
            CHECK(code != 0 && code != 7u && code != 8u && code != 9u);
            CHECK(fs::exists(markerPath));
            const cascade::core::GraphicsFaultMarker m = cascade::core::readGraphicsFaultMarker(markerPath);
            std::printf("graphics marker: module=%s count=%lu stamp=0x%08lX size=0x%08lX notice=%s\n", m.module.c_str(), m.count, m.stamp,
                        m.imageSize, m.noticeShown ? "shown" : "pending");
            CHECK(m.present);
            CHECK(m.module == "ig11icd64.dll");
            CHECK(m.count == 1);
            CHECK(m.stamp != 0);
            CHECK(m.imageSize != 0);
            CHECK(!m.noticeShown);
            // The text the handler wrote by hand is the text the program renders: nothing else is in the file, and no path.
            const std::string raw = readFile(markerPath);
            CHECK(raw == cascade::core::renderGraphicsFaultMarker(m));
            CHECK(raw.find(':') != std::string::npos && raw.find('\\') == std::string::npos && raw.find('/') == std::string::npos);
        }
        // (3) The same again: the count goes up, and a person already told is told again (a new crash is a new fact).
        {
            cascade::core::GraphicsFaultMarker told = cascade::core::readGraphicsFaultMarker(markerPath);
            CHECK(cascade::core::writeGraphicsFaultMarker(markerPath, cascade::core::withNoticeShown(told)));
            const fs::path dir = scratchDir("gfx-driver2");
            fs::remove_all(dir, ec);
            fs::create_directories(dir, ec);
            bool timedOut = false;
            (void)runFaultChild(kDriverFault, dir, true, timedOut, fakeDriverDll);
            const cascade::core::GraphicsFaultMarker m = cascade::core::readGraphicsFaultMarker(markerPath);
            CHECK(m.count == 2);
            CHECK(!m.noticeShown);
        }
        // (4) Diagnostics OFF: no report and no folder - and the marker is still left.
        {
            cascade::core::clearGraphicsFaultMarker(markerPath);
            CHECK(!fs::exists(markerPath));
            const fs::path dir = scratchDir("gfx-off");
            fs::remove_all(dir, ec);
            bool timedOut = false;
            (void)runFaultChild(kDriverFault, dir, false, timedOut, fakeDriverDll);
            CHECK(!fs::exists(dir));
            CHECK(cascade::core::readGraphicsFaultMarker(markerPath).module == "ig11icd64.dll");
        }
#if defined(_WIN32)
        _putenv_s("FOXSDR_DIAG_DIR", "");
#endif
        if (g_checksFailed == 0) {
            for (const char* tag : {"gfxdiag", "gfx-other", "gfx-driver", "gfx-driver2", "gfx-off"}) { fs::remove_all(scratchDir(tag), ec); }
        }
    }
#endif

    // --- Off means off ------------------------------------------------------
    //
    // The same fault, with capture disabled, must leave NOTHING behind. Not an
    // empty file, not a directory: a feature that is off leaves no trace.
    {
        const fs::path dir = scratchDir("disabled");
        std::error_code ec;
        fs::remove_all(dir, ec);
        bool timedOut = false;
        const unsigned long code = runFaultChild(0, dir, false, timedOut);
        CHECK(!timedOut);
        CHECK(code != 0);
        CHECK(code != 7u);
        CHECK(!fs::exists(dir));
    }

    // Fixtures are left on failure and cleaned on success, so a red run can
    // still be read.
    if (g_checksFailed == 0) {
        std::error_code ec;
        for (const char* tag : {"av", "terminate", "purecall", "invalidparam", "disabled", "abortA", "abortB", "abortA2"}) {
            fs::remove_all(scratchDir(tag), ec);
            fs::remove(scratchDir(tag).string() + ".expect", ec);
        }
    }
    return testSummary("test_crash_capture");
}
