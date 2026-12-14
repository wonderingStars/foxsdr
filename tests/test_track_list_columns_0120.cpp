// The map list's saved column text across the 0.99.120 / 0.99.121 border, in BOTH directions, against the code of the older build itself.
//
// tests/fixtures/columns_0_99_120/track_list_columns.hpp is `git show 005e263b:src/core/track_list_columns.hpp` (the released 0.99.120), kept as it was. It
// is compiled here as the older build's reader and writer; this tree's header is the newer. Both live in one namespace, so the two are used in two
// translation units' worth of code by name-prefixing the older one's namespace through a macro before it is included.
//
//   - A text 0.99.121 writes, naming vertical_rate, selected_altitude or selected_heading, LOADS on 0.99.120 without harm: the nine columns it knows keep
//     their order and ticks, the three it does not know are kept as unknown names and written back, so going back a version and forward again loses
//     the user's choice of the new columns (the header's own rule for names a newer build wrote).
//   - A text 0.99.120 wrote loads on 0.99.121 unchanged (the new columns come in after, hidden): the other half is tests/test_track_list_columns.cpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>

#define tracklist tracklist_0120
#include "fixtures/columns_0_99_120/track_list_columns.hpp"
#undef tracklist
#include "core/track_list_columns.hpp"
#include "test_check.hpp"

namespace nw = cascade::core::tracklist;
namespace old = cascade::core::tracklist_0120;

namespace {

std::string shownOld(const old::Layout& l) {
    std::string out;
    for (old::Column c : old::shownColumns(l)) { if (!out.empty()) { out += ","; } out += old::columnKey(c); }
    return out;
}
std::string shownNew(const nw::Layout& l) {
    std::string out;
    for (nw::Column c : nw::shownColumns(l)) { if (!out.empty()) { out += ","; } out += nw::columnKey(c); }
    return out;
}

}  // namespace

int main() {
    // 0.99.121 writes a layout with the new columns ticked and moved.
    nw::Layout l = nw::defaultLayout();
    nw::setShown(l, nw::Column::Altitude, true);
    nw::setShown(l, nw::Column::VerticalRate, true);
    nw::setShown(l, nw::Column::SelectedHeading, true);
    nw::moveColumn(l, nw::Column::VerticalRate, -1);
    const std::string saved = nw::formatLayout(l);
    CHECK(!saved.empty());

    // 0.99.120 reads it: no harm, the choices it knows stand, the new names are kept
    const old::Layout o = old::parseLayout(saved);
    CHECK(static_cast<int>(o.entries.size()) == old::kColumnCount);
    CHECK(old::kColumnCount == 9);
    CHECK(shownOld(o) == "callsign,id,altitude,note");                   // what it can show: its own columns, as the user ticked them
    CHECK(o.unknown.size() == 3u);                                       // the three it does not know, kept
    // and writes them back: forward again, the user's choice of the new columns is still there
    const std::string back = old::formatLayout(o);
    const nw::Layout again = nw::parseLayout(back);
    CHECK(again.entries.size() == l.entries.size());
    // (the new columns come back after the nine the older build knows, as it wrote them, but ticked or not exactly as they were)
    for (nw::Column c : {nw::Column::VerticalRate, nw::Column::SelectedAltitude, nw::Column::SelectedHeading}) {
        bool wasShown = false, nowShown = false;
        for (const nw::Entry& e : l.entries) { if (e.col == c) { wasShown = e.shown; } }
        for (const nw::Entry& e : again.entries) { if (e.col == c) { nowShown = e.shown; } }
        CHECK(wasShown == nowShown);
    }
    CHECK(nw::isDefault(nw::parseLayout("")));
    // a text of the old build's own, through the new reader, is the same choice
    const old::Layout ol = old::parseLayout("id,callsign,-altitude,speed,note");
    const std::string oldText = old::formatLayout(ol);
    CHECK(shownNew(nw::parseLayout(oldText)) == shownOld(ol));
    return testSummary("test_track_list_columns_0120");
}
