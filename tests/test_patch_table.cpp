// Tests for core/patch_table.hpp - the rows of the patch's Table part (lane E32).
//
//   R1  rows from several decoders come out in the order of arrival, newest first
//   R2  a POCSAG page is split into address, function and message; a line that does not fit the rule stays whole
//   R3  a row from a decoder that gives no fields is one message, and the Address and Function columns are empty
//   R4  a heading sorts, pressed again it turns round; blank cells come last; ties keep newest first; numbers sort as numbers
//   R5  FIND keeps only the rows whose cells hold the text, capitals aside
//   R6  PAUSE holds the table still, counts what waits, and RESUME loses nothing
//   R7  at most kTableMaxRows rows are held, waiting ones included: the oldest goes and is counted
//   R8  a line the engine served as several rows is put together as the decoder wrote it
//   R9  (review R3, core-1 7) digit-only cells mixed with text sort as one consistent order: numbers first, as numbers, then the text
//   R10 (review R3, core-1 9) the spaces a remote engine says stood between two rows are clamped to a row's width: one append is never more than that
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/patch_table.hpp"

#include <string>
#include <string_view>
#include <vector>

#include "core/decoder_wrap.hpp"
#include "test_check.hpp"

using cascade::core::patch::appendTableContinuation;
using cascade::core::patch::kTableMaxRows;
using cascade::core::patch::PagerFields;
using cascade::core::patch::splitPocsagLine;
using cascade::core::patch::TableColumn;
using cascade::core::patch::TableData;
using cascade::core::patch::TableRow;
using cascade::core::patch::tableRowFrom;

