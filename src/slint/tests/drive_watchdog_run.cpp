// drive_watchdog_run.cpp - the new window's own thread is under the freeze watchdog (lane SW1; a 28 s stall of that thread left no report).
//
// The REAL foxsdr-slint, bounded, on a scratch profile, its window thread held by the host's own `--diag-stall` flag (the one the classic window honours,
// tests/test_diag_hang.cpp). What a freeze leaves is read from the reports folder (FOXSDR_DIAG_DIR), and what it WOULD SEND is built with the uploader's own
// parser and body builder: nothing is sent (FOXSDR_NO_OUTSIDE_REPORTS, closed addresses).
//
//   1. a held window thread leaves ONE freeze report: watchdog `window`, thread `gui` / role `window`, the classic window's fields and words
//   2. an ordinary run leaves none
//   3. Diagnostics off: none
//   4. a debugger attached (Windows): none - a break is not a freeze
//   5. the whole process stopped and let go again (a PC asleep): none
//   6. the Performance meter's GPU counter read taking 5 s: the window thread does not wait for it (its worst tick stays short) and nothing is reported
//
// A window is opened: the GUI gate's label, run on the hidden desktop.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/crash_upload.hpp"
#include "silent_run.hpp"
#include "test_check.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

#if defined(_WIN32)

fs::path g_dir;

