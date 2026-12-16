// The Markers sheet's key column (ui/tools_bank.slint), 0.99.122: in German the fixed 148 px column cut "Lesezeichen" and hid the remove key. Every row's three keys are whole and inside
// the sheet, in the words of the bundled catalogues, and the note keeps at least 90 px.
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "render_harness.hpp"
#include "test_check.hpp"

#include "marker_sheet_specimen.h"
#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>   // after the generated header

using namespace foxsdr::slinttest;
using slint::language::AccessibleRole;

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);              \
            std::printf("\n");                    \
        }                                         \
    } while (0)

int main() {
    installHeadlessPlatform();
    auto ui = MarkerSheetSpecimen::create();
    const auto ss = [](const char* t) { return slint::SharedString(t); };
    std::vector<MarkerRow> rows;
    for (int i = 1; i <= 3; ++i) {
        MarkerRow r{};
        r.number = i;
        r.hz_text = ss("145.212500 MHz");
        r.note = ss(i == 2 ? "" : "repeater");
        r.dropped = ss("2026-11-14 22:13:20");
        rows.push_back(r);
    }
    MarkersModel model{};
    model.shown = true;
    model.rows = std::make_shared<slint::VectorModel<MarkerRow>>(rows);
    ui->set_model(model);

    struct Lang { const char* code; const char* tune; const char* mark; const char* remove; const char* note; };
    const Lang langs[] = {{"", "Tune", "Bookmark", "Remove this marker", "Note"},
                          {"de", "Abstimmen", "Lesezeichen", "Diese Markierung entfernen", "Notiz"},
                          {"fr", "Accorder", "Signet", "Retirer ce rep\303\250re", "Note"},
                          {"ru", "\320\235\320\260\321\201\321\202\321\200\320\276\320\270\321\202\321\214\321\201\321\217", "\320\227\320\260\320\272\320\273\320\260\320\264\320\272\320\260", "\320\243\320\264\320\260\320\273\320\270\321\202\321\214 \321\215\321\202\321\203 \320\274\320\265\321\202\320\272\321\203", "\320\227\320\260\320\274\320\265\321\202\320\272\320\260"}};   // UTF-8 bytes: the catalogues' own words
    for (const auto& lang : langs) {
        CHECK(slint::select_bundled_translation(lang.code));
        for (const float w : {600.f, 1024.f, 1600.f}) {
            const std::string at = std::string(*lang.code ? lang.code : "en") + " " + std::to_string(static_cast<int>(w));
            ui->set_win_w(w);
            render(ui, 1600, 700);
            settle(std::chrono::milliseconds(30));
            render(ui, 1600, 700).savePng(shotDir() + "marker-sheet-" + (*lang.code ? lang.code : "en") + "-" + std::to_string(static_cast<int>(w)) + ".png");
            const float sheetW = std::min(700.f, w - 24.f);
            const float right = (w - sheetW) / 2 + sheetW - 12.f;   // the sheet's content edge
            const struct { const char* label; float atLeast; } keys[] = {{lang.tune, ui->get_ref_tune_w()}, {lang.mark, ui->get_ref_mark_w()}, {lang.remove, 18.f}};
            for (const auto& k : keys) {
                int found = 0;
                for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, k.label)) {
                    const auto p = e.absolute_position();
                    const auto s = e.size();
                    if (e.accessible_role() != AccessibleRole::Button || p.y > 500.f) { continue; }
                    ++found;
                    CHECKV(s.width >= k.atLeast - 0.5f, "%s: %s is %.0f wide and wants %.0f", at.c_str(), k.label, s.width, k.atLeast);
                    CHECKV(p.x + s.width <= right + 0.5f, "%s: %s ends at %.0f, past the sheet's edge %.0f", at.c_str(), k.label, p.x + s.width, right);
                }
                CHECKV(found == 3, "%s: %d keys called %s, not 3", at.c_str(), found, k.label);
            }
            int notes = 0;
            for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, lang.note)) {
                if (e.accessible_role() != AccessibleRole::TextInput) { continue; }
                ++notes;
                CHECKV(e.size().width >= 90.f, "%s: the note field is %.0f wide", at.c_str(), e.size().width);
            }
            CHECKV(notes == 3, "%s: %d note fields, not 3", at.c_str(), notes);
        }
    }
    CHECK(slint::select_bundled_translation(""));
    return testSummary("test_slint_marker_sheet");
}
