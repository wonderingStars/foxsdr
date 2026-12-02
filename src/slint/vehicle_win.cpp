// vehicle_win.cpp - vehicle_win.hpp. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "vehicle_win.hpp"

#ifdef _WIN32
#include <windows.h>

#include <vector>
#endif

namespace foxsdr::slintvehicle {

#ifdef _WIN32
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) { return std::wstring(); }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) { MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n); }
    return w;
}

std::string narrow(const wchar_t* w, std::size_t len) {
    if (len == 0) { return std::string(); }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) { WideCharToMultiByte(CP_UTF8, 0, w, static_cast<int>(len), s.data(), n, nullptr, nullptr); }
    return s;
}

class RunKeyAutostart : public Autostart {
public:
    explicit RunKeyAutostart(std::string subkey) : subkey_(widen(subkey)), name_(widen(kRunValueName)) {}
    bool supported() const override { return true; }

    std::optional<std::string> read() override {
        wchar_t buf[1024];
        DWORD bytes = sizeof(buf);
        if (RegGetValueW(HKEY_CURRENT_USER, subkey_.c_str(), name_.c_str(), RRF_RT_REG_SZ, nullptr, buf, &bytes) != ERROR_SUCCESS) { return std::nullopt; }
        std::size_t len = bytes / sizeof(wchar_t);
        while (len > 0 && buf[len - 1] == L'\0') { --len; }
        return narrow(buf, len);
    }

    bool write(const std::string& command) override {
        const std::wstring w = widen(command);
        HKEY key = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, subkey_.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) { return false; }
        const LSTATUS st = RegSetValueExW(key, name_.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(w.c_str()), static_cast<DWORD>((w.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
        return st == ERROR_SUCCESS;
    }

    bool remove() override {
        const LSTATUS st = RegDeleteKeyValueW(HKEY_CURRENT_USER, subkey_.c_str(), name_.c_str());
        return st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND;
    }

private:
    std::wstring subkey_;
    std::wstring name_;
};

}  // namespace

std::unique_ptr<Autostart> makeRunKeyAutostart(const std::string& subkey) { return std::make_unique<RunKeyAutostart>(subkey); }

std::string executablePath() {
    std::vector<wchar_t> buf(32768);
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    if (n == 0 || n >= buf.size()) { return std::string(); }
    return narrow(buf.data(), n);
}

#else

namespace {

class NoAutostart : public Autostart {
public:
    bool supported() const override { return false; }
    std::optional<std::string> read() override { return std::nullopt; }
    bool write(const std::string&) override { return false; }
    bool remove() override { return false; }
};

}  // namespace

std::unique_ptr<Autostart> makeRunKeyAutostart(const std::string&) { return std::make_unique<NoAutostart>(); }
std::string executablePath() { return std::string(); }

#endif

}  // namespace foxsdr::slintvehicle
