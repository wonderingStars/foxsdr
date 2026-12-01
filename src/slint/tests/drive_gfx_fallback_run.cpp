// drive_gfx_fallback_run.cpp - A GRAPHICS FAULT AT START-UP DOES NOT END FOXSDR (0.99.118, lane CF1; src/slint/first_frame_guard.hpp has the rules),
// through the real program. A copy of foxsdr-slint.exe in a scratch folder gets the test's own opengl32.dll beside it (tests/fake_gl/fake_opengl32.cpp):
// a driver that answers everything up to the real context and then fails it, as the field PC did (report 6A57922110FDDF3D). SLINT_BACKEND=winit-femtovg
// puts the first process on Slint's OpenGL renderer, the one that report's panic comes from. No line of the program injects anything.
//
//   G1  A HEALTHY START with the guard armed: the window runs its frames, exit 0, nothing is started again
//   G2  THE CONTEXT IS REFUSED: the first process ends in a fast-fail (0xC0000409) with the field's panic; it is started ONCE more on Skia's software
//       renderer, which comes up, runs its frames and says the notice
//   G3  THE SAME FOR AN ACCESS VIOLATION (a jump to address 0 under slint_cpp.dll, the shape of "crash @ main")
//   G4  A SECOND FAULT on the software renderer: one restart, then the sentence and the end - never a third process
//   G5  A START THAT ENDS CLEANLY before the window has been up long enough: nothing is started again
//   G6  A BOUNDED RUN THAT DOES NOT ASK has no guard (every other test's runs are as they were)
//   G7  A CRASH AFTER THE WINDOW HAS STARTED is an ordinary crash: nothing is started again
//
// Each run reads the output of the whole chain: the pipe closes only when the last process of it has ended, so a chain that looped would never return
// (the ctest timeout is the bound). Registered with the GUI gate's label (windows are opened).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

// THE WORDS, spelled here and not taken from the program's headers: this test must build and fail against a program that has none of them.
const char* const kRestartLine = "first-frame guard: FoxSDR ended before its window had appeared";
const char* const kGaveUpLine = "first-frame guard: FoxSDR ended again before its window had appeared, without the graphics card";
const char* const kNoticeLine = "foxsdr-slint: window notice: FoxSDR stopped before its window appeared, so it started again without using the graphics card.";
const char* const kGaveUpSentence = "FoxSDR stopped again before its window appeared, even without using the graphics card, so it has not tried again.";
const char* const kSoftwareRenderer = "Skia renderer (skia backend software";
const char* const kStartedLine = "foxsdr-slint: the window has started";

void setEnv(const char* name, const std::string& value) {
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
}

