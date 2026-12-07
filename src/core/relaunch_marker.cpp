// relaunch_marker.cpp - see relaunch_marker.hpp. The body is master's takeRelaunchMarker
// (gui/software_gl.cpp, 0.99.90), unchanged.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/relaunch_marker.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

#include "core/diag_log.hpp"
#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace cascade::core {

namespace {
SoftwareGlReason g_relaunchReason = SoftwareGlReason::Unknown;
}

const char* softwareGlReasonCode(SoftwareGlReason r) {
    switch (r) {
        case SoftwareGlReason::ApiUnavailable: return "api-unavailable";
        case SoftwareGlReason::VersionUnavailable: return "version-unavailable";
        case SoftwareGlReason::FormatUnavailable: return "format-unavailable";
        case SoftwareGlReason::OldOpenGl: return "old-opengl";
        case SoftwareGlReason::Unknown: break;
    }
    return "unknown";
}

SoftwareGlReason parseSoftwareGlReason(const char* code) {
    if (code == nullptr) { return SoftwareGlReason::Unknown; }
    for (const SoftwareGlReason r : {SoftwareGlReason::ApiUnavailable, SoftwareGlReason::VersionUnavailable,
                                     SoftwareGlReason::FormatUnavailable, SoftwareGlReason::OldOpenGl}) {
        if (std::strcmp(code, softwareGlReasonCode(r)) == 0) { return r; }
    }
    return SoftwareGlReason::Unknown;
}

SoftwareGlReason softwareGlRelaunchReason() { return g_relaunchReason; }

#if defined(_WIN32)

bool takeSoftwareGlRelaunchMarker(std::string& parent) {
    const char* v = std::getenv(kSoftwareGlRelaunchEnv);
    if (v == nullptr || *v == '\0') { return false; }
    parent.clear();
    for (const char* p = v; *p != '\0' && parent.size() < 10; ++p) {
        if (*p >= '0' && *p <= '9') { parent.push_back(*p); }
    }
    _putenv_s(kSoftwareGlRelaunchEnv, "");  // removes it from both the C runtime's copy and the process's
    // The reason the first process gave (a word of the fixed list, or nothing), taken and cleared the same way.
    const char* why = std::getenv(kSoftwareGlReasonEnv);
    g_relaunchReason = parseSoftwareGlReason(why);
    _putenv_s(kSoftwareGlReasonEnv, "");
    return true;
}

#else

bool takeSoftwareGlRelaunchMarker(std::string&) { return false; }

#endif

// ---- the graphics-fault marker ---------------------------------------------------------------------------------------------------------

std::string graphicsFaultMarkerPath() {
    const std::string base = diagBaseDir();
    if (base.empty()) { return std::string(); }
    return (std::filesystem::path(base) / kGraphicsFaultMarkerName).string();
}

namespace {

// A plain "<letters, digits, . _ ->.dll" of at most 63 characters: what a module's file name is, and nothing a path or a person could be in.
bool plainModuleName(const std::string& s) {
    if (s.size() < 5 || s.size() > 63) { return false; }
    for (const char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) { return false; }
    }
    const std::string tail = s.substr(s.size() - 4);
    return (tail[0] == '.') && (tail[1] == 'd' || tail[1] == 'D') && (tail[2] == 'l' || tail[2] == 'L') && (tail[3] == 'l' || tail[3] == 'L');
}

bool parseNumber(const std::string& v, int base, unsigned long& out) {
    if (v.empty() || v.size() > 12) { return false; }
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v.c_str(), &end, base);
    if (end == nullptr || *end != '\0' || n > 0xFFFFFFFFull) { return false; }
    out = static_cast<unsigned long>(n);
    return true;
}

}  // namespace

GraphicsFaultMarker parseGraphicsFaultMarker(const std::string& text) {
    GraphicsFaultMarker m;
    std::size_t at = 0;
    while (at < text.size()) {
        std::size_t eol = text.find('\n', at);
        if (eol == std::string::npos) { eol = text.size(); }
        std::string line = text.substr(at, eol - at);
        at = eol + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) { line.pop_back(); }
        const std::size_t colon = line.find(": ");
        if (colon == std::string::npos) { continue; }
        const std::string key = line.substr(0, colon);
        const std::string value = line.substr(colon + 2);
        if (key == "module") {
            if (plainModuleName(value)) { m.module = value; }
        } else if (key == "count") {
            parseNumber(value, 10, m.count);
        } else if (key == "stamp") {
            parseNumber(value, 16, m.stamp);
        } else if (key == "size") {
            parseNumber(value, 16, m.imageSize);
        } else if (key == "notice") {
            m.noticeShown = value == "shown";
        }
    }
    m.present = !m.module.empty();
    return m;
}

std::string renderGraphicsFaultMarker(const GraphicsFaultMarker& m) {
    char buf[64];
    std::string out = "module: " + m.module + "\ncount: " + std::to_string(m.count) + "\n";
    std::snprintf(buf, sizeof(buf), "stamp: 0x%08lX\nsize: 0x%08lX\n", m.stamp, m.imageSize);
    out += buf;
    out += m.noticeShown ? "notice: shown\n" : "notice: pending\n";
    return out;
}

GraphicsFaultMarker readGraphicsFaultMarker(const std::string& path) {
    if (path.empty()) { return GraphicsFaultMarker{}; }
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    if (!in) { return GraphicsFaultMarker{}; }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() > 4096) { return GraphicsFaultMarker{}; }
    return parseGraphicsFaultMarker(text);
}

