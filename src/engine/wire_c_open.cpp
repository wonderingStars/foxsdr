// wire_c_open.cpp - see wire_c_open.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/wire_c_open.hpp"

#include <fstream>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#endif

namespace cascade::engine::wirec {

std::filesystem::path libraryFolderFor(const std::filesystem::path& base, const std::string& pluginName) {
    std::string safe;
    for (const unsigned char ch : pluginName) {
        const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-';
        safe += ok ? static_cast<char>(ch) : '_';
    }
    bool onlyDots = true;
    for (const char ch : safe) { onlyDots = onlyDots && ch == '.'; }
    if (safe.empty() || onlyDots) { safe = "plugin"; }
    if (safe.size() > 64) { safe.resize(64); }
    return base / "plugin-libs" / safe;
}

OpenCall recordingOpener(const std::string& file, std::shared_ptr<OpenRecord> keep) {
    return [file, keep](const std::string& what, bool isFolder, std::string&) {
        const std::string line = std::string(isFolder ? "folder " : "url ") + what + "\n";
        if (keep) {
            std::lock_guard<std::mutex> lk(keep->mutex);
            keep->lines += line;
        }
        if (!file.empty()) {
            std::ofstream out(std::filesystem::path(file), std::ios::app | std::ios::binary);
            out << line;
        }
        return true;
    };
}

bool openWithSystem(const std::string& what, bool isFolder, std::string& why) {
#if defined(_WIN32)
    std::wstring wide;
    wide.reserve(what.size());
    for (const unsigned char ch : what) { wide += static_cast<wchar_t>(ch); }   // the address is printable ASCII; a folder path is converted below
    if (isFolder) {
        const int n = MultiByteToWideChar(CP_UTF8, 0, what.c_str(), -1, nullptr, 0);
        if (n <= 0) {
            why = "the folder name could not be converted";
            return false;
        }
        wide.assign(static_cast<std::size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, what.c_str(), -1, wide.data(), n);
        wide.resize(static_cast<std::size_t>(n) - 1u);
    }
    // THIS RUNS ON A THREAD OF ITS OWN (openBounded): ShellExecute may hand the verb to a shell extension that needs COM on the calling thread; the documented requirement is
    // an STA with OLE1 DDE off (the same line source/sdrplay_service.cpp has before its ShellExecuteEx).
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const HINSTANCE r = ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if (SUCCEEDED(co)) { CoUninitialize(); }
    if (reinterpret_cast<INT_PTR>(r) <= 32) {
        why = isFolder ? "the folder could not be opened" : "the page could not be opened";
        return false;
    }
    return true;
#else
    (void)what;
    (void)isFolder;
    why = "opening is not available on this system";
    return false;
#endif
}

OpenResult openBounded(const OpenCall& call, const std::string& what, bool isFolder, std::chrono::milliseconds wait, std::shared_ptr<PendingOpen>& pending) {
    OpenResult out;
    if (pending) {
        out.why = "the system is still answering the last request; try again in a moment";
        return out;
    }
    if (!call) {
        out.why = "opening is not available on this system";
        return out;
    }
    const std::shared_ptr<PendingOpen> run = std::make_shared<PendingOpen>();
    run->folder = isFolder;
    try {
        // Everything the worker uses is a copy or lives in `run`: the control thread may be gone from this call, and from the engine, before the call returns.
        std::thread([call, what, isFolder, run] {
            std::string why;
            bool ok = false;
            try {
                ok = call(what, isFolder, why);
            } catch (...) {
                why = "the system's open raised an error";
            }
            {
                std::lock_guard<std::mutex> lk(run->mutex);
                run->ok = ok;
                run->why = std::move(why);
                run->done = true;
            }
            run->cv.notify_all();
        }).detach();
    } catch (const std::system_error&) {
        out.why = "the program could not start the thread that opens it";
        return out;
    }
    std::unique_lock<std::mutex> lk(run->mutex);
    if (run->cv.wait_for(lk, wait, [&run] { return run->done; })) {
        out.ok = run->ok;
        out.why = run->why;
        return out;
    }
    lk.unlock();
    pending = run;
    out.ok = true;
    out.late = true;
    return out;
}

}  // namespace cascade::engine::wirec