// The whole chain's output (stdout and stderr) and the FIRST process's exit code. Returns when every process holding the pipe has ended.
// NOT through a shell: the standard handles are given to the program outright (STARTF_USESTDHANDLES). Started through cmd's redirection, the
// program's attach to the parent's console leaves the C runtime writing to the pipe but moves the Win32 standard error to the console - and
// the panic's own words, which are written there, never arrive. The whole chain is in a job that ends with this function: a chain that
// looped would be killed at the bound and fail its checks, and nothing of a run is left behind.
std::string run(const std::string& cmd, unsigned long& code, const std::function<void(const std::string&)>& seen) {
    std::string out;
    code = ~0ul;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE readEnd = nullptr, writeEnd = nullptr;
    if (!::CreatePipe(&readEnd, &writeEnd, &sa, 1u << 16)) { return out; }
    ::SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
    const HANDLE nul = ::CreateFileA("NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    const HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
    limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    PROCESS_INFORMATION pi{};
    std::string line = cmd;
    const BOOL ok = ::CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
    ::CloseHandle(writeEnd);
    if (ok) {
        ::AssignProcessToJobObject(job, pi.hProcess);
        ::ResumeThread(pi.hThread);
        const auto t0 = std::chrono::steady_clock::now();
        char buf[4096];
        for (;;) {
            DWORD waiting = 0;
            if (!::PeekNamedPipe(readEnd, nullptr, 0, nullptr, &waiting, nullptr)) { break; }   // every writer has gone
            if (waiting > 0) {
                DWORD got = 0;
                if (!::ReadFile(readEnd, buf, sizeof(buf), &got, nullptr) || got == 0) { break; }
                out.append(buf, got);
                if (seen) { seen(out); }
                continue;
            }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(90)) {
                out += "\n[test] the chain was still running after 90 s and was ended\n";
                break;
            }
            ::Sleep(20);
        }
        if (::WaitForSingleObject(pi.hProcess, 10000) == WAIT_OBJECT_0) {
            DWORD c = 0;
            if (::GetExitCodeProcess(pi.hProcess, &c)) { code = c; }
        }
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
    ::CloseHandle(job);
    ::CloseHandle(readEnd);
    ::CloseHandle(nul);
    return out;
}

int count(const std::string& hay, const std::string& needle) {
    int n = 0;
    for (std::size_t at = 0; (at = hay.find(needle, at)) != std::string::npos; at += needle.size()) { ++n; }
    return n;
}

// The lines worth reading in the log of a run.
void show(const char* tag, unsigned long code, long long ms, const std::string& out) {
    std::printf("    %s: first process's exit 0x%08lX, chain over after %lld ms\n", tag, code, ms);
    std::size_t at = 0;
    while (at < out.size()) {
        std::size_t end = out.find('\n', at);
        if (end == std::string::npos) { end = out.size(); }
        const std::string line = out.substr(at, end - at);
        for (const char* want : {"first-frame guard", "window notice", "fake opengl32", "panicked", "Cannot create", "Slint: Build config", "frames painted", "bounded run: 2", "bounded run: 5 "}) {
            if (line.find(want) != std::string::npos) {
                std::printf("      | %.260s\n", line.c_str());
                break;
            }
        }
        at = end + 1;
    }
}

fs::path g_dir;
fs::path g_app;

std::string runApp(const char* tag, int frames, const char* backend, const char* fakeGl, bool guard, unsigned long& code, const std::function<void(const std::string&)>& seen = {}) {
    const fs::path cfg = g_dir / tag / "appdata" / "foxsdr" / "config.json";
    std::error_code ec;
    for (const char* sub : {"appdata", "local", "profile"}) { fs::create_directories(g_dir / tag / sub, ec); }
    fs::create_directories(cfg.parent_path(), ec);
    if (FILE* f = std::fopen(cfg.string().c_str(), "wb")) {
        std::fputs("{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"diagnosticsEnabled\": false, \"sourceKind\": \"siggen\", \"mainView\": \"receiver\", \"volume\": 0 }\n", f);
        std::fclose(f);
    }
    setEnv("APPDATA", (g_dir / tag / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / tag / "local").string());
    setEnv("USERPROFILE", (g_dir / tag / "profile").string());
    setEnv("HOME", (g_dir / tag / "profile").string());
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("SLINT_BACKEND", backend);
    setEnv("SLINT_DEBUG_PERFORMANCE", "refresh_lazy,console");   // Slint names its renderer on the error stream at the first frame
    setEnv("FOXSDR_FAKE_GL", fakeGl);
    setEnv("FOXSDR_FIRST_FRAME_GUARD", guard ? "1" : "");
    const auto t0 = std::chrono::steady_clock::now();
    const std::string out = run("\"" + (g_app / "foxsdr-slint.exe").string() + "\" --frames " + std::to_string(frames), code, seen);
    show(tag, code, std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(), out);
    if (FILE* f = std::fopen((g_dir / (std::string(tag) + ".out.txt")).string().c_str(), "wb")) {   // the whole output, kept with the folder when the test fails
        std::fwrite(out.data(), 1, out.size(), f);
        std::fclose(f);
    }
    return out;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_gfx_fallback_run\n");
    // Inherited by every process below: a crash here is the point of the test, and nothing may ask the desktop about it.
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    g_dir = fs::temp_directory_path() / ("foxsdr-gfx-fallback-" + std::to_string(::GetCurrentProcessId()));
    g_app = g_dir / "app";
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_app, ec);

    // THE COPY OF THE PROGRAM, with the test's opengl32.dll beside it. Never beside the build's own executables.
    const fs::path exe(FOXSDR_SLINT_EXE);
    CHECK(fs::exists(exe));
    CHECK(fs::exists(fs::path(FOXSDR_FAKE_GL_DLL)));
    fs::copy_file(exe, g_app / "foxsdr-slint.exe", ec);
    CHECK(!ec);
    for (const auto& e : fs::directory_iterator(exe.parent_path(), ec)) {
        if (e.is_regular_file() && e.path().extension() == ".dll") { fs::copy_file(e.path(), g_app / e.path().filename(), ec); }
    }
    fs::copy(exe.parent_path() / "resources", g_app / "resources", fs::copy_options::recursive, ec);
    fs::copy_file(FOXSDR_FAKE_GL_DLL, g_app / "opengl32.dll", ec);
    CHECK(!ec);

    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");   // no report leaves this computer from a test (core/report_send_guard.hpp)
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    for (const char* k : {"FOXSDR_GFX_FALLBACK", "FOXSDR_HANDOVER_RECORD", "FOXSDR_HANDOVER_AT", "FOXSDR_HANDOVER_FROM", "FOXSDR_INPUT_SCRIPT"}) { setEnv(k, ""); }

    unsigned long code = 0;
    // --- G1: a healthy start with the guard armed ---------------------------------------------------------------------------------------------
    {
        const std::string out = runApp("g1", 200, "winit-skia-software", "refuse", true, code);
        CHECK(code == 0);
        CHECK(out.find("frames painted") != std::string::npos);
        CHECK(count(out, kRestartLine) == 0);
        CHECK(count(out, kNoticeLine) == 0);
    }
    // --- G2: the context is refused ---------------------------------------------------------------------------------------------------------------
    {
        const std::string out = runApp("g2", 200, "winit-femtovg", "refuse", true, code);
        CHECK(out.find("Cannot create OpenGL context") != std::string::npos);   // the injected fault happened, with the field's words
        CHECK(code == 0xC0000409ul);                                            // ...and ended the first process as it did there
        CHECK(count(out, kRestartLine) == 1);                                   // started again, once
        CHECK(count(out, kSoftwareRenderer) == 1);                              // ...on the software renderer
        CHECK(count(out, "frames painted") == 1);                               // ...which ran to its end
        CHECK(count(out, kNoticeLine) == 1);                                    // ...and said so
        CHECK(count(out, kGaveUpLine) == 0);
        CHECK(count(out, "fake opengl32: wglCreateContextAttribsARB - refused") >= 1);
    }
    // --- G3: an access violation -------------------------------------------------------------------------------------------------------------------
    {
        const std::string out = runApp("g3", 200, "winit-femtovg", "crash", true, code);
        CHECK(code == 0xC0000005ul);
        CHECK(count(out, kRestartLine) == 1);
        CHECK(count(out, kSoftwareRenderer) == 1);
        CHECK(count(out, "frames painted") == 1);
        CHECK(count(out, kNoticeLine) == 1);
        CHECK(count(out, kGaveUpLine) == 0);
    }
    // --- G4: the software renderer faults too: one restart, a message, the end ----------------------------------------------------------------------
    {
        const std::string out = runApp("g4", 200, "winit-femtovg", "refuse+die-in-fallback", true, code);
        CHECK(code == 0xC0000409ul);
        CHECK(count(out, kRestartLine) == 1);                       // exactly one restart: no loop
        CHECK(count(out, "the process that carries the fallback mark is ended") == 1);   // the second fault happened, in the one restart
        CHECK(count(out, kGaveUpLine) == 1);
        CHECK(count(out, kGaveUpSentence) == 1);                    // the message the person is shown (a bounded run prints it and raises no dialog)
        CHECK(count(out, "frames painted") == 0);
    }
    // --- G5: a clean end before the window has been up long enough -------------------------------------------------------------------------------------
    {
        const std::string out = runApp("g5", 5, "winit-skia-software", "refuse", true, code);
        CHECK(code == 0);
        CHECK(out.find("frames painted") != std::string::npos);
        CHECK(count(out, kRestartLine) == 0);
    }
    // --- G6: a bounded run that does not ask has no guard ------------------------------------------------------------------------------------------------
    {
        const std::string out = runApp("g6", 200, "winit-femtovg", "refuse", false, code);
        CHECK(code == 0xC0000409ul);
        CHECK(count(out, kRestartLine) == 0);
        CHECK(count(out, "frames painted") == 0);
    }

    // --- G7: a crash AFTER the window has started is an ordinary crash: nothing is started again ------------------------------------------------------
    {
        const fs::path dieNow = g_dir / "g7.die-now";
        setEnv("FOXSDR_FAKE_GL_DIE_WHEN", dieNow.string());
        const std::string out = runApp("g7", 2000, "winit-skia-software", "refuse", true, code, [&dieNow](const std::string& soFar) {
            if (soFar.find(kStartedLine) != std::string::npos && !fs::exists(dieNow)) {
                if (FILE* f = std::fopen(dieNow.string().c_str(), "wb")) { std::fclose(f); }
            }
        });
        setEnv("FOXSDR_FAKE_GL_DIE_WHEN", "");
        CHECK(count(out, kStartedLine) == 1);                       // the window had started...
        CHECK(count(out, "the program is ended with an access violation, as asked") == 1);   // ...and then the crash happened
        CHECK(code == 0xC0000005ul);
        CHECK(count(out, kRestartLine) == 0);                       // not a start-up fault: no restart
        CHECK(count(out, "frames painted") == 0);
    }

    const int rc = testSummary("test_slint_gfx_fallback_run");
    if (rc == 0) {
        fs::remove_all(g_dir, ec);
    } else {
        std::printf("  kept for inspection: %s\n", g_dir.string().c_str());
    }
    return rc;
}
