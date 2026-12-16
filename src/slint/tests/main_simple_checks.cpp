// LANE SV2 (0.99.122): THE SIMPLE VIEW ON THE REAL WINDOW (main.slint), one mode of the test_slint_main_screen program (`--simple`). The owner, 15 Dec 2026, on 0.99.121: choosing
// one thing must bring the sound back with no pop-up - his screen showed the "Sound is muted" question laid over the Simple view. No pointer is taken and no window is shown.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "main.h"

#include "../simple_view_logic.hpp"
#include "core/i18n.hpp"
#include "core/plugin_abi.h"
#include "simple_view_names.hpp"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using Role = slint::language::AccessibleRole;
using Eh = slint::testing::ElementHandle;
using std::chrono::milliseconds;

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

int buttons(const slint::ComponentHandle<MainWindow>& ui, const std::string& label) {
    int n = 0;
    for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() == Role::Button) { ++n; }
    }
    return n;
}

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }
std::string tr(const char* s) { return cascade::i18n::tr(s); }

// THE FULL SET: the first `n` plugins of the real catalogue as the kit would list them installed (every one a decoder here, ADS-B and AIS with tracks).
std::vector<foxsdr::slintkit::PluginRow> installed(std::size_t n) {
    std::vector<foxsdr::slintkit::PluginRow> rows;
    for (std::size_t i = 0; i < n; ++i) {
        foxsdr::slintkit::PluginRow r;
        r.runId = foxsdr::simpleviewtest::kCatalogue[i].id;
        r.name = foxsdr::simpleviewtest::kCatalogue[i].name;
        r.file = r.runId + "-1.0.dll";
        r.caps = CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PANEL;
        if (r.runId == "adsb-decoder" || r.runId == "ais-decoder") { r.caps |= CASCADE_CAP_TRACK_SOURCE; }
        r.loaded = true;
        r.decoder = true;
        r.asleep = i != 0;
        rows.push_back(r);
    }
    return rows;
}

std::vector<SimpleRailRow> railRows(const std::vector<foxsdr::simpleview::RailItem>& items, const std::string& chosen) {
    std::vector<SimpleRailRow> out;
    for (const foxsdr::simpleview::RailItem& r : items) {
        SimpleRailRow x{};
        x.id = ss(r.id);
        x.label = ss(r.label);
        x.full = ss(r.full.empty() ? r.label : r.full);
        x.selected = r.id == chosen;
        x.running = r.running;
        out.push_back(x);
    }
    return out;
}

PageTab mapTab() {
    PageTab t{};
    t.id = ss("adsb-map");
    t.kind = 5;
    t.title = ss("ADS-B map");
    t.map.targets = modelOf(std::vector<MapTarget>{});
    t.map.legend = modelOf(std::vector<LegendRow>{});
    t.map.list_columns = modelOf(std::vector<slint::SharedString>{ss("CALLSIGN"), ss("ID"), ss("NOTE")});
    t.map.list_rows = modelOf(std::vector<TableRow>{});
    t.map.list_widths = modelOf(std::vector<float>{100.f, 90.f, 60.f});
    t.map.count_text = ss("0 targets");
    t.map.coverage_empty = true;
    t.map.j.layers = modelOf(std::vector<LayerRow>{});
    t.map.j.grid_labels = modelOf(std::vector<GridLabel>{});
    return t;
}

PageTab tableTab() {
    PageTab t{};
    t.id = ss("table");
    t.kind = 3;
    t.title = ss("Table");
    t.columns = modelOf(std::vector<slint::SharedString>{ss("TIME"), ss("MESSAGE")});
    t.rows = modelOf(std::vector<TableRow>{});
    t.widths = modelOf(std::vector<float>{120.f, 320.f});
    t.empty_text = ss("No messages yet");
    return t;
}

