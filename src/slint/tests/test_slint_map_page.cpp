// The map page's layout (MAP FOCUS, docs/multi-radio-records/map-focus.md): the body of every plugin page of kind 5 (ADS-B map, AIS, APRS, radiosondes, satellites ...) in the new window.
// What was wrong: in a 1600 x 1600 window the map sat in the bottom quarter under ~700 px of empty space (the toolbar took a share of the page's spare height), and in 1600 x 900 it was cut off
// by the window's bottom. What is held here, on the real PageBody laid out at the page sizes of 1600 x 1600, 1600 x 900 and 1024 x 640 windows:
//   A. the map pane is the page's focal point: its height is at least the page's height less 200 px at every size (and at least 60 % of the page at 1600 x 900, 55 % at 1024 x 640), its
//      bottom is the page's bottom, and no gap larger than 16 px lies between the toolbar row and the Layers row or between the Layers row and the map;
//   B. the fold: "Map options" is there and CLOSED by default (no Coverage tick, no GPS key); opened, the option rows and the GPS key appear, the map still ends at the page's bottom and
//      is shorter by about the rows' height; closed again, the map is back;
//   D. the same page TORN OFF (a TornWindow, the "+ Window" tab's result) at 700 x 500 and 1000 x 700: the map fills the window's content, the window's right and bottom edges resize it
//      (the offset the host adds), the map follows at once and its pane size reaches the kit (KitEvents.page-map-resized);
//   E. THE COLUMNS MENU UNDER A REAL HAND (0.99.121, a tester on 0.99.120: "I did have to figure out that I needed to stop the radio before adding columns"): a press on a column's tick, the
//      host publishes the page again while the button is down (every 33 ms while aircraft arrive, because every cell's text is in the page's signature; a hand takes 50 to 150 ms),
//      the release. keepPageModels (page_keep.hpp, the function the product's publisher calls) must hand the page the SAME model for the menu's rows, or the press is lost.
//   C. the divider between the target list and the map: at 260 px by default, follows the pointer from the press (many small moves land where one big one would; moving out and back
//      returns to the start), moves the map's left edge by the same amount, stops at 0 and at half the page, and a double-click puts it back to 260 px.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "map_page_specimen.h"
#include "../page_keep.hpp"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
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
            std::printf(__VA_ARGS__);              \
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
};

