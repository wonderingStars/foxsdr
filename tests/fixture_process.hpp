// Starting tests/fixtures/update_setup_fixture.cpp under a chosen file name, for tests/test_fetch_place.cpp and tests/test_update_setup.cpp. Windows only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <filesystem>
#include <string>

namespace testfixture {

// A running copy of the fixture. The destructor ends it and waits, so the file can be removed afterwards.
class RunningCopy {
public:
    RunningCopy() = default;
    RunningCopy(const RunningCopy&) = delete;
    RunningCopy& operator=(const RunningCopy&) = delete;
    ~RunningCopy() { stop(); }

    // Starts `exe` (already in place) with "<ms>" and, when given, a window title. CreateProcess, never the shell: it cannot show a prompt.
    bool start(const std::filesystem::path& exe, unsigned ms, const std::wstring& title = std::wstring()) {
        stop();
        ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);   // inherited: a child that cannot load says so by failing
        std::wstring cmd = L"\"" + exe.wstring() + L"\" " + std::to_wstring(ms);
        if (!title.empty()) { cmd += L" \"" + title + L"\""; }
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(exe.wstring().c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) { return false; }
        ::CloseHandle(pi.hThread);
        process_ = pi.hProcess;
        pid_ = pi.dwProcessId;
        return true;
    }
    unsigned long pid() const { return pid_; }
    bool running() const { return process_ != nullptr && ::WaitForSingleObject(process_, 0) == WAIT_TIMEOUT; }
    void stop() {
        if (process_ == nullptr) { return; }
        if (::WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) { ::TerminateProcess(process_, 0); }
        ::WaitForSingleObject(process_, 10000);
        ::CloseHandle(process_);
        process_ = nullptr;
        pid_ = 0;
    }

private:
    HANDLE process_ = nullptr;
    unsigned long pid_ = 0;
};

}  // namespace testfixture
#endif