// A spectrum as the host paints it: a floor with a few stations, in the trace's own picture.
slint::Image fakeTrace() {
    slint::SharedPixelBuffer<slint::Rgba8Pixel> buf(1024u, 340u);
    slint::Rgba8Pixel* p = buf.begin();
    for (std::size_t i = 0; i < 1024u * 340u; ++i) { p[i] = slint::Rgba8Pixel{0, 0, 0, 0}; }
    for (int x = 0; x < 1024; ++x) {
        double y = 260.0 - 6.0 * std::sin(x * 0.11) * std::cos(x * 0.037);
        for (const int at : {90, 260, 410, 512, 690, 870}) { y -= 190.0 * std::exp(-((x - at) * (x - at)) / 90.0); }
        for (int dy = 0; dy < 3; ++dy) { p[(static_cast<int>(y) + dy) * 1024 + x] = slint::Rgba8Pixel{0x7a, 0xd7, 0xff, 255}; }
    }
    return slint::Image(buf);
}

// Every face's words, in the language in force (the host's sentences are made the way simple_view_publish.cpp makes them).
void feed(const slint::ComponentHandle<MainWindow>& ui) {
    const auto& G = ui->global<SimpleView>();
    G.set_playing(true);
    G.set_radio_line(ss(tr("Playing")));
    G.set_title(ss(tr("Radio")));
    G.set_freq_value(ss("98.4"));
    G.set_freq_unit(ss("MHz"));
    G.set_signal_bars(6);
    G.set_volume_steps(4);
    G.set_stations_title(ss(tr("Stations found near you")));
    std::vector<SimpleChip> chips;
    for (const char* label : {"88.6", "90.2  BBC R2", "92.4  BBC R3", "94.0", "94.8", "97.6", "98.4  Heart FM", "100.2  Classic", "101.4", "102.6  Capital", "104.4", "107.9"}) {
        SimpleChip c{};
        c.label = ss(label);
        c.accessible = ss(label);
        c.on = std::string(label).rfind("98.4", 0) == 0;
        chips.push_back(c);
    }
    G.set_stations(modelOf(std::move(chips)));
    ui->set_pages(modelOf(std::vector<PageTab>{mapTab(), tableTab()}));
    ui->set_trace_image(fakeTrace());
    ui->set_freq_ticks(modelOf(std::vector<AxisTick>{{0.1f, ss("97.4")}, {0.3f, ss("97.9")}, {0.5f, ss("98.4")}, {0.7f, ss("98.9")}, {0.9f, ss("99.4")}}));
    ui->set_db_ticks(modelOf(std::vector<DbTick>{{0.1f, ss("-20")}, {0.5f, ss("-60")}, {0.9f, ss("-100")}}));
    ui->set_vfo_pos(0.5f);
    ui->set_vfo_half(0.04f);
}

