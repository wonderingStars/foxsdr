// LANE D1 (0.99.118 fix release): two faults of the main window's chrome, held on the REAL window (main.slint), run as two modes of the test_slint_main_screen program
// (main.slint can be compiled once per directory, so these ride in that program as the first-launch tour's anchors do):
//
//   --notes  The "Sound muted by <plugin>" bar and the "Retuned for <what>" line used to be overlays at the bottom of the page: they hid the bottom 28 px of every page (the map's zoom-out key
//            could not be clicked, the left panel's last line and the waterfall's foot were cut). They now live in the status bar, beside its keys. Held here, at 1024, 1280 and 1920 px wide:
//            (a) with a muting plugin on, the map page's zoom-out key is hit by a click at its own place;
//            (b) every pixel above the status bar is the same with and without each message (nothing is covered, nothing moves), on the receiver page, the map and the five banks;
//            (c) each key is whole, inside the bar and clickable, alone and with both messages up, and the status bar's own keys and clock stay where they were;
//            (d) the long specimen sentence is cut short with an ellipsis and does not push the clock or the Report key off the bar.
//   --strip  With two or more radios open and the window 1760 px wide or more, the radios' own block joined the receiver strip while the strip's fit rule did not count it, so the volume lane slid
//            under the BIAS TEE block. Held here for one to eight radios at every width from 1024 to 2560 px in steps of 16, in all 34 languages: no two blocks of the strip
//            intersect, the lanes keep their 396 px, the volume slider lies inside its lanes, and everything is inside the window.
//
// Pictures: with FOXSDR_D1_PICTURES set to a folder, the --notes run saves its frames there; FOXSDR_VL1_PICTURES does the same for the --strip run (synthetic data only).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "main.h"

#include "core/i18n.hpp"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using Role = slint::language::AccessibleRole;
using Eh = slint::testing::ElementHandle;

namespace {

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) {                               \
            std::printf("      ");                \
            std::printf(__VA_ARGS__);             \
            std::printf("\n");                    \
        }                                         \
    } while (0)

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
    float cx() const { return (x0 + x1) / 2.f; }
    float cy() const { return (y0 + y1) / 2.f; }
    bool hits(const Box& o) const { return x0 < o.x1 - 0.01f && o.x0 < x1 - 0.01f && y0 < o.y1 - 0.01f && o.y0 < y1 - 0.01f; }
};
Box boxOf(const Eh& e) { const auto p = e.absolute_position(); const auto s = e.size(); return Box{p.x, p.y, p.x + s.width, p.y + s.height}; }

// Elements by accessible label, a text element or a button as asked.
std::vector<Eh> byLabel(const slint::ComponentHandle<MainWindow>& ui, const std::string& label, bool text) {
    std::vector<Eh> out;
    for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
        const bool isText = e.accessible_role() == Role::Text;
        if (isText == text) { out.push_back(e); }
    }
    return out;
}
std::optional<Box> keyBox(const slint::ComponentHandle<MainWindow>& ui, const std::string& label) {
    const auto v = byLabel(ui, label, false);
    if (v.size() != 1) { return std::nullopt; }
    return boxOf(v[0]);
}
std::optional<Box> textBox(const slint::ComponentHandle<MainWindow>& ui, const std::string& label) {
    const auto v = byLabel(ui, label, true);
    if (v.size() != 1) { return std::nullopt; }
    return boxOf(v[0]);
}

// What the host would publish for a quiet moment: the strip, a few status chips, the clock.
void dress(const slint::ComponentHandle<MainWindow>& ui) {
    ui->set_version(ss("0.99.118"));
    ui->set_running(true);
    ui->set_decoding(true);
    ui->set_tuned_text(ss("145.500000 MHz"));
    ui->set_digits(modelOf<int>({0, 1, 4, 5, 5, 0, 0, 0, 0, 0}));
    ui->set_leading_zeros(1);
    ui->set_gain_norm(0.62f); ui->set_gain_text(ss("32 dB")); ui->set_gain_enabled(true); ui->set_gain_auto_enabled(true);
    ui->set_squelch_norm(0.29f); ui->set_squelch_text(ss("-85 dB")); ui->set_squelch_auto(true);
    ui->set_volume_norm(0.72f); ui->set_volume_text(ss("0.72"));
    ui->set_level_norm(0.55f); ui->set_level_text(ss("-12.4 dB"));
    ui->set_bias_tee_present(true); ui->set_bias_hint(ss("Off - 4.5 V on the cable - asks first"));
    std::vector<SectionRow> rows;
    const char* names[8] = {"Patch", "Source", "Radio", "Audio filters", "Sinks", "Transmit", "Recorder", "Frequency correction"};
    for (int i = 0; i < 8; ++i) { rows.push_back({ss(names[i]), ss("--"), ChipTone::Neutral, i == 2, LampState::Off, false}); }
    ui->set_sections(modelOf(std::move(rows)));
    std::vector<StatusCard> cards;
    const char* keys[7] = {"RECEIVER", "DECODERS", "OUTPUT", "SINK", "RECORDER", "WEB", "UNDERRUNS"};
    const char* values[7] = {"RUNNING", "2 running", "3.2 /s", "OPEN", "off", "port 8080", "0"};
    for (int i = 0; i < 7; ++i) {
        cards.push_back({ss(keys[i]), ss(values[i]), ss("detail"), ChipTone::Neutral, i == 0 ? LampState::Green : LampState::Off, i == 0, modelOf<slint::SharedString>({ss("detail")})});
    }
    ui->set_status(modelOf(std::move(cards)));
    ui->global<LaneC>().set_clock_text(ss("12:34:56 UTC"));
}

PageTab makeMapPage() {
    PageTab t{};
    t.id = ss("adsb-map");
    t.kind = 5;
    t.title = ss("ADS-B map");
    t.has_presets = true;
    PresetKeyModel p1{};
    p1.label = ss("ADS-B 1090 MHz");
    p1.lit = true;
    t.presets = modelOf(std::vector<PresetKeyModel>{p1});
    t.map.targets = modelOf(std::vector<MapTarget>{});
    t.map.legend = modelOf(std::vector<LegendRow>{});
    t.map.list_columns = modelOf(std::vector<slint::SharedString>{ss("CALLSIGN"), ss("ID")});
    TableRow r{};
    r.cells = modelOf(std::vector<slint::SharedString>{ss("FOXSDR1"), ss("4D2025")});
    t.map.list_rows = modelOf(std::vector<TableRow>{r});
    t.map.list_widths = modelOf(std::vector<float>{100.f, 90.f});
    t.map.count_text = ss("1 target");
    t.map.rx_text = ss("no receiver position");
    t.map.sort_label = ss("Callsign");
    t.map.sort_ascending = true;
    t.map.zoom_in = true;
    t.map.zoom_out = true;
    t.map.j.units = ss("Units: Automatic");
    t.map.j.cache_text = ss("No map tiles are kept on disk.");
    t.map.j.layers = modelOf(std::vector<LayerRow>{});
    t.map.j.grid_labels = modelOf(std::vector<GridLabel>{});
    return t;
}

