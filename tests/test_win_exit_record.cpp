// THE WINDOWS EXIT RECORD (0.99.119), against REAL PROCESSES that really end (core/exit_record.hpp, core/breadcrumb.hpp).
//
// Field reports of 0.99.117 and 0.99.118: "exit code 0 before the shutdown had finished", from a program that was
// drawing and then gone, with no fault code and no report of its own. Nothing could tell whether something inside it had
// called exit(), had called ExitProcess(), or whether it had been ended with TerminateProcess. These are those three,
// each as a real process, judged by the report the real watcher writes.
//
// This program plays three parts, as tests/test_sentinel_proc.cpp does:
//
//   <md dll> <mt dll>   the test: starts stand-in applications, and reads what the sentinel wrote;
//   --app ...           a stand-in for the application: the real breadcrumb, exit recording armed and the sentinel
//                       started in the order engine/process_boot.cpp does it, then one ending;
//   --sentinel          the real watcher (runSentinelMain).
//
// The two DLLs are tests/fixtures/exit_probe_dll.cpp built with the C runtime shared (/MD) and linked in (/MT, as every
// published plugin is). Nothing here crashes, so no dialog can appear; every ending is an orderly one or a kill.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "core/breadcrumb.hpp"
#include "core/crash_upload.hpp"
#include "core/diag_log.hpp"
#include "core/exit_record.hpp"
#include "core/sentinel.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using namespace cascade::core;
using breadcrumb::Phase;

namespace {

constexpr const char* kRecordLead = "sentinel: exit record: ";
constexpr const char* kNoRecordWords =
    "sentinel: exit record: no exit record: the process was ended by TerminateProcess (by another program, or from "
    "inside without an exit call)";
// A folder with a space and letters outside ASCII, built from code points so that no source encoding can change it.
const wchar_t* const kOddFolder = L"plüg ins été 中";

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
bool contains(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }
void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

std::string argValue(int argc, char** argv, const char* name, const char* fallback = "") {
    const std::string key = std::string("--") + name + "=";
    for (int i = 2; i < argc; ++i) {
        if (std::strncmp(argv[i], key.c_str(), key.size()) == 0) { return argv[i] + key.size(); }
    }
    return fallback;
}

// ===========================================================================
// THE STAND-IN FOR THE APPLICATION
// ===========================================================================
// The performance counter, in microseconds: one clock for every process on the machine.
long long nowUs() {
    LARGE_INTEGER f{}, c{};
    ::QueryPerformanceFrequency(&f);
    ::QueryPerformanceCounter(&c);
    return c.QuadPart * 1000000ll / f.QuadPart;
}

void drawFrames(int beats) {
    for (int i = 0; i < beats; ++i) {
        breadcrumb::beat();
        sleepMs(5);
    }
}

void toRunning() {
    breadcrumb::setPhase(Phase::CreatingWindow);
    breadcrumb::setPhase(Phase::AwaitingFirstFrame);
    drawFrames(40);
}

using LeaveFn = void (*)(int);

int standIn(int argc, char** argv) {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    const fs::path dir = argValue(argc, argv, "dir");
    const std::string scenario = argValue(argc, argv, "scenario");
    const bool diag = argValue(argc, argv, "diag", "on") == "on";
    const bool hooks = argValue(argc, argv, "hooks", "on") == "on";
    const bool otherThread = argValue(argc, argv, "thread", "main") == "other";
    const int code = std::atoi(argValue(argc, argv, "code", "0").c_str());
    const fs::path crashes = dir / "crashes";
    const fs::path logs = dir / "logs";
    std::error_code ec;
    fs::create_directories(crashes, ec);
    fs::create_directories(logs, ec);
    DiagLog::instance().configure(logs.string(), diag);
    diagLogf("FoxSDR (stand-in) starting");

    // The order of engine/process_boot.cpp, step 13.
    if (hooks) { installExitRecording(); }
    SentinelOptions so;
    so.crashDir = crashes.string();
    so.logDir = logs.string();
    sentinelConfigure(so);
    sentinelSetEnabled(diag);
    std::printf("SENTINEL %lu\n", sentinelProcessId());
    std::fflush(stdout);
    breadcrumb::setPhase(Phase::BuildingApp);

    // The DLL is loaded while the application is "building", as a plugin is.
    HMODULE dll = nullptr;
    std::string dllPath = argValue(argc, argv, "dll");
    if (!dllPath.empty()) {
        fs::path p = dllPath;
        if (argValue(argc, argv, "odd") == "yes") { p = dir / kOddFolder / fs::path(dllPath).filename(); }
        dll = ::LoadLibraryW(p.wstring().c_str());
        if (dll == nullptr) {
            std::fprintf(stderr, "stand-in: the probe DLL did not load (%lu)\n", ::GetLastError());
            return 9;
        }
    }

    toRunning();
    if (scenario == "clean") {
        std::printf("QUITTING %lld\n", nowUs());
        std::fflush(stdout);
        breadcrumb::setPhase(Phase::ShutdownBegun);
        breadcrumb::setPhase(Phase::ShutdownStoppingReceiver);
        breadcrumb::setPhase(Phase::ShutdownUnloadingPlugins);
        breadcrumb::setPhase(Phase::ShutdownWritingMarker);
        breadcrumb::setPhase(Phase::ShutdownClosingWindow);
        breadcrumb::setPhase(Phase::Finished);
        return 0;
    }
    std::printf("READY 0\n");
    std::fflush(stdout);
    if (scenario == "run") {
        for (;;) { drawFrames(1); }
    }
    sleepMs(30);

    auto leave = [&] {
        if (scenario == "exe-exit") { std::exit(code); }
        if (scenario == "self-terminate") { ::TerminateProcess(::GetCurrentProcess(), static_cast<UINT>(code)); }
        if (scenario == "off-then-exit") {  // reports switched off in the page, the watcher still there
            breadcrumb::setFlag(breadcrumb::kFlagReportsOff, true);
            std::exit(code);
        }
        const char* name = scenario == "dll-exitprocess" ? "exitProbeExitProcess" : "exitProbeExit";
        auto fn = reinterpret_cast<LeaveFn>(reinterpret_cast<void*>(::GetProcAddress(dll, name)));
        if (fn != nullptr) { fn(code); }
    };
    if (scenario == "exe-return") { return code; }
    if (otherThread) {
        std::thread t(leave);
        for (;;) { sleepMs(1000); }
    }
    leave();
    std::fprintf(stderr, "stand-in: scenario '%s' did not end the process\n", scenario.c_str());
    return 9;
}

// ===========================================================================
// THE TEST
// ===========================================================================
std::wstring wide(const std::string& s) {
    if (s.empty()) { return std::wstring(); }
    const int n = ::MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) { ::MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n); }
    return out;
}