// One picture of one face.
void shoot(const slint::ComponentHandle<MainWindow>& ui, const std::string& lang, std::size_t plugins, const std::string& face, std::uint32_t w, std::uint32_t h) {
    const auto& G = ui->global<SimpleView>();
    const std::vector<foxsdr::simpleview::RailItem> all = foxsdr::simpleview::railOf(installed(plugins));
    const std::string firstId = all.size() > 1 ? all[1].id : std::string("radio");
    std::string chosen = "radio";
    if (face == "aircraft" || face == "generic") {
        chosen = firstId;
        for (const auto& r : all) {
            if (face == "aircraft" && r.runId == "adsb-decoder") { chosen = r.id; }
            if (face == "generic" && r.runId == "companion-trunkfmt") { chosen = r.id; }
        }
    }
    if (face == "more") { chosen = "more"; }
    G.set_rail(modelOf(railRows(foxsdr::simpleview::shortRailOf(all, chosen, {}), chosen)));
    G.set_everything(modelOf(railRows(foxsdr::simpleview::searchRail(all, ""), chosen)));
    G.set_radio_note(ss(""));
    G.set_sound_stop_label(ss(""));
    G.set_place_body(ss(""));
    G.set_face_note(ss(""));
    G.set_count_text(ss(""));
    G.set_hint_text(ss(""));
    if (face == "radio") { G.set_face(0); }
    if (face == "radio-muted") {
        G.set_face(0);
        G.set_radio_note(ss(cascade::core::formatText(cascade::i18n::tr("%s has the sound, so the radio is silent."), "ACARS")));
        G.set_sound_stop_label(ss(cascade::core::formatText(cascade::i18n::tr("Stop %s and resume sound"), "ACARS")));
    }
    if (face == "radio-empty") {
        G.set_face(0);
        G.set_stations(modelOf(std::vector<SimpleChip>{}));
        G.set_stations_note(ss(tr("No stations found so far. Press Play, then choose Look for stations again.")));
    }
    if (face == "aircraft") {
        G.set_face(1);
        G.set_page_index(0);
        G.set_face_running(true);
        G.set_count_text(ss(tr("No aircraft yet")));
        G.set_hint_text(ss(tr("Choose an aircraft in the list to see its details.")));
        G.set_place_body(ss(tr("FoxSDR uses it to work out how far away each aircraft is. It is kept on this PC. Street maps come from OpenStreetMap, whose server sees your internet address and which area the map shows.")));
        G.set_place_key(ss(tr("Tell FoxSDR where you are")));
    }
    if (face == "generic") {
        G.set_face(2);
        G.set_page_index(1);
        G.set_face_running(true);
        for (const auto& r : all) { if (r.id == chosen) { G.set_title(ss(r.label)); } }
        G.set_radio_note(ss(cascade::core::formatText(cascade::i18n::tr("%s has the sound, so the radio is silent."), "ACARS")));
        G.set_sound_stop_label(ss(cascade::core::formatText(cascade::i18n::tr("Stop %s and resume sound"), "ACARS")));
    }
    if (face == "more") { G.set_face(5); }
    ui->set_win_w(static_cast<float>(w));
    ui->set_win_h(static_cast<float>(h));
    render(ui, w, h);
    settle(milliseconds(30));
    render(ui, w, h).savePng(shotDir() + "simple-" + lang + "-" + std::to_string(plugins) + "p-" + face + "-" + std::to_string(w) + "x" + std::to_string(h) + ".png");
}

}  // namespace

// THE PICTURES: every face with 0, 3, 12 and 60 plugins installed at the three window sizes, English then German (a bundled language cannot be switched back off in a process).
void simplePictures(const slint::ComponentHandle<MainWindow>& ui) {
    const std::pair<std::uint32_t, std::uint32_t> sizes[] = {{1024u, 700u}, {1600u, 1000u}, {1920u, 1080u}};
    ui->set_mute_question_open(false);
    ui->global<SimpleView>().set_active(true);
    for (const std::string lang : {"en", "de"}) {
        if (lang != "en") {
            const bool ok = slint::select_bundled_translation(lang);
            CHECKV(ok, "the %s words are not bundled in this program", lang.c_str());
            CHECK(cascade::i18n::setLanguage(lang) == lang);
        }
        feed(ui);
        for (const auto& [w, h] : sizes) {
            for (const std::size_t n : {0u, 3u, 12u, 60u}) { shoot(ui, lang, n, "radio", w, h); }
            for (const char* face : {"radio-muted", "aircraft", "generic", "more"}) { shoot(ui, lang, 60, face, w, h); }
            shoot(ui, lang, 60, "radio-empty", w, h);
            feed(ui);
        }
    }
}

