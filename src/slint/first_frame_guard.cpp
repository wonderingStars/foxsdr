// first_frame_guard.cpp - see first_frame_guard.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "first_frame_guard.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#endif

#include "core/i18n.hpp"
#include "core/relaunch_marker.hpp"
#include "core/sentinel.hpp"

namespace foxsdr::slintguard {

using cascade::i18n::tr;

// ---- the rules -------------------------------------------------------------------------------------------------------------------------

Verdict decide(const Ending& e) {
    if (e.windowHadStarted || e.sessionEnding) { return Verdict::LetItBe; }
    // 0xCFFFFFFF is "Close the program" pressed on a window Windows judged hung: a person's choice, which is not undone.
    if (e.exitCode == cascade::core::kWindowsHungCloseCode || !cascade::core::isCrashLikeExitCode(e.exitCode)) { return Verdict::LetItBe; }
    return e.wasRestart ? Verdict::GiveUp : Verdict::StartAgain;
}

bool shouldGuard(bool bounded, const char* boundedEnv, bool isRestart) {
    if (isRestart) { return false; }
    return !bounded || (boundedEnv != nullptr && std::strcmp(boundedEnv, "1") == 0);
}

bool windowHasStarted(long long msInLoop, long ticks) { return msInLoop >= kStartedAfterMs && ticks >= kStartedAfterTicks; }

Mark parseMark(const std::string& value) {
    Mark m;
    const std::size_t a = value.find(':');
    const std::size_t b = a == std::string::npos ? a : value.find(':', a + 1);
    if (b == std::string::npos) { return m; }
    const auto number = [&value](std::size_t from, std::size_t to, int base, unsigned long long& out) {
        if (to <= from || to - from > 16) { return false; }
        out = 0;
        for (std::size_t i = from; i < to; ++i) {
            const char c = value[i];
            int d = -1;
            if (c >= '0' && c <= '9') { d = c - '0'; }
            else if (base == 16 && c >= 'a' && c <= 'f') { d = c - 'a' + 10; }
            else if (base == 16 && c >= 'A' && c <= 'F') { d = c - 'A' + 10; }
            if (d < 0) { return false; }
            out = out * static_cast<unsigned long long>(base) + static_cast<unsigned long long>(d);
        }
        return true;
    };
    unsigned long long pid = 0, code = 0, handle = 0;
    if (!number(0, a, 10, pid) || !number(a + 1, b, 16, code) || !number(b + 1, value.size(), 10, handle)) { return m; }
    m.present = true;
    m.firstPid = static_cast<unsigned long>(pid);
    m.firstExit = static_cast<unsigned long>(code);
    m.startedEvent = static_cast<std::uintptr_t>(handle);
    return m;
}

namespace {

// THE REMEMBERED GRAPHICS-DRIVER FAULT (core/relaunch_marker.hpp): when the last run died inside a graphics card's driver, this start is the restarted one
// from the first frame. Windows only: the marker is written by the Windows crash handler.
void rememberedGraphicsFault(Mark& m) {
#if defined(_WIN32)
    const std::string path = cascade::core::graphicsFaultMarkerPath();
    if (path.empty()) { return; }
    const cascade::core::GraphicsFaultMarker g = cascade::core::readGraphicsFaultMarker(path);
    if (!g.present) { return; }
    cascade::core::GlChoice choice = cascade::core::GlChoice::Unset;   // FOXSDR_GL, the setting the classic window's start-up reads, is honoured the same way
    if (const char* gl = std::getenv("FOXSDR_GL")) {
        if (_stricmp(gl, "hardware") == 0) { choice = cascade::core::GlChoice::Hardware; }
        if (_stricmp(gl, "software") == 0) { choice = cascade::core::GlChoice::Software; }
    }
    const cascade::core::GraphicsStartDecision d = cascade::core::decideGraphicsStart(g, cascade::core::readDriverIdentity(g.module), choice);
    if (const std::string line = cascade::core::graphicsStartLine(d, g); !line.empty()) { std::fprintf(stderr, "foxsdr-slint: %s\n", line.c_str()); }
    if (d.clearMarker) { cascade::core::clearGraphicsFaultMarker(path); }
    if (!d.software) { return; }
    m.present = true;   // the restarted program's start: Skia's software renderer, and no guard of its own
    m.remembered = true;
    m.module = g.module;
    m.noticeDue = d.showNotice;
    if (d.showNotice) { cascade::core::writeGraphicsFaultMarker(path, cascade::core::withNoticeShown(g)); }   // told once: written before it is shown
#else
    (void)m;
#endif
}

}  // namespace

Mark takeMark() {
    Mark m;
    const char* v = std::getenv(kMarkEnv);
    if (v != nullptr && *v != '\0') {
        m = parseMark(v);
#if defined(_WIN32)
        ::SetEnvironmentVariableA(kMarkEnv, nullptr);   // removed from both copies of the environment
        _putenv_s(kMarkEnv, "");
#else
        ::unsetenv(kMarkEnv);
#endif
    }
    if (!m.present) { rememberedGraphicsFault(m); }
    return m;
}

// ---- the words ---------------------------------------------------------------------------------------------------------------------------

std::string noticeTitle() { return tr("FoxSDR started again"); }
std::string noticeTitle(const Mark& m) { return m.remembered ? cascade::core::graphicsNoticeTitle() : noticeTitle(); }
std::string noticeSentence(const Mark& m) { return m.remembered ? cascade::core::graphicsNoticeText(m.module) : noticeSentence(); }
std::string noticeSentence() { return tr("FoxSDR stopped before its window appeared, so it started again without using the graphics card."); }
std::string gaveUpSentence() {
    return tr("FoxSDR stopped again before its window appeared, even without using the graphics card, so it has not tried again.");
}

#if defined(_WIN32)

namespace {

constexpr const wchar_t* kCmdLineEnv = L"FOXSDR_GFX_GUARD_CMDLINE";   // to the guard: the program's own command line
constexpr const wchar_t* kTextEnv = L"FOXSDR_GFX_GUARD_TEXT";         // to the guard: the message, already in the person's language

std::wstring wide(const std::string& s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) { ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n); }
    return w;
}

