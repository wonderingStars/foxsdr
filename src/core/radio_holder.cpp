// radio_holder.cpp - see radio_holder.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/radio_holder.hpp"

#include <algorithm>
#include <cctype>
#include <mutex>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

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

namespace cascade::core::holder {

const std::vector<KnownProgram>& knownPrograms() {
    // ONLY FILE NAMES READ ON AN OFFICIAL PAGE (14 Dec 2026). Not listed because no official page opened named the executable: SDRuno, HDSDR, SDR Console, dump1090's Windows builds.
    // CubicSDR and the rtl-sdr tools are named by their build files' targets (the .exe suffix is the build system's Windows default, not printed on the page).
    static const std::vector<KnownProgram> table = {
        {"SDRSharp.exe", "SDR#", "https://airspy.com/quickstart/ (\"run SDRSharp.exe\")"},
        {"sdrpp.exe", "SDR++", "https://github.com/AlexandreRouma/SDRPlusPlus README (\"sdrpp.exe -r root_dev\")"},
        {"CubicSDR.exe", "CubicSDR", "https://github.com/cjcliffe/CubicSDR CMakeLists.txt (add_executable(CubicSDR ...))"},
        {"rtl_tcp.exe", "rtl_tcp", "https://github.com/osmocom/rtl-sdr src/CMakeLists.txt (add_executable(rtl_tcp ...))"},
        {"rtl_sdr.exe", "rtl_sdr", "https://github.com/osmocom/rtl-sdr src/CMakeLists.txt (add_executable(rtl_sdr ...))"},
        {"rtl_fm.exe", "rtl_fm", "https://github.com/osmocom/rtl-sdr src/CMakeLists.txt (add_executable(rtl_fm ...))"},
        {"sdrangel.exe", "SDRangel", "https://github.com/f4exb/sdrangel/wiki/Quick-start (\"invoke sdrangel.exe\")"},
        {"spyserver.exe", "SpyServer", "https://airspy.com/quickstart/ (\"double click on spyserver.exe\")"},
    };
    return table;
}

namespace {
std::mutex g_seamMutex;
ProcessLister g_seam;

std::string lower(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}
}  // namespace

std::vector<std::string> listRunningImageNames() {
    std::vector<std::string> out;
#if defined(_WIN32)
    const HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) { return out; }   // a list that cannot be read says nothing
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);   // "If you do not initialize dwSize, Process32First fails" (the PROCESSENTRY32W page)
    for (BOOL ok = ::Process32FirstW(snap, &e); ok; ok = ::Process32NextW(snap, &e)) {
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, e.szExeFile, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) { continue; }
        std::string s(static_cast<std::size_t>(n), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, e.szExeFile, -1, s.data(), n, nullptr, nullptr);
        s.resize(static_cast<std::size_t>(n) - 1u);
        out.push_back(std::move(s));
    }
    ::CloseHandle(snap);
#endif
    return out;
}

void setProcessListerForTest(ProcessLister lister) {
    std::lock_guard<std::mutex> lk(g_seamMutex);
    g_seam = std::move(lister);
}

Holder whoHoldsTheRadio(bool vmwareHeld, const ProcessLister& lister) {
    Holder h;
    if (vmwareHeld) {
        h.name = "VMware";
        h.certain = true;
        return h;
    }
    ProcessLister use = lister;
    if (!use) {
        std::lock_guard<std::mutex> lk(g_seamMutex);
        use = g_seam;
    }
    const std::vector<std::string> running = use ? use() : listRunningImageNames();
    std::vector<std::string> lowered;
    lowered.reserve(running.size());
    for (const std::string& r : running) { lowered.push_back(lower(r)); }
    for (const KnownProgram& k : knownPrograms()) {
        if (std::find(lowered.begin(), lowered.end(), lower(k.image)) == lowered.end()) { continue; }
        if (std::find(h.programs.begin(), h.programs.end(), std::string(k.name)) == h.programs.end()) { h.programs.push_back(k.name); }
    }
    return h;
}

std::string holderName(const Holder& h) {
    if (!h.name.empty()) { return h.name; }
    std::string s;
    for (std::size_t i = 0; i < h.programs.size(); ++i) {
        if (i != 0) { s += i + 1 == h.programs.size() ? std::string(" ") + i18n::tr("or") + " " : std::string(", "); }
        s += h.programs[i];
    }
    return s;
}

std::string holderSentence(const Holder& h) {
    if (h.certain) { return formatText(i18n::tr("%s is holding a USB device on this PC, and it may be this radio. Close %s, then pick the radio again."), h.name.c_str(), h.name.c_str()); }
    if (h.programs.empty()) { return std::string(); }
    const std::string names = holderName(h);
    if (h.programs.size() == 1) {
        return formatText(i18n::tr("%s is running on this PC and may be the one using the radio. Close it, then pick the radio again."), names.c_str());
    }
    return formatText(i18n::tr("These radio programs are running on this PC: %s. One of them may be using the radio. Close it, then pick the radio again."), names.c_str());
}

}  // namespace cascade::core::holder
