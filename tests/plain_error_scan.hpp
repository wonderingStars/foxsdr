// plain_error_scan.hpp - which strings of a source file a person may be shown as an error, for tests/test_plain_errors.cpp.
//
// Two kinds: every TRANSLATION KEY (tr, trId, FOX_TR_NOOP; @tr in .slint) - every translated word is shown to a person - and every English literal handed
// straight to an error setter: setError("..."), lastError_ = "...", error = "...", sourceError_ = "...", why = "...", out.error = std::string("..."),
// refuse(FOXAPI_x, "..."). A literal that reaches the screen by a longer road (built with snprintf, passed through a variable) is not seen here; the display
// rule (plainSourceLine) is what covers those.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cctype>
#include <string>
#include <vector>

namespace plainerrscan {

struct Found {
    std::string text;
    std::string how;  // "tr", "setError", ...
};

struct Tok {
    char kind;  // 'i' identifier, 's' string, 'p' punctuation
    std::string text;
};

// Comments skipped; string literals decoded only as far as this rule needs (an escaped quote or backslash, \n as a space).
inline std::vector<Tok> lexCpp(const std::string& s) {
    std::vector<Tok> out;
    const std::size_t n = s.size();
    std::size_t i = 0;
    const auto quoted = [&](char q) {
        std::string r;
        while (i < n && s[i] != q && s[i] != '\n') {
            if (s[i] == '\\' && i + 1 < n) {
                const char d = s[i + 1];
                r += d == 'n' || d == 't' ? ' ' : d;
                i += 2;
                continue;
            }
            r += s[i++];
        }
        if (i < n && s[i] == q) { ++i; }
        return r;
    };
    while (i < n) {
        const char c = s[i];
        if (c == '/' && i + 1 < n && s[i + 1] == '/') {
            while (i < n && s[i] != '\n') { ++i; }
        } else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
            const std::size_t e = s.find("*/", i + 2);
            i = e == std::string::npos ? n : e + 2;
        } else if (c == '"') {
            ++i;
            out.push_back({'s', quoted('"')});
        } else if (c == '\'') {
            // a digit separator (1'000) is part of the number before it
            if (i > 0 && std::isalnum(static_cast<unsigned char>(s[i - 1]))) {
                ++i;
            } else {
                ++i;
                (void)quoted('\'');
            }
        } else if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            const std::size_t a = i;
            while (i < n && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '_')) { ++i; }
            const std::string id = s.substr(a, i - a);
            if (id == "R" && i < n && s[i] == '"') {  // a raw string: R"delim( ... )delim"
                const std::size_t open = s.find('(', i);
                if (open == std::string::npos) { break; }
                const std::string close = ")" + s.substr(i + 1, open - i - 1) + "\"";
                const std::size_t end = s.find(close, open + 1);
                out.push_back({'s', s.substr(open + 1, end == std::string::npos ? std::string::npos : end - open - 1)});
                i = end == std::string::npos ? n : end + close.size();
            } else {
                out.push_back({'i', id});
            }
        } else if (std::isspace(static_cast<unsigned char>(c))) {
            ++i;
        } else {
            out.push_back({'p', std::string(1, c)});
            ++i;
        }
    }
    return out;
}

inline std::vector<Found> userStrings(const std::string& src, bool slint) {
    std::vector<Found> out;
    if (slint) {
        std::size_t at = 0;
        while ((at = src.find("@tr(\"", at)) != std::string::npos) {
            std::size_t i = at + 5;
            std::string r;
            while (i < src.size() && src[i] != '"') {
                if (src[i] == '\\' && i + 1 < src.size()) {
                    r += src[i + 1] == 'n' ? ' ' : src[i + 1];
                    i += 2;
                    continue;
                }
                r += src[i++];
            }
            out.push_back({r, "@tr"});
            at = i;
        }
        return out;
    }
    const std::vector<Tok> t = lexCpp(src);
    const auto punct = [&](std::size_t k, char c) { return k < t.size() && t[k].kind == 'p' && t[k].text[0] == c; };
    // the literals starting at k, joined as the compiler joins adjacent ones
    const auto literals = [&](std::size_t k, std::string& joined) {
        bool any = false;
        joined.clear();
        while (k < t.size() && t[k].kind == 's') {
            joined += t[k++].text;
            any = true;
        }
        return any;
    };
    for (std::size_t k = 0; k < t.size(); ++k) {
        if (t[k].kind != 'i') { continue; }
        const std::string& id = t[k].text;
        std::string text;
        if ((id == "tr" || id == "trId" || id == "FOX_TR_NOOP" || id == "setError") && punct(k + 1, '(')) {
            if (literals(k + 2, text)) {
                const std::size_t h = text.find("##");
                if (h != std::string::npos && id != "setError") { text.resize(h); }
                out.push_back({text, id});
            }
        } else if ((id == "lastError_" || id == "sourceError_" || id == "lastError" || id == "error" || id == "error_" || id == "why") && punct(k + 1, '=') &&
                   !punct(k + 2, '=')) {
            std::size_t j = k + 2;
            if (j + 4 < t.size() && t[j].text == "std" && punct(j + 1, ':') && punct(j + 2, ':') && t[j + 3].text == "string" && punct(j + 4, '(')) { j += 5; }
            if (literals(j, text)) { out.push_back({text, id}); }
        } else if (id == "refuse" && punct(k + 1, '(') && k + 2 < t.size() && t[k + 2].kind == 'i' && t[k + 2].text.rfind("FOXAPI_", 0) == 0 && punct(k + 3, ',')) {
            if (literals(k + 4, text)) { out.push_back({text, "refuse"}); }
        }
    }
    return out;
}

}  // namespace plainerrscan
