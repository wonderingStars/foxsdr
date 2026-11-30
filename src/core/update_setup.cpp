// update_setup.cpp - see update_setup.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/update_setup.hpp"

#include <cstdlib>

#include "core/package_identity.hpp"  // fakePackageSeamsOpen: is this a test or bounded run
#include "core/updater.hpp"           // wellFormedVersion

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace cascade::core {

namespace {

std::string lowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return out;
}

#if defined(_WIN32)
std::string narrowAscii(const wchar_t* w) {
    // A setup's name is ASCII. Any other character becomes '?', which no setup name holds, so such a name simply does not match.
    std::string out;
    for (; w != nullptr && *w != L'\0'; ++w) { out.push_back(*w < 128 ? static_cast<char>(*w) : '?'); }
    return out;
}

struct WindowSearch {
    const std::vector<unsigned long>* pids = nullptr;
    HWND best = nullptr;
    long long bestArea = 0;
    HWND minimised = nullptr;
};

BOOL CALLBACK considerWindow(HWND window, LPARAM param) {
    auto& search = *reinterpret_cast<WindowSearch*>(param);
    DWORD pid = 0;
    ::GetWindowThreadProcessId(window, &pid);
    bool ours = false;
    for (const unsigned long p : *search.pids) { ours = ours || p == pid; }
    // NOTHING HERE SENDS THE OTHER PROGRAM A MESSAGE (no window text is read): a setup that has stopped answering must not stop FoxSDR.
    if (!ours || !::IsWindowVisible(window)) { return TRUE; }
    if (::IsIconic(window)) {
        if (search.minimised == nullptr) { search.minimised = window; }
        return TRUE;
    }
    RECT r{};
    if (!::GetWindowRect(window, &r)) { return TRUE; }
    // Setup is a Delphi program: besides the wizard it has a visible application window with no size, which is never the one to show.
    const long long area = static_cast<long long>(r.right - r.left) * static_cast<long long>(r.bottom - r.top);
    if (area > search.bestArea) {
        search.bestArea = area;
        search.best = window;
    }
    return TRUE;
}
#endif

}  // namespace

bool isUpdateSetupImageName(const std::string& imageName) {
    const std::string name = lowerAscii(imageName);
    const std::string prefix = "foxsdr-setup-";
    const std::size_t extension = 4;  // ".exe" and ".tmp"
    if (name.size() <= prefix.size() + extension || name.compare(0, prefix.size(), prefix) != 0) { return false; }
    const std::string tail = name.substr(name.size() - extension);
    if (tail != ".exe" && tail != ".tmp") { return false; }
    return wellFormedVersion(name.substr(prefix.size(), name.size() - prefix.size() - extension));
}

std::vector<unsigned long> updateSetupAmong(const std::vector<ProcessEntry>& processes, unsigned long selfPid) {
    std::vector<unsigned long> out;
    for (const ProcessEntry& p : processes) {
        if (p.pid != selfPid && isUpdateSetupImageName(p.image)) { out.push_back(p.pid); }
    }
    return out;
}

std::vector<unsigned long> runningUpdateSetups() {
#if defined(_WIN32)
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) { return {}; }
    // THIS USER'S SESSION ONLY: another signed-in person's setup is not ours to speak of. A process whose session cannot be asked is kept.
    DWORD ownSession = 0;
    const bool knowOwn = ::ProcessIdToSessionId(::GetCurrentProcessId(), &ownSession) != FALSE;
    std::vector<ProcessEntry> processes;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Process32FirstW(snapshot, &entry); more != FALSE; more = ::Process32NextW(snapshot, &entry)) {
        DWORD session = 0;
        if (knowOwn && ::ProcessIdToSessionId(entry.th32ProcessID, &session) != FALSE && session != ownSession) { continue; }
        processes.push_back({entry.th32ProcessID, narrowAscii(entry.szExeFile)});
    }
    ::CloseHandle(snapshot);
    return updateSetupAmong(processes, ::GetCurrentProcessId());
#else
    return {};
#endif
}

std::vector<unsigned long> runningUpdateSetupsForWindow() {
    if (fakePackageSeamsOpen()) {
        const char* look = std::getenv("FOXSDR_LOOK_FOR_UPDATE_SETUP");
        if (look == nullptr || *look == '\0') { return {}; }
    }
    return runningUpdateSetups();
}

void* updateSetupWindow(const std::vector<unsigned long>& pids) {
#if defined(_WIN32)
    if (pids.empty()) { return nullptr; }
    WindowSearch search;
    search.pids = &pids;
    ::EnumWindows(&considerWindow, reinterpret_cast<LPARAM>(&search));
    return search.best != nullptr ? search.best : search.minimised;
#else
    (void)pids;
    return nullptr;
#endif
}

bool bringUpdateSetupForward(const std::vector<unsigned long>& pids) {
#if defined(_WIN32)
    const HWND window = static_cast<HWND>(updateSetupWindow(pids));
    if (window == nullptr) { return false; }
    if (::IsIconic(window)) { ::ShowWindowAsync(window, SW_RESTORE); }
    return ::SetForegroundWindow(window) != FALSE;
#else
    (void)pids;
    return false;
#endif
}

bool UpdateSetupWatch::claim(std::uint64_t nowSeconds) {
    const std::vector<unsigned long> pids = list_ ? list_() : std::vector<unsigned long>();
    lookedAt_ = nowSeconds;
    if (pids.empty()) {
        clear();
        return false;
    }
    active_ = true;
    showFailed_ = !(show_ && show_(pids));
    return true;
}

bool UpdateSetupWatch::poll(std::uint64_t nowSeconds) {
    if (!active_ || nowSeconds < lookedAt_ + kUpdateSetupLookAgainSeconds) { return false; }
    lookedAt_ = nowSeconds;
    if (list_ && !list_().empty()) { return false; }
    clear();
    return true;
}

}  // namespace cascade::core
