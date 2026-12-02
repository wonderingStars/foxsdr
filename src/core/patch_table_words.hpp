// patch_table_words.hpp - THE TABLE PART'S SENTENCES, in one place, so that the new window and the classic window say the same things (lane E32). Every one is a translation key.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_PATCH_TABLE_WORDS_HPP
#define CASCADE_CORE_PATCH_TABLE_WORDS_HPP

#include <cstddef>
#include <string>

#include "core/i18n.hpp"
#include "core/patch_table.hpp"
#include "core/utf8_text.hpp"

namespace cascade::core::patch {

inline const char* tableHeadingText(TableColumn c) {
    using cascade::i18n::tr;
    switch (c) {
        case TableColumn::Time: return tr("Time");
        case TableColumn::From: return tr("From");
        case TableColumn::Address: return tr("Address");
        case TableColumn::Function: return tr("Function");
        case TableColumn::Message: return tr("Message");
    }
    return "";
}

// A receiver line's From cell, with one %s for the plugin's name.
inline const char* tableReceiverName() { return cascade::i18n::tr("%s (receiver)"); }
inline const char* tableFindHint() { return cascade::i18n::tr("Find"); }
inline const char* tableFindTooltip() { return cascade::i18n::tr("Keeps only the rows that hold what you type."); }
inline const char* tablePauseLabel(const TableData& t) {
    using cascade::i18n::tr;
    return t.paused() ? tr("RESUME") : tr("PAUSE");
}
inline const char* tablePauseTooltip() { return cascade::i18n::tr("Holds the rows still so you can read them. New rows wait, and are put in when you resume."); }
inline const char* tableHeadingTooltip() { return cascade::i18n::tr("Press a heading to sort by it; press it again to turn the order round."); }
// The inspector's sentence.
inline const char* tableHelpText() {
    return cascade::i18n::tr("Shows what the decoders wired to it say, one message a row, newest first. Press a heading to sort, FIND to keep the rows with your text, PAUSE to hold the table while rows arrive. Its rows are not saved.");
}

// The counts: the rows (or how many FIND keeps of them), what waits while paused, and what the cap has taken.
inline std::string tableStatusText(const TableData& t, std::size_t shown) {
    using cascade::i18n::tr;
    std::string s;
    if (!t.find().empty()) {
        cascade::core::formatUtf8(s, tr("%zu of %zu rows"), shown, t.size());
    } else {
        cascade::core::formatUtf8(s, t.size() == 1u ? tr("%zu row") : tr("%zu rows"), t.size());
    }
    if (t.paused()) { s += "  \xC2\xB7  " + cascade::core::formatText(tr("%zu waiting"), t.waiting()); }
    if (t.dropped() > 0u) { s += "  \xC2\xB7  " + cascade::core::formatText(tr("%zu oldest dropped (it holds %zu)"), static_cast<std::size_t>(t.dropped()), kTableMaxRows); }
    return s;
}

// Why no row is drawn ("" while rows are). `wired`: something is wired into the part.
inline const char* tableEmptyText(const TableData& t, std::size_t shown, bool wired) {
    using cascade::i18n::tr;
    if (shown != 0u) { return ""; }
    if (t.size() > 0u) { return tr("No row holds that text."); }
    if (t.waiting() > 0u) { return tr("Paused: the new rows are waiting."); }
    if (!wired) { return tr("Wire a decoder's text output here - one or several."); }
    return tr("Each decoded message appears here as a row.");
}

}  // namespace cascade::core::patch

#endif  // CASCADE_CORE_PATCH_TABLE_WORDS_HPP