namespace {

void add(TableData& t, const char* from, const std::string& line, long long ms) { t.add(tableRowFrom(from, line, ms)); }

// The shown messages, top row first.
std::string shown(const TableData& t) {
    std::string s;
    for (const TableRow* r : t.view()) { s += (s.empty() ? "" : "|") + r->message; }
    return s;
}
std::string column(const TableData& t, TableColumn c) {
    std::string s;
    for (const TableRow* r : t.view()) { s += cascade::core::patch::tableCell(*r, c) + ","; }
    return s;
}

void mergeAndOrder() {
    TableData t;
    add(t, "POCSAG", "POCSAG 1200 addr=1234567 func=3 alpha: one", 1000);
    add(t, "APRS", "two", 2000);
    add(t, "POCSAG", "POCSAG 512 addr=0000008 func=0 numeric: three", 3000);
    // R1
    CHECK(t.size() == 3u);
    CHECK(shown(t) == "three|two|one");
    CHECK(column(t, TableColumn::From) == "POCSAG,APRS,POCSAG,");
    CHECK(!t.view().empty() && t.view().front()->time.size() == 8u);   // "hh:mm:ss"
    CHECK(t.sortColumn() == TableColumn::Time);
    CHECK(t.descending());
    // The Time heading turns it round.
    t.pressHeading(TableColumn::Time);
    CHECK(!t.descending());
    CHECK(shown(t) == "one|two|three");
    t.pressHeading(TableColumn::Time);
    CHECK(shown(t) == "three|two|one");
}

void split() {
    // R2: the decoder's own forms.
    struct Good {
        const char* line;
        const char* address;
        const char* function;
        const char* message;
    };
    const Good good[] = {
        {"POCSAG 1200 addr=1234567 func=3 alpha: FOXSDR FIXTURE", "1234567", "3", "FOXSDR FIXTURE"},
        {"POCSAG 512 addr=0091234 func=0 numeric: 0800-123456", "0091234", "0", "0800-123456"},
        {"POCSAG 1200 addr=1234561 func=1 tone:", "1234561", "1", "tone"},
        {"POCSAG 2400 addr=1234560 func=3 alpha: AB<ERR>", "1234560", "3", "AB<ERR>"},
        {"POCSAG 1200 addr=1234567 func=2 alpha partial: CUT OF", "1234567", "2", "partial: CUT OF"},
        {"POCSAG 1200 addr=1234567 func=2 numeric partial:", "1234567", "2", "partial:"},
        {"POCSAG 1200 addr=1234567 func=0 numeric:", "1234567", "0", "numeric"},
        {"POCSAG 1200 addr=1234567 func=3 watch=Night shift alpha: GO", "1234567", "3", "watch=Night shift GO"},
        {"POCSAG 1200 addr=1234567 func=1 watch=gate tone:", "1234567", "1", "watch=gate"},
        // the page's own words may look like the head's: they stay in the message
        {"POCSAG 1200 addr=1234567 func=3 alpha: addr=7654321 func=1 tone:", "1234567", "3", "addr=7654321 func=1 tone:"},
        {"POCSAG 1200 addr=1234567 func=3 alpha:  two  spaces ", "1234567", "3", " two  spaces "},
    };
    for (const Good& g : good) {
        PagerFields f;
        const bool ok = splitPocsagLine(g.line, f);
        CHECK(ok);
        if (!ok) {
            std::printf("  not split: %s\n", g.line);
            continue;
        }
        CHECK(f.address == g.address);
        CHECK(f.function == g.function);
        CHECK(f.message == g.message);
        if (f.message != g.message) { std::printf("  message of \"%s\" is \"%s\"\n", g.line, f.message.c_str()); }
    }
    // ...and what does not fit is not guessed at.
    const char* bad[] = {
        "POCSAG 1200 stats: batches=3 corrected=1 discarded=0",
        "POCSAG 1200 addr=1234567 func=3 alpha:NOSPACE",
        "POCSAG 1200 addr=123456 func=3 alpha: six digits",
        "POCSAG 1200 addr=12345678 func=3 alpha: eight digits",
        "POCSAG 1200 addr=12345x7 func=3 alpha: not a number",
        "POCSAG 1200 addr=<ERR>12 func=3 alpha: not a number either",
        "POCSAG 9600 addr=1234567 func=3 alpha: no such rate",
        "POCSAG 1200 addr=1234567 func=4 alpha: no such function",
        "POCSAG 1200 addr=1234567 func=3 beta: no such kind",
        "POCSAG 1200 addr=1234567 func=3 tone: a tone has no text",
        "POCSAG 1200 addr=1234567 func=3 watch= alpha: no label",
        "POCSAG 1200 addr=1234567 func=3 watch=label with no end",
        "POCSAG 1200 addr=1234567 func=3",
        " POCSAG 1200 addr=1234567 func=3 alpha: led by a space",
        "FLEX addr=1234567 func=3 alpha: another decoder",
        "heard POCSAG 1200 addr=1234567 func=3 alpha: quoted",
        "",
    };
    for (const char* line : bad) {
        PagerFields f;
        f.message = "untouched";
        const bool ok = splitPocsagLine(line, f);
        CHECK(!ok);
        if (ok) { std::printf("  wrongly split: %s\n", line); }
        CHECK(f.message == "untouched");
        const TableRow r = tableRowFrom("POCSAG", line, 0);
        CHECK(!r.split);
        CHECK(r.message == line);   // whole
        CHECK(r.address.empty() && r.function.empty());
    }
}

void fieldsOrLine() {
    // R3
    TableData t;
    add(t, "APRS", "G0ABC>APRS: hello", 1000);
    CHECK(!t.hasFields());
    CHECK(shown(t) == "G0ABC>APRS: hello");
    CHECK(column(t, TableColumn::Address) == ",");
    add(t, "POCSAG", "POCSAG 1200 addr=1234567 func=3 alpha: paged", 2000);
    CHECK(t.hasFields());
    CHECK(column(t, TableColumn::Address) == "1234567,,");
    CHECK(column(t, TableColumn::Function) == "3,,");
    CHECK(shown(t) == "paged|G0ABC>APRS: hello");
}

void sorting() {
    // R4
    TableData t;
    add(t, "b decoder", "POCSAG 1200 addr=0000010 func=1 alpha: pear", 1000);
    add(t, "A decoder", "no fields here", 2000);
    add(t, "c decoder", "POCSAG 1200 addr=0000009 func=2 alpha: Apple", 3000);
    add(t, "A decoder", "POCSAG 1200 addr=0000010 func=1 alpha: banana", 4000);
    t.pressHeading(TableColumn::From);
    CHECK(t.sortColumn() == TableColumn::From);
    CHECK(!t.descending());
    CHECK(column(t, TableColumn::From) == "A decoder,A decoder,b decoder,c decoder,");
    CHECK(shown(t) == "banana|no fields here|pear|Apple");   // the two ties keep newest first
    t.pressHeading(TableColumn::From);
    CHECK(t.descending());
    CHECK(shown(t) == "Apple|pear|banana|no fields here");   // turned round, the ties still newest first
    t.pressHeading(TableColumn::Message);
    CHECK(!t.descending());
    CHECK(shown(t) == "Apple|banana|no fields here|pear");
    t.pressHeading(TableColumn::Address);
    CHECK(shown(t) == "Apple|banana|pear|no fields here");   // 9 before 10; the two 10s newest first; the blank last
    t.pressHeading(TableColumn::Address);
    CHECK(shown(t) == "banana|pear|Apple|no fields here");   // the blank still last
    t.pressHeading(TableColumn::Function);
    CHECK(column(t, TableColumn::Function) == "1,1,2,,");
    // A new heading after a turned one starts the usual way round; Time starts newest first again.
    t.pressHeading(TableColumn::Time);
    CHECK(t.descending());
    CHECK(shown(t) == "banana|Apple|no fields here|pear");
    // Digits as numbers, not as letters.
    TableData n;
    add(n, "x", "100", 1);
    add(n, "x", "20", 2);
    add(n, "x", "3", 3);
    n.pressHeading(TableColumn::Message);
    CHECK(shown(n) == "3|20|100");
}

void finding() {
    // R5
    TableData t;
    add(t, "Pager one", "POCSAG 1200 addr=1234567 func=3 alpha: Fire alarm", 1000);
    add(t, "APRS", "weather report", 2000);
    add(t, "Pager two", "POCSAG 1200 addr=7654321 func=0 numeric: 999", 3000);
    t.setFind("FIRE");
    CHECK(shown(t) == "Fire alarm");
    t.setFind("pager");
    CHECK(shown(t) == "999|Fire alarm");   // the From cell
    t.setFind("765432");
    CHECK(shown(t) == "999");              // the Address cell
    t.setFind("report");
    CHECK(shown(t) == "weather report");
    t.setFind(t.view().empty() ? std::string("x") : t.view().front()->time);
    CHECK(!t.view().empty());              // the Time cell
    t.setFind("nothing like it");
    CHECK(t.view().empty());
    CHECK(t.size() == 3u);                 // FIND hides, it does not remove
    // A row that arrives while the find stands is judged by it too.
    t.setFind("fire");
    add(t, "APRS", "a bonfire", 4000);
    add(t, "APRS", "nothing", 5000);
    CHECK(shown(t) == "a bonfire|Fire alarm");
    t.setFind("");
    CHECK(t.view().size() == 5u);
}

void pausing() {
    // R6
    TableData t;
    add(t, "d", "1", 1);
    add(t, "d", "2", 2);
    t.setPaused(true);
    CHECK(t.paused());
    add(t, "d", "3", 3);
    add(t, "d", "4", 4);
    CHECK(shown(t) == "2|1");
    CHECK(t.size() == 2u);
    CHECK(t.waiting() == 2u);
    t.pressHeading(TableColumn::Time);   // a paused table still sorts and finds what is on it
    CHECK(shown(t) == "1|2");
    t.pressHeading(TableColumn::Time);
    const std::uint64_t before = t.revision();
    add(t, "d", "5", 5);
    CHECK(t.revision() != before);       // the count of waiting rows moved
    CHECK(t.waiting() == 3u);
    t.setPaused(false);
    CHECK(t.waiting() == 0u);
    CHECK(shown(t) == "5|4|3|2|1");
    CHECK(t.dropped() == 0u);
}

void capped() {
    // R7
    CHECK(kTableMaxRows == 5000u);
    TableData t;
    for (std::size_t i = 0; i < kTableMaxRows; ++i) { add(t, "d", std::to_string(i), static_cast<long long>(i)); }
    CHECK(t.size() == kTableMaxRows);
    CHECK(t.dropped() == 0u);
    add(t, "d", std::to_string(kTableMaxRows), 5000);
    CHECK(t.size() == kTableMaxRows);
    CHECK(t.dropped() == 1u);
    CHECK(t.view().front()->message == "5000");
    CHECK(t.view().back()->message == "1");   // "0", the oldest, went
    // Waiting rows are held rows too.
    TableData p;
    add(p, "d", "POCSAG 1200 addr=1234567 func=3 alpha: first", 0);
    CHECK(p.hasFields());
    p.setPaused(true);
    for (std::size_t i = 0; i < kTableMaxRows + 10; ++i) { add(p, "d", std::to_string(i), static_cast<long long>(i)); }
    CHECK(p.size() + p.waiting() == kTableMaxRows);
    CHECK(p.dropped() == 11u);
    CHECK(!p.hasFields());               // the one split row has gone, so the columns it filled go
    p.setPaused(false);
    CHECK(p.size() == kTableMaxRows);
    CHECK(p.view().front()->message == std::to_string(kTableMaxRows + 9));
    CHECK(p.view().back()->message == "10");
}

void selecting() {
    TableData t;
    add(t, "d", "one", 1);
    add(t, "d", "two", 2);
    CHECK(t.selected() == 0u);
    const std::uint64_t one = t.view().back()->seq;
    t.select(one);
    CHECK(t.selected() == one);
    add(t, "d", "three", 3);             // new rows do not move the selection to another row
    CHECK(t.selected() == one);
    t.pressHeading(TableColumn::Message);
    CHECK(t.selected() == one);
    t.select(one);                       // pressed again: nothing selected
    CHECK(t.selected() == 0u);
}

// R8: the engine's own wrapping (core/decoder_wrap.hpp), undone.
void rejoin() {
    const auto roundTrip = [](const std::string& line) {
        std::string joined;
        std::size_t from = 0, row = 0, prevEnd = 0;
        do {
            const cascade::core::DecoderRow r = cascade::core::decoderRowAt(line, from, row == 0);
            char field[160];
            cascade::core::copyDecoderRow(field, line, r, row == 0, false);
            if (row == 0) {
                joined = field;
            } else {
                appendTableContinuation(joined, field, static_cast<int>(r.begin - prevEnd));
            }
            prevEnd = r.begin + r.length;
            from = r.next;
            ++row;
        } while (from < line.size());
        CHECK(row > 1u);
        CHECK(joined == line);
        if (joined != line) { std::printf("  joined %zu bytes, want %zu\n", joined.size(), line.size()); }
    };
    std::string words;
    for (int i = 0; i < 80; ++i) { words += "word" + std::to_string(i) + " "; }
    roundTrip(words + "end");                                       // broken at spaces
    roundTrip(std::string(500, 'x'));                               // broken in the middle of a word
    roundTrip(std::string(150, 'a') + "     " + std::string(150, 'b'));   // a run of spaces at the break
    std::string utf;
    for (int i = 0; i < 120; ++i) { utf += "\xC3\xA9"; }
    roundTrip(utf);                                                 // never inside a character
}

void mixedCellsAreOneOrder() {
    // R9. "9" < "10" as numbers, "10" < "1a" as text and "1a" < "9" as text is a cycle: the sort was not an ordering.
    using cascade::core::patch::table_detail::compareText;
    CHECK(compareText("9", "10") < 0);
    CHECK(compareText("10", "1a") < 0);
    CHECK(compareText("9", "1a") < 0);    // RED today: "1a" < "9" (text), which closes the cycle 9 < 10 < 1a < 9
    CHECK(compareText("1a", "9") > 0);
    CHECK(compareText("b", "2") > 0);     // text after digits
    CHECK(compareText("2", "b") < 0);
    CHECK(compareText("007", "7") == 0);
    CHECK(compareText("ab", "AB") == 0);
    // transitivity over every triple of a mixed set (a strict weak ordering, which std::stable_sort needs)
    const char* cells[] = {"9", "10", "1a", "b", "2", "A1", "100", "1", "a", "11b"};
    for (const char* x : cells) {
        for (const char* y : cells) {
            CHECK(compareText(x, y) == -compareText(y, x));
            for (const char* z : cells) {
                if (compareText(x, y) < 0 && compareText(y, z) < 0) { CHECK(compareText(x, z) < 0); }
            }
        }
    }
    // and through the table: ascending, then turned round
    TableData t;
    for (const char* c : {"10", "1a", "9", "b", "2"}) { add(t, "x", c, 1); }
    t.pressHeading(TableColumn::Message);
    CHECK(shown(t) == "2|9|10|1a|b");
    t.pressHeading(TableColumn::Message);
    CHECK(shown(t) == "b|1a|10|9|2");
}

void spacesBetweenRowsAreClamped() {
    // R10
    std::string line = "first";
    appendTableContinuation(line, "  second", 100000);   // RED today: 100000 spaces appended (a remote engine could say two thousand million)
    CHECK(line.size() <= std::string("first").size() + 159u + std::string("second").size());
    CHECK(line.compare(0, 5, "first") == 0 && line.compare(line.size() - 6, 6, "second") == 0);
    std::string few = "a";
    appendTableContinuation(few, "  b", 3);
    CHECK(few == "a   b");                                // an honest count is kept
    std::string none = "a";
    appendTableContinuation(none, "  b", -5);
    CHECK(none == "ab");
}

}  // namespace

int main() {
    mergeAndOrder();
    split();
    fieldsOrLine();
    sorting();
    finding();
    pausing();
    capped();
    selecting();
    rejoin();
    mixedCellsAreOneOrder();
    spacesBetweenRowsAreClamped();
    return testSummary("test_patch_table");
}