bool sameAbove(const Frame& a, const Frame& b, int yLimit, int* firstDiffY = nullptr, int* firstDiffX = nullptr) {
    if (a.width != b.width || a.height != b.height) { return false; }
    for (int y = 0; y < yLimit && y < static_cast<int>(a.height); ++y) {
        for (std::uint32_t x = 0; x < a.width; ++x) {
            const auto& p = a.px[static_cast<std::size_t>(y) * a.width + x];
            const auto& q = b.px[static_cast<std::size_t>(y) * b.width + x];
            if (p.r != q.r || p.g != q.g || p.b != q.b) {
                if (firstDiffY) { *firstDiffY = y; }
                if (firstDiffX) { *firstDiffX = static_cast<int>(x); }
                return false;
            }
        }
    }
    return true;
}

const char* const kLongMuted = "APRS decoder, FT8 decoder, POCSAG pager, ADS-B Aircraft Decoder and 3 more plugins";
// the words the window shows: @tr("Sound is held by {}, which is not playing anything.", names) in English (lane MU1: a plugin holding the sound is not a mute)
std::string mutedSentence(const std::string& who) { return "Sound is held by " + who + ", which is not playing anything."; }
const char* const kStarvedNote = "APRS decoder missed part of the signal: this computer is not keeping up, so it may decode nothing.";
std::string retunedSentence(const std::string& what) { return "Retuned for " + what; }
// lane MU2: a data decoder has no sound to play - its own sentence (@tr("Sound is off while {} is decoding; it has no sound to play."))
std::string dataOnlySentence(const std::string& who) { return "Sound is off while " + who + " is decoding; it has no sound to play."; }


// ---------------------------------------------------------------------------------------------------------------------------
// LANE SV2 (0.99.122, the release drive's fault B): THE NOTICES ARE READ WHOLE. With AIS running, German cut "Retuned for AIS" to "Neu ..." and the sound-off sentence in the middle, and the first
// notice lay on the status lamp. When the width is short the bar gives way in this order: the three keys on the right fold behind one "More" key, then the sentences are set smaller (never under
// 8 px), then on two lines, and only then are they cut, with the whole sentence in the tip. "Stop plugin" and "Go back" are always whole, the lamp is never covered, and with no notice up
// nothing is different. English, German, French and Russian at 1024 and 1280. Each notice says how it was set with a mark that draws nothing: StatusNote::fit-mark, as wide as the type size in
// px and as high as the number of lines (3 = cut).
struct Fit { float font; int lines; };
std::vector<Fit> noticeFits(const slint::ComponentHandle<MainWindow>& ui) {
    std::vector<Fit> out;
    for (const auto& e : Eh::find_by_element_id(ui, "StatusNote::fit-mark")) { out.push_back({e.size().width, static_cast<int>(e.size().height + 0.5f)}); }
    return out;
}
std::string withName(const char* english, const std::string& name) {
    std::string t = cascade::i18n::tr(english);
    const auto at = t.find("{}");
    if (at != std::string::npos) { t.replace(at, 2, name); }
    return t;
}