void setEnv(const char* name, const std::string& value) {
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

enum class Interference { None, Debugger, Sleep };

struct Run {
    bool started = false;
    DWORD exitCode = 0;
    std::string out;
    std::vector<std::string> reports;   // the text of every hang-*.txt this run left
};

// Suspend or resume every thread of the process, as a machine going to sleep stops all of them at once (the watchdog's own thread included).
bool wholeProcess(HANDLE process, const char* entry) {
    using Fn = LONG(NTAPI*)(HANDLE);
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const Fn fn = ntdll != nullptr ? reinterpret_cast<Fn>(::GetProcAddress(ntdll, entry)) : nullptr;
    return fn != nullptr && fn(process) >= 0;
}

Run runWindow(const std::string& tag, const std::string& args, bool diagnostics, Interference how = Interference::None) {
    Run r;
    const fs::path diag = g_dir / tag;
    std::error_code ec;
    fs::remove_all(diag, ec);
    fs::create_directories(diag, ec);
    const fs::path cfg = g_dir / (tag + ".json");
    {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"mainView\": \"receiver\", \"volume\": 0, "
             "\"diagnosticsEnabled\": "
          << (diagnostics ? "true" : "false") << " }\n";
    }
    std::string silentWhy;
    if (!silent_run::silenceSettingsFile(cfg, silentWhy)) {
        std::printf("  REFUSED to start the program, its settings would not be silent: %s\n", silentWhy.c_str());
        return r;
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());

    const fs::path log = g_dir / (tag + ".out");
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    const HANDLE out = ::CreateFileW(log.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (out == INVALID_HANDLE_VALUE) { return r; }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::string cmd = std::string("\"") + FOXSDR_SLINT_EXE + "\" " + args;
    const DWORD flags = how == Interference::Debugger ? DEBUG_ONLY_THIS_PROCESS : 0;
    if (!::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si, &pi)) {
        ::CloseHandle(out);
        return r;
    }
    r.started = true;
    const auto began = std::chrono::steady_clock::now();
    const auto tooLong = [&] { return std::chrono::steady_clock::now() - began > std::chrono::seconds(120); };

    if (how == Interference::Debugger) {
        // A debugger that does nothing but let the program run: its mere presence is what is tested.
        for (bool done = false; !done && !tooLong();) {
            DEBUG_EVENT e{};
            if (!::WaitForDebugEvent(&e, 500)) { continue; }
            DWORD how2 = DBG_CONTINUE;
            if (e.dwDebugEventCode == EXCEPTION_DEBUG_EVENT && e.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT) { how2 = DBG_EXCEPTION_NOT_HANDLED; }
            if (e.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && e.u.CreateProcessInfo.hFile != nullptr) { ::CloseHandle(e.u.CreateProcessInfo.hFile); }
            if (e.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && e.u.LoadDll.hFile != nullptr) { ::CloseHandle(e.u.LoadDll.hFile); }
            if (e.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT) { done = true; }
            ::ContinueDebugEvent(e.dwProcessId, e.dwThreadId, how2);
        }
    } else if (how == Interference::Sleep) {
        // Wait for the window to be turning over, stop the whole process for longer than the threshold, let it go.
        while (!tooLong() && readFile(log).find("the window has started") == std::string::npos && ::WaitForSingleObject(pi.hProcess, 100) == WAIT_TIMEOUT) {}
        std::this_thread::sleep_for(std::chrono::seconds(2));
        const bool stopped = wholeProcess(pi.hProcess, "NtSuspendProcess");
        std::this_thread::sleep_for(std::chrono::seconds(9));
        const bool let = wholeProcess(pi.hProcess, "NtResumeProcess");
        CHECK(stopped && let);
    }
    if (::WaitForSingleObject(pi.hProcess, 120000) != WAIT_OBJECT_0) {
        ::TerminateProcess(pi.hProcess, 99);   // the process this test started, by its handle
        ::WaitForSingleObject(pi.hProcess, 5000);
    }
    ::GetExitCodeProcess(pi.hProcess, &r.exitCode);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(out);
    r.out = readFile(log);
    for (const auto& e : fs::directory_iterator(diag / "crashes", ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("hang-", 0) == 0 && e.path().extension() == ".txt") { r.reports.push_back(readFile(e.path())); }
    }
    std::printf("    %s: exit %lu, %zu freeze report(s)\n", tag.c_str(), static_cast<unsigned long>(r.exitCode), r.reports.size());
    return r;
}

bool hasLine(const std::string& text, const std::string& line) {
    return text.find("\n" + line + "\n") != std::string::npos || text.find("\n" + line + "\r\n") != std::string::npos || text.rfind(line + "\n", 0) == 0;
}

// The host's own summary of a bounded run: "... host tick time over the last N ticks: mean a ms, p95 b ms, worst c ms, ...". -1 = no such line.
double worstTickMs(const std::string& out) {
    const std::size_t line = out.find("host tick time over the last");
    const std::size_t at = line == std::string::npos ? std::string::npos : out.find("worst ", line);
    return at == std::string::npos ? -1.0 : std::atof(out.c_str() + at + 6);
}

#endif

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_watchdog_run\n");
#if !defined(_WIN32)
    std::printf("  Windows only: nothing run here\n");
    return testSummary("test_slint_watchdog_run");
#else
    // Each run starts the real foxsdr-slint, which shows a real window and takes activation; a hidden desktop does not change that. Nothing runs unless
    // FOXSDR_TEST_TAKES_POINTER=1 is set on a machine nobody is using; otherwise the test says so and counts itself skipped, never passed.
    const char* takesPointer = std::getenv("FOXSDR_TEST_TAKES_POINTER");
    if (takesPointer == nullptr || std::string(takesPointer) != "1") {
        ++g_checksSkipped;
        std::printf("SKIP: test_slint_watchdog_run starts the real window program and shows a window; set FOXSDR_TEST_TAKES_POINTER=1 to run it\n");
        return testSummary("test_slint_watchdog_run");
    }
    g_dir = fs::temp_directory_path() / ("foxsdr-slint-watchdog-" + std::to_string(::GetCurrentProcessId()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "profile" / "AppData" / "Roaming", ec);
    fs::create_directories(g_dir / "profile" / "AppData" / "Local", ec);
    setEnv("USERPROFILE", (g_dir / "profile").string());
    setEnv("APPDATA", (g_dir / "profile" / "AppData" / "Roaming").string());
    setEnv("LOCALAPPDATA", (g_dir / "profile" / "AppData" / "Local").string());
    setEnv("FOXSDR_INSTANCE_SCOPE", "sw1watchdog" + std::to_string(::GetCurrentProcessId()));
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }

    std::printf("a held window thread leaves a freeze report\n");
    {
        const Run r = runWindow("stall", "--frames 900 --diag-stall 7000", true);
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.out.find("--diag-stall wedging the window thread for 7000 ms") != std::string::npos);
        CHECK(r.reports.size() == 1u);
        if (r.reports.size() == 1u) {
            const std::string& t = r.reports.front();
            // the classic window's words for its own window thread, line for line
            CHECK(t.rfind("kind: hang", 0) == 0);
            CHECK(hasLine(t, "watchdog: window"));
            CHECK(hasLine(t, "thread: gui"));
            CHECK(hasLine(t, "thread-role: window"));
            CHECK(hasLine(t, "pass-phase: none"));
            CHECK(hasLine(t, "threshold-ms: 5000"));
            CHECK(hasLine(t, "frame-scope: other"));
            CHECK(hasLine(t, "window-system: win32"));
            CHECK(t.find("\n--- outcome ---") != std::string::npos);   // the stall ended, and the report says so
            cascade::core::ParsedReport parsed;
            CHECK(cascade::core::parseReportText(t, parsed));
            const std::string body = cascade::core::uploadJson(parsed, "");
            CHECK(body.find("\"kind\":\"hang\"") != std::string::npos);
            CHECK(body.find("\"watchdog\":\"window\"") != std::string::npos);
            CHECK(body.find("\"threadRole\":\"window\"") != std::string::npos);
            CHECK(body.find("freeze: the frame was in other") != std::string::npos);
        }
    }

    std::printf("an ordinary run leaves none\n");
    {
        const Run r = runWindow("ordinary", "--frames 240", true);
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.reports.empty());
    }

    std::printf("Diagnostics off: none\n");
    {
        const Run r = runWindow("off", "--frames 240 --diag-stall 7000", false);
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.out.find("--diag-stall wedging the window thread") != std::string::npos);
        CHECK(r.reports.empty());
    }

    std::printf("a debugger attached: none\n");
    {
        const Run r = runWindow("debugger", "--frames 240 --diag-stall 7000", true, Interference::Debugger);
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.out.find("--diag-stall wedging the window thread") != std::string::npos);
        CHECK(r.reports.empty());
    }

    std::printf("the whole process stopped for 9 s and let go (a PC asleep): none\n");
    {
        const Run r = runWindow("asleep", "--frames 600", true, Interference::Sleep);
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.reports.empty());
    }

    std::printf("a GPU counter read that takes 5 s: the window thread goes on\n");
    {
        setEnv("FOXSDR_SLINT_PERF_HOLD_MS", "5000");
        const Run r = runWindow("counter", "--frames 240", true);
        setEnv("FOXSDR_SLINT_PERF_HOLD_MS", "");
        CHECK(r.started && r.exitCode == 0);
        CHECK(r.reports.empty());
        const double worst = worstTickMs(r.out);
        std::printf("    worst host tick %.1f ms\n", worst);
        CHECK(worst >= 0.0 && worst < 2500.0);
    }

    if (g_checksFailed.load() == 0) { fs::remove_all(g_dir, ec); }
    return testSummary("test_slint_watchdog_run");
#endif
}
