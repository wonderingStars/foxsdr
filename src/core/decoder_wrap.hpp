// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// A LONG DECODER LINE AS SEVERAL ROWS (a tester, 0.99.117: the sentence that explains DMR voice was cut off on screen).
//
// A line of decoder output crosses the engine API as a list item, whose text holds 159 bytes (FoxListItem::detail[160]); widening it would change the API. So the engine serves a longer line
// as the rows that follow each other: the first as it begins, each further one indented by two spaces so that it does not read as a new message. A row is broken after the last space in its
// second half, and otherwise between two UTF-8 characters, never inside one. The count of decoder lines (FoxReceiverState::decoderLinesTotal, the ids of DECODER_LINES) counts ROWS: an
// interface reads the new rows by that count, exactly as before.
//
// Allocation-free (the pass that fills the ring allocates nothing, whatever the decoders say). Engine-clean: the standard library only.
#pragma once

#include <cstddef>
#include <cstring>
#include <string_view>

namespace cascade::core {

constexpr std::size_t kDecoderRowBytes = 159;        // what a row holds: the list item's field less its NUL
constexpr std::size_t kDecoderIndentBytes = 2;       // "  " in front of a following row
constexpr std::size_t kDecoderRowsMax = 64;          // rows of one line (about 10,000 bytes: past what a decoder's 4,096-byte line buffer hands over); a longer line ends in "..."

struct DecoderRow {
    std::size_t begin = 0;     // the first byte of the line this row carries
    std::size_t length = 0;    // how many it carries
    std::size_t next = 0;      // where the following row begins; >= the line's size = there is none
};

// The row of `text` that begins at `from`; `first` is the line's first row (no indent).
inline DecoderRow decoderRowAt(std::string_view text, std::size_t from, bool first) {
    DecoderRow r;
    r.begin = from;
    const std::size_t room = kDecoderRowBytes - (first ? 0 : kDecoderIndentBytes);
    if (from >= text.size() || text.size() - from <= room) {
        r.length = from >= text.size() ? 0 : text.size() - from;
        r.next = text.size();
        return r;
    }
    // After the last space of the second half: the space ends this row and is not repeated on the next.
    for (std::size_t k = from + room; k > from + room / 2; --k) {
        if (text[k] != ' ') { continue; }
        r.length = k - from;
        std::size_t n = k;
        while (n < text.size() && text[n] == ' ') { ++n; }
        r.next = n;
        return r;
    }
    // No space there: as much as fits, ending between two characters (a continuation byte is 10xxxxxx). A character is four bytes at most, so three steps back find its start; text that
    // is not UTF-8 at all is cut where it stands rather than stepped back through.
    std::size_t end = from + room;
    for (int back = 0; back < 3 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u; ++back) { --end; }
    r.length = end - from;
    r.next = end;
    return r;
}

// A line as it is served: up to its first NUL, as the copy into a list item has always taken it. The count and the rows must both work from this.
inline std::string_view decoderLineText(std::string_view text) { return text.substr(0, text.find('\0')); }

// How many rows a line is served as (1 for a line that fits, an empty one included).
inline std::size_t decoderRowCount(std::string_view line) {
    const std::string_view text = decoderLineText(line);
    std::size_t rows = 0, from = 0;
    do {
        from = decoderRowAt(text, from, rows == 0).next;
        ++rows;
    } while (from < text.size() && rows < kDecoderRowsMax);
    return rows;
}

// The row's text into a list item's field, NUL-ended. `last` marks the final row of a line that kDecoderRowsMax cut short: it ends in "...".
template <std::size_t N>
inline void copyDecoderRow(char (&dst)[N], std::string_view text, const DecoderRow& row, bool first, bool cutShort) {
    static_assert(N > kDecoderRowBytes, "a row must fit its field");
    std::size_t at = 0;
    if (!first) { dst[at++] = ' '; dst[at++] = ' '; }
    std::size_t length = row.length;
    if (cutShort && at + length + 3 > kDecoderRowBytes) {   // room for the "...", ending between two characters
        length = kDecoderRowBytes - at - 3;
        for (int back = 0; back < 3 && length > 0 && (static_cast<unsigned char>(text[row.begin + length]) & 0xC0u) == 0x80u; ++back) { --length; }
    }
    if (length > 0) { std::memcpy(dst + at, text.data() + row.begin, length); }
    at += length;
    if (cutShort) { std::memcpy(dst + at, "...", 3); at += 3; }
    dst[at] = '\0';
}

}  // namespace cascade::core