void checkNoticesReadWhole(const slint::ComponentHandle<MainWindow>& ui) {
    auto& wm = ui->global<WorkspaceModel>();
    int adds = 0, asks = 0, reports = 0, stops = 0, backs = 0;
    wm.on_add_open_requested([&] { ++adds; });
    ui->on_feature_request_clicked([&] { ++asks; });
    ui->on_bug_report_clicked([&] { ++reports; });
    ui->on_stop_muting_plugin([&] { ++stops; });
    ui->on_retune_go_back([&] { ++backs; });
    ui->set_pages(modelOf(std::vector<PageTab>{}));
    ui->set_bank_index(0);
    ui->set_view_index(0);
    const char* picDir = std::getenv("FOXSDR_D1_PICTURES");
    const auto set = [&](const std::string& muted, const std::string& retuned) {
        ui->set_muted_by(ss(muted)); ui->set_muted_own(ss("")); ui->set_muted_data_only(ss(muted)); ui->set_playing_note(ss("")); ui->set_starved_note(ss(""));
        ui->set_hold_attention(false); ui->set_retuned_for(ss(retuned)); ui->set_updates_note(ss("")); ui->set_updates_note_tip(ss(""));
    };
    for (const std::string lang : {"en", "de", "fr", "ru"}) {   // English first: a bundled language cannot be switched back off
        if (lang != "en") {
            cascade::i18n::setLanguage(lang);
            CHECKV(slint::select_bundled_translation(lang), "the %s words are not bundled in this program", lang.c_str());
        }
        const std::string stopW = cascade::i18n::tr("Stop plugin"), backW = cascade::i18n::tr("Go back"), moreW = cascade::i18n::tr("More");
        const std::string addW = cascade::i18n::tr("Add a radio"), askW = cascade::i18n::tr("Request a feature"), bugW = cascade::i18n::tr("Report a bug / dislike");
        const std::string sound = withName("Sound is off while {} is decoding; it has no sound to play.", "AIS"), retune = withName("Retuned for {}", "AIS");
        wm.set_can_add(true);
        wm.set_add_key(ss(addW));
        const char* L = lang.c_str();
        const auto renderAt = [&](std::uint32_t w) { ui->set_win_w(static_cast<float>(w)); ui->set_win_h(700.f); render(ui, w, 700); return render(ui, w, 700); };
        const std::string chipKey = cascade::i18n::tr("RECEIVER"), chipValue = cascade::i18n::tr("RUNNING");
        {
            std::vector<StatusCard> cards;
            const char* keys[5] = {"", "DECODERS", "OUTPUT", "SINK", "RECORDER"};
            const char* values[5] = {"", "2 running", "3.2 /s", "OPEN", "off"};
            for (int i = 0; i < 5; ++i) {
                cards.push_back({ss(i ? keys[i] : chipKey), ss(i ? values[i] : chipValue), ss(i ? "detail" : ""), ChipTone::Neutral, i == 0 ? LampState::Green : LampState::Off, i == 0, modelOf<slint::SharedString>({ss("detail")})});
            }
            ui->set_status(modelOf(std::move(cards)));
        }
        set("", "");
        renderAt(1920);
        const auto chipN = keyBox(ui, chipKey + " " + chipValue);
        CHECKV(chipN && chipN->w() > 60.f, "%s: the first status chip is not found at 1920", L);
        const float chipW = chipN ? chipN->w() : 0.f;
        // THE FIRST CHIP IS WHOLE OR IT IS THE LAMP ALONE (PI1's picture: German, 1024, the sound notice only - a sliver of the first letter beside the lamp). The lamp ends 19 px into the chip, its word starts at 25.
        const auto chipCheck = [&](const char* where, std::uint32_t w, int state, bool folded) {
            const auto area = Eh::find_by_element_id(ui, "MainWindow::chips-area");
            const float room = area.size() == 1 ? area[0].size().width : -1.f;
            const bool whole = room >= chipW - 0.5f, lampAlone = room >= 19.f && room <= 25.f;
            CHECKV(whole || lampAlone, "%s %u %s %d: the first chip is cut in a word: %.0f px of its %.0f", L, w, where, state, room, chipW);
            CHECKV(folded || whole, "%s %u %s %d: the three keys are not folded although the first chip is not whole (%.0f of %.0f px)", L, w, where, state, room, chipW);
        };
        // what each notice and its key take when there is room for everything
        set("AIS", "AIS");
        renderAt(1920);
        const auto soundN = textBox(ui, sound), retuneN = textBox(ui, retune);
        const auto stopN = keyBox(ui, stopW), backN = keyBox(ui, backW);
        CHECKV(soundN && retuneN && stopN && backN, "%s: the notices are not found at 1920", L);
        if (!(soundN && retuneN && stopN && backN)) { continue; }
        for (const std::uint32_t w : {1024u, 1280u}) {
            const float W = static_cast<float>(w);
            for (const int state : {0, 1, 2, 3}) {   // none, the sound notice, the retune notice, both
                const bool hasSound = state == 1 || state == 3, hasRetune = state >= 2;
                set(hasSound ? "AIS" : "", hasRetune ? "AIS" : "");
                const Frame f = renderAt(w);
                if (picDir) { f.savePng(std::string(picDir) + "/notices-" + lang + "-" + std::to_string(w) + "-" + std::to_string(state) + ".png"); }
                const auto more = keyBox(ui, moreW);
                const auto fits = noticeFits(ui);
                const std::size_t wanted = (hasSound ? 1u : 0u) + (hasRetune ? 1u : 0u);
                CHECKV(fits.size() == wanted, "%s %u state %d: %d notices say how they are set, wanted %d", L, w, state, static_cast<int>(fits.size()), static_cast<int>(wanted));
                for (const Fit& ft : fits) { CHECKV(ft.lines == 1 && ft.font == 11.f, "%s %u state %d: a notice is set at %.0f px on %d lines (3 = cut); folding the keys leaves room for it whole", L, w, state, ft.font, ft.lines); }
                if (state == 0) {
                    CHECKV(!more.has_value() && keyBox(ui, askW) && keyBox(ui, bugW) && keyBox(ui, addW), "%s %u with no notice: the three keys are not as they were", L, w);
                    continue;
                }
                chipCheck("state", w, state, more.has_value());
                const auto chips = Eh::find_by_element_id(ui, "MainWindow::chips-area");
                CHECKV(chips.size() == 1 && chips[0].size().width >= 19.f, "%s %u state %d: the status lamp is covered (the chips have %.0f px)", L, w, state, chips.size() == 1 ? chips[0].size().width : -1.f);
                const float chipsEnd = chips.size() == 1 ? chips[0].absolute_position().x + chips[0].size().width : 0.f;
                const auto clock = keyBox(ui, cascade::i18n::tr("Clock"));
                CHECKV(clock && clock->x1 <= W + 0.01f, "%s %u state %d: the clock is not whole", L, w, state);
                const auto ask = keyBox(ui, askW);
                const float rightFrom = more ? more->x0 : (ask ? ask->x0 : W);
                std::vector<Box> notes;
                const auto check = [&](bool present, const std::string& words, const Box& natural, const std::string& keyWords, const Box& keyNatural, int& calls) {
                    if (!present) { return; }
                    const auto note = textBox(ui, words);
                    const auto key = keyBox(ui, keyWords);
                    CHECKV(note && key, "%s %u state %d: '%s' or its key is missing", L, w, state, words.c_str());
                    if (!note || !key) { return; }
                    CHECKV(note->w() >= natural.w() - 0.6f, "%s %u state %d: '%s' is given %.0f px of the %.0f it needs", L, w, state, words.c_str(), note->w(), natural.w());
                    CHECKV(note->x0 >= chipsEnd - 0.5f && note->x1 <= rightFrom + 0.5f, "%s %u state %d: '%s' (x %.0f..%.0f) lies on the chips (to %.0f) or on the keys (from %.0f)", L, w, state, words.c_str(), note->x0, note->x1, chipsEnd, rightFrom);
                    CHECKV(key->w() >= keyNatural.w() - 0.5f && key->x1 <= note->x1 + 0.5f, "%s %u state %d: the '%s' key is not whole (%.0f of %.0f px)", L, w, state, keyWords.c_str(), key->w(), keyNatural.w());
                    for (const Box& o : notes) { CHECKV(!o.hits(*note), "%s %u state %d: the two notices lie on each other", L, w, state); }
                    notes.push_back(*note);
                    calls = 0;
                    click(ui->window(), key->cx(), key->cy());
                    CHECKV(calls == 1, "%s %u state %d: a click on '%s' gave %d calls", L, w, state, keyWords.c_str(), calls);
                };
                check(hasSound, sound, *soundN, stopW, *stopN, stops);
                check(hasRetune, retune, *retuneN, backW, *backN, backs);
                // a folded key is still one press away: each of the three is in the menu under "More" and does what its key did
                if (more) {
                    struct Entry { std::string words; int* calls; };
                    const Entry rows[] = {Entry{addW, &adds}, Entry{askW, &asks}, Entry{bugW, &reports}};
                    const Entry& first = rows[0];
                    for (const Entry& en : rows) {
                        click(ui->window(), more->cx(), more->cy());
                        renderAt(w);
                        const auto item = keyBox(ui, en.words);
                        CHECKV(item.has_value(), "%s %u state %d: '%s' is not in the menu under More", L, w, state, en.words.c_str());
                        if (!item) { continue; }
                        // a row of a popup reports its place inside the popup; the popup opens where main.slint puts it: 260 px from the window's right edge, its three rows and its 12 px above the bar
                        const float mx = W - 260.f + item->cx(), my = 700.f - 28.f - 3.f * 26.f - 12.f + item->cy();
                        CHECKV(mx >= 0.f && mx <= W && my >= 0.f && my < 700.f - 28.f, "%s %u: the menu row is not above the bar and inside the window (%.0f, %.0f)", L, w, mx, my);
                        if (picDir && &en == &first) { render(ui, w, 700).savePng(std::string(picDir) + "/menu-" + lang + "-" + std::to_string(w) + "-" + std::to_string(state) + ".png"); }
                        *en.calls = 0;
                        click(ui->window(), mx, my);
                        CHECKV(*en.calls == 1, "%s %u state %d: a click on '%s' in the menu gave %d calls (row %.0f..%.0f x %.0f..%.0f y in the popup, clicked %.0f %.0f)", L, w, state, en.words.c_str(), *en.calls, item->x0, item->x1, item->y0, item->y1, mx, my);
                        renderAt(w);
                    }
                }
            }
        }
        // the order of giving way, past what folding can do: a long list of plugins is set smaller or on two lines, not cut; an impossible one is cut, the keys stay whole, the sentence stays whole in the tree
        for (const int times : {1, 6}) {
            std::string names = kLongMuted;
            for (int i = 1; i < times; ++i) { names += std::string(", ") + kLongMuted; }
            set(names, "AIS");
            renderAt(1024);
            const auto fits = noticeFits(ui);
            CHECKV(fits.size() == 2, "%s long x%d: %d notices", L, times, static_cast<int>(fits.size()));
            if (fits.size() == 2) {
                const Fit& ft = fits[0];
                CHECKV(ft.font >= 8.f, "%s long x%d: set at %.0f px, under 8", L, times, ft.font);
                if (times == 1) { CHECKV(ft.lines <= 2 && (ft.lines == 2 || ft.font < 11.f), "%s: the long sentence at 1024 is at %.0f px on %d lines; it must be set smaller or on two lines, not cut", L, ft.font, ft.lines); }
                else { CHECKV(ft.lines == 3, "%s: the impossible sentence says %d lines; it cannot fit and must be cut", L, ft.lines); }
            }
            CHECKV(textBox(ui, withName("Sound is off while {} is decoding; it has no sound to play.", names)).has_value(), "%s long x%d: the whole sentence is not in the tree", L, times);
            chipCheck("long", 1024, times, keyBox(ui, moreW).has_value());
            if (picDir && times == 6) { render(ui, 1024, 700).savePng(std::string(picDir) + "/long-" + lang + "-1024.png"); }
            const auto stop = keyBox(ui, stopW), back = keyBox(ui, backW);
            CHECKV(stop && back && stop->w() >= stopN->w() - 0.5f && back->w() >= backN->w() - 0.5f && !stop->hits(*back), "%s long x%d: the two keys are not whole", L, times);
        }
        // A CUT SENTENCE SHOWS ITS START. Two names with the same letters in another order, first in the list: if the strip's picture does not change, the line that holds them is not drawn at all
        // (the first build of this work centred the whole wrapped text, so the strip showed its second line and the sentence's beginning was lost).
        {
            std::string rest;
            for (int i = 0; i < 6; ++i) { rest += std::string(", ") + kLongMuted; }
            Frame a, b;
            set("ABCDEFGH" + rest, "AIS");
            a = renderAt(1024);
            set("HGFEDCBA" + rest, "AIS");
            b = renderAt(1024);
            bool differs = false;
            for (std::uint32_t y = 700 - 28; y < 700 && !differs; ++y) {
                for (std::uint32_t x = 0; x < 1024 && !differs; ++x) {
                    const auto& p = a.px[static_cast<std::size_t>(y) * a.width + x];
                    const auto& q = b.px[static_cast<std::size_t>(y) * b.width + x];
                    differs = p.r != q.r || p.g != q.g || p.b != q.b;
                }
            }
            CHECKV(differs, "%s: the cut sentence does not show its start (changing the first name changes nothing in the strip)", L);
        }
        set("", "");
    }
}

}  // namespace