int runSimpleChecks() {
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    const auto frame = [&](std::uint32_t w, std::uint32_t h) {
        ui->set_win_w(static_cast<float>(w));
        ui->set_win_h(static_cast<float>(h));
        render(ui, w, h);
        settle(milliseconds(30));
        return render(ui, w, h);
    };
    const auto& G = ui->global<SimpleView>();
    G.set_active(true);
    G.set_face(0);

    // THE "Sound is muted" QUESTION NEVER COVERS THE SIMPLE VIEW...
    ui->set_mute_question_text(slint::SharedString("ACARS is still running and is muting the audio. Stop it so sound resumes?"));
    ui->set_mute_stop_label(slint::SharedString("Stop ACARS and resume sound"));
    ui->set_mute_question_open(true);
    const Frame over = frame(1280, 800);
    over.savePng(shotDir() + "simple-window-mute-question.png");
    CHECKV(buttons(ui, "Stop ACARS and resume sound") == 0 && buttons(ui, "Keep it running") == 0, "the question is drawn over the Simple view");
    CHECKV(!ui->get_modal_busy(), "the hidden question still holds everything else back");
    // ...and in the Standard view it is exactly as it was: asked, and holding other sheets back
    G.set_active(false);
    frame(1280, 800);
    CHECKV(buttons(ui, "Stop ACARS and resume sound") == 1 && buttons(ui, "Keep it running") == 1, "the Standard view lost its question");
    CHECK(ui->get_modal_busy());

    // ONE CONTROL, ONE NAME: in Simple the Standard window underneath answers to nothing, and the page's heading is not a second "Radio"
    {
        const auto named = [&](const std::string& label) {
            int n = 0;
            for (const auto& e : Eh::find_by_accessible_label(ui, label)) { (void)e; ++n; }
            return n;
        };
        G.set_active(false);
        frame(1280, 800);
        const int standardMode = named(tr("Mode")) + named(tr("Tuned frequency"));
        CHECKV(standardMode > 0, "the Standard view shows neither label: the check below would prove nothing");
        G.set_active(true);
        G.set_face(0);
        G.set_title(ss(tr("Radio")));
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));
        G.set_rail(modelOf(std::vector<SimpleRailRow>{{ss("radio"), ss(tr("Radio")), true, false, ss("")}}));
        frame(1280, 800);
        CHECKV(named(tr("Mode")) + named(tr("Tuned frequency")) == 0, "%d controls of the Standard view still answer under the Simple view", named(tr("Mode")) + named(tr("Tuned frequency")));
        CHECKV(named(tr("Radio")) == 1, "%d controls answer to \"Radio\" in the Simple view", named(tr("Radio")));
        CHECKV(buttons(ui, tr("Next station")) == 1 && buttons(ui, tr("Play")) == 1, "the Radio page lost its keys");

        // ONE STORY while a plugin has the sound: the sentence and the key that gives it back, and nothing that says it is playing or offers stations
        G.set_playing(true);
        G.set_radio_line(ss(tr("Playing")));
        G.set_stations_title(ss(tr("Stations found near you")));
        G.set_radio_note(ss(cascade::core::formatText(cascade::i18n::tr("%s has the sound, so the radio is silent."), "ACARS")));
        G.set_sound_stop_label(ss(cascade::core::formatText(cascade::i18n::tr("Stop %s and resume sound"), "ACARS")));
        const Frame held = frame(1280, 800);
        held.savePng(shotDir() + "simple-window-sound-held.png");
        CHECKV(buttons(ui, cascade::core::formatText(cascade::i18n::tr("Stop %s and resume sound"), "ACARS")) == 1, "no key that gives the sound back");
        CHECKV(named(tr("Playing")) == 0 && named(tr("Stations found near you")) == 0, "the page says it is playing and offers stations while the radio is silent");
        CHECKV(buttons(ui, tr("Next station")) == 0 && buttons(ui, tr("Stop")) == 0 && buttons(ui, tr("Look for stations again")) == 0, "radio keys are offered while the radio is silent");
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));
        frame(1280, 800);
        CHECKV(buttons(ui, tr("Next station")) == 1, "the Radio page does not come back when the sound does");
    }

    // THE TITLE BAR'S MENU (found by UT1): the brand is exposed as a button, so its accessible action (a screen reader, the keyboard, the input script's `click`) opens the menu, in both views.
    // About FoxSDR, with the attribution the licence requires, is reached from there.
    {
        static int opened = 0;
        ui->set_version(ss("9.9.9"));
        ui->on_brand_clicked([] { ++opened; });
        for (const bool simple : {false, true}) {
            ui->global<SimpleView>().set_active(simple);
            frame(1280, 800);
            opened = 0;
            const auto brand = Eh::find_by_accessible_label(ui, "FoxSDR 9.9.9 menu");
            CHECKV(brand.size() == 1, "%s view: %zu brand buttons", simple ? "Simple" : "Standard", brand.size());
            for (const auto& e : brand) { e.invoke_accessible_default_action(); }
            frame(1280, 800);
            CHECKV(opened == 1, "%s view: the brand's accessible action opens nothing (%d calls)", simple ? "Simple" : "Standard", opened);
        }
    }

    simplePictures(ui);
    return testSummary("test_slint_main_simple");
}
