// file_read.cpp - see file_read.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/file_read.hpp"

#include <atomic>
#include <fstream>
#include <ios>
#include <cstring>
#include <streambuf>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace cascade::core {

namespace {

std::atomic<ReadFaultHook> g_hook{nullptr};

// A buffer whose read fails by THROWING, as libstdc++'s filebuf does for a directory or a disk
// that returns an error.
class ThrowingBuf final : public std::streambuf {
protected:
    int_type underflow() override { throw std::ios_base::failure("simulated read error"); }
};

}  // namespace

void setReadFaultHookForTest(ReadFaultHook hook) { g_hook.store(hook); }

bool slurpStream(std::istream& in, std::string& out) {
    out.clear();
    char buf[16384];
    for (;;) {
        // read(), not the buffer's own iterators: it catches what the buffer throws and sets badbit.
        in.read(buf, sizeof buf);
        const std::streamsize n = in.gcount();
        if (n > 0) { out.append(buf, static_cast<std::size_t>(n)); }
        if (!in) { break; }
    }
    return !in.bad();
}

void replaceFile(const fs::path& from, const fs::path& to, std::error_code& ec) noexcept {
    ec.clear();
#ifdef _WIN32
    try {
        // FileRenameInfoEx wants full path names, with the system's own separators.
        const std::wstring source = fs::absolute(from).lexically_normal().make_preferred().wstring();
        const std::wstring target = fs::absolute(to).lexically_normal().make_preferred().wstring();
        // (the name is a flexible array at the end of the structure; FILE_RENAME_INFO's Flags is REPLACE_IF_EXISTS | POSIX_SEMANTICS = 0x3)
        const std::size_t bytes = sizeof(FILE_RENAME_INFO) + target.size() * sizeof(wchar_t);
        std::vector<unsigned long long> raw((bytes + 7) / 8, 0ull);   // (8-byte aligned, as the structure's handle member needs)
        FILE_RENAME_INFO* info = reinterpret_cast<FILE_RENAME_INFO*>(raw.data());
        info->Flags = 0x1u | 0x2u;
        info->RootDirectory = nullptr;
        info->FileNameLength = static_cast<DWORD>(target.size() * sizeof(wchar_t));
        std::memcpy(info->FileName, target.data(), target.size() * sizeof(wchar_t));
        DWORD err = 0;
        const HANDLE h = ::CreateFileW(source.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            err = ::GetLastError();
        } else {
            // 22 is FILE_INFO_BY_HANDLE_CLASS::FileRenameInfoEx (Windows 10 version 1607 and later; spelled as a number for the older SDKs)
            if (::SetFileInformationByHandle(h, static_cast<FILE_INFO_BY_HANDLE_CLASS>(22), info, static_cast<DWORD>(bytes)) == 0) { err = ::GetLastError(); }
            ::CloseHandle(h);
        }
        if (err == 0) { return; }
        // A HOLD ON THE TARGET (access denied, a sharing or lock violation, a mapped file) is the answer, for the caller's retry; anything else may be "this system has
        // no such rename", and the ordinary rename gives the answer it always did.
        if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_USER_MAPPED_FILE) {
            ec.assign(static_cast<int>(err), std::system_category());
            return;
        }
    } catch (...) {
    }
#endif
    fs::rename(from, to, ec);
}

bool replaceMayClear(const std::error_code& ec) noexcept {
#ifdef _WIN32
    if (ec.category() != std::system_category()) { return false; }
    const int v = ec.value();
    return v == 5 || v == 32 || v == 33 || v == 1224;
#else
    (void)ec;
    return false;
#endif
}

ReadResult readTextFile(const fs::path& path, std::string& text) {
    text.clear();
    try {
        std::error_code ec;
        if (fs::is_directory(path, ec)) { return ReadResult::IsDirectory; }
#ifdef _WIN32
        // A READER NEVER REFUSES A REPLACE (0.99.118, 13 "settings could not be saved" reports at uptime 0-25 s). std::ifstream opens with read and write sharing but
        // never delete sharing, and on Windows the rename that replaces config.json fails while any handle to it is open without FILE_SHARE_DELETE. This opens the
        // file with all three, so a save (or a dated copy, or a scanner's replace) goes through while this whole-file read is under way; the reader keeps the
        // old file's bytes. Nothing else about the read changes.
        {
            const HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h == INVALID_HANDLE_VALUE) { return ReadResult::CannotOpen; }
            if (const ReadFaultHook hook = g_hook.load(); hook != nullptr && hook(path.string())) {
                ::CloseHandle(h);
                ThrowingBuf buf;
                std::istream is(&buf);
                return slurpStream(is, text) ? ReadResult::Ok : ReadResult::ReadError;
            }
            char buf[16384];
            bool ok = true;
            for (;;) {
                DWORD got = 0;
                if (!::ReadFile(h, buf, sizeof buf, &got, nullptr)) { ok = false; break; }
                if (got == 0) { break; }
                text.append(buf, static_cast<std::size_t>(got));
            }
            ::CloseHandle(h);
            return ok ? ReadResult::Ok : ReadResult::ReadError;
        }
#else
        std::ifstream f(path, std::ios::binary);
        if (!f) { return ReadResult::CannotOpen; }
        if (const ReadFaultHook hook = g_hook.load(); hook != nullptr && hook(path.string())) {
            ThrowingBuf buf;
            std::istream is(&buf);
            return slurpStream(is, text) ? ReadResult::Ok : ReadResult::ReadError;
        }
        return slurpStream(f, text) ? ReadResult::Ok : ReadResult::ReadError;
#endif
    } catch (...) {
        // Nothing here may end the program: a name that cannot be converted, an allocation.
        return ReadResult::ReadError;
    }
}

}  // namespace cascade::core