// ============================================================================================================================================================================
int runStatusNoteChecks() {
    std::printf("test_slint_main_notes: the status bar's two notes cover nothing and move nothing\n");
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    dress(ui);
    ui->set_pages(modelOf(std::vector<PageTab>{makeMapPage()}));
    int stops = 0, backs = 0, zoomOut = 0, opens = 0, starvedStops = 0;
    ui->on_stop_muting_plugin([&] { ++stops; });
    ui->on_stop_starved_plugin([&] { ++starvedStops; });
    ui->on_retune_go_back([&] { ++backs; });
    ui->on_open_updates_store([&] { ++opens; });
    ui->global<KitEvents>().on_page_map_zoom_key([&](int, int d) { if (d < 0) { ++zoomOut; } });
    const char* picDir = std::getenv("FOXSDR_D1_PICTURES");

    struct State { const char* name; std::string muted; std::string retuned; std::string updates = ""; std::string playing = ""; std::string starved = ""; bool attention = false; std::string ownNames = ""; std::string dataOnly = ""; };
    // the words the status note shows for the holders of the sound (lane MU2): each kind in its own sentence, the holders with sound of their own first. With no data decoder named,
    // every name in `muted` is a holder with sound of its own, as before.
    const auto holdWords = [](const State& st) {
        const std::string own = st.dataOnly.empty() ? st.muted : st.ownNames;
        std::string t = own.empty() ? std::string() : mutedSentence(own);
        if (!st.dataOnly.empty()) { t += (t.empty() ? "" : " ") + dataOnlySentence(st.dataOnly); }
        return t;
    };
    const std::vector<State> states = {
        {"muted", "APRS decoder", ""},
        {"retuned", "", "Page Probe C"},
        {"both", "APRS decoder", "Page Probe C"},
        {"long", kLongMuted, ""},
        {"long-both", kLongMuted, "Page Probe C"},
        {"updates", "", "", "3 plugin updates available"},   // lane G: the third note
        {"all-three", "APRS decoder", "Page Probe C", "3 plugin updates available"},
        {"long-all-three", kLongMuted, "Page Probe C", "3 plugin updates available"},
        {"playing", "", "", "", "Playing sound from TETRA Monitor"},   // 0.99.119: a plugin's own sound is playing over its mute
        {"playing-both", "", "Page Probe C", "", "Playing sound from TETRA Monitor"},
        {"attention", "APRS decoder", "", "", "", "", true},                      // lane MU1: the Mute key was just pressed over the hold: the same note in the warn tone
        {"starved", "", "", "", "", kStarvedNote},                                 // lane MU1: a decoder denied part of the stream, nothing else on the bar: its own Stop plugin key
        {"held-starved", "APRS decoder", "", "", "", kStarvedNote},               // the owner's DAB radio: both at once - ONE Stop plugin key
        {"starved-both", "", "Page Probe C", "", "", kStarvedNote},
        {"data-only", "ADS-B Aircraft Decoder", "", "", "", "", false, "", "ADS-B Aircraft Decoder"},                                            // lane MU2: a data decoder holds the sound: its own sentence, the same Stop plugin key
        {"data-only-attention", "ADS-B Aircraft Decoder", "", "", "", "", true, "", "ADS-B Aircraft Decoder"},                                    // ...with the Mute key just pressed over it
        {"mixed", "DAB Radio and ADS-B Aircraft Decoder", "", "", "", "", false, "DAB Radio", "ADS-B Aircraft Decoder"},                         // one of each kind: two sentences, one key
        {"data-only-starved", "ADS-B Aircraft Decoder", "", "", "", kStarvedNote, false, "", "ADS-B Aircraft Decoder"},                           // a data decoder that was also denied part of the stream: one note, one key
    };
    const auto setState = [&](const State* s) { ui->set_muted_by(ss(s ? s->muted : "")); ui->set_muted_own(ss(s ? (s->dataOnly.empty() ? s->muted : s->ownNames) : "")); ui->set_muted_data_only(ss(s ? s->dataOnly : "")); ui->set_playing_note(ss(s ? s->playing : "")); ui->set_starved_note(ss(s ? s->starved : "")); ui->set_hold_attention(s && s->attention); ui->set_retuned_for(ss(s ? s->retuned : "")); ui->set_updates_note(ss(s ? s->updates : "")); ui->set_updates_note_tip(ss(s && !s->updates.empty() ? "Counted from the plugin list saved on this computer on 2026-12-05. Opens the plugin store." : "")); };

    struct Size { std::uint32_t w, h; };
    const Size sizes[] = {{1024, 640}, {1280, 720}, {1920, 1080}};
    struct Page { const char* name; int bank; int view; };
    const Page pages[] = {{"receiver", 0, 0}, {"map", 0, 3}, {"decode", 1, 0}, {"tools", 2, 0}, {"extend", 3, 0}, {"system", 4, 0}};

    // the long specimen's natural width: the whole sentence, at a width that holds all of it
    float naturalLong = 0.f;
    {
        ui->set_win_w(1920.f); ui->set_win_h(1080.f);
        ui->set_bank_index(0); ui->set_view_index(0);
        setState(&states[3]);
        render(ui, 1920, 1080);
        const auto t = textBox(ui, mutedSentence(kLongMuted));
        CHECKV(t.has_value() && t->w() > 300.f, "the long sentence's natural width is not measurable");
        naturalLong = t ? t->w() : 0.f;
        setState(nullptr);
    }
    for (const Size& sz : sizes) {
        const int W = static_cast<int>(sz.w), H = static_cast<int>(sz.h);
        const auto renderAt = [&] { ui->set_win_w(static_cast<float>(sz.w)); ui->set_win_h(static_cast<float>(sz.h)); return render(ui, sz.w, sz.h); };

        // ---- (b) nothing is covered and nothing moves: every page, every state ----
        for (const Page& pg : pages) {
            ui->set_bank_index(pg.bank);
            ui->set_view_index(pg.view);
            setState(nullptr);
            renderAt();
            const Frame base = renderAt();
            const Frame again = renderAt();
            CHECKV(sameAbove(base, again, H), "%ux%u %s: the page does not hold still between two renders", sz.w, sz.h, pg.name);
            if (picDir && pg.view == 0 && pg.bank >= 0) { base.savePng(std::string(picDir) + "/" + std::to_string(sz.w) + "-" + pg.name + "-none.png"); }
            if (picDir && pg.view == 3) { base.savePng(std::string(picDir) + "/" + std::to_string(sz.w) + "-" + pg.name + "-none.png"); }
            for (const State& st : states) {
                setState(&st);
                const Frame f = renderAt();
                int dy = -1, dx = -1;
                CHECKV(sameAbove(base, f, H - 28, &dy, &dx), "%ux%u %s with '%s': the page above the status bar changed (first difference at x %d y %d)", sz.w, sz.h, pg.name, st.name, dx, dy);
                if (picDir && (std::string(st.name) == "both" || std::string(st.name) == "long-both" || std::string(st.name) == "all-three")) { f.savePng(std::string(picDir) + "/" + std::to_string(sz.w) + "-" + pg.name + "-" + st.name + ".png"); }
            }
        }

        // ---- (c) and (d): the keys, whole and clickable; the bar's own keys stay where they were ----
        ui->set_bank_index(0);
        ui->set_view_index(0);
        setState(nullptr);
        renderAt();
        const auto reqBase = keyBox(ui, "Request a feature");
        const auto repBase = keyBox(ui, "Report a bug / dislike");
        const auto clockBase = keyBox(ui, "Clock");
        CHECKV(reqBase && repBase && clockBase, "%ux%u: the bar's own keys are not found (%d %d %d)", sz.w, sz.h, reqBase ? 1 : 0, repBase ? 1 : 0, clockBase ? 1 : 0);
        for (const State& st : states) {
            setState(&st);
            renderAt();
            const bool hasMuted = !st.muted.empty(), hasPlaying = !st.playing.empty(), hasRetuned = !st.retuned.empty(), hasUpdates = !st.updates.empty(), hasStarved = !st.starved.empty();
            const auto stop = keyBox(ui, "Stop plugin");
            const auto back = keyBox(ui, "Go back");
            const auto openKey = keyBox(ui, "Open");
            CHECKV((hasMuted || hasPlaying || hasStarved) == stop.has_value(), "%ux%u '%s': Stop plugin key present=%d wanted %d", sz.w, sz.h, st.name, stop ? 1 : 0, (hasMuted || hasPlaying || hasStarved) ? 1 : 0);
            CHECKV(hasRetuned == back.has_value(), "%ux%u '%s': Go back key present=%d wanted %d", sz.w, sz.h, st.name, back ? 1 : 0, hasRetuned ? 1 : 0);
            CHECKV(hasUpdates == openKey.has_value(), "%ux%u '%s': the updates note's Open key present=%d wanted %d", sz.w, sz.h, st.name, openKey ? 1 : 0, hasUpdates ? 1 : 0);
            const auto inBar = [&](const char* what, const std::optional<Box>& b) {
                if (!b) { return; }
                CHECKV(b->x0 >= 0.f && b->x1 <= static_cast<float>(W) + 0.01f && b->y0 >= static_cast<float>(H - 28) - 0.01f && b->y1 <= static_cast<float>(H) + 0.01f && b->w() >= 20.f,
                       "%ux%u '%s': %s is not whole inside the status bar: x %.0f..%.0f y %.0f..%.0f", sz.w, sz.h, st.name, what, b->x0, b->x1, b->y0, b->y1);
            };
            inBar("Stop plugin", stop);
            inBar("Go back", back);
            inBar("Open", openKey);
            const auto req = keyBox(ui, "Request a feature");
            const auto rep = keyBox(ui, "Report a bug / dislike");
            const auto clk = keyBox(ui, "Clock");
            // 0.99.122 (fault B): when the notices need their room the bar's own keys fold behind one "More" key, and only then. The old expectation "they never move" holds while they are unfolded.
            const auto more = keyBox(ui, "More");
            CHECKV(clk && (more ? (!req && !rep) : (req && rep)), "%ux%u '%s': the bar's own keys went missing", sz.w, sz.h, st.name);
            if (more && clk && clockBase) {
                CHECKV(std::fabs(clk->x0 - clockBase->x0) < 0.5f && more->x1 <= clk->x0 + 0.5f, "%ux%u '%s': the clock moved, or the More key lies on it", sz.w, sz.h, st.name);
                for (const auto* n : {&stop, &back, &openKey}) { if (*n) { CHECKV(!(*n)->hits(*more) && !(*n)->hits(*clk), "%ux%u '%s': a note key lies on More or the clock", sz.w, sz.h, st.name); } }
                if (stop && back) { CHECKV(!stop->hits(*back), "%ux%u '%s': the two note keys lie on each other", sz.w, sz.h, st.name); }
            } else if (req && rep && clk && reqBase && repBase && clockBase) {
                CHECKV(std::fabs(rep->x0 - repBase->x0) < 0.5f && std::fabs(rep->x1 - repBase->x1) < 0.5f && std::fabs(clk->x0 - clockBase->x0) < 0.5f && std::fabs(req->x0 - reqBase->x0) < 0.5f,
                       "%ux%u '%s': the bar's own keys moved (Report x %.0f was %.0f, clock x %.0f was %.0f)", sz.w, sz.h, st.name, rep->x0, repBase->x0, clk->x0, clockBase->x0);
                CHECKV(rep->x1 <= static_cast<float>(W) + 0.01f && clk->x1 <= static_cast<float>(W) + 0.01f, "%ux%u '%s': the Report key or the clock runs off the window (%.0f, %.0f)", sz.w, sz.h, st.name, rep->x1, clk->x1);
                for (const auto* n : {&stop, &back, &openKey}) {
                    if (!*n) { continue; }
                    CHECKV(!(*n)->hits(*req) && !(*n)->hits(*rep) && !(*n)->hits(*clk), "%ux%u '%s': a note key lies on one of the bar's own keys", sz.w, sz.h, st.name);
                }
                if (stop && back) { CHECKV(!stop->hits(*back), "%ux%u '%s': the two note keys lie on each other", sz.w, sz.h, st.name); }
                if (openKey && stop) { CHECKV(!openKey->hits(*stop), "%ux%u '%s': the updates key lies on the Stop plugin key", sz.w, sz.h, st.name); }
                if (openKey && back) { CHECKV(!openKey->hits(*back), "%ux%u '%s': the updates key lies on the Go back key", sz.w, sz.h, st.name); }
            }
            // clickable: a real click at the centre of each key reaches its callback, once
            if (stop) {   // ONE key, and it is the hold's or the playing note's when there is one; the starved note's own only when it stands alone
                stops = 0; starvedStops = 0;
                click(ui->window(), stop->cx(), stop->cy());
                const bool alone = !hasMuted && !hasPlaying;
                CHECKV(alone ? (starvedStops == 1 && stops == 0) : (stops == 1 && starvedStops == 0), "%ux%u '%s': a click on Stop plugin gave %d hold calls and %d starved calls", sz.w, sz.h, st.name, stops, starvedStops);
            }
            if (hasStarved && !hasMuted) { CHECKV(textBox(ui, st.starved).has_value(), "%ux%u '%s': the missed-signal sentence is not in the accessibility tree", sz.w, sz.h, st.name); }
            if (openKey) { opens = 0; click(ui->window(), openKey->cx(), openKey->cy()); CHECKV(opens == 1, "%ux%u '%s': a click on Open (the updates note) gave %d calls", sz.w, sz.h, st.name, opens); }
            if (back) { backs = 0; click(ui->window(), back->cx(), back->cy()); CHECKV(backs == 1, "%ux%u '%s': a click on Go back gave %d calls", sz.w, sz.h, st.name, backs); }
            // the sentences are named for the accessibility tree whole, whatever the room
            // (with a starved decoder as well, the hold sentence and the missed-signal sentence are ONE note with the one key: the accessible label is both)
            if (hasMuted) { CHECKV(textBox(ui, holdWords(st) + (hasStarved ? " " + st.starved : std::string())).has_value(), "%ux%u '%s': the held sentence is not in the accessibility tree", sz.w, sz.h, st.name); }
            // LANE MU2: a data decoder is never "held" - the holder sentence is for plugins with sound of their own only
            if (!st.dataOnly.empty() && st.ownNames.empty()) { CHECKV(!textBox(ui, mutedSentence(st.muted)).has_value() && textBox(ui, dataOnlySentence(st.dataOnly) + (hasStarved ? " " + st.starved : std::string())).has_value(), "%ux%u '%s': a data decoder is called held, or its own sentence is missing", sz.w, sz.h, st.name); }
            if (!st.dataOnly.empty() && !st.ownNames.empty()) { CHECKV(!textBox(ui, mutedSentence(st.muted)).has_value() && textBox(ui, mutedSentence(st.ownNames) + " " + dataOnlySentence(st.dataOnly)).has_value(), "%ux%u '%s': the mixed note is not each kind in its own sentence", sz.w, sz.h, st.name); }
            if (hasPlaying) {
                CHECKV(textBox(ui, st.playing).has_value(), "%ux%u '%s': the playing sentence is not in the accessibility tree", sz.w, sz.h, st.name);
                CHECKV(!textBox(ui, mutedSentence("TETRA Monitor")).has_value(), "%ux%u '%s': the bar still says muted", sz.w, sz.h, st.name);
            }
            if (hasRetuned) { CHECKV(textBox(ui, retunedSentence(st.retuned)).has_value(), "%ux%u '%s': the retuned sentence is not in the accessibility tree", sz.w, sz.h, st.name); }
            if (hasUpdates) { CHECKV(textBox(ui, st.updates).has_value(), "%ux%u '%s': the updates sentence is not in the accessibility tree", sz.w, sz.h, st.name); }
            // (d) the long sentence is cut short where the room is short
            if (st.muted == kLongMuted) {
                const auto t = textBox(ui, mutedSentence(st.muted));
                if (t) {
                    CHECKV(t->x1 <= static_cast<float>(W) && t->w() >= 0.f, "%ux%u '%s': the long sentence runs off the window", sz.w, sz.h, st.name);
                    // the specimen's natural width is what it is given when the bar has room for all of it (measured first, at 1920)
                    CHECKV(t->w() <= naturalLong + 0.5f, "%ux%u '%s': the long sentence is wider (%.0f) than its natural %.0f", sz.w, sz.h, st.name, t->w(), naturalLong);
                    if (W == 1024 && std::string(st.name) == "long-both") { CHECKV(t->w() < naturalLong - 40.f, "%ux%u '%s': the long sentence keeps %.0f of its natural %.0f px beside the second note (it must give way)", sz.w, sz.h, st.name, t->w(), naturalLong); }
                }
            }
        }

        // ---- the playing note's ground is the neutral one, the muted note's the warning one ----
        {
            const auto ground = [&](const State& st, const std::string& words) -> std::optional<std::uint32_t> {
                setState(&st);
                const Frame f = renderAt();
                const auto t = textBox(ui, words);
                if (!t) { return std::nullopt; }
                // The box is the whole note: StatusNote (main.slint) carries the accessible label and its inner Text has role none. x0 + 4 lies in the note's 8 px left
                // padding, past its hairline border (1 or 2 px) and short of every letter, so it is the note's ground. (x0 - 4 was the status bar's ground, the same for every note.)
                const int x = static_cast<int>(t->x0) + 4, y = static_cast<int>(t->cy());
                const auto& q = f.px[static_cast<std::size_t>(y) * f.width + static_cast<std::size_t>(x)];
                return (static_cast<std::uint32_t>(q.r) << 16) | (static_cast<std::uint32_t>(q.g) << 8) | static_cast<std::uint32_t>(q.b);
            };
            const auto warn = ground(states[10], mutedSentence(states[10].muted));       // the hold note with the Mute key just pressed over it
            const auto held = ground(states[0], mutedSentence(states[0].muted));         // the hold note as it stands: quiet, not an alarm
            const auto starvedGround = ground(states[11], states[11].starved);           // the missed-signal note is a warning
            const auto neutral = ground(states[1], retunedSentence(states[1].retuned));
            CHECKV(held && neutral && starvedGround && warn && *held == *neutral && *starvedGround == *warn && *held != *warn, "%ux%u: the hold note's ground is %06x (neutral %06x, attention %06x, missed-signal %06x)",
                   sz.w, sz.h, held ? *held : 0u, neutral ? *neutral : 0u, warn ? *warn : 0u, starvedGround ? *starvedGround : 0u);
            // LANE MU2: a data decoder's note is as quiet as the hold note, and goes to the warn tone on the Mute key's press just the same
            const auto dataHeld = ground(states[14], dataOnlySentence(states[14].dataOnly));
            const auto dataWarn = ground(states[15], dataOnlySentence(states[15].dataOnly));
            CHECKV(dataHeld && dataWarn && held && warn && *dataHeld == *held && *dataWarn == *warn, "%ux%u: the data decoder note's ground is %06x (hold %06x), with attention %06x (hold's %06x)", sz.w, sz.h,
                   dataHeld ? *dataHeld : 0u, held ? *held : 0u, dataWarn ? *dataWarn : 0u, warn ? *warn : 0u);
            const auto playing = ground(states[8], states[8].playing);
            CHECKV(warn && neutral && playing && *playing == *neutral && *playing != *warn, "%ux%u: the playing note's ground is %06x (neutral %06x, warning %06x)",
                   sz.w, sz.h, playing ? *playing : 0u, neutral ? *neutral : 0u, warn ? *warn : 0u);
        }

        // ---- (a) the map's zoom-out key is hit by a click at its own place with a muting plugin on ----
        ui->set_bank_index(0);
        ui->set_view_index(3);
        for (const State* st : {static_cast<const State*>(nullptr), &states[0], &states[2], &states[4], &states[5], &states[6], &states[7]}) {
            setState(st);
            renderAt();
            const auto z = keyBox(ui, "Zoom out");
            CHECKV(z.has_value(), "%ux%u map: the Zoom out key is not found", sz.w, sz.h);
            if (!z) { continue; }
            zoomOut = 0;
            click(ui->window(), z->cx(), z->cy());
            CHECKV(zoomOut == 1, "%ux%u map with '%s': a click at the zoom-out key (x %.0f y %.0f, bar from y %d) gave %d zoom calls", sz.w, sz.h, st ? st->name : "no note", z->cx(), z->cy(), H - 28, zoomOut);
        }
        setState(nullptr);
    }
    // THE BELL IS NOT THERE WHILE IT HAS NOTHING TO SHOW (nothing in the program raises a count yet, and it only opened the SYSTEM page); it is back with a count.
    ui->set_notifications(0);
    settle(std::chrono::milliseconds(30));
    CHECKV(!keyBox(ui, "Notifications").has_value(), "the bell is in the title bar with nothing to show");
    ui->set_notifications(2);
    settle(std::chrono::milliseconds(30));
    CHECKV(keyBox(ui, "Notifications").has_value(), "the bell is missing with 2 notifications");
    checkNoticesReadWhole(ui);
    return testSummary("test_slint_main_notes");
}

