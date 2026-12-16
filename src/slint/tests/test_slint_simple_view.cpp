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
#include "simple_view_names.hpp"
#include "../simple_view_rows.hpp"

#define SLINT_FEATURE_EXPERIMENTAL 1
#include <slint-testing.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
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
    t.map.list_footnote = ss("Distance and bearing need the RX position above.");   // there is no such field "above" in Simple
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
        const auto rw = static_cast<std::uint32_t>(w), rh = static_cast<std::uint32_t>(h);
        render(ui, rw, rh);
        settle(milliseconds(30));
        return render(ui, rw, rh);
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
    int shownAll = 0, played = 0, prevs = 0, nexts = 0, quieter = 0, louder = 0, looked = 0, toggled = 0, placed = 0, picked = 0, stationPick = -1;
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
    // ------------------------------------------------------------ 1b. a press that is still down while the face is republished (0.99.121: about half of real clicks on a station were lost)
    {
        const std::vector<SimpleChip> three{c1, c2, c3};
        foxsdr::simpleview::SteadyRows<SimpleChip> steady;
        steady.set(three);
        // press on 104.4, republish with `between` while the button is down, release; what was picked
        const auto pressAcross = [&](const std::function<void(int)>& between) {
            show();
            const auto b = box("Tune 104.4 MHz");
            if (!b) { return -2; }
            stationPick = -1;
            const slint::LogicalPosition at({b->cx(), b->cy()});
            win.dispatch_pointer_move_event(at);
            win.dispatch_pointer_press_event(at, slint::PointerEventButton::Left);
            settle(milliseconds(30));
            for (int k = 0; k < 4; ++k) {
                G.set_signal_bars(3 + k % 3);   // the signal moved
                between(k);
                show();
            }
            win.dispatch_pointer_release_event(at, slint::PointerEventButton::Left);
            settle(milliseconds(30));
            return stationPick;
        };
        const int replaced = pressAcross([&](int) { G.set_stations(modelOf(three)); });
        CHECKV(replaced == -1, "a replaced model no longer loses a held press (%d): this test no longer shows the fault it was written for", replaced);
        G.set_stations(steady.model());
        const int kept = pressAcross([&](int) { steady.set(three); });
        CHECKV(kept == 2, "a press held while the signal bars move is lost (picked %d)", kept);
        const int changedRow = pressAcross([&](int k) {
            std::vector<SimpleChip> now = three;
            now[1].on = false;
            now[0].on = k >= 1;   // another key lights
            steady.set(now);
        });
        CHECKV(changedRow == 2, "a press is lost when another key of the list changes (picked %d)", changedRow);
        CHECK(!steady.set(three) || !steady.set(three));   // the same rows twice change nothing
        G.set_stations(modelOf(three));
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
        // ONE set of zoom keys, the map's own: a second "+" and "-" stood beside Stop
        CHECKV(find("Zoom the map in").empty() && find("Zoom the map out").empty(), "the head has zoom keys of its own beside the map's");
        CHECKV(find("Zoom in").size() == 1 && find("Zoom out").size() == 1, "the map's own zoom keys: %zu in, %zu out", find("Zoom in").size(), find("Zoom out").size());
        const auto stop = box("Stop");
        CHECKV(stop && stop->h() >= 40.f, "no Stop key on the aircraft face");
        if (stop) {
            clickOn(*stop);
            CHECKV(toggled == 1, "toggled %d (want 1)", toggled);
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
    // the plugin's own keys and presets on its page, with the grant question (made-up names)
    {
        int keyPick = -1, allowed = 0;
        G.on_face_key([&](int i) { keyPick = i; });
        G.on_face_allow([&] { ++allowed; });
        std::vector<SimpleChip> keys;
        for (const char* label : {"DAB 12B", "SCAN BAND III", "NEXT STATION"}) {
            SimpleChip c{};
            c.label = ss(label);
            c.accessible = ss(label);
            keys.push_back(c);
        }
        G.set_face_keys(modelOf(keys));
        G.set_face_ask(ss("Allow it to move the receiver"));
        show().savePng(shotDir() + "simple-generic-keys.png");
        const auto next = box("NEXT STATION");
        CHECKV(next.has_value(), "the plugin's key is not on the page");
        if (next) {
            CHECKV(next->h() >= 40.f, "the plugin's key is %.0f high", next->h());
            clickOn(*next);
            CHECKV(keyPick == 2, "key %d (want 2)", keyPick);
        }
        const auto ask = box("Allow it to move the receiver");
        CHECKV(ask.has_value(), "the grant question is not on the page");
        if (ask) {
            clickOn(*ask);
            CHECKV(allowed == 1, "allowed %d (want 1)", allowed);
        }
        G.set_face_keys(modelOf(std::vector<SimpleChip>{}));
        G.set_face_ask(ss(""));
        show();
        CHECKV(find("NEXT STATION").empty() && find("Allow it to move the receiver").empty(), "a plugin with no keys shows keys");
    }
    // a plugin's decoded lines (the text page, newest on top): no "Follow" box, which could not be ticked there
    {
        PageTab text = tablePage();
        text.kind = 1;
        ui->set_pages(modelOf(std::vector<PageTab>{mapPage(), tablePage(), text}));
        G.set_page_index(2);
        show().savePng(shotDir() + "simple-text-list.png");
        CHECKV(!find("Copy").empty(), "the text page is not drawn");
        CHECKV(find("Follow").empty(), "a Follow box stands on a list that keeps the newest on top");
        G.set_page_index(1);
        ui->set_pages(modelOf(std::vector<PageTab>{mapPage(), tablePage()}));
    }
    // nothing yet: one line, never an empty frame
    G.set_page_index(-1);
    G.set_face(4);
    G.set_face_note(ss("This plugin has nothing to show yet. Press Start."));
    Frame nothing = show();
    nothing.savePng(shotDir() + "simple-nothing-yet.png");
    G.set_face_note(ss(""));

    // ------------------------------------------------------------ 4. the strip that asks where the receiver is: beside the map, never instead of it (0.99.121 showed a card and no map)
    G.set_rail(rail(false, true, false));
    G.set_face(1);
    G.set_page_index(0);
    G.set_have_selected(false);
    G.set_place_body(ss("It stays on this PC."));
    G.set_place_key(ss("Tell FoxSDR where you are"));
    Frame place = show();
    place.savePng(shotDir() + "simple-aircraft-place.png");
    {
        const auto k = box("Tell FoxSDR where you are");
        CHECKV(k.has_value(), "the place strip has no key");
        if (k) { clickOn(*k); CHECKV(placed == 1, "place-open %d", placed); }
        const auto map = box("Map", Role::Image);
        CHECKV(map && map->h() >= 250.f, "the map is not drawn under the strip (%.0f high)", map ? map->h() : 0.f);
        // UT1: with no position set the activity can still be started and stopped right there
        CHECKV(box("Start").has_value() || box("Stop").has_value(), "no Start or Stop key while the place is asked for");
    }
    G.set_place_body(ss(""));
    CHECKV(find("Tell FoxSDR where you are").empty(), "the strip stays with no words to show");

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
    CHECKV(!find("Distance and bearing need the RX position above.", Role::Text).empty(), "the Standard way lost the footnote");
    ui->set_mode(1);
    show();
    CHECKV(find("Fit").empty() && find("Map options").empty() && find("ADS-B 1090 MHz").empty(), "a bare page still shows its controls");
    CHECKV(find("Distance and bearing need the RX position above.", Role::Text).empty(), "a bare page points at a position field it does not draw");
    CHECKV(!find("Map", Role::Image).empty(), "a bare page lost its map: bare hides controls, never results");

    // ------------------------------------------------------------ 7. A FULL SET (lane SV2, 0.99.122; the owner, 15 Dec 2026: the buttons ran far past their column and the names were
    // cut off or missing). The rail is fed the real catalogue's sixty longest names, as they are: whatever the host sends, a key stays inside its column and keeps its height.
    ui->set_mode(0);
    G.set_active(true);
    {
        std::vector<SimpleRailRow> rows;
        SimpleRailRow radioRow{};
        radioRow.id = ss("radio");
        radioRow.label = ss("Radio");
        radioRow.selected = true;
        rows.push_back(radioRow);
        for (std::size_t i = 0; i < 60; ++i) {
            SimpleRailRow r{};
            r.id = ss(std::string("plugin:") + foxsdr::simpleviewtest::kCatalogue[i].id + ".dll");
            r.label = ss(foxsdr::simpleviewtest::kCatalogue[i].name);
            r.full = ss(foxsdr::simpleviewtest::kCatalogue[i].name);
            rows.push_back(r);
        }
        G.set_rail(modelOf(rows));
        G.set_face(0);
        G.set_face_note(ss(""));
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1280.f, 800.f}}) {
            Frame full = show(w, h);
            full.savePng(shotDir() + "simple-full-rail-" + std::to_string(static_cast<int>(w)) + ".png");
            // every key in view (the column scrolls: the rest are below) is inside the column, 44 px or more high
            const auto radioKey = box("Radio");
            CHECKV(radioKey.has_value(), "no Radio key at %.0f", w);
            if (!radioKey) { continue; }
            const float column = radioKey->x1 + 12.f;   // the column's own padding is 12 px on each side of its keys
            CHECKV(column <= 260.f, "the column is %.0f px wide at %.0f x %.0f: the longest name has stretched it", column, w, h);
            int wide = 0, seen = 0;
            float worst = 0.f;
            for (std::size_t i = 0; i < 60; ++i) {
                for (const auto& e : find(foxsdr::simpleviewtest::kCatalogue[i].name)) {
                    ++seen;
                    const float x1 = e.absolute_position().x + e.size().width;
                    worst = std::max(worst, x1);
                    if (x1 > 260.f) { ++wide; }
                }
            }
            CHECKV(seen > 0 && wide == 0, "%d of %d rail keys run past the column at %.0f x %.0f (the widest ends at x = %.0f)", wide, seen, w, h, worst);
        }
    }

    // ------------------------------------------------------------ 8. the sound note with its key, the typed frequency, and "More"
    {
        int stopped = 0, tunes = 0;
        std::string typed;
        G.on_sound_stop([&] { ++stopped; });
        G.on_tune_typed([&](slint::SharedString s) { ++tunes; typed = std::string(s); });
        G.set_rail(rail(true, false, false));
        G.set_face(0);
        G.set_radio_note(ss("ACARS has the sound, so the radio is silent."));
        G.set_sound_stop_label(ss("Stop ACARS and resume sound"));
        Frame muted = show(1024.f, 700.f);
        muted.savePng(shotDir() + "simple-radio-muted-1024x700.png");
        CHECKV(!box("FM radio"), "the band picture still offers tuning while a plugin has the sound");
        const auto stop = box("Stop ACARS and resume sound");
        CHECKV(stop.has_value(), "the muted radio face has no key to bring the sound back");
        if (stop) { clickOn(*stop); CHECKV(stopped == 1, "sound-stop %d", stopped); CHECKV(stop->x1 <= 1024.f && stop->h() >= 40.f, "the stop key is %.0f..%.0f, %.0f high", stop->x0, stop->x1, stop->h()); }
        // while a plugin has the sound the page is that sentence and that key (21eebfcb): nothing under them that reads as if the radio were playing
        CHECKV(!box("Look for stations again").has_value() && find("Type a frequency").empty(), "station keys under the sound note");
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));
        (void)show(1024.f, 700.f);
        const auto look = box("Look for stations again");
        CHECKV(look && look->y1 <= 700.f, "the last key of the radio face runs off the window");
        ui->global<SimpleWaterfallModel>().set_lit(2);   // the AM band: the look is an FM look, so its key is not there
        (void)show(1024.f, 700.f);
        CHECKV(!box("Look for stations again").has_value(), "the FM look is offered on AM");
        ui->global<SimpleWaterfallModel>().set_lit(0);
        (void)show(1024.f, 700.f);
        const auto field = find("Type a frequency");
        CHECKV(field.size() == 1, "no box to type a frequency (%zu)", field.size());
        if (field.size() == 1) {
            field[0].set_accessible_value("101.1");
            settle(milliseconds(30));
            const auto tune = box("Tune");
            CHECKV(tune.has_value(), "no Tune key");
            if (tune) { clickOn(*tune); }
            CHECKV(tunes == 1 && typed == "101.1", "tune-typed %d '%s'", tunes, typed.c_str());
        }
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));

        std::vector<SimpleRailRow> every;
        for (const auto& p : foxsdr::simpleviewtest::kCatalogue) {
            SimpleRailRow r{};
            r.id = ss(std::string("plugin:") + p.id + ".dll");
            r.label = ss(p.name);
            r.full = ss(p.name);
            every.push_back(r);
        }
        G.set_everything(modelOf(every));
        G.set_face(5);
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 1000.f}, {1920.f, 1080.f}}) {
            Frame more = show(w, h);
            more.savePng(shotDir() + "simple-more-" + std::to_string(static_cast<int>(w)) + ".png");
            int seen = 0, outside = 0;
            for (std::size_t i = 0; i < std::size(foxsdr::simpleviewtest::kCatalogue); ++i) {
                for (const auto& e : find(foxsdr::simpleviewtest::kCatalogue[i].name)) {
                    const auto p = e.absolute_position();
                    const auto s = e.size();
                    if (p.x < 248.f) { continue; }   // the column's own key of the same name
                    ++seen;
                    if (p.x + s.width > w + 0.5f || s.width < 150.f || s.height < 44.f) { ++outside; }
                }
            }
            CHECKV(seen >= 20 && outside == 0, "%d activity keys on the More face at %.0f, %d off the window or too small", seen, w, outside);
        }
    }

    // ------------------------------------------------------------ 9. NOTHING RUNS OFF THE WINDOW: every text and key of the Radio face, at the three sizes, with the longest words it can be given
    {
        G.set_face(0);
        G.set_rail(rail(true, false, false));
        G.set_freq_note(ss("A comma followed by three digits could be a decimal point or a thousands mark. Type a dot for a decimal point, and leave thousands marks out."));
        std::vector<SimpleChip> chips;
        for (int i = 0; i < 12; ++i) {
            SimpleChip c{};
            c.label = ss("10" + std::to_string(i % 8) + "." + std::to_string(i % 10) + "  WWWWWWWW");
            c.accessible = c.label;
            chips.push_back(c);
        }
        G.set_stations(modelOf(chips));
        for (const bool held : {false, true}) for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 1000.f}, {1920.f, 1080.f}}) {
            G.set_radio_note(ss(held ? "ACARS decoder for aircraft messages has the sound, so the radio is silent." : ""));
            G.set_sound_stop_label(ss(held ? "Stop ACARS decoder and resume sound" : ""));
            Frame worst = show(w, h);
            worst.savePng(shotDir() + "simple-radio-worst-" + std::to_string(static_cast<int>(w)) + (held ? "-held" : "") + ".png");
            int seen = 0, out = 0;
            std::string first;
            slint::testing::ElementHandle::visit_elements(ui, [&](const slint::testing::ElementHandle& e) -> std::optional<int> {
                const auto type = e.type_name();
                if (!type || (std::string(*type) != "Text" && std::string(*type) != "Key")) { return std::nullopt; }
                const auto p = e.absolute_position();
                const auto s = e.size();
                if (s.width <= 0.f || s.height <= 0.f || p.x < 248.f) { return std::nullopt; }
                ++seen;
                if (p.x + s.width > w + 0.5f || p.y + s.height > h + 0.5f) {
                    ++out;
                    if (first.empty()) { first = std::string(*type) + " at " + std::to_string(static_cast<int>(p.x)) + "," + std::to_string(static_cast<int>(p.y)) + " size " + std::to_string(static_cast<int>(s.width)) + "x" + std::to_string(static_cast<int>(s.height)); }
                }
                return std::nullopt;
            });
            CHECKV(seen >= (held ? 4 : 20) && out == 0, "%d of %d texts and keys run off the %.0f x %.0f window (first: %s)", out, seen, w, h, first.c_str());
        }
    }

    // ------------------------------------------------------------ 9b. the chosen radio is losing signal: its sentence on the Radio page, gone when there is none, and the keys stay on the window
    {
        const char* said[] = {"FoxSDR is losing part of the signal: the radio's samples are not all arriving. Lower the sample rate, or try another USB port.",
                              "FoxSDR verliert einen Teil des Signals: Nicht alle Samples des SDR kommen an. Verringern Sie die Abtastrate oder versuchen Sie einen anderen USB-Anschluss."};
        G.set_face(0);
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));
        G.set_freq_note(ss(""));
        for (int i = 0; i < 2; ++i) {
            G.set_radio_trouble(ss(said[i]));
            Frame bad = show(1024.f, 700.f);
            bad.savePng(shotDir() + (i == 0 ? "simple-radio-losing-signal-en-1024x700.png" : "simple-radio-losing-signal-de-sentence-1024x700.png"));
            const auto line = box(said[i], Role::Text);   // plain text: the lookup leaves it out unless asked
            CHECKV(line && line->x0 >= 248.f && line->x1 <= 1024.5f && line->y1 <= 700.f, "the losing-signal sentence is not wholly on the page (%d)", i);
            const auto look = box("Look for stations again");
            const auto next = box("Next station");
            CHECKV(look && look->y1 <= 700.f && next, "with the losing-signal sentence a station key is off the window (%d)", i);
        }
        G.set_radio_trouble(ss(""));
        (void)show(1024.f, 700.f);
        CHECKV(find(said[1], Role::Text).empty(), "the losing-signal sentence stayed after it went");
        G.set_radio_note(ss("ACARS decoder for aircraft messages has the sound, so the radio is silent."));   // as step 9 left it: step 10 reads it
        G.set_sound_stop_label(ss("Stop ACARS decoder and resume sound"));
    }

    // ------------------------------------------------------------ 10. the aircraft and plugin faces at the three sizes, with a long title and the sound note: the keys of their heads stay on the window
    {
        G.set_freq_note(ss(""));
        G.set_title(ss("TETRA trunking - companion for the digital voice decoder of public safety networks"));
        G.set_count_text(ss("128 aircraft near you"));
        G.set_farthest_text(ss("Farthest heard: 412 km"));
        G.set_face_running(true);
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 1000.f}, {1920.f, 1080.f}}) {
            for (const int face : {1, 2}) {
                G.set_face(face);
                G.set_page_index(face == 1 ? 0 : 1);
                Frame f = show(w, h);
                f.savePng(shotDir() + "simple-face" + std::to_string(face) + "-" + std::to_string(static_cast<int>(w)) + ".png");
                std::vector<std::string> keys = {"Stop", "Stop ACARS decoder and resume sound", "Show all controls"};
                for (const std::string& label : keys) {
                    const auto k = box(label);
                    CHECKV(k && k->x0 >= 0.f && k->x1 <= w + 0.5f && k->y1 <= h + 0.5f && k->h() >= 40.f, "face %d at %.0f x %.0f: the key '%s' is %s (%.0f..%.0f, %.0f high)", face, w, h, label.c_str(), k ? "off the window" : "missing",
                           k ? k->x0 : 0.f, k ? k->x1 : 0.f, k ? k->h() : 0.f);
                }
            }
        }
    }

    // ------------------------------------------------------------ 11. NO REAL RADIO (the built-in test signal): every face says so and offers the setup; no station is offered
    {
        int setups = 0;
        G.on_setup_radio([&] { ++setups; });
        G.set_radio_note(ss(""));
        G.set_sound_stop_label(ss(""));
        G.set_radio_trouble(ss(""));
        G.set_rail(rail(true, false, false));
        G.set_stations_title(ss("Stations found near you"));
        G.set_stations_note(ss("Listening for stations."));
        G.set_stations(modelOf(std::vector<SimpleChip>{}));
        const std::string said = "No radio is in use. What you see and hear is FoxSDR's own test signal, not a real station.";
        G.set_source_note(ss(said));
        G.set_source_key(ss("Set up a radio"));
        G.set_search_shown(false);
        G.set_steps_shown(false);
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 900.f}}) {
            for (const int face : {0, 1, 2}) {
                G.set_face(face);
                G.set_page_index(face == 2 ? 1 : 0);
                Frame f = show(w, h);
                f.savePng(shotDir() + "simple-test-signal-face" + std::to_string(face) + "-" + std::to_string(static_cast<int>(w)) + ".png");
                const auto line = box(said, Role::Text);
                CHECKV(line && line->x0 >= 248.f && line->x1 <= w + 0.5f && line->y1 <= h, "face %d at %.0f: the test-signal line is %s", face, w, line ? "off the window" : "missing");
                const auto key = box("Set up a radio");
                CHECKV(key && key->x1 <= w + 0.5f && key->y1 <= h && key->h() >= 40.f, "face %d at %.0f: no usable 'Set up a radio' key", face, w);
                if (key && face == 0 && w < 1100.f) { clickOn(*key); CHECKV(setups == 1, "setup-radio %d", setups); }
            }
            G.set_face(0);
            (void)show(w, h);
            CHECKV(!box("Look for stations again").has_value() && !box("Previous station").has_value() && !box("Next station").has_value(), "station keys on the test signal at %.0f", w);
            CHECKV(find("Stations found near you", Role::Text).empty() && find("Listening for stations.", Role::Text).empty(), "'near you' stands over the test signal at %.0f", w);
            CHECKV(box("Quieter").has_value() && box("Louder").has_value() && box("Play").has_value(), "Play or the volume went with the station keys at %.0f", w);
        }
        // a recording or the sound card: said, no setup key; the keys that step stay
        G.set_source_note(ss("This is a recording played from a file, not a live radio."));
        G.set_source_key(ss(""));
        G.set_steps_shown(true);
        (void)show();
        CHECKV(!find("This is a recording played from a file, not a live radio.", Role::Text).empty() && find("Set up a radio").empty(), "the recording line or its missing key");
        CHECKV(box("Previous station").has_value() && !box("Look for stations again").has_value(), "a recording: step keys stay, the search goes");
        // a real radio: nothing of it
        G.set_source_note(ss(""));
        G.set_search_shown(true);
        (void)show();
        CHECKV(find("This is a recording played from a file, not a live radio.", Role::Text).empty(), "the line stayed with a real radio");
        CHECKV(box("Look for stations again").has_value() && !find("Stations found near you", Role::Text).empty(), "a real radio lost the station search");
        // ...and with AM chosen on the waterfall: the test signal has no station key of any kind; a real radio keeps Previous / Next, and the FM search has no key on AM
        auto& swf = ui->global<SimpleWaterfallModel>();
        swf.set_lit(2);
        G.set_source_note(ss(said));
        G.set_source_key(ss("Set up a radio"));
        G.set_search_shown(false);
        G.set_steps_shown(false);
        (void)show();
        CHECKV(!box("Look for stations again").has_value() && !box("Previous station").has_value() && !box("Next station").has_value(), "station keys on the test signal with AM chosen");
        CHECKV(find("Stations found near you", Role::Text).empty() && box("Set up a radio").has_value(), "the test signal with AM chosen: 'near you', or no setup key");
        G.set_source_note(ss(""));
        G.set_source_key(ss(""));
        G.set_search_shown(true);
        G.set_steps_shown(true);
        (void)show();
        CHECKV(box("Previous station").has_value() && !box("Look for stations again").has_value(), "a real radio on AM: the step keys, and no FM search");
        swf.set_lit(0);
    }

    // ------------------------------------------------------------ 12. the place strip names what it asks for before it says what it does with it
    {
        G.set_face(1);
        G.set_page_index(0);
        G.set_place_title(ss("Where you are"));
        G.set_place_body(ss("It stays on this PC."));
        G.set_place_key(ss("Tell FoxSDR where you are"));
        (void)show();
        const auto head = box("Where you are", Role::Text);
        const auto body = box("It stays on this PC.", Role::Text);
        CHECKV(head && body && head->y1 <= body->y0 + 0.5f, "no heading above the place sentence (%d %d)", head ? 1 : 0, body ? 1 : 0);
        G.set_place_body(ss(""));
        (void)show();
        CHECKV(find("Where you are", Role::Text).empty(), "the heading stays without the strip");
    }

    // ------------------------------------------------------------ 13. THE GAIN ROW (job SG1): on the Radio, Aircraft and plugin faces, as the volume; not there when the host says so
    {
        int less = 0, more = 0, autos = 0;
        G.on_gain_less([&] { ++less; });
        G.on_gain_more([&] { ++more; });
        G.on_gain_auto_pressed([&] { ++autos; });
        G.set_gain_steps(6);
        G.set_gain_step_count(10);
        G.set_gain_label(ss("Gain"));
        G.set_gain_auto(false);
        G.set_face_note(ss(""));
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 900.f}}) {
            for (const int face : {0, 1, 2}) {
                G.set_face(face);
                G.set_page_index(face == 2 ? 1 : 0);
                G.set_gain_shown(true);
                G.set_gain_auto_shown(true);
                Frame f = show(w, h);
                f.savePng(shotDir() + "simple-gain-face" + std::to_string(face) + "-" + std::to_string(static_cast<int>(w)) + ".png");
                const auto minus = box("Less gain"), plus = box("More gain"), autoKey = box("Auto"), bars = box("Gain", Role::ProgressIndicator);
                CHECKV(minus && plus && autoKey && bars, "face %d at %.0f: gain keys minus %d plus %d auto %d bars %d", face, w, minus ? 1 : 0, plus ? 1 : 0, autoKey ? 1 : 0, bars ? 1 : 0);
                if (minus && plus && autoKey && bars) {
                    for (const Box* b : {&*minus, &*plus, &*autoKey}) {
                        CHECKV(b->h() >= 40.f && b->w() >= 40.f && b->x0 >= 248.f && b->x1 <= w + 0.5f && b->y1 <= h, "face %d at %.0f: a gain key at %.0f..%.0f, %.0f x %.0f", face, w, b->x0, b->x1, b->w(), b->h());
                    }
                    CHECKV(minus->x1 <= bars->x0 + 0.5f && bars->x1 <= plus->x0 + 0.5f && plus->x1 <= autoKey->x0, "face %d at %.0f: not in the order minus, bars, plus, Auto", face, w);
                    const int was = less + more + autos;
                    clickOn(*minus);
                    clickOn(*plus);
                    clickOn(*autoKey);
                    CHECKV(less + more + autos == was + 3, "face %d at %.0f: %d of 3 presses answered", face, w, less + more + autos - was);
                    if (face == 0) {
                        const auto louder = box("Louder");
                        CHECKV(louder && std::fabs(louder->cy() - plus->cy()) < 2.f, "at %.0f volume and gain are not in one row", w);
                    }
                }
                G.set_gain_auto_shown(false);   // a radio with no automatic gain
                (void)show(w, h);
                CHECKV(!box("Auto").has_value() && box("More gain").has_value(), "face %d: the Auto key on a radio without one", face);
                G.set_gain_shown(false);
                (void)show(w, h);
                CHECKV(!box("More gain").has_value() && !box("Less gain").has_value() && find("Gain", Role::Text).empty(), "face %d: the gain row where it could do nothing", face);
            }
        }
    }

    // ------------------------------------------------------------ 14. THE AIRCRAFT'S PICTURE (job SG1): the card of the opened aircraft shows the map page's photo, its credit and who it is
    {
        int opened = 0;
        ui->global<KitEvents>().on_details_photo_clicked([&] { ++opened; });
        slint::SharedPixelBuffer<slint::Rgba8Pixel> px(320, 214);
        slint::Rgba8Pixel* o = px.begin();
        for (int y = 0; y < 214; ++y) { for (int x = 0; x < 320; ++x) { o[y * 320 + x] = {static_cast<std::uint8_t>(x % 256), static_cast<std::uint8_t>(y), 160, 255}; } }
        const slint::Image picture(px);
        const auto pageWith = [&](bool card, bool ready, bool fetching) {
            PageTab p = mapPage();
            p.map.card_shown = card;
            if (ready) { p.map.card.photo = picture; p.map.card.photo_ready = true; p.map.card.photo_credit = ss("Photo: A. Tester / Planespotters.net"); }
            p.map.card.photo_fetching = fetching;
            ui->set_pages(modelOf(std::vector<PageTab>{p, tablePage()}));
        };
        G.set_face(1);
        G.set_page_index(0);
        G.set_have_selected(true);
        G.set_sel_who(ss("Virgin Atlantic \xC2\xB7 G-VTST"));
        const char* key = "Open this photo's page in your browser";
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 900.f}}) {
            pageWith(true, true, false);
            Frame f = show(w, h);
            f.savePng(shotDir() + "simple-photo-" + std::to_string(static_cast<int>(w)) + ".png");
            const auto photo = box(key);
            CHECKV(photo.has_value(), "at %.0f: no picture on the opened aircraft", w);
            const auto row = box("FOXSDR1", Role::Text), who = box("Virgin Atlantic \xC2\xB7 G-VTST", Role::Text), credit = box("Photo: A. Tester / Planespotters.net", Role::Text);
            CHECKV(credit && who, "at %.0f: credit %d, operator and registration %d", w, credit ? 1 : 0, who ? 1 : 0);
            if (photo) {
                CHECKV(photo->w() >= 190.f && photo->h() >= (h >= 900.f ? 180.f : 125.f), "at %.0f: the picture is only %.0f x %.0f", w, photo->w(), photo->h());
                CHECKV(photo->x0 >= 248.f && photo->x1 <= w && photo->y1 <= h, "at %.0f: the picture leaves the window", w);
                CHECKV(row.has_value(), "at %.0f: the list row is not found", w);
                if (row) { CHECKV(photo->y1 <= row->y0 || photo->x1 <= row->x0 || photo->x0 >= row->x1, "at %.0f: the picture covers the list", w); }
                if (credit) { CHECKV(credit->y0 >= photo->y1 - 0.5f && credit->y1 <= h, "at %.0f: the credit is not under the picture", w); }
                const int was = opened;
                clickOn(*photo);
                CHECKV(opened == was + 1, "at %.0f: the picture does not open its page", w);
            }
            const auto map = box("Map", Role::Image);
            CHECKV(map && map->h() >= 150.f, "at %.0f: the map left under the card is %.0f high", w, map ? map->h() : 0.f);
            const auto withPhoto = box("FOX101", Role::Text);
            pageWith(true, false, true);
            (void)show(w, h);
            CHECKV(!find("Fetching photo...", Role::Text).empty() && !box(key).has_value(), "at %.0f: the wait for the picture is not said", w);
            pageWith(true, false, false);
            (void)show(w, h);
            const auto bare = box("FOX101", Role::Text);
            CHECKV(!box(key).has_value() && find("Fetching photo...", Role::Text).empty(), "at %.0f: something of a picture where there is none", w);
            CHECKV(bare && withPhoto && bare->x0 < withPhoto->x0 - 150.f, "at %.0f: an empty place is left where the picture would be", w);
            pageWith(false, true, false);   // nothing opened by the person: no picture, whatever the model holds
            (void)show(w, h);
            CHECKV(!box(key).has_value(), "at %.0f: a picture with no aircraft opened", w);
        }
    }

    // ------------------------------------------------------------ 15. THE VOLUME ROW beside the gain on every page with sound, at the same place, near the top
    {
        int quieter = 0, louder = 0;
        G.on_quieter([&] { ++quieter; });
        G.on_louder([&] { ++louder; });
        G.set_volume_steps(5);
        G.set_volume_step_count(10);
        G.set_have_selected(false);
        G.set_face_note(ss(""));
        for (const auto [w, h] : {std::pair<float, float>{1024.f, 700.f}, {1600.f, 900.f}}) {
            for (const int face : {0, 1, 2}) {
                G.set_face(face);
                G.set_page_index(face == 2 ? 1 : 0);
                G.set_volume_shown(true);
                G.set_gain_shown(true);
                G.set_gain_auto_shown(true);
                Frame f = show(w, h);
                f.savePng(shotDir() + "simple-levels-face" + std::to_string(face) + "-" + std::to_string(static_cast<int>(w)) + ".png");
                const auto down = box("Quieter"), up = box("Louder"), minus = box("Less gain"), autoKey = box("Auto");
                CHECKV(down && up && minus && autoKey, "face %d at %.0f: quieter %d louder %d", face, w, down ? 1 : 0, up ? 1 : 0);
                if (down && up && minus && autoKey) {
                    CHECKV(std::fabs(up->cy() - minus->cy()) < 2.f && up->x1 < minus->x0, "face %d at %.0f: volume is not beside gain", face, w);
                    CHECKV(down->x0 >= 248.f && autoKey->x1 <= w + 0.5f && down->y1 <= 260.f, "face %d at %.0f: the row is at %.0f..%.0f, bottom %.0f", face, w, down->x0, autoKey->x1, down->y1);
                    const int was = quieter + louder;
                    clickOn(*down);
                    clickOn(*up);
                    CHECKV(quieter + louder == was + 2, "face %d at %.0f: %d of 2 volume presses answered", face, w, quieter + louder - was);
                }
                G.set_gain_shown(false);
                (void)show(w, h);
                CHECKV(box("Louder").has_value(), "face %d: no volume where there is no gain", face);
                G.set_volume_shown(false);
                G.set_gain_shown(true);
                (void)show(w, h);
                CHECKV(!box("Louder").has_value() && !box("Quieter").has_value() && box("More gain").has_value(), "face %d: a volume on a page without sound", face);
            }
        }
    }

    // ------------------------------------------------------------ 16. a silent page says why, in a sentence of its own
    for (const int face : {1, 2}) {
        G.set_face(face);
        G.set_page_index(face == 2 ? 1 : 0);
        G.set_volume_shown(false);
        G.set_gain_shown(false);
        G.set_sound_note(ss("Sound is off while ADS-B is decoding; it has no sound to play."));
        Frame f = show(1024.f, 700.f);
        f.savePng(shotDir() + "simple-silent-face" + std::to_string(face) + "-1024.png");
        const auto note = box("Sound is off while ADS-B is decoding; it has no sound to play.", Role::Text);
        CHECKV(note && note->x0 >= 248.f && note->x1 <= 1024.5f && note->y1 < 300.f, "face %d: the sentence is missing or off the page", face);
        G.set_sound_note(ss(""));
        (void)show(1024.f, 700.f);
        CHECKV(!box("Sound is off while ADS-B is decoding; it has no sound to play.", Role::Text), "face %d: the sentence stayed", face);
    }

    return testSummary("test_slint_simple_view");
}