std::string narrow(const std::wstring& w) {
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) { ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr); }
    return s;
}

std::wstring envValue(const wchar_t* name) {
    const DWORD n = ::GetEnvironmentVariableW(name, nullptr, 0);
    if (n == 0) { return std::wstring(); }
    std::wstring v(n, L'\0');
    const DWORD got = ::GetEnvironmentVariableW(name, v.data(), n);
    v.resize(got < n ? got : 0);
    return v;
}

std::wstring ownExe() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) { return std::wstring(); }
    return std::wstring(buf.data(), n);
}

// This process's environment as a block for CreateProcess, without the names in `drop` and with `add` appended. Built as a block of its own so
// that this process's environment, which its other threads may be reading, is never changed.
std::vector<wchar_t> environmentBlock(const std::vector<std::wstring>& drop, const std::vector<std::wstring>& add) {
    std::vector<wchar_t> out;
    wchar_t* const all = ::GetEnvironmentStringsW();
    for (const wchar_t* p = all; p != nullptr && *p != L'\0'; p += std::wcslen(p) + 1) {
        const std::wstring entry(p);
        bool dropped = false;
        for (const std::wstring& name : drop) {
            dropped = dropped || (entry.size() > name.size() && entry[name.size()] == L'=' && ::_wcsnicmp(entry.c_str(), name.c_str(), name.size()) == 0);
        }
        if (!dropped) { out.insert(out.end(), p, p + entry.size() + 1); }
    }
    if (all != nullptr) { ::FreeEnvironmentStringsW(all); }
    for (const std::wstring& entry : add) { out.insert(out.end(), entry.c_str(), entry.c_str() + entry.size() + 1); }
    out.push_back(L'\0');
    return out;
}

HANDLE inheritableEvent() {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return ::CreateEventW(&sa, TRUE, FALSE, nullptr);   // manual reset: once set it stays set
}

