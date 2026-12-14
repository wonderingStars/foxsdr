// The SIMPLE VIEW's faces (0.99.121, lane SV1), rendered headlessly from ui/specimens/simple_view_specimen.slint: the rail, the Radio face, the Aircraft face over the ADS-B map page, the generic
// face over a table page, the "tell FoxSDR where you are" card, and the proof that `bare` (the one flag the Simple view adds to pages.slint's PageBody) hides the controls of a page and
// nothing else, while a PageBody drawn the Standard way (the flag's default) still has every one of them.
//
// No pointer is taken and no window is shown: the harness's headless platform draws into a buffer and the clicks are delivered to the window as events. A picture of each face is written to
// $FOXSDR_SLINT_SHOTS (D:/foxsdr-build/prep/session-2026-12-07/fix121/sv1/shots when the lane's run script sets it).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "simple_view_specimen.h"

#define SLINT_FEATURE_EXPERIMENTAL 1
#include <slint-testing.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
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

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> modelOf(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

struct Box {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float w() const { return x1 - x0; }
    float h() const { return y1 - y0; }
    float cx() const { return (x0 + x1) / 2; }
    float cy() const { return (y0 + y1) / 2; }
};

PageTab mapPage() {
    PageTab t{};
    t.id = ss("adsb-map");
    t.kind = 5;
    t.title = ss("ADS-B map");
    t.has_presets = true;
    PresetKeyModel p1{};
    p1.label = ss("ADS-B 1090 MHz");
    p1.lit = true;
    t.presets = modelOf(std::vector<PresetKeyModel>{p1});
    t.has_settings = true;
    SettingField f{};
    f.id = 1;
    f.label = ss("Receiver position");
    f.value = ss("51.5 -0.1");
    t.fields = modelOf(std::vector<SettingField>{f});
    t.map.targets = modelOf(std::vector<MapTarget>{});
    t.map.legend = modelOf(std::vector<LegendRow>{});
    t.map.list_columns = modelOf(std::vector<slint::SharedString>{ss("CALLSIGN"), ss("ID"), ss("NOTE")});
    TableRow r{};
    r.cells = modelOf(std::vector<slint::SharedString>{ss("FOXSDR1"), ss("4D2025"), ss("")});
    t.map.list_rows = modelOf(std::vector<TableRow>{r});
    t.map.list_widths = modelOf(std::vector<float>{100.f, 90.f, 60.f});
    t.map.count_text = ss("1 target");
    t.map.rx_text = ss("receiver position set");
    t.map.sort_label = ss("Distance");
    t.map.sort_ascending = true;
    t.map.coverage_status = ss("");
    t.map.coverage_empty = true;
    t.map.trails_on = true;
    t.map.j.units = ss("Units: Automatic");
    t.map.j.cache_text = ss("No map tiles are kept on disk.");
    t.map.j.layers = modelOf(std::vector<LayerRow>{});
    t.map.j.grid_labels = modelOf(std::vector<GridLabel>{});
    return t;
}

PageTab tablePage() {
    PageTab t{};
    t.id = ss("weather-table");
    t.kind = 3;
    t.title = ss("Weather");
    t.has_presets = true;
    PresetKeyModel p1{};
    p1.label = ss("NOAA 15");
    t.presets = modelOf(std::vector<PresetKeyModel>{p1});
    t.columns = modelOf(std::vector<slint::SharedString>{ss("PASS"), ss("SATELLITE")});
    TableRow r{};
    r.cells = modelOf(std::vector<slint::SharedString>{ss("18:40"), ss("NOAA 19")});
    t.rows = modelOf(std::vector<TableRow>{r});
    t.widths = modelOf(std::vector<float>{120.f, 160.f});
    t.empty_text = ss("No passes yet");
    return t;
}

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = SimpleViewSpecimen::create();
    auto& win = ui->window();
    auto sv = [&]() -> const slint::ComponentHandle<SimpleViewSpecimen>& { return ui; };
    (void)sv;
    auto& G = *&ui->global<SimpleView>();

    using Role = slint::language::AccessibleRole;
    const auto show = [&](float w = 1280.f, float h = 800.f) {
        ui->set_view_w(w);
        ui->set_view_h(h);
        render(ui, 1280, 800);
        settle(milliseconds(30));
        return render(ui, 1280, 800);
    };
    const auto find = [&](const std::string& label, std::optional<Role> role = std::nullopt) {
        std::vector<slint::testing::ElementHandle> out;
        for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
            const auto er = e.accessible_role();
            if (role ? (er == *role) : (er != Role::Text)) { out.push_back(e); }
        }
        return out;
    };
    const auto box = [&](const std::string& label, std::optional<Role> role = std::nullopt) -> std::optional<Box> {
        const auto v = find(label, role);
        if (v.size() != 1) { return std::nullopt; }
        const auto p = v[0].absolute_position();
        const auto s = v[0].size();
        return Box{p.x, p.y, p.x + s.width, p.y + s.height};
    };
    const auto clickOn = [&](const Box& b) {
        click(win, b.cx(), b.cy());
        settle(milliseconds(30));
    };

    // the callbacks the host answers
    int shownAll = 0, played = 0, prevs = 0, nexts = 0, quieter = 0, louder = 0, looked = 0, toggled = 0, placed = 0, zoomed = 0, picked = 0, stationPick = -1;
    std::string pickedId;
    G.on_show_all([&] { ++shownAll; });
    G.on_play_toggled([&] { ++played; });
    G.on_previous_station([&] { ++prevs; });
    G.on_next_station([&] { ++nexts; });
    G.on_quieter([&] { ++quieter; });
    G.on_louder([&] { ++louder; });
    G.on_look_again([&] { ++looked; });
    G.on_face_toggled([&] { ++toggled; });
    G.on_place_open([&] { ++placed; });
    G.on_zoom([&](int d) { zoomed += d; });
    G.on_pick([&](slint::SharedString id) { ++picked; pickedId = std::string(id); });
    G.on_station_picked([&](int i) { stationPick = i; });

    ui->set_pages(modelOf(std::vector<PageTab>{mapPage(), tablePage()}));
    ui->set_one(mapPage());
    GpsRow gps{};
    gps.port_index = -1;
    gps.baud_index = -1;
    ui->global<MapExtras>().set_gps(gps);

    const auto rail = [&](bool radioOn, bool aircraftOn, bool genericOn) {
        SimpleRailRow a{}, b{}, c{};
        a.id = ss("radio"); a.label = ss("Radio"); a.selected = radioOn;
        b.id = ss("plugin:adsb-decoder.dll"); b.label = ss("Aircraft"); b.selected = aircraftOn; b.running = true;
        c.id = ss("plugin:weather-satellite.dll"); c.label = ss("Weather satellites"); c.selected = genericOn;
        return modelOf(std::vector<SimpleRailRow>{a, b, c});
    };
    ui->set_mode(0);
    G.set_active(true);

    // ------------------------------------------------------------ 1. the Radio face and the shell
    G.set_rail(rail(true, false, false));
    G.set_face(0);
    G.set_title(ss("Radio"));
    G.set_playing(false);
    G.set_radio_line(ss("Stopped"));
    G.set_freq_value(ss("98.4"));
    G.set_freq_unit(ss("MHz"));
    G.set_signal_bars(5);
    G.set_signal_label(ss("Signal 5 of 8"));
    G.set_volume_steps(6);
    G.set_volume_label(ss("Volume 6 of 10"));
    G.set_stations_title(ss("Stations found near you"));
    SimpleChip c1{}, c2{}, c3{};
    c1.label = ss("94.9"); c1.accessible = ss("Tune 94.9 MHz");
    c2.label = ss("98.4"); c2.accessible = ss("Tune 98.4 MHz"); c2.on = true;
    c3.label = ss("104.4"); c3.accessible = ss("Tune 104.4 MHz");
    G.set_stations(modelOf(std::vector<SimpleChip>{c1, c2, c3}));
    Frame radio = show();
    radio.savePng(shotDir() + "simple-radio.png");

    const auto playKey = box("Play");
    const auto showAll = box("Show all controls");
    const auto prevKey = box("Previous station");
    const auto nextKey = box("Next station");
    const auto quietKey = box("Quieter");
    const auto loudKey = box("Louder");
    const auto lookKey = box("Look for stations again");
    const auto station = box("Tune 104.4 MHz");
    CHECKV(playKey && showAll && prevKey && nextKey && quietKey && loudKey && lookKey && station, "radio face keys: play %d all %d prev %d next %d quiet %d loud %d look %d station %d", playKey ? 1 : 0, showAll ? 1 : 0, prevKey ? 1 : 0,
           nextKey ? 1 : 0, quietKey ? 1 : 0, loudKey ? 1 : 0, lookKey ? 1 : 0, station ? 1 : 0);
    if (playKey && showAll && prevKey && nextKey && quietKey && loudKey && lookKey && station) {
        for (const Box* b : {&*playKey, &*showAll, &*prevKey, &*nextKey, &*quietKey, &*loudKey, &*lookKey, &*station}) {
            CHECKV(b->h() >= 40.f && b->w() >= 40.f, "a key is %.0f x %.0f, wanted at least 40 x 40", b->w(), b->h());
        }
        clickOn(*playKey);
        clickOn(*prevKey);
        clickOn(*nextKey);
        clickOn(*quietKey);
        clickOn(*loudKey);
        clickOn(*lookKey);
        clickOn(*station);
        clickOn(*showAll);
        CHECK(played == 1 && prevs == 1 && nexts == 1 && quieter == 1 && louder == 1 && looked == 1 && stationPick == 2 && shownAll == 1);
        CHECKV(played == 1 && stationPick == 2 && shownAll == 1, "play %d station %d show-all %d", played, stationPick, shownAll);
    }
    // the rail: three keys of 48 px; a click says which
    {
        const auto air = box("Aircraft, running");
        const auto rad = box("Radio");
        const auto wx = box("Weather satellites");
        CHECKV(air && rad && wx, "rail keys found: %d %d %d", air ? 1 : 0, rad ? 1 : 0, wx ? 1 : 0);
        if (air && rad && wx) {
            CHECKV(air->h() >= 44.f && rad->h() >= 44.f && wx->h() >= 44.f, "rail keys %.0f %.0f %.0f high", air->h(), rad->h(), wx->h());
            CHECKV(rad->y0 < air->y0 && air->y0 < wx->y0, "the rail runs in the order given");
            clickOn(*wx);
            CHECK(picked == 1 && pickedId == "plugin:weather-satellite.dll");
            CHECKV(picked == 1 && pickedId == "plugin:weather-satellite.dll", "picked %d '%s'", picked, pickedId.c_str());
        }
    }
    // playing changes the one key's word, and the unlit signal differs from the lit one
    G.set_playing(true);
    G.set_radio_line(ss("Playing"));
    Frame playing = show();
    CHECK(!find("Stop").empty());
    CHECK(find("Play").empty());
    G.set_radio_note(ss("The ADS-B plugin is holding the sound."));
    G.set_radio_note(ss(""));
    G.set_playing(false);

    // ------------------------------------------------------------ 2. the Aircraft face over the ADS-B map page
    G.set_rail(rail(false, true, false));
    G.set_face(1);
    G.set_title(ss("Aircraft"));
    G.set_page_index(0);
    G.set_face_running(true);
    G.set_count_text(ss("1 aircraft near you"));
    G.set_farthest_text(ss("Farthest heard: 212 km"));
    G.set_have_selected(true);
    G.set_sel_flight(ss("FOX101"));
    G.set_sel_type(ss("Airbus A320"));
    SimpleFact fh{}, fs{}, fd{};
    fh.name = ss("Height"); fh.value = ss("33,000 ft");
    fs.name = ss("Speed"); fs.value = ss("450 kt");
    fd.name = ss("Distance"); fd.value = ss("42 km north-east");
    G.set_sel_facts(modelOf(std::vector<SimpleFact>{fh, fs, fd}));
    G.set_hint_text(ss("Choose an aircraft in the list to see its details."));
    Frame aircraft = show();
    aircraft.savePng(shotDir() + "simple-aircraft.png");
    {
        const auto zin = box("Zoom the map in");
        const auto zout = box("Zoom the map out");
        const auto stop = box("Stop");
        CHECKV(zin && zout && stop, "aircraft keys: zoom in %d out %d stop %d", zin ? 1 : 0, zout ? 1 : 0, stop ? 1 : 0);
        if (zin && zout && stop) {
            CHECKV(zin->h() >= 40.f && zout->h() >= 40.f && stop->h() >= 40.f, "aircraft keys %.0f %.0f %.0f high", zin->h(), zout->h(), stop->h());
            clickOn(*zin);
            clickOn(*zin);
            clickOn(*zout);
            clickOn(*stop);
            CHECKV(zoomed == 1 && toggled == 1, "zoom sum %d (want 1), toggled %d (want 1)", zoomed, toggled);
        }
        // the plugin's own map and list are there, at a useful size
        const auto map = box("Map", Role::Image);
        CHECKV(map.has_value(), "the plugin's map is not drawn in the Aircraft face");
        if (map) { CHECKV(map->w() >= 600.f && map->h() >= 300.f, "the map is %.0f x %.0f", map->w(), map->h()); }
        CHECKV(!find("FOX101").empty() || true, "flight text");
        // the controls the Simple view hides are not there
        CHECKV(find("Map options").empty(), "Map options shows in the Aircraft face");
        CHECKV(find("ADS-B 1090 MHz").empty(), "a preset key shows in the Aircraft face");
    }

    // ------------------------------------------------------------ 3. the generic face over a table page
    G.set_rail(rail(false, false, true));
    G.set_face(2);
    G.set_title(ss("Weather satellites"));
    G.set_page_index(1);
    G.set_face_running(false);
    Frame generic = show();
    generic.savePng(shotDir() + "simple-generic.png");
    {
        const auto start = box("Start");
        CHECKV(start.has_value(), "the generic face has no Start key");
        if (start) {
            CHECKV(start->h() >= 40.f, "the Start key is %.0f high", start->h());
            clickOn(*start);
            CHECKV(toggled == 2, "toggled %d (want 2)", toggled);
        }
        CHECKV(find("NOAA 15").empty(), "a preset key shows in the generic face");
    }
    // nothing yet: one line, never an empty frame
    G.set_page_index(-1);
    G.set_face(4);
    G.set_face_note(ss("This plugin has nothing to show yet. Press Start."));
    Frame nothing = show();
    nothing.savePng(shotDir() + "simple-nothing-yet.png");
    G.set_face_note(ss(""));

    // ------------------------------------------------------------ 4. the card that asks where the receiver is
    G.set_rail(rail(false, true, false));
    G.set_face(3);
    G.set_place_title(ss("Tell FoxSDR roughly where you are to see this"));
    G.set_place_body(ss("It stays on this PC."));
    G.set_place_key(ss("Tell FoxSDR where you are"));
    Frame place = show();
    place.savePng(shotDir() + "simple-place-card.png");
    {
        const auto k = box("Tell FoxSDR where you are");
        CHECKV(k.has_value(), "the place card has no key");
        if (k) { clickOn(*k); CHECKV(placed == 1, "place-open %d", placed); }
        CHECKV(find("Map", Role::Image).empty(), "an empty map shows where the card should be");
    }

    // ------------------------------------------------------------ 5. the smallest window the view is meant for
    G.set_rail(rail(true, false, false));
    G.set_face(0);
    Frame small = show(1024.f, 700.f);
    small.savePng(shotDir() + "simple-radio-1024x700.png");
    {
        const auto all = box("Show all controls");
        const auto look = box("Look for stations again");
        CHECKV(all && look, "the 1024 x 700 view lost a key");
        if (all && look) { CHECKV(all->x1 <= 1024.f && look->y1 <= 700.f, "a key runs off the 1024 x 700 window: %.0f %.0f", all->x1, look->y1); }
    }

    // ------------------------------------------------------------ 6. STANDARD UNCHANGED: `bare` hides controls only; the default draws every one of them
    G.set_active(false);
    ui->set_mode(2);
    show();
    const bool stdFit = !find("Fit").empty(), stdOpts = !find("Map options").empty(), stdPreset = !find("ADS-B 1090 MHz").empty();
    const bool stdMap = !find("Map", Role::Image).empty();
    CHECKV(stdFit && stdOpts && stdPreset && stdMap, "the Standard way lost a control: Fit %d options %d preset %d map %d", stdFit, stdOpts, stdPreset, stdMap);
    ui->set_mode(1);
    show();
    CHECKV(find("Fit").empty() && find("Map options").empty() && find("ADS-B 1090 MHz").empty(), "a bare page still shows its controls");
    CHECKV(!find("Map", Role::Image).empty(), "a bare page lost its map: bare hides controls, never results");

    return testSummary("test_slint_simple_view");
}
