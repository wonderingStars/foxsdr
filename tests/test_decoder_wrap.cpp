// test_decoder_wrap.cpp - a long decoder line as several rows (core/decoder_wrap.hpp). The engine half (the ids, the count, the real writers) is test_engine_api_03's
// testLongDecoderLinesWrapOntoFollowingRows; here are the rules at their edges: what fits stays one row, every byte of a longer line is served, no row splits a character, a NUL ends a line
// as it always has, bytes that are not UTF-8 cannot stall the walk, and a line past the row limit says it was cut.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/decoder_wrap.hpp"
#include "test_check.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace cascade::core;

namespace {

// The rows exactly as the engine's ring makes them.
std::vector<std::string> rowsOf(const std::string& line) {
    const std::string_view text = decoderLineText(line);
    const std::size_t count = decoderRowCount(line);
    std::vector<std::string> out;
    std::size_t from = 0;
    for (std::size_t r = 0; r < count; ++r) {
        const DecoderRow row = decoderRowAt(text, from, r == 0);
        char field[160];
        copyDecoderRow(field, text, row, r == 0, r + 1 == count && row.next < text.size());
        out.push_back(field);
        from = row.next;
    }
    return out;
}

std::string bodyOf(const std::vector<std::string>& rows) {   // the rows' text with the following rows' indent taken off
    std::string out;
    for (std::size_t i = 0; i < rows.size(); ++i) { out += i == 0 ? rows[i] : rows[i].substr(kDecoderIndentBytes); }
    return out;
}

std::string noSpaces(const std::string& s) {
    std::string out;
    for (const char c : s) { if (c != ' ') { out += c; } }
    return out;
}

void whatFitsIsOneRow() {
    CHECK(decoderRowCount("") == 1 && rowsOf("") == std::vector<std::string>({""}));
    for (const std::size_t n : {std::size_t{1}, std::size_t{158}, std::size_t{159}}) {
        const std::string s(n, 'a');
        CHECK(decoderRowCount(s) == 1);
        CHECK(rowsOf(s) == std::vector<std::string>({s}));
    }
    const std::vector<std::string> two = rowsOf(std::string(160, 'a'));   // one past: the 160th byte is not lost
    CHECK(two.size() == 2 && two[0] == std::string(159, 'a') && two[1] == "  a");
}

void everyByteOfALongLine() {
    for (std::size_t n = 150; n <= 800; ++n) {
        std::string s;
        for (int w = 0; s.size() < n; ++w) { s += "w" + std::to_string(w) + (w % 7 == 0 ? "  " : " "); }
        s.resize(n);
        const std::vector<std::string> rows = rowsOf(s);
        for (const std::string& r : rows) { CHECK(r.size() <= kDecoderRowBytes); }
        if (noSpaces(bodyOf(rows)) != noSpaces(s)) { CHECK(false); std::printf("  lost at %zu bytes\n", n); return; }
    }
    // no space at all: the bytes come through exactly
    std::string solid;
    for (int i = 0; solid.size() < 700; ++i) { solid += static_cast<char>('a' + i % 26); }
    CHECK(bodyOf(rowsOf(solid)) == solid);
}

void noCharacterIsSplit() {
    for (const std::string unit : {std::string("\xC3\xA9"), std::string("\xE2\x82\xAC"), std::string("\xF0\x9F\x93\xA1")}) {   // 2, 3 and 4 bytes
        for (std::size_t lead = 0; lead < 4; ++lead) {
            std::string s(lead, 'x');
            while (s.size() < 500) { s += unit; }
            const std::vector<std::string> rows = rowsOf(s);
            CHECK(bodyOf(rows) == s);
            for (std::size_t i = 0; i < rows.size(); ++i) {
                const std::string body = i == 0 ? rows[i] : rows[i].substr(kDecoderIndentBytes);
                // whole characters only: the body is a run of the unit, after the lead's ASCII on the first row
                const std::size_t skip = i == 0 ? lead : 0;
                CHECK(body.size() >= skip && (body.size() - skip) % unit.size() == 0);
            }
        }
    }
}

void aNulEndsTheLine() {
    std::string s = "before";
    s += '\0';
    s += std::string(400, 'z');
    CHECK(decoderRowCount(s) == 1);
    CHECK(rowsOf(s) == std::vector<std::string>({"before"}));
}

void badBytesStillMoveOn() {
    const std::string junk(1000, '\x80');   // continuation bytes with no lead
    const std::vector<std::string> rows = rowsOf(junk);
    CHECK(rows.size() >= 7 && rows.size() <= 9);   // about 1000 / 155: not one byte a row
    CHECK(bodyOf(rows) == junk);
}

void aLinePastTheLimitSaysSo() {
    const std::string endless(20000, 'q');
    CHECK(decoderRowCount(endless) == kDecoderRowsMax);
    const std::vector<std::string> rows = rowsOf(endless);
    CHECK(rows.size() == kDecoderRowsMax);
    CHECK(rows.back().size() == kDecoderRowBytes && rows.back().substr(rows.back().size() - 3) == "...");
    CHECK(rows[kDecoderRowsMax - 2].find("...") == std::string::npos);
    // a decoder's whole line buffer (4,096 bytes and a poll's worth over it) stays under the limit: nothing of a real line is cut
    CHECK(decoderRowCount(std::string(8192, 'q')) < kDecoderRowsMax);
    CHECK(rowsOf(std::string(8192, 'q')).back().find("...") == std::string::npos);
    // the "..." never lands inside a character
    std::string wide;
    while (wide.size() < 20000) { wide += "\xE2\x82\xAC"; }
    const std::string last = rowsOf(wide).back();
    CHECK(last.size() <= kDecoderRowBytes && (last.size() - kDecoderIndentBytes - 3) % 3 == 0);
}

}  // namespace

int main() {
    std::printf("test_decoder_wrap\n");
    whatFitsIsOneRow();
    everyByteOfALongLine();
    noCharacterIsSplit();
    aNulEndsTheLine();
    badBytesStillMoveOn();
    aLinePastTheLimitSaysSo();
    return testSummary("test_decoder_wrap");
}