// ============================================================================================================================================================================
int runStripChecks() {
    std::printf("test_slint_main_strip: no two blocks of the receiver strip intersect, whatever the radios and the width\n");
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    dress(ui);
    auto& wm = ui->global<WorkspaceModel>();
    const int H = 420;
    int worst = 0;
    const char* picDir = std::getenv("FOXSDR_VL1_PICTURES");
    // ALL 34 languages (English and the 33 catalogues of resources/lang; lane VL1, 0.99.120). English first: a bundled language cannot be switched back off in a process.
    const char* langs[] = {"en", "bg", "ca", "cs", "da", "de", "el", "es", "et", "fi", "fr", "hr", "hu", "id", "it", "ja", "ko", "lt", "lv", "nb", "nl", "pl", "pt-BR", "pt-PT", "ro", "ru", "sk", "sl", "sv", "tr", "uk", "vi", "zh-CN", "zh-TW"};
    for (const char* lang : langs) {
        if (std::string(lang) != "en") {
            const bool ok = slint::select_bundled_translation(lang);
            CHECKV(ok, "the %s words are not bundled in this program", lang);
        }
        int cases = 0, fails = 0, twoRowCases = 0, radioCases = 0;
        const bool fullCounts = std::string(lang) == "en" || std::string(lang) == "de" || std::string(lang) == "fr";   // one to eight radios in these three (as before); one, two and eight in the rest
        for (int count = 1; count <= 8; ++count) {
            if (!fullCounts && count != 1 && count != 2 && count != 8) { continue; }
            wm.set_radio_count(count);
            for (int w = 1024; w <= 2560; w += 16) {
                ui->set_win_w(static_cast<float>(w)); ui->set_win_h(static_cast<float>(H));
                const Frame frame = render(ui, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(H));
                // pictures (FOXSDR_VL1_PICTURES = a folder; synthetic data only): a few languages at a few widths, one and two radios
                if (picDir && (count == 1 || count == 2) && (w == 1024 || w == 1280 || w == 1760 || w == 1856 || w == 2560)
                    && (std::string(lang) == "en" || std::string(lang) == "de" || std::string(lang) == "ru" || std::string(lang) == "ja")) {
                    frame.savePng(std::string(picDir) + "/strip-" + lang + "-x" + std::to_string(count) + "-" + std::to_string(w) + ".png");
                }
                struct Named { const char* what; std::optional<Box> box; };
                const auto byId = [&](const char* id) -> std::optional<Box> {
                    const auto v = Eh::find_by_element_id(ui, std::string("MainWindow::") + id);
                    if (v.size() != 1) { return std::nullopt; }
                    return boxOf(v[0]);
                };
                std::vector<Named> blocks = {{"STOP block", byId("stopb")}, {"frequency block", byId("freqb")}, {"mode block", byId("modeb")}, {"lanes", byId("lanesb")}, {"BIAS TEE block", byId("biasb")}};
                for (const auto& e : Eh::find_by_element_type_name(ui, "RadioStripBlock")) { Box rb = boxOf(e); rb.x1 = std::min(rb.x1, rb.x0 + 262.f); blocks.push_back({"radios block", rb}); }   // the block is 262 px (its own min/max width): what a placed element reports is not its drawing
                ++cases;
                bool bad = false;
                const auto fail = [&](const char* fmt, auto... a) {
                    bad = true;
                    std::printf("      [%s x%d @%d] ", lang, count, w);
                    std::printf(fmt, a...);
                    std::printf("\n");
                };
                for (const auto& b : blocks) { if (!b.box) { fail("%s not found by its id", b.what); } }
                if (bad) { CHECK(false); ++fails; continue; }
                const bool radiosShown = blocks.size() > 5;
                if (radiosShown) { ++radioCases; }
                for (std::size_t i = 0; i < blocks.size(); ++i) {
                    const Box& a = *blocks[i].box;
                    if (a.x0 < -0.01f || a.x1 > static_cast<float>(w) + 0.01f) { fail("%s lies outside the window: x %.0f..%.0f", blocks[i].what, a.x0, a.x1); }
                    for (std::size_t j = i + 1; j < blocks.size(); ++j) {
                        if (a.hits(*blocks[j].box)) { fail("%s (x %.0f..%.0f y %.0f..%.0f) and %s (x %.0f..%.0f y %.0f..%.0f) intersect", blocks[i].what, a.x0, a.x1, a.y0, a.y1, blocks[j].what, blocks[j].box->x0, blocks[j].box->x1, blocks[j].box->y0, blocks[j].box->y1); }
                    }
                }
                const Box& lanes = *blocks[3].box;
                const Box& bias = *blocks[4].box;
                if (lanes.w() < 396.f - 0.01f) { fail("the lanes keep %.0f px, under their 396", lanes.w()); }
                if (bias.y0 > 60.f) { ++twoRowCases; }
                // the volume slider: the rightmost slider of the strip's rows; it lies inside the lanes and not on the BIAS TEE block
                std::optional<Box> vol;
                for (const auto& e : Eh::find_by_element_type_name(ui, "Slider")) {
                    const Box b = boxOf(e);
                    if (b.y0 < 36.f || b.y0 > 215.f || b.x0 < lanes.x0 - 400.f) { continue; }
                    if (b.y0 > lanes.y1 || b.y1 < lanes.y0) { continue; }
                    if (!vol || b.x0 > vol->x0) { vol = b; }
                }
                if (!vol) { fail("no slider found in the lanes"); }
                else {
                    if (vol->x1 > lanes.x1 + 0.5f) { fail("the volume slider (x %.0f..%.0f) runs past the lanes (to %.0f)", vol->x0, vol->x1, lanes.x1); }
                    if (vol->hits(bias)) { fail("the volume slider (x %.0f..%.0f) lies under the BIAS TEE block (x %.0f..%.0f)", vol->x0, vol->x1, bias.x0, bias.x1); }
                }
                // LEAF CHECKS (lane VL1): not only the blocks but what is drawn in them. Everything of the strip lies inside the strip (its rectangle clips what does not), the BIAS TEE key
                // lies inside its own block and on none of the three lanes' groups, and the three groups (gain, squelch, volume) lie on none of each other.
                if (const auto sbBox = byId("sb")) {
                    if (bias.x0 < sbBox->x0 - 0.01f || bias.x1 > sbBox->x1 + 0.01f || bias.y1 > sbBox->y1 + 0.01f) { fail("the BIAS TEE block (x %.0f..%.0f y %.0f..%.0f) is not whole inside the strip (x %.0f..%.0f y %.0f..%.0f)", bias.x0, bias.x1, bias.y0, bias.y1, sbBox->x0, sbBox->x1, sbBox->y0, sbBox->y1); }
                    std::vector<Box> groups;
                    for (const auto& e : Eh::find_by_element_type_name(ui, "SliderGroup")) {
                        const Box b = boxOf(e);
                        if (b.y0 >= sbBox->y0 - 0.01f && b.y1 <= sbBox->y1 + 0.5f && b.x0 >= lanes.x0 - 0.5f) { groups.push_back(b); }
                    }
                    if (groups.size() != 3) { fail("the strip holds %d slider groups, not three (gain, squelch, volume)", static_cast<int>(groups.size())); }
                    for (std::size_t i = 0; i < groups.size(); ++i) {
                        if (groups[i].x0 < lanes.x0 - 0.5f || groups[i].x1 > lanes.x1 + 0.5f) { fail("slider group %d (x %.0f..%.0f) runs outside the lanes (x %.0f..%.0f)", static_cast<int>(i), groups[i].x0, groups[i].x1, lanes.x0, lanes.x1); }
                        if (groups[i].hits(bias)) { fail("slider group %d (x %.0f..%.0f y %.0f..%.0f) lies on the BIAS TEE block", static_cast<int>(i), groups[i].x0, groups[i].x1, groups[i].y0, groups[i].y1); }
                        for (std::size_t j = i + 1; j < groups.size(); ++j) { if (groups[i].hits(groups[j])) { fail("slider groups %d and %d intersect", static_cast<int>(i), static_cast<int>(j)); } }
                    }
                    // the BIAS TEE key itself: the keys of the strip that lie at the block's own x
                    int biasKeys = 0;
                    for (const auto& e : Eh::find_by_element_type_name(ui, "Key")) {
                        const Box b = boxOf(e);
                        if (b.x0 < bias.x0 - 0.5f || b.x0 > bias.x1 || b.y0 < bias.y0 - 0.5f || b.y1 > sbBox->y1 + 0.5f) { continue; }
                        ++biasKeys;
                        if (b.x1 > bias.x1 + 0.5f || b.y1 > bias.y1 + 0.5f) { fail("a key of the BIAS TEE block (x %.0f..%.0f y %.0f..%.0f) runs outside the block (x %.0f..%.0f y %.0f..%.0f)", b.x0, b.x1, b.y0, b.y1, bias.x0, bias.x1, bias.y0, bias.y1); }
                        for (const Box& g : groups) { if (b.hits(g)) { fail("the BIAS TEE key (x %.0f..%.0f) lies on a slider group (x %.0f..%.0f)", b.x0, b.x1, g.x0, g.x1); } }
                    }
                    if (biasKeys < 1) { fail("the BIAS TEE key is not found in its block"); }
                }
                if (bad) { CHECK(false); ++fails; } else { CHECK(true); }
            }
        }
        std::printf("  %s: %d cases, %d with the radios block in the strip, %d with the second row, %d failed\n", lang, cases, radioCases, twoRowCases, fails);
        worst += fails;
        CHECKV(radioCases > 0, "%s: no case showed the radios block in the strip (the test would prove nothing)", lang);
    }
    return testSummary("test_slint_main_strip");
}
