// plugin_notices.cpp - the loader's reader of a module's notices table (core/plugin_notices.hpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/plugin_notices.hpp"

#include <algorithm>
#include <string_view>

#include "core/utf8_text.hpp"

namespace cascade::core {

namespace {

bool idByte(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
}

// The id out of its fixed field: terminated within it, and of the allowed bytes.
bool readId(const char (&field)[CASCADE_NOTICE_ID_CHARS], std::string& out) {
    std::size_t n = 0;
    while (n < CASCADE_NOTICE_ID_CHARS && field[n] != '\0') {
        if (!idByte(field[n])) { return false; }
        ++n;
    }
    if (n == 0 || n >= CASCADE_NOTICE_ID_CHARS) { return false; }
    out.assign(field, n);
    return true;
}

// A string of the plugin's, read no further than its bound: not empty, terminated within `cap` bytes, UTF-8, and with no control character - but a new line
// where `lines` allows one.
bool readWords(const char* s, std::size_t cap, bool lines, std::string& out) {
    if (s == nullptr) { return false; }
    std::size_t n = 0;
    while (n < cap && s[n] != '\0') {
        const auto c = static_cast<unsigned char>(s[n]);
        if ((c < 0x20u && !(lines && c == '\n')) || c == 0x7Fu) { return false; }
        ++n;
    }
    if (n == 0 || n >= cap) { return false; }
    if (!isValidUtf8(std::string_view(s, n))) { return false; }
    out.assign(s, n);
    return true;
}

}  // namespace

std::vector<PluginNoticeSpec> noticeSpecsFrom(const CascadeNoticesApi* api) {
    std::vector<PluginNoticeSpec> out;
    if (api == nullptr || api->notices == nullptr) { return out; }
    const std::uint32_t count = std::min<std::uint32_t>(api->count, CASCADE_MAX_NOTICES);
    for (std::uint32_t i = 0; i < count; ++i) {
        const CascadeNoticeSpec& s = api->notices[i];
        if (s.structSize != static_cast<std::uint32_t>(sizeof(CascadeNoticeSpec))) { continue; }
        PluginNoticeSpec copy;
        if (!readId(s.id, copy.id) || !readWords(s.title, CASCADE_NOTICE_TITLE_BYTES, false, copy.title) ||
            !readWords(s.body, CASCADE_NOTICE_BODY_BYTES, true, copy.body) || !readWords(s.tickLabel, CASCADE_NOTICE_TICK_BYTES, false, copy.tickLabel)) {
            continue;
        }
        const bool taken = std::any_of(out.begin(), out.end(), [&](const PluginNoticeSpec& have) { return have.id == copy.id; });
        if (!taken) { out.push_back(std::move(copy)); }
    }
    return out;
}

}  // namespace cascade::core
