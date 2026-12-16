// test_i18n_window_texts.cpp - TEXTS A PERSON READS IN THE NEW WINDOW GO THROUGH THE TRANSLATION CALL (0.99.122, row "de").
//
// The German window showed English rows in the find field, on the waterfall's foot line and in the right-click menus: the literals went straight to the screen.
// test_i18n holds every key that IS asked for to every catalogue; it cannot see a text nobody asks for. This reads src/slint/main.cpp and holds:
//   1. the listed texts appear only inside tr(...) or FOX_TR_NOOP(...);
//   2. every menu entry's label (the third argument of entry(MenuItemKind::...)) that is written as words asks for its translation.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "test_check.hpp"

#ifndef CASCADE_SOURCE_DIR
#error "CASCADE_SOURCE_DIR is defined by the root CMakeLists.txt"
#endif

namespace {

// The entries with ids 601 to 607 of the FoxSDR menu are held by that menu's own change (lane PI1), made beside this one.
bool heldByAppMenu(const std::string& call) {
    for (const char* id : {" 601,", " 602,", " 603,", " 604,", " 605,", " 606,", " 607,"}) {
        if (call.find(std::string("entry(MenuItemKind::Item,") + id) != std::string::npos) { return true; }
    }
    return false;
}

// True when a // comment has started before `at` on its own line (the slashes counted only outside a string).
bool inComment(const std::string& src, std::size_t at) {
    const std::size_t nl = src.rfind('\n', at);
    bool quoted = false;
    for (std::size_t i = nl == std::string::npos ? 0 : nl + 1; i + 1 < at; ++i) {
        if (quoted && src[i] == '\\') { ++i; continue; }
        if (src[i] == '"') { quoted = !quoted; continue; }
        if (!quoted && src[i] == '/' && src[i + 1] == '/') { return true; }
    }
    return false;
}

// Every occurrence of the literal `text` (with its quotes) is inside tr( ) or FOX_TR_NOOP( ). False when it is not there at all, too.
bool onlyTranslated(const std::string& src, const std::string& text) {
    const std::string lit = "\"" + text + "\"";
    std::size_t at = src.find(lit), seen = 0;
    bool all = true;
    for (; at != std::string::npos; at = src.find(lit, at + lit.size())) {
        const std::size_t start = src.rfind('\n', at);
        if (inComment(src, at) || heldByAppMenu(src.substr(start + 1, at - start - 1))) { continue; }
        ++seen;
        const bool tr = at >= 3 && src.compare(at - 3, 3, "tr(") == 0;
        const bool noop = at >= 12 && src.compare(at - 12, 12, "FOX_TR_NOOP(") == 0;
        if (!tr && !noop) {
            std::size_t line = 1;
            for (std::size_t i = 0; i < at; ++i) { if (src[i] == '\n') { ++line; } }
            std::printf("    line %zu: %s is not translated\n", line, lit.c_str());
            all = false;
        }
    }
    if (seen == 0) { std::printf("    %s is not in the file\n", lit.c_str()); }
    return all && seen > 0;
}

// The third argument of the call whose '(' is at `open`, as source text.
std::string thirdArgument(const std::string& src, std::size_t open) {
    int depth = 0, commas = 0;
    std::size_t from = std::string::npos;
    bool quoted = false;
    for (std::size_t i = open; i < src.size(); ++i) {
        const char c = src[i];
        if (quoted) {
            if (c == '\\') { ++i; } else if (c == '"') { quoted = false; }
            continue;
        }
        if (c == '"') { quoted = true; continue; }
        if (c == '(' || c == '{' || c == '[') { ++depth; continue; }
        if (c == ')' || c == '}' || c == ']') {
            if (--depth == 0) { return from == std::string::npos ? std::string() : src.substr(from, i - from); }
            continue;
        }
        if (c == ',' && depth == 1) {
            ++commas;
            if (commas == 2) { from = i + 1; }
            if (commas == 3) { return src.substr(from, i - from); }
        }
    }
    return std::string();
}

// A literal holding a word of three or more letters.
bool writtenAsWords(const std::string& arg) {
    bool quoted = false;
    int run = 0;
    for (std::size_t i = 0; i < arg.size(); ++i) {
        const char c = arg[i];
        if (c == '"') { quoted = !quoted; run = 0; continue; }
        if (!quoted) { continue; }
        if (c == '\\') { ++i; run = 0; continue; }
        run = std::isalpha(static_cast<unsigned char>(c)) ? run + 1 : 0;
        if (run == 3) { return true; }
    }
    return false;
}

}  // namespace

int main() {
    std::printf("test_i18n_window_texts\n");
    std::ifstream in(std::string(CASCADE_SOURCE_DIR) + "/src/slint/main.cpp", std::ios::binary);
    const std::string src((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!src.empty());

    std::printf("  the find field's own rows\n");
    for (const char* t : {"Tune to %s", "the receiver", "Signal path", "Decode", "Tools", "Extend", "System", "show the bank", "Mode %s", "demodulation", "Decode bank", "plugin",
                          "fitted module", "Display", "Key bindings", "Updates", "Language", "Diagnostics", "Usage reporting", "Serial ports", "System bank", "%s bank",
                          "what FoxSDR can do", "Request a feature", "send a request to the FoxSDR team", "Report a bug / dislike", "send a report to the FoxSDR team", "About FoxSDR",
                          "version, licences"}) {
        CHECK(onlyTranslated(src, t));
    }

    std::printf("  the waterfall's foot line, the tooltips and the saved-picture note\n");
    for (const char* t : {"%.0f lines/s", "1 line/s", "1 line / %.0f s", "%.0f min of history", "%.0f s of history", "Gain - the radio's first stage; drag the slider, or scroll over it (%s)",
                          "This radio has no gain stage", "Automatic squelch - sits 8 dB above the measured noise floor",
                          "Automatic squelch - follows the noise floor so weak carriers open it and noise does not", "FoxSDR will switch it on again whenever this radio is opened, until you turn it off.",
                          "right-click to remove", "the snapshot was refused", "cannot write %s", "Remove marker M%d", "Yes, remove all %zu", "Floor", "Ceiling",
                          "RECEIVING", "STOPPED", "RECEIVER VIEW", "PATCH RUNNING", "%d RUNNING", "now", "%s s ago"}) {
        CHECK(onlyTranslated(src, t));
    }

    std::printf("  every menu entry written as words asks for its translation\n");
    std::size_t entries = 0;
    for (std::size_t at = src.find("entry(MenuItemKind::"); at != std::string::npos; at = src.find("entry(MenuItemKind::", at + 1)) {
        const std::string label = thirdArgument(src, at + 5);
        ++entries;
        const bool ok = heldByAppMenu(src.substr(at, 40)) || !writtenAsWords(label) || label.find("tr(") != std::string::npos;
        if (!ok) { std::printf("    menu label not translated: %s\n", label.c_str()); }
        CHECK(ok);
    }
    CHECK(entries > 40);   // the menus are still built this way; if not, this file looks at nothing and must be brought up to date

    return testSummary("test_i18n_window_texts");
}