std::string selfPath() {
    char buf[MAX_PATH * 2] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    return std::string(buf, n);
}

fs::path scratch(const char* tag) {
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
    const fs::path dir = base / (std::string("cascade-exitrec-") + tag + "-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return dir;
}

struct Death {
    bool started = false;
    DWORD appExit = 0xDEAD0001ul;
    unsigned long appPid = 0;
    double quitMs = -1;  // from the stand-in's QUITTING stamp to the process having ended
    std::vector<fs::path> reports;
    std::string text;
    ParsedReport parsed;
    bool parsedOk = false;
    std::string record;  // the whole "sentinel: exit record: ..." line, or empty
};

// Starts a stand-in, waits for it to end (or ends it with `killWith` once it says READY) and for its watcher to go,
// then reads what was written.
Death live(const fs::path& dir, const std::string& scenario, const std::string& extra, int killWith = -1) {
    Death d;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readEnd = nullptr;
    HANDLE writeEnd = nullptr;
    if (!::CreatePipe(&readEnd, &writeEnd, &sa, 0)) { return d; }
    ::SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = L"\"" + wide(selfPath()) + L"\" --app \"--dir=" + wide(dir.string()) + L"\" --scenario=" +
                       wide(scenario) + L" " + wide(extra);
    cmd.push_back(L'\0');
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    PROCESS_INFORMATION pi{};
    const auto t0 = std::chrono::steady_clock::now();
    const BOOL ok = ::CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr,
                                     &si, &pi);
    ::CloseHandle(writeEnd);
    if (!ok) {
        ::CloseHandle(readEnd);
        return d;
    }
    ::CloseHandle(pi.hThread);
    d.started = true;
    d.appPid = pi.dwProcessId;

    std::string seen;
    auto pump = [&] {
        DWORD avail = 0;
        while (::PeekNamedPipe(readEnd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[1024];
            DWORD got = 0;
            if (!::ReadFile(readEnd, buf, sizeof(buf), &got, nullptr) || got == 0) { break; }
            seen.append(buf, got);
        }
    };
    HANDLE watch = nullptr;
    const auto deadline = t0 + std::chrono::seconds(30);
    bool killed = false;
    while (::WaitForSingleObject(pi.hProcess, 2) != WAIT_OBJECT_0 && std::chrono::steady_clock::now() < deadline) {
        pump();
        const std::size_t at = seen.find("SENTINEL ");
        if (watch == nullptr && at != std::string::npos && seen.find('\n', at) != std::string::npos) {
            const unsigned long pid = std::strtoul(seen.c_str() + at + 9, nullptr, 10);
            if (pid != 0) { watch = ::OpenProcess(SYNCHRONIZE, FALSE, pid); }
        }
        if (killWith >= 0 && !killed && contains(seen, "READY")) {
            ::TerminateProcess(pi.hProcess, static_cast<UINT>(killWith));
            killed = true;
        }
    }
    const long long endedUs = nowUs();
    pump();
    if (const std::size_t q = seen.find("QUITTING "); q != std::string::npos) {
        d.quitMs = static_cast<double>(endedUs - std::strtoll(seen.c_str() + q + 9, nullptr, 10)) / 1000.0;
    }
    if (::WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0) {
        ::GetExitCodeProcess(pi.hProcess, &d.appExit);
    } else {
        ::TerminateProcess(pi.hProcess, 99);
    }
    // The watcher may have started and gone before its number was read: then there is nothing to wait for.
    const std::size_t at = seen.find("SENTINEL ");
    if (watch == nullptr && at != std::string::npos) {
        const unsigned long pid = std::strtoul(seen.c_str() + at + 9, nullptr, 10);
        if (pid != 0) { watch = ::OpenProcess(SYNCHRONIZE, FALSE, pid); }
    }
    if (watch != nullptr) {
        ::WaitForSingleObject(watch, 5000);
        ::CloseHandle(watch);
    }
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(readEnd);

    std::error_code ec;
    const std::string mid = "-" + std::to_string(d.appPid) + "-";
    for (const auto& e : fs::directory_iterator(dir / "crashes", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("crash-", 0) == 0 && contains(n, mid) && n.size() > 4 && n.compare(n.size() - 4, 4, ".txt") == 0) {
            d.reports.push_back(e.path());
        }
    }
    if (d.reports.size() == 1) {
        d.text = readFile(d.reports[0]);
        d.parsedOk = parseReportText(d.text, d.parsed);
        const std::size_t from = d.text.find(kRecordLead);
        if (from != std::string::npos) { d.record = d.text.substr(from, d.text.find('\n', from) - from); }
    }
    return d;
}

std::string dllArg(const std::string& path) { return "\"--dll=" + path + "\""; }
std::string leaf(const std::string& path) { return fs::path(path).filename().string(); }

// "<lead><module>+0x<hex> <tail>"
bool recordNames(const std::string& record, const char* how, const std::string& module, const char* thread) {
    const std::string lead = std::string(kRecordLead) + "the program ended itself: " + how + " was called from " + module + "+0x";
    if (record.rfind(lead, 0) != 0) { return false; }
    std::size_t i = lead.size();
    const std::size_t digits = i;
    while (i < record.size() && std::strchr("0123456789ABCDEF", record[i]) != nullptr) { ++i; }
    return i > digits && record.substr(i) == std::string(" ") + thread;
}

void show(const char* tag, const Death& d) {
    std::printf("%s: exit 0x%08lX, %zu report(s)\n  reason: %s\n  record: %s\n", tag, d.appExit, d.reports.size(),
                d.parsed.reason.c_str(), d.record.c_str());
}

const char* const kMain = "on the main (window) thread";
const char* const kOther = "on another thread";
// An exit() in a module with its own copy of the C runtime reaches Windows as ExitProcess: the words say both.
std::string viaProcess(const char* thread) {
    return std::string(thread) + ", directly or by that module's own copy of the C runtime's exit";
}

// What the processes above cannot show: the writer's refusals and the watcher's, in this process, on a page of its own. The hooks are not installed here.
void rules() {
    alignas(64) static breadcrumb::Page page;
    auto fresh = [](Phase phase) {
        std::memset(&page, 0, sizeof(page));
        breadcrumb::attach(&page.crumb);
        breadcrumb::attachExitCaller(&page.caller);
        breadcrumb::noteExitRecordingArmed();
        breadcrumb::setPhase(phase);
    };
    auto snapshot = [] {
        breadcrumb::Snapshot s = breadcrumb::read(&page.crumb);
        breadcrumb::readExitCaller(&page.caller, s);
        return s;
    };
    auto note = [](breadcrumb::ExitCall call, const char* module, std::uint64_t offset) {
        breadcrumb::noteExitCaller(call, breadcrumb::ExitThread::Other, module, offset);
    };
    using breadcrumb::ExitCall;

    // Reports off: nothing is written into the page at all.
    fresh(Phase::Running);
    breadcrumb::setFlag(breadcrumb::kFlagReportsOff, true);
    note(ExitCall::CExit, "a.dll", 0x10);
    CHECK(snapshot().exitCall == ExitCall::None && page.caller.module[0] == '\0' && page.caller.offset == 0);
    CHECK(sentinelExitRecordLine(snapshot(), true, 0).empty());
    // The shutdown's last stage: nothing written, and nothing said even of a code that is not 0.
    fresh(Phase::ShutdownClosingWindow);
    note(ExitCall::ExitProcess, "a.dll", 0x10);
    CHECK(snapshot().exitCall == ExitCall::None);
    CHECK(sentinelExitRecordLine(snapshot(), true, 3).empty());
    // The first record stays.
    fresh(Phase::Running);
    note(ExitCall::CExit, "first.dll", 0x1A2B);
    note(ExitCall::ExitProcess, "second.dll", 0x99);
    CHECK(sentinelExitRecordLine(snapshot(), true, 0) ==
          "sentinel: exit record: the program ended itself: exit() was called from first.dll+0x1A2B on another thread");
    // A crash code, an unknown code and a process that was not recording say nothing.
    CHECK(sentinelExitRecordLine(snapshot(), true, 0xC0000005ul).empty());
    CHECK(sentinelExitRecordLine(snapshot(), true, kWindowsHungCloseCode).empty());
    CHECK(sentinelExitRecordLine(snapshot(), false, 0).empty());
    CHECK(sentinelExitRecordLine(snapshot(), true, sentinelPosixExitCode(breadcrumb::ExitHow::Exited, 0)).empty());
    breadcrumb::Snapshot unarmed = snapshot();
    unarmed.exitArmed = false;
    CHECK(sentinelExitRecordLine(unarmed, true, 0).empty());
    CHECK(sentinelExitRecordLine(breadcrumb::Snapshot(), true, 0).empty());
    // Whatever the page holds, only a plain file name is printed.
    for (const char* bad : {"C:\\Users\\Somebody\\x.dll", "folder/x.dll", "two words.dll", "unknown-image", "?????.dll", ""}) {
        fresh(Phase::Running);
        note(ExitCall::CExit, bad, 0x40);
        CHECK(sentinelExitRecordLine(snapshot(), true, 0) ==
              "sentinel: exit record: the program ended itself: exit() was called from an unknown module on another thread");
    }
    // A name longer than the field is cut and terminated.
    fresh(Phase::Running);
    note(ExitCall::CExit, std::string(200, 'a').c_str(), 1);
    CHECK(std::strlen(snapshot().exitModule) == breadcrumb::kExitModuleChars - 1);
    // A log section that is already full keeps the record as its last line, and the reader keeps it.
    fresh(Phase::Running);
    note(ExitCall::CExit, "full.dll", 0x7);
    SentinelFacts f;
    f.exitKnown = true;
    f.crumb = snapshot();
    f.nowMs = breadcrumb::nowMs();
    const SentinelVerdict v = decideSentinel(f);
    SentinelReportInfo info;
    for (int i = 0; i < DiagLog::kRingLines; ++i) { info.logLines.push_back("line " + std::to_string(i)); }
    info.logTotalLines = info.logLines.size();
    ParsedReport parsed;
    CHECK(parseReportText(renderSentinelReport(v, info), parsed));
    CHECK(parsed.log.size() == static_cast<std::size_t>(DiagLog::kRingLines));
    CHECK(!parsed.log.empty() && parsed.log.back() == v.exitRecord && parsed.log.front() == "line 1");
    CHECK(contains(uploadJson(parsed, ""), v.exitRecord));
    breadcrumb::attachExitCaller(nullptr);
    breadcrumb::attach(nullptr);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--sentinel") == 0) { return runSentinelMain(argc, argv); }
    if (argc >= 2 && std::strcmp(argv[1], "--app") == 0) { return standIn(argc, argv); }
    if (argc < 3) {
        std::printf("usage: test_win_exit_record <exit_probe_md.dll> <exit_probe_mt.dll>\n");
        return 1;
    }
    const std::string md = argv[1];
    const std::string mt = argv[2];
    const std::string self = leaf(selfPath());
    const std::string crashZero = std::string(kSentinelReasonCrash) +
                                  " - exit code 0 before the shutdown had finished; phase running; silent 0 s";
    rules();

    // 1. exit(0) from the executable's own code, and a return from main.
    for (const char* scenario : {"exe-exit", "exe-return"}) {
        const Death d = live(scratch(scenario), scenario, "");
        show(scenario, d);
        CHECK(d.appExit == 0 && d.reports.size() == 1 && d.parsedOk);
        CHECK(d.parsed.reason == crashZero);
        CHECK(recordNames(d.record, "exit()", self, kMain));
    }
    // 2. exit(0) from a DLL. A shared C runtime runs the application's exit hook; a plugin's own copy does not, and
    //    the ending is seen as the ExitProcess it becomes.
    {
        const Death d = live(scratch("md-exit"), "dll-exit", dllArg(md));
        show("exit() from a /MD DLL", d);
        CHECK(d.appExit == 0 && d.reports.size() == 1);
        CHECK(d.parsed.reason == crashZero);
        CHECK(recordNames(d.record, "exit()", leaf(md), kMain));
    }
    {
        const Death d = live(scratch("mt-exit"), "dll-exit", dllArg(mt));
        show("exit() from a /MT DLL", d);
        CHECK(d.appExit == 0 && d.reports.size() == 1);
        CHECK(recordNames(d.record, "ExitProcess", leaf(mt), viaProcess(kMain).c_str()));
    }
    // 3. ExitProcess(0) called directly from the DLL, either way it is built.
    for (const std::string& dll : {md, mt}) {
        const Death d = live(scratch("exitprocess"), "dll-exitprocess", dllArg(dll));
        show("ExitProcess from a DLL", d);
        CHECK(d.appExit == 0 && d.reports.size() == 1);
        CHECK(recordNames(d.record, "ExitProcess", leaf(dll), viaProcess(kMain).c_str()));
    }
    // ...and from a thread that is not the window's.
    {
        const Death d = live(scratch("md-other"), "dll-exit", dllArg(md) + " --thread=other");
        show("exit() from a /MD DLL on another thread", d);
        CHECK(recordNames(d.record, "exit()", leaf(md), kOther));
        const Death e = live(scratch("mt-other"), "dll-exit", dllArg(mt) + " --thread=other");
        show("exit() from a /MT DLL on another thread", e);
        CHECK(recordNames(e.record, "ExitProcess", leaf(mt), viaProcess(kOther).c_str()));
    }
    // 4. TerminateProcess with code 0 from ANOTHER process, and 5. from inside: no record, and the words say so
    //    without claiming it came from outside.
    {
        const Death d = live(scratch("killed"), "run", "", 0);
        show("TerminateProcess from outside", d);
        CHECK(d.appExit == 0 && d.reports.size() == 1);
        CHECK(d.parsed.reason == crashZero);
        CHECK(d.record == kNoRecordWords);
        const Death e = live(scratch("self"), "self-terminate", "");
        show("TerminateProcess from inside", e);
        CHECK(e.appExit == 0 && e.reports.size() == 1);
        CHECK(e.record == kNoRecordWords);
        // The two records differ from each other in nothing, and neither changes the group.
        CHECK(!d.parsed.signature.empty() && d.parsed.signature == e.parsed.signature);
    }
    // TWO MODULES, ONE GROUP: the record is not part of the reason or the signature.
    {
        const Death a = live(scratch("group-a"), "dll-exit", dllArg(md));
        const Death b = live(scratch("group-b"), "dll-exit", dllArg(mt));
        const Death c = live(scratch("group-c"), "run", "", 0);
        CHECK(a.record != b.record && !a.record.empty() && !b.record.empty());
        CHECK(a.parsed.signature == b.parsed.signature && a.parsed.signature == c.parsed.signature);
        CHECK(a.parsed.reason == b.parsed.reason && a.parsed.reason == c.parsed.reason);
        // IT IS SENT: the line is in the request the uploader would make, whole.
        const std::string body = uploadJson(a.parsed, "");
        CHECK(contains(body, a.record));
    }
    // 6. exit(3) and exit(1) from the DLL: the record, and the words and class those codes had.
    for (int code : {3, 1}) {
        const std::string extra = dllArg(md) + " --code=" + std::to_string(code);
        const Death d = live(scratch("code"), "dll-exit", extra);
        show("exit(n) from a DLL", d);
        CHECK(d.appExit == static_cast<DWORD>(code) && d.reports.size() == 1);
        const std::string words = code == 3 ? "unknown exit code"
                                            : "exit code 1 (as taskkill /F leaves it, or the application ended itself)";
        CHECK(d.parsed.reason == std::string(kSentinelReasonOutside) + " - " + words + "; phase running; silent 0 s");
        CHECK(recordNames(d.record, "exit()", leaf(md), kMain));
    }
    // 7. A clean quit through the shutdown files nothing.
    {
        const fs::path dir = scratch("clean");
        const Death d = live(dir, "clean", dllArg(md));
        CHECK(d.started && d.appExit == 0 && d.reports.empty());
    }
    // 8. Reports off: nothing is filed, with the switch off from the start and switched off in the page.
    {
        const Death d = live(scratch("off"), "dll-exit", dllArg(md) + " --diag=off");
        CHECK(d.appExit == 0 && d.reports.empty());
        const Death e = live(scratch("off-later"), "off-then-exit", "");
        CHECK(e.appExit == 0 && e.reports.empty());
    }
    // 9. A folder with a space and letters outside ASCII: the file name and nothing of the folder.
    {
        const fs::path dir = scratch("odd");
        std::error_code ec;
        fs::create_directories(dir / kOddFolder, ec);
        fs::copy_file(md, dir / kOddFolder / leaf(md), fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
        const Death d = live(dir, "dll-exit", dllArg(md) + " --odd=yes");
        show("a DLL in an odd folder", d);
        CHECK(recordNames(d.record, "exit()", leaf(md), kMain));
        CHECK(!contains(d.record, "\\") && !contains(d.record, "/") && !contains(d.record, "ins "));
    }

    // WHAT THE HOOK COSTS THE ORDINARY QUIT: the time from the start of the shutdown to the process having ended, with
    // the hooks armed and without, alternated so that a busy machine weighs on both. Printed for the report; the bound is wide
    // because other builds run beside the tests.
    {
        std::vector<double> with, without;
        for (int i = 0; i < 15; ++i) {
            const Death a = live(scratch("quit-on"), "clean", "");
            const Death b = live(scratch("quit-off"), "clean", "--hooks=off");
            CHECK(a.appExit == 0 && b.appExit == 0 && a.reports.empty() && b.reports.empty());
            CHECK(a.quitMs >= 0 && b.quitMs >= 0);
            with.push_back(a.quitMs);
            without.push_back(b.quitMs);
        }
        std::sort(with.begin(), with.end());
        std::sort(without.begin(), without.end());
        std::printf("clean quit, shutdown to process gone, median of 15: %.2f ms with the exit hooks, %.2f ms without\n",
                    with[7], without[7]);
        CHECK(with[7] < without[7] + 100.0);
    }

    return testSummary("test_win_exit_record");
}