// Starts `commandLine` of this executable, handing it exactly `handles` (made inheritable) and, when they are files or pipes, `out` and `err`
// as its standard output and error.
bool startSelf(std::wstring commandLine, std::vector<wchar_t>& environment, std::vector<HANDLE> handles, HANDLE out, HANDLE err, PROCESS_INFORMATION& pi) {
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    const auto usable = [](HANDLE h) {
        if (h == nullptr || h == INVALID_HANDLE_VALUE) { return false; }
        const DWORD type = ::GetFileType(h);
        return type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE;
    };
    const auto pass = [&handles](HANDLE h) {
        for (const HANDLE seen : handles) {
            if (seen == h) { return; }
        }
        ::SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        handles.push_back(h);
    };
    if (usable(out) || usable(err)) {
        si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        if (usable(out)) { si.StartupInfo.hStdOutput = out; pass(out); }
        if (usable(err)) { si.StartupInfo.hStdError = err; pass(err); }
    }
    std::vector<unsigned char> attrBuf;
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    attrBuf.resize(size);
    auto* const attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    if (!::InitializeProcThreadAttributeList(attrs, 1, 0, &size)) { return false; }
    bool ok = ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), handles.size() * sizeof(HANDLE), nullptr, nullptr) != 0;
    if (ok) {
        si.lpAttributeList = attrs;
        const std::wstring exe = ownExe();
        ok = !exe.empty() && ::CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                              environment.data(), nullptr, &si.StartupInfo, &pi) != 0;
    }
    ::DeleteProcThreadAttributeList(attrs);
    return ok;
}

void say(const std::string& line) {
    const HANDLE h = ::GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) { return; }
    const std::string whole = line + "\n";
    DWORD wrote = 0;
    ::WriteFile(h, whole.data(), static_cast<DWORD>(whole.size()), &wrote, nullptr);
}

std::string hex(unsigned long code) {
    char b[16] = {};
    std::snprintf(b, sizeof(b), "0x%08lX", code);
    return b;
}

// Waits for the program: true when it said its window had started; otherwise `e` says how it ended. False with e.exitCode 0 when nothing
// can be waited on.
bool waitForStart(HANDLE program, HANDLE startedEvent, Ending& e) {
    const HANDLE both[2] = {startedEvent, program};   // the event first: a program that said so and then ended had started
    const DWORD r = ::WaitForMultipleObjects(2, both, FALSE, INFINITE);
    if (r == WAIT_OBJECT_0) { return true; }
    if (r != WAIT_OBJECT_0 + 1) { return false; }
    DWORD code = 0;
    if (::GetExitCodeProcess(program, &code)) { e.exitCode = code; }
    e.windowHadStarted = ::WaitForSingleObject(startedEvent, 0) == WAIT_OBJECT_0;
    e.sessionEnding = ::GetSystemMetrics(SM_SHUTTINGDOWN) != 0;
    return false;
}

}  // namespace

WindowStart::WindowStart(const Mark& mark) {
    if (mark.present && mark.startedEvent != 0) {
        event_ = reinterpret_cast<void*>(mark.startedEvent);
        ::SetHandleInformation(static_cast<HANDLE>(event_), HANDLE_FLAG_INHERIT, 0);   // nothing this program starts is given it
    }
}

WindowStart::~WindowStart() {
    if (event_ != nullptr) { ::CloseHandle(static_cast<HANDLE>(event_)); }
}

void WindowStart::started() {
    if (event_ != nullptr) { ::SetEvent(static_cast<HANDLE>(event_)); }
}

bool WindowStart::arm(bool bounded, const std::string& gaveUp) {
    if (event_ != nullptr) { return false; }
    const HANDLE started = inheritableEvent();
    if (started == nullptr) { return false; }
    HANDLE self = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), ::GetCurrentProcess(), ::GetCurrentProcess(), &self, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0)) {
        ::CloseHandle(started);
        return false;
    }
    std::wstring cmd = L"\"" + ownExe() + L"\" " + wide(kGuardArg) + L" " + std::to_wstring(reinterpret_cast<std::uintptr_t>(self)) + L" " +
                       std::to_wstring(reinterpret_cast<std::uintptr_t>(started));
    if (bounded) { cmd += L" " + wide(kQuietArg); }
    std::vector<wchar_t> env = environmentBlock({kCmdLineEnv, kTextEnv}, {std::wstring(kCmdLineEnv) + L"=" + ::GetCommandLineW(), std::wstring(kTextEnv) + L"=" + wide(gaveUp)});
    // A bounded run's guard writes where the run writes - through the C runtime's handles, which are the redirected ones even when a console was
    // borrowed. A real session's standard error is the log's capture pipe, which dies with this process: it is not passed on.
    const auto crtHandle = [](std::FILE* f) {
        const int fd = ::_fileno(f);
        return fd >= 0 ? reinterpret_cast<HANDLE>(::_get_osfhandle(fd)) : INVALID_HANDLE_VALUE;
    };
    PROCESS_INFORMATION pi{};
    const bool ok = startSelf(cmd, env, {self, started}, bounded ? crtHandle(stdout) : nullptr, bounded ? crtHandle(stderr) : nullptr, pi);
    ::CloseHandle(self);
    if (!ok) {
        ::CloseHandle(started);
        return false;
    }
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    ::SetHandleInformation(started, HANDLE_FLAG_INHERIT, 0);
    event_ = started;
    return true;
}

