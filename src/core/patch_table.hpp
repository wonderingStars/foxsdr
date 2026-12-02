// patch_table.hpp - THE TABLE PART'S ROWS: what the decoders wired into a Table said, as rows a person can read, sort and search (lane E32, 2026-12-01).
//
// Plain code with no window, no engine and no plugin in it, so tests/test_patch_table.cpp holds every rule. Both windows (the new one and the classic one) keep one TableData for each
// Table node and draw what view() returns.
//
// THE RULES.
//   * One row per decoded message. A row has the time this window received it, the decoder that said it, and the message. Where a rule below can split the decoder's line into its own
//     fields, the row also has an address and a function; where none can, the WHOLE line stays in the message and no field is guessed.
//   * Newest first unless a heading was pressed. Pressing a heading sorts by that column; pressing it again turns the order round. Rows with nothing in the sorted column come last either
//     way round, and rows that tie stay newest first.
//   * FIND keeps the rows whose shown cells hold the typed text (capital letters do not matter).
//   * PAUSE holds the rows on screen still. Rows that arrive wait in a second list and are counted; resuming puts them all in.
//   * AT MOST kTableMaxRows ROWS ARE HELD, waiting ones included: the oldest is dropped and counted.
//   * MEMORY ONLY. Nothing here is written to a file, a setting or a log, and nothing is sent anywhere: a row may be a private plugin's text (CASCADE_FLAG_PRIVATE_DATA).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_TABLE_HPP
#define CASCADE_CORE_PATCH_TABLE_HPP

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace cascade::core::patch {

inline constexpr std::size_t kTableMaxRows = 5000;

enum class TableColumn : std::uint8_t { Time = 0, From = 1, Address = 2, Function = 3, Message = 4 };
inline constexpr int kTableColumns = 5;

struct TableRow {
    std::uint64_t seq = 0;          // the order it arrived in (unique within one table)
    std::int64_t timeMs = 0;        // when the window received it, unix milliseconds
    std::string time;               // the same as shown: "14:03:07"
    std::string from;               // which decoder said it
    std::string address;            // empty unless a split rule gave one
    std::string function;           // empty unless a split rule gave one
    std::string message;
    bool split = false;             // a rule took the line apart
};

// The clock text of a row, in this PC's own time.
inline std::string tableClock(std::int64_t timeMs) {
    const std::time_t t = static_cast<std::time_t>(timeMs / 1000);
    std::tm tm{};
#if defined(_WIN32)
    if (localtime_s(&tm, &t) != 0) { return std::string(); }
#else
    if (localtime_r(&t, &tm) == nullptr) { return std::string(); }
#endif
    char b[16];
    std::snprintf(b, sizeof(b), "%02d:%02d:%02d", tm.tm_hour, tm.tm_min, tm.tm_sec);
    return std::string(b);
}

// =================================================================================================================================
// THE SPLIT RULES. The one place a decoder's line is taken apart. A line that does not fit a rule exactly is left alone.
//
// POCSAG, as the plugin writes it (src/pocsag/pocsag_decoder.h in the plugins repository, Engine::deliver):
//     POCSAG <512|1200|2400> addr=<7 digits> func=<0..3>[ watch=<the user's label>] tone:
//     POCSAG <512|1200|2400> addr=<7 digits> func=<0..3>[ watch=<label>] <alpha|numeric>[ partial]:[ <the page>]
// Its other lines ("POCSAG 1200 stats: batches=...") do not fit and stay whole.
// =================================================================================================================================
struct PagerFields {
    std::string address, function, message;
};

namespace table_detail {

inline bool eat(std::string_view& s, std::string_view word) {
    if (s.substr(0, word.size()) != word) { return false; }
    s.remove_prefix(word.size());
    return true;
}
inline std::size_t digitsAtFront(std::string_view s) {
    std::size_t n = 0;
    while (n < s.size() && s[n] >= '0' && s[n] <= '9') { ++n; }
    return n;
}

}  // namespace table_detail

inline bool splitPocsagLine(std::string_view line, PagerFields& out) {
    using table_detail::digitsAtFront;
    using table_detail::eat;
    std::string_view s = line;
    if (!eat(s, "POCSAG ")) { return false; }
    const std::string_view baud = s.substr(0, digitsAtFront(s));
    if (baud != "512" && baud != "1200" && baud != "2400") { return false; }
    s.remove_prefix(baud.size());
    if (!eat(s, " addr=")) { return false; }
    if (digitsAtFront(s) != 7u) { return false; }
    const std::string_view address = s.substr(0, 7);
    s.remove_prefix(7);
    if (!eat(s, " func=")) { return false; }
    if (digitsAtFront(s) != 1u || s[0] > '3') { return false; }
    const std::string_view function = s.substr(0, 1);
    s.remove_prefix(1);

    // The words that end the head of the line. With a watch label in front of them the label ends at the first one.
    struct Kind {
        std::string_view marker;    // with its leading space
        std::string_view word;      // what is shown when the page has no text
        bool partial, tone;
    };
    static constexpr Kind kKinds[] = {
        {" tone:", "tone", false, true},
        {" alpha:", "alpha", false, false},
        {" alpha partial:", "alpha", true, false},
        {" numeric:", "numeric", false, false},
        {" numeric partial:", "numeric", true, false},
    };
    std::string_view watch;
    const Kind* kind = nullptr;
    if (s.substr(0, 7) == " watch=") {
        std::size_t at = std::string_view::npos;
        for (const Kind& k : kKinds) {
            const std::size_t p = s.find(k.marker, 7);
            if (p < at) {
                at = p;
                kind = &k;
            }
        }
        if (kind == nullptr || at == 7u) { return false; }   // no end, or an empty label
        watch = s.substr(1, at - 1);                         // "watch=<label>", as the decoder wrote it
        s.remove_prefix(at);
    } else {
        for (const Kind& k : kKinds) {
            if (s.substr(0, k.marker.size()) == k.marker) {
                kind = &k;
                break;
            }
        }
        if (kind == nullptr) { return false; }
    }
    s.remove_prefix(kind->marker.size());
    std::string_view body;
    if (!s.empty()) {
        if (kind->tone || s[0] != ' ') { return false; }
        body = s.substr(1);
    }

    out.address.assign(address);
    out.function.assign(function);
    std::string m;
    const auto add = [&m](std::string_view part) {
        if (part.empty()) { return; }
        if (!m.empty()) { m += ' '; }
        m.append(part);
    };
    add(watch);
    if (kind->partial) { add("partial:"); }
    add(body);
    if (m.empty()) { m.assign(kind->word); }
    out.message = std::move(m);
    return true;
}

// A row of what a decoder said: split where a rule fits, whole where none does.
inline TableRow tableRowFrom(std::string_view from, std::string_view line, std::int64_t timeMs) {
    TableRow r;
    r.timeMs = timeMs;
    r.time = tableClock(timeMs);
    r.from.assign(from);
    PagerFields f;
    if (splitPocsagLine(line, f)) {
        r.split = true;
        r.address = std::move(f.address);
        r.function = std::move(f.function);
        r.message = std::move(f.message);
    } else {
        r.message.assign(line);
    }
    return r;
}

// =================================================================================================================================
// A LINE THE ENGINE SERVED AS SEVERAL ROWS, put together again (core/decoder_wrap.hpp). DECODER_LINES value[2] is the row's place in its line (0 the first) and value[3] the number of
// spaces that stood between the row before and this one (the row break swallows them). A further row's text is indented by two spaces, which are not the decoder's.
// =================================================================================================================================
// THE COUNT IS CLAMPED (review R3, core-1 9): it arrives from the engine, which for a remote session is another program, and the line grew by exactly that many spaces - one append
// of up to two thousand million bytes. The engine cuts a line into rows of at most kDecoderRowBytes (159, core/decoder_wrap.hpp), so no honest gap between two rows is wider.
inline constexpr int kMaxSpacesBetweenRows = 159;
inline void appendTableContinuation(std::string& line, std::string_view rowText, int spacesBetween) {
    if (rowText.size() >= 2 && rowText[0] == ' ' && rowText[1] == ' ') { rowText.remove_prefix(2); }
    line.append(static_cast<std::size_t>(spacesBetween > 0 ? (spacesBetween < kMaxSpacesBetweenRows ? spacesBetween : kMaxSpacesBetweenRows) : 0), ' ');
    line.append(rowText);
}

// =================================================================================================================================
// THE SORT'S COMPARISONS
// =================================================================================================================================
namespace table_detail {

inline char lowerAscii(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
// -1, 0, 1: capital letters do not matter; two runs of digits are compared as numbers, so address 9 comes before address 10.
// ONE ORDERING (review R3, core-1 7): a cell of only digits comes BEFORE any cell that is not, and each kind is ordered within itself (numbers as numbers, text as text). Comparing
// numbers only when BOTH cells were digits made "9" < "10" (numbers), "10" < "1a" (text) and "1a" < "9" (text) a cycle, which std::stable_sort must not be given (rows out of
// order, and an assertion in a debug build).
inline int compareText(std::string_view a, std::string_view b) {
    const bool aNumber = !a.empty() && digitsAtFront(a) == a.size();
    const bool bNumber = !b.empty() && digitsAtFront(b) == b.size();
    if (aNumber != bNumber) { return aNumber ? -1 : 1; }
    if (aNumber) {
        while (a.size() > 1 && a[0] == '0') { a.remove_prefix(1); }
        while (b.size() > 1 && b[0] == '0') { b.remove_prefix(1); }
        if (a.size() != b.size()) { return a.size() < b.size() ? -1 : 1; }
    }
    const std::size_t n = std::min(a.size(), b.size());
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char x = static_cast<unsigned char>(lowerAscii(a[i])), y = static_cast<unsigned char>(lowerAscii(b[i]));
        if (x != y) { return x < y ? -1 : 1; }
    }
    return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}
inline bool holds(std::string_view hay, std::string_view lowerNeedle) {
    if (lowerNeedle.size() > hay.size()) { return false; }
    return std::search(hay.begin(), hay.end(), lowerNeedle.begin(), lowerNeedle.end(), [](char h, char n) { return lowerAscii(h) == n; }) != hay.end();
}

}  // namespace table_detail

inline const std::string& tableCell(const TableRow& r, TableColumn c) {
    switch (c) {
        case TableColumn::Time: return r.time;
        case TableColumn::From: return r.from;
        case TableColumn::Address: return r.address;
        case TableColumn::Function: return r.function;
        case TableColumn::Message: return r.message;
    }
    return r.message;
}

// =================================================================================================================================
// ONE TABLE'S ROWS AND WHAT THE USER HAS ASKED OF IT
// =================================================================================================================================
class TableData {
public:
    // ---- rows in ----
    // `r.seq` is set here. While paused the row waits.
    void add(TableRow r) {
        r.seq = ++lastSeq_;
        if (r.split) { ++splitRows_; }
        (paused_ ? waiting_ : rows_).push_back(std::move(r));
        while (rows_.size() + waiting_.size() > kTableMaxRows) {
            std::deque<TableRow>& oldest = rows_.empty() ? waiting_ : rows_;
            if (oldest.front().split) { --splitRows_; }
            oldest.pop_front();
            ++dropped_;
        }
        ++revision_;
    }

    // ---- pause ----
    bool paused() const { return paused_; }
    void setPaused(bool on) {
        if (on == paused_) { return; }
        paused_ = on;
        if (!on) {
            for (TableRow& r : waiting_) { rows_.push_back(std::move(r)); }
            waiting_.clear();
        }
        ++revision_;
    }
    std::size_t waiting() const { return waiting_.size(); }

    // ---- the counts ----
    std::size_t size() const { return rows_.size(); }              // the rows on the table (waiting ones not among them)
    std::uint64_t dropped() const { return dropped_; }             // rows lost to the cap, ever
    // Whether any row held was split into fields: only then do the Address and Function columns have anything to show.
    bool hasFields() const { return splitRows_ > 0; }
    // Moves with every change view() or a count could show.
    std::uint64_t revision() const { return revision_; }

    // ---- sort ----
    TableColumn sortColumn() const { return column_; }
    bool descending() const { return descending_; }
    void pressHeading(TableColumn c) {
        if (c == column_) {
            descending_ = !descending_;
        } else {
            column_ = c;
            descending_ = c == TableColumn::Time;   // times start newest first, words and numbers start from the beginning
        }
        ++revision_;
    }

    // ---- find ----
    const std::string& find() const { return find_; }
    void setFind(const std::string& text) {
        if (text == find_) { return; }
        find_ = text;
        ++revision_;
    }

    // ---- selection ----
    std::uint64_t selected() const { return selected_; }           // a row's seq, 0 = none
    void select(std::uint64_t seq) {                               // the selected row again: none
        selected_ = seq == selected_ ? 0 : seq;
        ++revision_;
    }

    // ---- what is shown ----
    // The rows to draw, in order: those on the table that FIND keeps, sorted. The pointers hold until the next add, setPaused or clear.
    std::vector<const TableRow*> view() const {
        std::string needle = find_;
        for (char& c : needle) { c = table_detail::lowerAscii(c); }
        std::vector<const TableRow*> out;
        out.reserve(rows_.size());
        for (auto it = rows_.rbegin(); it != rows_.rend(); ++it) {   // newest first: the order ties keep
            if (!needle.empty()) {
                bool found = false;
                for (int c = 0; c < kTableColumns && !found; ++c) { found = table_detail::holds(tableCell(*it, static_cast<TableColumn>(c)), needle); }
                if (!found) { continue; }
            }
            out.push_back(&*it);
        }
        if (column_ == TableColumn::Time) {
            if (!descending_) { std::reverse(out.begin(), out.end()); }   // the order of arrival, which is the order of the times
            return out;
        }
        const TableColumn column = column_;
        const bool down = descending_;
        std::stable_sort(out.begin(), out.end(), [column, down](const TableRow* a, const TableRow* b) {
            const std::string& x = tableCell(*a, column);
            const std::string& y = tableCell(*b, column);
            if (x.empty() || y.empty()) { return !x.empty() && y.empty(); }   // a blank cell comes last, either way round
            const int c = table_detail::compareText(x, y);
            return down ? c > 0 : c < 0;
        });
        return out;
    }

private:
    std::deque<TableRow> rows_, waiting_;
    std::uint64_t lastSeq_ = 0, dropped_ = 0, selected_ = 0, revision_ = 0;
    std::size_t splitRows_ = 0;
    bool paused_ = false, descending_ = true;
    TableColumn column_ = TableColumn::Time;
    std::string find_;
};

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_TABLE_HPP