PageTab makePage() {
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
    t.settings_open = false;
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
    t.map.rx_text = ss("no receiver position: Set RX here, then click the map");
    t.map.sort_label = ss("Callsign");
    t.map.sort_ascending = true;
    t.map.coverage_status = ss("set the RX position to measure coverage");
    t.map.coverage_empty = true;
    t.map.trails_on = true;
    t.map.j.units = ss("Units: Automatic");
    t.map.j.cache_text = ss("No map tiles are kept on disk.");
    t.map.j.layers = modelOf(std::vector<LayerRow>{});
    t.map.j.grid_labels = modelOf(std::vector<GridLabel>{});
    return t;
}

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = MapPageSpecimen::create();
    auto& win = ui->window();
    ui->set_page(makePage());
    GpsRow gps{};
    gps.port_index = -1;
    gps.baud_index = -1;
    gps.key_label = ss("Read position from GPS");
    gps.key_enabled = true;   // enabled, so no "name the port first" note sits under the key
    ui->global<MapExtras>().set_gps_shown(true);
    ui->global<MapExtras>().set_gps_hint(ss("Name the port the GPS receiver is on first."));
    ui->global<MapExtras>().set_gps(gps);

    const auto show = [&](float pw, float ph) {
        ui->set_view_w(pw);
        ui->set_view_h(ph);
        render(ui, 1600, 1600);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
    };
    using Role = slint::language::AccessibleRole;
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
    const auto mapBox = [&]() { return box("Map", Role::Image); };

    struct Size { const char* name; float pw, ph, minFrac; };
    const Size sizes[] = {{"1600x1600", 1240.f, 1373.f, 0.0f}, {"1600x900", 1240.f, 673.f, 0.60f}, {"1024x640", 664.f, 413.f, 0.55f}};

    // ---------------------------------------------------------------- A and B: the page at each size, options folded, then opened
    float closedMapH[3] = {0, 0, 0};
    int si = 0;
    for (const Size& s : sizes) {
        show(s.pw, s.ph);
        const auto m = mapBox();
        const auto fit = box("Fit");
        const auto layers = box("Layers");
        const auto opts = box("Map options");
        CHECKV(m && fit && layers, "%s: found map %d fit %d layers %d", s.name, m ? 1 : 0, fit ? 1 : 0, layers ? 1 : 0);
        CHECKV(opts.has_value(), "%s: the Map options key is not there", s.name);
        if (!(m && fit && layers)) { ++si; continue; }
        std::printf("  %s: page %.0f x %.0f, map at (%.0f, %.0f) %.0f x %.0f, Fit y %.0f..%.0f, Layers y %.0f..%.0f\n", s.name, s.pw, s.ph, m->x0, m->y0, m->w(), m->h(), fit->y0, fit->y1, layers->y0, layers->y1);
        closedMapH[si] = m->h();
        CHECKV(m->h() >= s.ph - 200.f, "%s: the map is %.0f high, wanted at least %.0f", s.name, m->h(), s.ph - 200.f);
        CHECKV(m->h() >= s.minFrac * s.ph, "%s: the map is %.0f of %.0f high, wanted %.0f %%", s.name, m->h(), s.ph, s.minFrac * 100.f);
        CHECKV(std::fabs(m->y1 - s.ph) <= 1.f, "%s: the map ends at y %.0f, the page at %.0f", s.name, m->y1, s.ph);
        CHECKV(layers->y0 - fit->y1 <= 16.f, "%s: %.0f px between the toolbar row and the Layers row", s.name, layers->y0 - fit->y1);
        CHECKV(m->y0 - layers->y1 <= 16.f, "%s: %.0f px between the Layers row and the map", s.name, m->y0 - layers->y1);
        CHECKV(m->x1 >= s.pw - 1.f && m->w() >= s.pw - 330.f, "%s: the map is %.0f wide on a %.0f page", s.name, m->w(), s.pw);
        // B: closed by default
        CHECKV(find("Coverage").empty(), "%s: the Coverage tick shows with the options folded", s.name);
        CHECKV(find("Read position from GPS").empty(), "%s: the GPS key shows with the options folded", s.name);
        if (!opts) { ++si; continue; }
        // open the fold
        click(win, (opts->x0 + opts->x1) / 2, (opts->y0 + opts->y1) / 2);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        const auto mo = mapBox();
        const auto gpsKey = box("Read position from GPS");
        const auto lay2 = box("Layers");
        CHECKV(!find("Coverage").empty() && !find("Reset coverage").empty(), "%s: the option rows did not appear", s.name);
        CHECKV(gpsKey.has_value(), "%s: the GPS key did not appear", s.name);
        if (mo && gpsKey && lay2) {
            CHECKV(std::fabs(mo->y1 - s.ph) <= 1.f, "%s: open, the map ends at y %.0f of %.0f", s.name, mo->y1, s.ph);
            CHECKV(mo->h() < m->h() - 30.f && mo->h() > 100.f, "%s: open, the map is %.0f high (closed %.0f)", s.name, mo->h(), m->h());
            CHECKV(lay2->y0 - gpsKey->y1 <= 16.f, "%s: open, %.0f px between the last option row and the Layers row", s.name, lay2->y0 - gpsKey->y1);
        } else {
            CHECKV(false, "%s: open, an element is missing", s.name);
        }
        // close it again
        const auto opts2 = box("Map options");
        if (opts2) { click(win, (opts2->x0 + opts2->x1) / 2, (opts2->y0 + opts2->y1) / 2); }
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        const auto mc = mapBox();
        CHECKV(mc && std::fabs(mc->h() - closedMapH[si]) <= 1.f && find("Coverage").empty(), "%s: closed again, the map is %.0f high (was %.0f)", s.name, mc ? mc->h() : -1.f, closedMapH[si]);
        ++si;
    }

    // ---------------------------------------------------------------- C: the divider
    show(1240.f, 673.f);
    const auto div = [&]() { return box("Resize target list", Role::Slider); };
    const auto d0 = div();
    CHECKV(d0.has_value(), "the divider between the list and the map is not there");
    if (d0) {
        const auto m0 = mapBox();
        CHECKV(std::fabs(d0->x0 - 260.f) <= 1.f, "the list's default width: divider at x %.0f", d0->x0);
        CHECKV(m0 && std::fabs(m0->x0 - d0->x1) <= 1.f, "the map starts at the divider's right edge (%.0f vs %.0f)", m0 ? m0->x0 : -1.f, d0->x1);
        const float cx = (d0->x0 + d0->x1) / 2, cy = (d0->y0 + d0->y1) / 2;
        // one drag of 100 px to the right, in ten small moves
        press(win, cx, cy);
        for (int i = 1; i <= 10; ++i) { moveTo(win, cx + 10.f * static_cast<float>(i), cy); render(ui, 1600, 1600); }
        release(win, cx + 100.f, cy);
        render(ui, 1600, 1600);
        auto d1 = div();
        auto m1 = mapBox();
        CHECKV(d1 && std::fabs(d1->x0 - (d0->x0 + 100.f)) <= 1.f, "after +100 the divider is at %.1f (wanted %.1f): it must follow the pointer, not compound", d1 ? d1->x0 : -1.f, d0->x0 + 100.f);
        CHECKV(m0 && m1 && std::fabs((m1->x0 - m0->x0) - 100.f) <= 1.f && std::fabs((m0->w() - m1->w()) - 100.f) <= 1.f, "the map's left edge and width change by the divider's 100 px");
        // out and back to the press point: the list is where it began
        const float c1 = d1 ? (d1->x0 + d1->x1) / 2 : cx;
        press(win, c1, cy);
        for (int i = 1; i <= 8; ++i) { moveTo(win, c1 + 25.f * static_cast<float>(i), cy); render(ui, 1600, 1600); }
        for (int i = 7; i >= 0; --i) { moveTo(win, c1 + 25.f * static_cast<float>(i), cy); render(ui, 1600, 1600); }
        release(win, c1, cy);
        render(ui, 1600, 1600);
        d1 = div();
        CHECKV(d1 && std::fabs(d1->x0 - (d0->x0 + 100.f)) <= 1.f, "out 200 and back: the divider is at %.1f (wanted %.1f)", d1 ? d1->x0 : -1.f, d0->x0 + 100.f);
        // the limits: far right stops at half the page, far left at 0
        const float c2 = d1 ? (d1->x0 + d1->x1) / 2 : c1;
        press(win, c2, cy);
        moveTo(win, 1500.f, cy);
        render(ui, 1600, 1600);
        release(win, 1500.f, cy);
        render(ui, 1600, 1600);
        auto d2 = div();
        CHECKV(d2 && std::fabs(d2->x0 - 620.f) <= 1.f, "dragged far right the list stops at half the page (620): divider at %.1f", d2 ? d2->x0 : -1.f);
        const float c3 = d2 ? (d2->x0 + d2->x1) / 2 : c2;
        press(win, c3, cy);
        moveTo(win, -300.f, cy);
        render(ui, 1600, 1600);
        release(win, -300.f, cy);
        render(ui, 1600, 1600);
        auto d3 = div();
        auto m3 = mapBox();
        CHECKV(d3 && std::fabs(d3->x0) <= 1.f, "dragged far left the list is hidden (0): divider at %.1f", d3 ? d3->x0 : -1.f);
        CHECKV(m3 && m3->x0 <= 8.f && m3->w() >= 1240.f - 8.f, "with the list hidden the map takes the page (%.0f wide from %.0f)", m3 ? m3->w() : -1.f, m3 ? m3->x0 : -1.f);
        // a double-click puts it back to 260
        const float c4 = d3 ? (d3->x0 + d3->x1) / 2 : 3.f;
        click(win, c4, cy);
        click(win, c4, cy);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        auto d4 = div();
        CHECKV(d4 && std::fabs(d4->x0 - 260.f) <= 1.f, "a double-click resets the list to 260: divider at %.1f", d4 ? d4->x0 : -1.f);
    }

    // ---------------------------------------------------------------- E: the Columns menu, a press held across a republish
    {
        ui->set_torn_mode(false);
        std::vector<std::pair<std::string, std::string>> acts;
        ui->global<MapJEvents>().on_act([&](int, slint::SharedString op, slint::SharedString arg) { acts.emplace_back(std::string(op), std::string(arg)); });
        const auto choice = [](const char* key, const char* label, bool shown, bool locked) {
            MapColumnChoice c{};
            c.key = ss(key);
            c.label = ss(label);
            c.shown = shown || locked;
            c.locked = locked;
            c.can_up = !locked;
            c.can_down = true;
            return c;
        };
        // what the publisher makes at every tick: a NEW model for every list, and the cells' text changed (an aircraft moved)
        const auto publish = [&](int tick) {
            PageTab t = makePage();
            t.map.cols_open = true;
            t.map.col_choices = modelOf(std::vector<MapColumnChoice>{choice("callsign", "Callsign", true, true), choice("id", "ID", true, true), choice("altitude", "Altitude", false, false), choice("speed", "Speed", false, false)});
            TableRow r{};
            r.cells = modelOf(std::vector<slint::SharedString>{ss("FOXSDR" + std::to_string(tick)), ss("4D2025"), ss(std::to_string(1000 + tick) + " ft")});
            t.map.list_rows = modelOf(std::vector<TableRow>{r});
            return t;
        };
        const auto tickWith = [&](int tick, bool keep) {
            PageTab t = publish(tick);
            if (keep) { foxsdr::slinthost::keepPageModels(ui->get_page(), t); }   // the product's publishPages does exactly this before it sets the row
            ui->set_page(t);
            render(ui, 1600, 1600);
        };
        const auto tickBox = [&](const char* label) { return box(label, Role::Checkbox); };
        show(1240.f, 1373.f);
        tickWith(0, false);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        auto alt = tickBox("Altitude");
        CHECKV(alt.has_value(), "E: the Altitude tick of the Columns menu is not there");
        if (alt) {
            const float ax = (alt->x0 + alt->x1) / 2, ay = (alt->y0 + alt->y1) / 2;
            // the control: press and release with nothing published between (what a scripted click does)
            acts.clear();
            press(win, ax, ay);
            release(win, ax, ay);
            CHECKV(acts.size() == 1 && acts[0].first == "col-show" && acts[0].second == "altitude:1", "E: a plain press and release on the Altitude tick gave %zu events (wanted col-show altitude:1)", acts.size());
            // the hand: press, three publishes at 33 ms while the button is down, release
            for (int variant = 0; variant < 2; ++variant) {
                const bool keep = variant == 0;
                tickWith(10, false);   // start each from a page the window holds
                alt = tickBox("Altitude");
                if (!alt) { CHECKV(false, "E: the Altitude tick went away"); continue; }
                acts.clear();
                press(win, (alt->x0 + alt->x1) / 2, (alt->y0 + alt->y1) / 2);
                for (int k = 1; k <= 3; ++k) { tickWith(10 + k, keep); }
                release(win, (alt->x0 + alt->x1) / 2, (alt->y0 + alt->y1) / 2);
                render(ui, 1600, 1600);
                const std::size_t got = acts.size();
                std::printf("  E: Altitude tick, press, 3 publishes (%s), release: %zu events\n", keep ? "kept as the product does" : "NOT kept", got);
                if (keep) { CHECKV(got == 1 && acts[0].first == "col-show" && acts[0].second == "altitude:1", "E: the press held across three publishes gave %zu events (wanted one col-show altitude:1): the Columns menu's rows were rebuilt under the press", got); }
            }
        }
        ui->set_page(makePage());
        ui->global<MapJEvents>().on_act([](int, slint::SharedString, slint::SharedString) {});
    }

    // ---------------------------------------------------------------- D: torn off
    float evW = -1, evH = -1;
    int evN = 0;
    ui->global<KitEvents>().on_page_map_resized([&](int, float w, float h) { evW = w; evH = h; ++evN; });
    ui->set_torn_mode(true);
    const float tx = 40.f, ty = 40.f;
    for (const float tw : {700.f, 1000.f}) {
        const float th = tw == 700.f ? 500.f : 700.f;
        ui->set_torn_w(tw);
        ui->set_torn_h(th);
        render(ui, 1600, 1600);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        const auto m = mapBox();
        CHECKV(m.has_value(), "torn %.0f: the map is not there", tw);
        if (!m) { continue; }
        std::printf("  torn %.0f x %.0f: map at (%.0f, %.0f) %.0f x %.0f\n", tw, th, m->x0, m->y0, m->w(), m->h());
        CHECKV(std::fabs(m->x1 - (tx + tw - 1.f)) <= 2.f && std::fabs(m->y1 - (ty + th - 1.f)) <= 2.f, "torn %.0f: the map ends at (%.0f, %.0f), the window's content at (%.0f, %.0f)", tw, m->x1, m->y1, tx + tw - 1.f, ty + th - 1.f);
        CHECKV(m->h() >= 0.6f * th, "torn %.0f: the map is %.0f of %.0f high", tw, m->h(), th);
        // the right edge, 3 px inside it, pulled 100 px; the bottom edge pulled 80 px
        const float ey = ty + th / 2.f;
        press(win, tx + tw - 3.f, ey);
        moveTo(win, tx + tw - 3.f + 100.f, ey);
        render(ui, 1600, 1600);
        release(win, tx + tw - 3.f + 100.f, ey);
        render(ui, 1600, 1600);
        CHECKV(std::fabs(ui->get_torn_w() - (tw + 100.f)) <= 1.f && std::fabs(ui->get_torn_h() - th) <= 1.f, "torn %.0f: the right edge gave %.0f x %.0f, wanted %.0f x %.0f", tw, ui->get_torn_w(), ui->get_torn_h(), tw + 100.f, th);
        const float nw = ui->get_torn_w();
        press(win, tx + nw / 2.f, ty + th - 3.f);
        moveTo(win, tx + nw / 2.f, ty + th - 3.f + 80.f);
        render(ui, 1600, 1600);
        release(win, tx + nw / 2.f, ty + th - 3.f + 80.f);
        render(ui, 1600, 1600);
        settle(milliseconds(30));
        render(ui, 1600, 1600);
        CHECKV(std::fabs(ui->get_torn_h() - (th + 80.f)) <= 1.f && std::fabs(ui->get_torn_w() - nw) <= 1.f, "torn %.0f: the bottom edge gave %.0f x %.0f, wanted %.0f x %.0f", tw, ui->get_torn_w(), ui->get_torn_h(), nw, th + 80.f);
        const auto m2 = mapBox();
        CHECKV(m2 && std::fabs(m2->x1 - (tx + ui->get_torn_w() - 1.f)) <= 2.f && std::fabs(m2->y1 - (ty + ui->get_torn_h() - 1.f)) <= 2.f, "torn %.0f: after the edges the map ends at (%.0f, %.0f)", tw, m2 ? m2->x1 : -1.f, m2 ? m2->y1 : -1.f);
        CHECKV(m2 && evN > 0 && std::fabs(evW - m2->w()) <= 1.f && std::fabs(evH - m2->h()) <= 1.f, "torn %.0f: the kit was told the pane is %.0f x %.0f (it is %.0f x %.0f)", tw, evW, evH, m2 ? m2->w() : -1.f, m2 ? m2->h() : -1.f);
    }
    // THE LEGEND AND THE CHART'S NAME ON A NARROW MAP (0.99.122, UT1 11): the satellites' altitude legend was drawn over the box that names the chart. The legend's title is written once, the two
    // never overlap, and on a wide map the legend stays where it was, 10 px from the top.
    {
        PageTab t = makePage();
        t.map.chart_lines = modelOf(std::vector<slint::SharedString>{ss("EQUIRECTANGULAR - WGS 84"), ss("NATURAL EARTH 1:110m COASTLINE")});
        LegendRow head{}, row{};
        head.label = ss("ORBITAL ALTITUDE - km");
        head.heading = true;
        row.label = ss("850-1200 km");
        t.map.legend = modelOf(std::vector<LegendRow>{head, row, row, row, row, row});
        ui->set_page(t);
        ui->set_torn_mode(true);   // the specimen's window that really resizes the page
        float wideTop = -1.f, narrowest = 1.0e9f;
        for (const float pw : {1500.f, 900.f, 760.f, 680.f, 620.f, 560.f}) {
            ui->set_torn_w(pw);
            ui->set_torn_h(700.f);
            render(ui, 1600, 1600);
            settle(milliseconds(30));
            render(ui, 1600, 1600);
            if (pw == 560.f) { render(ui, 1600, 1600).savePng(shotDir() + "map-legend-narrow.png"); }
            const auto title = find("ORBITAL ALTITUDE - km", Role::Text);
            CHECKV(title.size() == 1, "%.0f wide: the legend's title is written %zu times", pw, title.size());
            const auto legend = box("Legend", Role::List);
            const auto chart = box("NATURAL EARTH 1:110m COASTLINE", Role::Text);
            CHECKV(legend && chart, "%.0f wide: the legend or the chart's name was not found", pw);
            if (!legend || !chart) { continue; }
            const bool apart = chart->x1 + 7.f <= legend->x0 || legend->x1 <= chart->x0 - 7.f || chart->y1 + 7.f <= legend->y0 || legend->y1 <= chart->y0 - 7.f;
            CHECKV(apart, "%.0f wide: the legend (%.0f..%.0f, from y %.0f) is over the chart's name (%.0f..%.0f, to y %.0f)", pw, legend->x0, legend->x1, legend->y0, chart->x0, chart->x1, chart->y1);
            { const auto mm = mapBox(); if (mm) { narrowest = std::min(narrowest, mm->w()); std::printf("  legend: page %.0f, map %.0f wide, legend %.0f..%.0f from y %.0f, chart's name %.0f..%.0f to y %.0f\n", pw, mm->w(), legend->x0, legend->x1, legend->y0, chart->x0, chart->x1, chart->y1); } }
            const auto m = mapBox();
            if (pw == 1500.f && m) { wideTop = legend->y0 - m->y0; }
        }
        CHECKV(std::fabs(wideTop - 10.f) <= 1.5f, "on a wide map the legend starts %.1f px down, not 10", wideTop);
        CHECKV(narrowest < 320.f, "the narrowest map tried was %.0f wide: the case was not reached", narrowest);
        ui->set_torn_mode(false);
    }
    // ---------------------------------------------------------------- the toolbar on a narrow map (0.99.122): "On screen only" is never squeezed (its label wrapped into a column, the row
    // grew, and narrower still the box was drawn under "Map options"): it is whole in the row, or folded into "Map options"; no two keys or ticks overlap; no empty stretch between the rows.
    {
        ui->set_page(makePage());
        ui->set_torn_mode(true);
        struct Lang { const char* code; const char* options; const char* rx; const char* layers; const char* map; };
        const Lang langs[] = {{"", "Map options", "Set RX here", "Layers", "Map"}, {"de", "Karteneinstellungen", "RX hierher setzen", "Ebenen", "Karte"}};
        for (const auto& lang : langs) {
            CHECK(slint::select_bundled_translation(lang.code));
            {
                PageTab g = makePage();
                if (*lang.code) { g.map.j.units = ss("Einheiten: Automatisch"); }
                ui->set_page(g);
            }
            for (const float pw : {420.f, 560.f, 700.f, 1024.f}) {
                if (pw < 500.f && *lang.code) { continue; }   // below the sizes asked for: German's keys alone no longer fit there; the English case is the folding itself
                const std::string at = std::string(*lang.code ? lang.code : "en") + " " + std::to_string(static_cast<int>(pw));
                ui->set_torn_w(pw);
                ui->set_torn_h(700.f);
                render(ui, 1600, 1600);
                settle(milliseconds(30));
                render(ui, 1600, 1600).savePng(shotDir() + "map-toolbar-" + (*lang.code ? lang.code : "en") + "-" + std::to_string(static_cast<int>(pw)) + ".png");
                const auto m = box(lang.map, Role::Image);
                CHECKV(m.has_value(), "%s: the map is not there", at.c_str());
                if (!m) { continue; }
                // every key and tick above the map
                const auto gather = [&]() {
                    std::vector<std::pair<std::string, Box>> out;
                    const auto mm = box(lang.map, Role::Image);
                    slint::testing::ElementHandle::visit_elements(ui, [&](const slint::testing::ElementHandle& e) {
                        const auto role = e.accessible_role();
                        if (!role || (*role != Role::Button && *role != Role::Checkbox)) { return; }
                        const auto p = e.absolute_position();
                        const auto s = e.size();
                        if (s.width <= 0.f && *role != Role::Checkbox) { return; }
                        if (!mm || p.y >= mm->y0 - 1.f) { return; }
                        const auto label = e.accessible_label();
                        out.emplace_back(std::string(*role == Role::Checkbox ? "tick " : "key ") + (label ? std::string(*label) : std::string()), Box{p.x, p.y, p.x + s.width, p.y + s.height});
                    });
                    return out;
                };
                const auto check = [&](const std::vector<std::pair<std::string, Box>>& all, const char* when) {
                    for (std::size_t i = 0; i < all.size(); ++i) {
                        const Box& a = all[i].second;
                        if (all[i].first.rfind("tick ", 0) == 0) {
                            CHECKV(a.w() >= 60.f && a.h() <= 22.f, "%s %s: %s is squeezed to %.0f x %.0f", at.c_str(), when, all[i].first.c_str(), a.w(), a.h());
                        }
                        for (std::size_t j = i + 1; j < all.size(); ++j) {
                            const Box& b = all[j].second;
                            const bool over = std::min(a.x1, b.x1) - std::max(a.x0, b.x0) > 0.5f && std::min(a.y1, b.y1) - std::max(a.y0, b.y0) > 0.5f;
                            CHECKV(!over, "%s %s: %s (%.0f..%.0f) lies over %s (%.0f..%.0f)", at.c_str(), when, all[i].first.c_str(), a.x0, a.x1, all[j].first.c_str(), b.x0, b.x1);
                        }
                    }
                };
                const auto closed = gather();
                check(closed, "closed");
                for (const auto& c : closed) { CHECKV(c.second.x1 <= m->x1 + 1.f, "%s: %s ends at %.0f, past the page's edge %.0f", at.c_str(), c.first.c_str(), c.second.x1, m->x1); }
                const auto rx = box(lang.rx, Role::Button), layers = box(lang.layers, Role::Button), opts = box(lang.options, Role::Button);
                CHECKV(rx && layers && opts, "%s: a key of the toolbar is not there", at.c_str());
                if (!rx || !layers || !opts) { continue; }
                CHECKV(layers->y0 - rx->y1 <= 16.f, "%s: %.0f px of nothing between the first and second rows of keys", at.c_str(), layers->y0 - rx->y1);
                CHECKV(opts->x1 <= m->x1 + 1.f, "%s: Map options ends at %.0f, past the page's edge %.0f", at.c_str(), opts->x1, m->x1);
                const auto ticks = [](const std::vector<std::pair<std::string, Box>>& all) { return std::count_if(all.begin(), all.end(), [](const auto& c) { return c.first.rfind("tick ", 0) == 0; }); };
                if (pw >= 700.f) { CHECKV(ticks(closed) == 1, "%s: On screen only left the row where there is room (%d ticks)", at.c_str(), static_cast<int>(ticks(closed))); }
                if (pw <= 420.f) { CHECKV(ticks(closed) == 0, "%s: On screen only did not fold into Map options", at.c_str()); }
                if (ticks(closed) == 0) {
                    find(lang.options, Role::Button).at(0).invoke_accessible_default_action();
                    render(ui, 1600, 1600);
                    settle(milliseconds(30));
                    render(ui, 1600, 1600);
                    const auto opened = gather();
                    bool there = false;
                    for (const auto& c : opened) {
                        if (c.first == std::string("tick ") + (*lang.code ? "Nur auf dem Bildschirm" : "On screen only")) {
                            there = true;
                            CHECKV(c.second.w() >= 60.f && c.second.h() <= 22.f, "%s: folded, On screen only is %.0f x %.0f", at.c_str(), c.second.w(), c.second.h());
                        }
                    }
                    CHECKV(there, "%s: folded, On screen only is not in Map options either", at.c_str());
                    find(lang.options, Role::Button).at(0).invoke_accessible_default_action();
                    render(ui, 1600, 1600);
                    settle(milliseconds(30));
                }
            }
        }
        CHECK(slint::select_bundled_translation(""));
        ui->set_torn_mode(false);
    }

    // THE EMPTY LIST IN A LOW PAGE (0.99.122, UT1): "No targets. ..." was cut after its first line by the note under the list. The sentence is whole wherever the list's row can hold it;
    // the note gives way, and is back where there is room for both.
    {
        ui->set_torn_mode(false);
        PageTab t = makePage();
        t.map.list_footnote = ss("Distance and bearing need the RX position above.");
        t.map.list_rows = modelOf(std::vector<TableRow>{});
        t.map.list_columns = modelOf(std::vector<slint::SharedString>{ss("CALLSIGN"), ss("ID"), ss("NOTE")});
        t.map.list_widths = modelOf(std::vector<float>{100.f, 90.f, 60.f});
        ui->set_page(t);
        const std::string sentence = "No targets. Decoded aircraft, ships and stations appear here.";
        int without = 0, with = 0;
        for (float ph = 130.f; ph <= 460.f; ph += 5.f) {
            show(664.f, ph);
            const auto map = find("Map");
            const auto words = find(sentence, Role::Text);
            const auto note = find("Distance and bearing need the RX position above.", Role::Text);
            if (map.empty() || map[0].size().height < 90.f) { continue; }
            const float rowBottom = map[0].absolute_position().y + map[0].size().height;
            CHECKV(words.size() == 1, "low page %.0f: the empty sentence is there %d times", ph, static_cast<int>(words.size()));
            if (words.empty()) { continue; }
            const float bottom = words[0].absolute_position().y + words[0].size().height;
            const float limit = note.empty() ? rowBottom : note[0].absolute_position().y;
            CHECKV(bottom <= limit + 0.5f, "low page %.0f (row %.0f high): the sentence ends at %.0f, past %s at %.0f", ph, map[0].size().height, bottom, note.empty() ? "the row's end" : "the note", limit);
            (note.empty() ? without : with) += 1;
        }
        CHECKV(without > 0 && with > 0, "low page: the note gave way %d times and stayed %d times", without, with);
    }

    // THE TOOLBAR'S TWO GREY NOTES end in dots in a narrow window: resting the pointer on one gives the whole sentence in a tip.
    {
        PageTab t = makePage();
        t.map.rx_text = ss("no receiver position: Set RX here, then click the map");
        t.map.j.cache_text = ss("16 map tiles are kept on disk (1.2 MB).");
        ui->set_page(t);
        show(664.f, 600.f);
        for (const char* note : {"no receiver position: Set RX here, then click the map", "16 map tiles are kept on disk (1.2 MB)."}) {
            const auto at = find(note, Role::Text);
            CHECKV(at.size() == 1, "note tip: '%s' is there %d times before the pointer rests", note, static_cast<int>(at.size()));
            if (at.empty()) { continue; }
            const auto p = at[0].absolute_position();
            const auto sz = at[0].size();
            win.dispatch_pointer_move_event(slint::LogicalPosition({p.x + 4.f, p.y + sz.height / 2.f}));
            for (int i = 0; i < 12; ++i) { settle(milliseconds(100)); render(ui, 1600, 1600); }
            CHECKV(find(note, Role::Text).size() == 2, "note tip: '%s' has no tip", note);
            win.dispatch_pointer_move_event(slint::LogicalPosition({1500.f, 1500.f}));
            for (int i = 0; i < 4; ++i) { settle(milliseconds(100)); render(ui, 1600, 1600); }
        }
    }

    return testSummary("test_slint_map_page");
}