RendererChoice::RendererChoice(bool restart) {
    if (!restart) { return; }
    const std::wstring before = envValue(L"SLINT_BACKEND");
    had_ = !before.empty();
    before_ = narrow(before);
    ::SetEnvironmentVariableW(L"SLINT_BACKEND", wide(kFallbackBackend).c_str());
    set_ = true;
}

RendererChoice::~RendererChoice() {
    if (set_) { ::SetEnvironmentVariableW(L"SLINT_BACKEND", had_ ? wide(before_).c_str() : nullptr); }
}

int runGuardMain(int argc, char** argv) {
    if (argc < 4 || std::strcmp(argv[1], kGuardArg) != 0) { return 2; }
    const HANDLE program = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::strtoull(argv[2], nullptr, 10)));
    const HANDLE startedEvent = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::strtoull(argv[3], nullptr, 10)));
    const bool quiet = argc >= 5 && std::strcmp(argv[4], kQuietArg) == 0;
    if (program == nullptr || startedEvent == nullptr || ::WaitForSingleObject(startedEvent, 0) == WAIT_FAILED || ::WaitForSingleObject(program, 0) == WAIT_FAILED) { return 2; }
    const unsigned long firstPid = ::GetProcessId(program);
    Ending first;
    if (waitForStart(program, startedEvent, first)) { return 0; }
    if (decide(first) != Verdict::StartAgain) { return 0; }

    // THE ONE RESTART.
    const std::wstring commandLine = envValue(kCmdLineEnv);
    const std::wstring message = envValue(kTextEnv);
    if (commandLine.empty()) { return 2; }
    const HANDLE again = inheritableEvent();
    if (again == nullptr) { return 1; }
    char code[16] = {};
    std::snprintf(code, sizeof(code), "%lx", first.exitCode);
    const std::wstring mark = wide(kMarkEnv) + L"=" + std::to_wstring(firstPid) + L":" + wide(code) + L":" + std::to_wstring(reinterpret_cast<std::uintptr_t>(again));
    std::vector<wchar_t> env = environmentBlock({kCmdLineEnv, kTextEnv, wide(kMarkEnv)}, {mark});
    say("first-frame guard: FoxSDR ended before its window had appeared (exit " + hex(first.exitCode) + "); starting it once more without the graphics card");
    PROCESS_INFORMATION pi{};
    if (!startSelf(commandLine, env, {again}, ::GetStdHandle(STD_OUTPUT_HANDLE), ::GetStdHandle(STD_ERROR_HANDLE), pi)) {
        say("first-frame guard: it could not be started again (Windows error " + std::to_string(::GetLastError()) + ")");
        return 1;
    }
    ::CloseHandle(pi.hThread);
    ::AllowSetForegroundWindow(pi.dwProcessId);
    Ending second;
    second.wasRestart = true;
    const bool ranOn = waitForStart(pi.hProcess, again, second);
    const Verdict v = ranOn ? Verdict::LetItBe : decide(second);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(again);
    if (v != Verdict::GiveUp) { return 0; }
    say("first-frame guard: FoxSDR ended again before its window had appeared, without the graphics card (exit " + hex(second.exitCode) + "); not starting it again");
    say(narrow(message));
    if (!quiet && !message.empty()) { ::MessageBoxW(nullptr, message.c_str(), L"FoxSDR", MB_OK | MB_ICONERROR | MB_SETFOREGROUND); }
    return 1;
}

#else  // not Windows: no guard.

WindowStart::WindowStart(const Mark&) {}
WindowStart::~WindowStart() {}
bool WindowStart::arm(bool, const std::string&) { return false; }
void WindowStart::started() {}
RendererChoice::RendererChoice(bool) {}
RendererChoice::~RendererChoice() {}
int runGuardMain(int, char**) { return 2; }

#endif

}  // namespace foxsdr::slintguard