bool writeGraphicsFaultMarker(const std::string& path, const GraphicsFaultMarker& m) {
    if (path.empty() || !m.present) { return false; }
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    std::ofstream out(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
    if (!out) { return false; }
    const std::string text = renderGraphicsFaultMarker(m);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

void clearGraphicsFaultMarker(const std::string& path) {
    if (path.empty()) { return; }
    std::error_code ec;
    std::filesystem::remove(std::filesystem::path(path), ec);
}

DriverIdentity parseDriverImage(const unsigned char* b, std::size_t n) {
    DriverIdentity id;
    if (b == nullptr || n < 0x40 || b[0] != 'M' || b[1] != 'Z') { return id; }
    const unsigned long lfanew = static_cast<unsigned long>(b[0x3C]) | (static_cast<unsigned long>(b[0x3D]) << 8) |
                                 (static_cast<unsigned long>(b[0x3E]) << 16) | (static_cast<unsigned long>(b[0x3F]) << 24);
    // PE signature (4) + COFF header (20) + optional header up to SizeOfImage (offset 56 in both PE32 and PE32+).
    if (lfanew < 0x40 || lfanew > n || n - lfanew < 24 + 60) { return id; }
    const unsigned char* pe = b + lfanew;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) { return id; }
    const auto le32 = [](const unsigned char* p) {
        return static_cast<unsigned long>(p[0]) | (static_cast<unsigned long>(p[1]) << 8) | (static_cast<unsigned long>(p[2]) << 16) |
               (static_cast<unsigned long>(p[3]) << 24);
    };
    id.stamp = le32(pe + 8);            // IMAGE_FILE_HEADER.TimeDateStamp
    id.imageSize = le32(pe + 24 + 56);  // IMAGE_OPTIONAL_HEADER.SizeOfImage
    id.found = true;
    return id;
}

DriverIdentity readDriverIdentity(const std::string& module) {
#if defined(_WIN32)
    if (!plainModuleName(module)) { return DriverIdentity{}; }
    char dir[MAX_PATH] = {};
    const UINT n = ::GetSystemDirectoryA(dir, static_cast<UINT>(sizeof(dir)));
    if (n == 0 || n >= sizeof(dir)) { return DriverIdentity{}; }
    std::ifstream in(std::filesystem::path(std::string(dir)) / module, std::ios::binary);
    if (!in) { return DriverIdentity{}; }
    unsigned char head[4096] = {};
    in.read(reinterpret_cast<char*>(head), sizeof(head));
    return parseDriverImage(head, static_cast<std::size_t>(in.gcount()));
#else
    (void)module;
    return DriverIdentity{};
#endif
}

std::string graphicsStartLine(const GraphicsStartDecision& d, const GraphicsFaultMarker& m) {
    switch (d.rule) {
        case GraphicsStartRule::Remembered:
            return "window: a fault in the graphics driver (" + m.module + ", " + std::to_string(m.count) +
                   (m.count == 1 ? " time" : " times") + ") is remembered; the software renderer is used from the start";
        case GraphicsStartRule::DriverChanged:
            return "window: the graphics driver module " + m.module + " is not the one that faulted; the remembered fault is cleared and the graphics card is tried again";
        case GraphicsStartRule::ChoseHardware:
            return "window: FOXSDR_GL=hardware clears the remembered graphics driver fault; the graphics card is used";
        case GraphicsStartRule::NotRemembered:
        case GraphicsStartRule::ChoseSoftware:
            break;
    }
    return std::string();
}

std::string graphicsNoticeTitle() { return cascade::i18n::tr("FoxSDR is drawing without your graphics card"); }

// The sentence is one catalogue key with ONE %s (the driver's file name); FOXSDR_GL=hardware and the marker's file name are literal words inside it
// and are not translated.
std::string graphicsNoticeText(const std::string& module) {
    std::string out;
    formatUtf8(out,
               cascade::i18n::tr("The last time FoxSDR ran, your computer's graphics driver (%s) stopped working while FoxSDR was open. So that FoxSDR keeps "
                                 "running, it now draws its window with its own software graphics instead of the graphics card. It looks the same and uses a "
                                 "little more of the processor.\n\nThis message is shown once. FoxSDR tries the graphics card again by itself after the "
                                 "graphics driver is updated. To use the graphics card again now, start FoxSDR with the setting FOXSDR_GL=hardware, or "
                                 "delete the file graphics-fault.txt in the FoxSDR folder in your local application data folder."),
               module.c_str());
    return out;
}

GraphicsStartDecision decideGraphicsStart(const GraphicsFaultMarker& m, const DriverIdentity& now, GlChoice choice) {
    GraphicsStartDecision d;
    if (!m.present) { return d; }
    if (choice == GlChoice::Hardware) {
        d.rule = GraphicsStartRule::ChoseHardware;
        d.clearMarker = true;
        return d;
    }
    if (choice == GlChoice::Software) {
        d.rule = GraphicsStartRule::ChoseSoftware;
        return d;
    }
    // A driver update: the module is on disk and is not the build that crashed. A driver that cannot be read (not in System32, or no stamp was
    // kept) cannot be shown to have changed, and the marker stands.
    if (now.found && m.stamp != 0 && (now.stamp != m.stamp || (m.imageSize != 0 && now.imageSize != m.imageSize))) {
        d.rule = GraphicsStartRule::DriverChanged;
        d.clearMarker = true;
        return d;
    }
    d.rule = GraphicsStartRule::Remembered;
    d.software = true;
    d.showNotice = !m.noticeShown;
    return d;
}

}  // namespace cascade::core
