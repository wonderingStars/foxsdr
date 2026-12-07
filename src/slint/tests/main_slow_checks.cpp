// THE SLOW-RADIO STRIP ON THE REAL WINDOW (0.99.119; owner, 7 Dec 2026: "a permanent strip, which costs 32 pixels per row on every page"). The "<radio> is slow to respond." rows used to be an overlay
// drawn over the bottom of the page; they are now a strip of the layout. Run as `test_slint_main_screen --slow` (main.slint can be compiled once per directory), the ctest test_slint_main_slow:
//
//   (a) with no row the window is what it is without the strip: rows set and cleared give the same frame, pixel for pixel;
//   (b) with 1, 2 and 3 rows, on the receiver, the map and the five banks, with and without the running plugins' strip: each row is 32 px, the rows end where the status bar (or the running
//       strip) begins, the sections panel and the page end where the rows begin, the map's zoom-out key moves up by 32 px a row and is clicked at its own place, and the rail, the running strip
//       and the status bar do not change by one pixel;
//   (c) each row keeps its keys: Keep waiting, Cancel and, for an SDRplay radio, the service restart, in that order, inside the row, each reaching the callback with the radio, choice and serial;
//   (d) German and French at 1024 and 1280 px, and a very long radio name: the sentence is cut inside the row and every key stays whole in the window;
//   (e) Side by side and 2 x 2 with a pane's 3D SURFACE on: the panes end where the rows begin.
//
// Pictures: with FOXSDR_H_PICTURES set to a folder the run saves its frames there (made-up data only). Run on the old layout and the new, the "rows0" files are the before / after pair of (a).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "main.h"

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
#include <tuple>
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

constexpr float kRow = 32.f;       // a row of the strip
constexpr float kStatus = 28.f;    // the status bar (Theme.status-h)
constexpr float kRunning = 28.f;   // the running plugins' strip
constexpr float kFoot = 44.f;      // the sections panel's foot, under its scrolling list

using Ui = slint::ComponentHandle<MainWindow>;

slint::SharedString ss(const std::string& s) { return slint::SharedString(s.c_str()); }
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
bool near1(float a, float b) { return std::fabs(a - b) < 0.5f; }

// Elements with an accessible label, a text element or a button as asked, top to bottom.
std::vector<Box> boxes(const Ui& ui, const std::string& label, bool text) {
    std::vector<Box> out;
    for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
        if ((e.accessible_role() == Role::Text) == text) { out.push_back(boxOf(e)); }
    }
    std::sort(out.begin(), out.end(), [](const Box& a, const Box& b) { return a.y0 < b.y0; });
    return out;
}
std::vector<Box> ofType(const Ui& ui, const char* type) {
    std::vector<Box> out;
    for (const auto& e : Eh::find_by_element_type_name(ui, type)) { out.push_back(boxOf(e)); }
    return out;
}
float bottomOf(const std::vector<Box>& v) {
    float y = -1.f;
    for (const Box& b : v) { y = std::max(y, b.y1); }
    return y;
}

bool sameRegion(const Frame& a, const Frame& b, int x0, int x1, int y0, int y1) {
    if (a.width != b.width || a.height != b.height) { return false; }
    for (int y = std::max(0, y0); y < y1 && y < static_cast<int>(a.height); ++y) {
        for (int x = std::max(0, x0); x < x1 && x < static_cast<int>(a.width); ++x) {
            const auto& p = a.px[static_cast<std::size_t>(y) * a.width + static_cast<std::size_t>(x)];
            const auto& q = b.px[static_cast<std::size_t>(y) * b.width + static_cast<std::size_t>(x)];
            if (p.r != q.r || p.g != q.g || p.b != q.b) { return false; }
        }
    }
    return true;
}

SlowRadioRow slowRow(int radio, const std::string& name, bool sdrplay, bool restarting = false) {
    SlowRadioRow r{};
    r.radio = radio;
    r.name = ss(name);
    r.sdrplay = sdrplay;
    r.serial = 100 + radio;
    r.restarting = restarting;
    return r;
}
// n rows as the host publishes them: radio 1 is the SDRplay one.
void setRows(const Ui& ui, int n, const std::string& first = "SDRplay RSPduo") {
    std::vector<SlowRadioRow> rows;
    for (int i = 1; i <= n; ++i) { rows.push_back(slowRow(i, i == 1 ? first : "Radio " + std::to_string(i), i == 1)); }
    ui->set_slow_radios(modelOf(std::move(rows)));
}
std::string sentence(int radio) { return "The " + (radio == 1 ? std::string("SDRplay RSPduo") : "Radio " + std::to_string(radio)) + " is slow to respond."; }

void dress(const Ui& ui) {
    ui->set_version(ss("0.99.119"));
    ui->set_running(true);
    ui->set_tuned_text(ss("145.500000 MHz"));
    ui->set_digits(modelOf<int>({0, 1, 4, 5, 5, 0, 0, 0, 0, 0}));
    ui->set_leading_zeros(1);
    std::vector<SectionRow> rows;
    const char* names[8] = {"Patch", "Source", "Radio", "Audio filters", "Sinks", "Transmit", "Recorder", "Frequency correction"};
    for (int i = 0; i < 8; ++i) { rows.push_back({ss(names[i]), ss("--"), ChipTone::Neutral, i == 2, LampState::Off, false}); }
    ui->set_sections(modelOf(std::move(rows)));
    std::vector<StatusCard> cards;
    cards.push_back({ss("RECEIVER"), ss("RUNNING"), ss("detail"), ChipTone::Neutral, LampState::Green, true, modelOf<slint::SharedString>({ss("detail")})});
    ui->set_status(modelOf(std::move(cards)));
    ui->global<LaneC>().set_clock_text(ss("12:34:56 UTC"));
}

PageTab mapPage() {
    PageTab t{};
    t.id = ss("adsb-map");
    t.kind = 5;
    t.title = ss("ADS-B map");
    t.presets = modelOf(std::vector<PresetKeyModel>{});
    t.map.targets = modelOf(std::vector<MapTarget>{});
    t.map.legend = modelOf(std::vector<LegendRow>{});
    t.map.list_columns = modelOf(std::vector<slint::SharedString>{ss("CALLSIGN"), ss("ID")});
    t.map.list_rows = modelOf(std::vector<TableRow>{});
    t.map.list_widths = modelOf(std::vector<float>{100.f, 90.f});
    t.map.count_text = ss("1 target");
    t.map.rx_text = ss("no receiver position");
    t.map.sort_label = ss("Callsign");
    t.map.zoom_in = true;
    t.map.zoom_out = true;
    t.map.j.units = ss("Units: Automatic");
    t.map.j.cache_text = ss("No map tiles are kept on disk.");
    t.map.j.layers = modelOf(std::vector<LayerRow>{});
    t.map.j.grid_labels = modelOf(std::vector<GridLabel>{});
    return t;
}

slint::Image solid(std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    slint::SharedPixelBuffer<slint::Rgba8Pixel> buf(64, 32);
    for (auto* p = buf.begin(); p != buf.end(); ++p) { *p = slint::Rgba8Pixel{r, g, b, 255}; }
    return slint::Image(buf);
}
RadioPaneData paneData(int radio) {
    const std::string n = std::to_string(radio);
    RadioPaneData d{};
    d.radio = radio;
    d.prefix = ss("Radio " + n);
    d.select_label = ss("Select Radio " + n);
    d.stop_label = ss("Stop Radio " + n);
    d.spectrum_label = ss("Radio " + n + " spectrum");
    d.waterfall_label = ss("Radio " + n + " waterfall");
    d.resize_label = ss("Resize Radio " + n);
    d.device = ss("Made-up radio " + n);
    d.frequency = ss("145.500000 MHz");
    d.mode = ss("NFM");
    d.running = true;
    d.gain = ss("32 dB"); d.squelch = ss("-60 dB"); d.volume = ss("70%"); d.rate = ss("2.400 MS/s");
    d.trace = solid(255, 0, 255);
    d.picture = solid(0, 0, 255);
    d.axis_unit = ss("MHz");
    d.freq_ticks = modelOf(std::vector<AxisTick>{});
    d.db_ticks = modelOf(std::vector<DbTick>{});
    d.age_ticks = modelOf(std::vector<AgeTick>{});
    d.bands = modelOf(std::vector<BandSegment>{});
    d.bookmarks = modelOf(std::vector<BookmarkMark>{});
    d.marks = modelOf(std::vector<PluginMark>{});
    d.wf_marks = modelOf(std::vector<PluginMark>{});
    d.airband_channels = modelOf(std::vector<AirbandChannel>{});
    d.markers = modelOf(std::vector<UserMarker>{});
    d.wf_gap_pos = -1;
    d.wf_rail_pos = -1;
    d.cursor_pos = -1;
    return d;
}

}  // namespace

// ============================================================================================================================================================================
int runSlowStripChecks() {
    std::printf("test_slint_main_slow: the slow-radio rows are a strip of the layout and cover nothing\n");
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    dress(ui);
    ui->set_pages(modelOf(std::vector<PageTab>{mapPage()}));
    int zoomOut = 0;
    std::vector<std::tuple<int, int, int>> chosen;
    ui->on_slow_radio_choice([&](int radio, int what, int serial) { chosen.emplace_back(radio, what, serial); });
    ui->global<KitEvents>().on_page_map_zoom_key([&](int, int d) { if (d < 0) { ++zoomOut; } });
    const char* picDir = std::getenv("FOXSDR_H_PICTURES");

    struct Size { std::uint32_t w, h; };
    const Size sizes[] = {{1024, 640}, {1280, 720}, {1600, 900}, {1920, 1080}};
    struct Page { const char* name; int bank; int view; };
    const Page pages[] = {{"receiver", 0, 0}, {"map", 0, 3}, {"decode", 1, 0}, {"tools", 2, 0}, {"extend", 3, 0}, {"system", 4, 0}};

    Size at{1024, 640};
    const auto frame = [&] {
        ui->set_win_w(static_cast<float>(at.w)); ui->set_win_h(static_cast<float>(at.h));
        render(ui, at.w, at.h);
        moveTo(ui->window(), 200.f, 4.f);   // the pointer rests on the title bar for every frame: a key left hovered by the last click would change a picture
        settle();
        return render(ui, at.w, at.h);
    };
    const auto save = [&](const Frame& f, const std::string& name) {
        if (picDir) { f.savePng(std::string(picDir) + "/" + std::to_string(at.w) + "x" + std::to_string(at.h) + "-" + name + ".png"); }
    };

    for (const Size& sz : sizes) {
        at = sz;
        const float W = static_cast<float>(sz.w), H = static_cast<float>(sz.h);
        const bool pictured = sz.w == 1024 || sz.w == 1600;
        for (const bool running : {false, true}) {
            ui->set_running_strip_shown(running);
            const float floor = H - kStatus - (running ? kRunning : 0.f);   // where the rows end
            for (const Page& pg : pages) {
                ui->set_bank_index(pg.bank);
                ui->set_view_index(pg.view);
                const std::string tag = std::string(pg.name) + (running ? "-running" : "");
                setRows(ui, 0);
                const Frame base = frame();
                if (pictured) { save(base, tag + "-rows0"); }
                const auto repBase = boxes(ui, "Report a bug / dislike", false);
                const auto clockBase = boxes(ui, "Clock", false);
                const auto zoomBase = boxes(ui, "Zoom out", false);
                CHECKV(repBase.size() == 1 && clockBase.size() == 1, "%ux%u %s: the status bar's keys are not found", sz.w, sz.h, tag.c_str());
                CHECKV(pg.view != 3 || zoomBase.size() == 1, "%ux%u %s: the map's Zoom out key is not found", sz.w, sz.h, tag.c_str());

                for (int n = 1; n <= 3; ++n) {
                    const float top = floor - kRow * static_cast<float>(n);   // where the rows begin
                    setRows(ui, n);
                    const Frame f = frame();
                    if (pictured) { save(f, tag + "-rows" + std::to_string(n)); }
                    float railW = 0.f;
                    for (int i = 1; i <= n; ++i) {
                        const auto r = boxes(ui, sentence(i), true);
                        CHECKV(r.size() == 1, "%ux%u %s, %d rows: row %d is not found", sz.w, sz.h, tag.c_str(), n, i);
                        if (r.size() != 1) { continue; }
                        railW = r[0].x0;
                        CHECKV(near1(r[0].h(), kRow) && near1(r[0].y0, top + kRow * static_cast<float>(i - 1)) && near1(r[0].x1, W),
                               "%ux%u %s, %d rows: row %d is at x %.0f..%.0f y %.0f..%.0f, wanted 32 px from y %.0f", sz.w, sz.h, tag.c_str(), n, i, r[0].x0, r[0].x1, r[0].y0, r[0].y1, top + kRow * static_cast<float>(i - 1));
                    }
                    CHECKV(railW > 20.f && railW < 200.f, "%ux%u %s, %d rows: the strip starts at x %.0f, not beside the rail", sz.w, sz.h, tag.c_str(), n, railW);
                    // the sections panel: its list ends a foot above the rows
                    const auto tp = ui->get_tour_panel();
                    CHECKV(near1(tp.y + tp.h + kFoot, top), "%ux%u %s, %d rows: the panel's list ends at y %.0f and its foot at %.0f; the rows begin at %.0f", sz.w, sz.h, tag.c_str(), n, tp.y + tp.h, tp.y + tp.h + kFoot, top);
                    // the page: its bottom is where the rows begin
                    const float bottom = bottomOf(ofType(ui, pg.view == 3 ? "PageBody" : "WaterfallView"));
                    CHECKV(near1(bottom, top), "%ux%u %s, %d rows: the page ends at y %.0f; the rows begin at %.0f", sz.w, sz.h, tag.c_str(), n, bottom, top);
                    // the rail, the running strip and the status bar do not change
                    CHECKV(sameRegion(base, f, 0, static_cast<int>(railW), 0, static_cast<int>(H)), "%ux%u %s, %d rows: the icon rail changed", sz.w, sz.h, tag.c_str(), n);
                    CHECKV(sameRegion(base, f, 0, static_cast<int>(W), static_cast<int>(floor), static_cast<int>(H)), "%ux%u %s, %d rows: what lies under the rows changed", sz.w, sz.h, tag.c_str(), n);
                    const auto rep = boxes(ui, "Report a bug / dislike", false);
                    const auto clk = boxes(ui, "Clock", false);
                    CHECKV(rep.size() == 1 && clk.size() == 1 && repBase.size() == 1 && clockBase.size() == 1 && near1(rep[0].y0, repBase[0].y0) && near1(clk[0].x0, clockBase[0].x0),
                           "%ux%u %s, %d rows: the status bar's keys moved", sz.w, sz.h, tag.c_str(), n);
                    if (pg.view == 3 && zoomBase.size() == 1) {
                        const auto z = boxes(ui, "Zoom out", false);
                        CHECKV(z.size() == 1 && near1(z[0].y0, zoomBase[0].y0 - kRow * static_cast<float>(n)) && z[0].y1 <= top + 0.5f,
                               "%ux%u %s, %d rows: the zoom-out key ends at y %.0f (was %.0f); the rows begin at %.0f", sz.w, sz.h, tag.c_str(), n, z.empty() ? -1.f : z[0].y1, zoomBase[0].y1, top);
                        if (z.size() == 1) {
                            zoomOut = 0;
                            click(ui->window(), z[0].cx(), z[0].cy());
                            CHECKV(zoomOut == 1, "%ux%u %s, %d rows: a click at the zoom-out key gave %d zoom calls", sz.w, sz.h, tag.c_str(), n, zoomOut);
                        }
                    }
                }
                setRows(ui, 0);
                const Frame after = frame();
                CHECKV(sameRegion(base, after, 0, static_cast<int>(W), 0, static_cast<int>(H)), "%ux%u %s: with the rows gone the window is not what it was", sz.w, sz.h, tag.c_str());
            }
        }

        // ---- (c) the keys of three rows ----
        ui->set_running_strip_shown(false);
        ui->set_bank_index(0);
        ui->set_view_index(0);
        setRows(ui, 3);
        frame();
        const float top = H - kStatus - 3 * kRow;
        const auto inStrip = [&](std::vector<Box> v) {
            v.erase(std::remove_if(v.begin(), v.end(), [&](const Box& b) { return b.cy() < top || b.cy() > H - kStatus; }), v.end());
            return v;
        };
        const auto keep = inStrip(boxes(ui, "Keep waiting", false));
        const auto cancel = inStrip(boxes(ui, "Cancel", false));
        const auto restart = inStrip(boxes(ui, "Restart the SDRplay service (Windows may ask for admin)", false));
        CHECKV(keep.size() == 3 && cancel.size() == 3 && restart.size() == 1, "%ux%u: %zu Keep waiting, %zu Cancel, %zu restart keys in the strip (wanted 3, 3, 1)", sz.w, sz.h, keep.size(), cancel.size(), restart.size());
        if (keep.size() == 3 && cancel.size() == 3 && restart.size() == 1) {
            const auto press = [&](const Box& b, int radio, int what) {
                chosen.clear();
                click(ui->window(), b.cx(), b.cy());
                CHECKV(chosen.size() == 1 && chosen[0] == std::make_tuple(radio, what, 100 + radio), "%ux%u: the key of radio %d, choice %d, gave %zu calls", sz.w, sz.h, radio, what, chosen.size());
            };
            for (int i = 0; i < 3; ++i) {
                const float rowTop = top + kRow * static_cast<float>(i);
                for (const Box* b : {&keep[i], &cancel[i]}) { CHECKV(b->y0 >= rowTop - 0.5f && b->y1 <= rowTop + kRow + 0.5f && b->x1 <= W + 0.5f, "%ux%u: a key of row %d is not inside it", sz.w, sz.h, i + 1); }
                CHECKV(keep[i].x1 <= cancel[i].x0 + 0.5f, "%ux%u: row %d's Cancel is not after Keep waiting", sz.w, sz.h, i + 1);
                press(keep[i], i + 1, 1);
                press(cancel[i], i + 1, 2);
            }
            CHECKV(cancel[0].x1 <= restart[0].x0 + 0.5f && restart[0].y0 >= top - 0.5f && restart[0].y1 <= top + kRow + 0.5f && restart[0].x1 <= W + 0.5f, "%ux%u: the restart key is not row 1's last key", sz.w, sz.h);
            press(restart[0], 1, 3);
            // while the service is being restarted the key takes no press
            ui->set_slow_radios(modelOf(std::vector<SlowRadioRow>{slowRow(1, "SDRplay RSPduo", true, true)}));
            frame();
            const auto greyed = boxes(ui, "Restart the SDRplay service (Windows may ask for admin)", false);
            chosen.clear();
            if (greyed.size() == 1) { click(ui->window(), greyed[0].cx(), greyed[0].cy()); }
            CHECKV(greyed.size() == 1 && chosen.empty(), "%ux%u: the restart key of a restarting row gave %zu calls", sz.w, sz.h, chosen.size());
        }
        setRows(ui, 0);
    }

    // ---- (e) Side by side and 2 x 2, radio 1's pane on the 3D SURFACE ----
    {
        auto& wm = ui->global<WorkspaceModel>();
        std::vector<WorkspaceCell> cells;
        for (int i = 1; i <= 8; ++i) {
            WorkspaceCell c{};
            c.occupied = i <= 4;
            c.label = ss("Radio " + std::to_string(i));
            c.pane = paneData(i);
            cells.push_back(c);
        }
        std::vector<PaneWf3d> surfaces(8);
        for (auto& s : surfaces) { s.picture = solid(0, 120, 0); s.labels = modelOf(std::vector<Scene3DLabel>{}); s.zoom = 1.f; }
        surfaces[0].on = true;
        std::vector<MixRow> mix;
        for (int i = 1; i <= 4; ++i) { MixRow m{}; m.radio = i; m.name = ss("Radio " + std::to_string(i)); mix.push_back(m); }
        wm.set_cells(modelOf(std::move(cells)));
        wm.set_wf3d(modelOf(std::move(surfaces)));
        wm.set_mix(modelOf(std::move(mix)));
        wm.set_radio_count(4);
        ui->set_bank_index(0);
        ui->set_view_index(0);
        ui->set_running_strip_shown(true);
        for (const Size& sz : {Size{1280, 720}, Size{1920, 1080}}) {
            at = sz;
            const float H = static_cast<float>(sz.h);
            for (int layout = 1; layout <= 2; ++layout) {
                wm.set_shown_layout(layout);
                const char* what = layout == 1 ? "side-by-side" : "2x2";
                for (const int n : {0, 3}) {
                    setRows(ui, n);
                    const Frame f = frame();
                    save(f, std::string(what) + "-rows" + std::to_string(n));
                    const float top = H - kStatus - kRunning - kRow * static_cast<float>(n);
                    const auto grid = ofType(ui, "RadioWorkspace");
                    const auto panes = ofType(ui, "RadioPane");
                    const auto surface = ofType(ui, "PaneWf3dView");
                    CHECKV(grid.size() == 1 && panes.size() == static_cast<std::size_t>(layout == 1 ? 2 : 4),
                           "%ux%u %s, %d rows: %zu grids, %zu panes", sz.w, sz.h, what, n, grid.size(), panes.size());
                    if (grid.size() != 1 || panes.empty()) { continue; }
                    // A pane's surface gets what is left under its header (30), readouts (28), the spectrum's floor (60) and the splitter (6): in a pane of 124 px or less there is none
                    const std::size_t wanted = panes[0].h() > 124.5f ? 1u : 0u;
                    CHECKV(surface.size() == wanted, "%ux%u %s, %d rows: %zu surfaces in panes %.0f px high", sz.w, sz.h, what, n, surface.size(), panes[0].h());
                    CHECKV(near1(grid[0].y1, top),"%ux%u %s, %d rows: the panes' grid ends at y %.0f; the rows begin at %.0f", sz.w, sz.h, what, n, grid[0].y1, top);
                    for (std::size_t i = 0; i < panes.size(); ++i) {
                        CHECKV(panes[i].y1 <= top + 0.5f, "%ux%u %s, %d rows: a pane runs to y %.0f, under the rows at %.0f", sz.w, sz.h, what, n, panes[i].y1, top);
                        for (std::size_t j = i + 1; j < panes.size(); ++j) { CHECKV(!panes[i].hits(panes[j]), "%ux%u %s, %d rows: two panes overlap", sz.w, sz.h, what, n); }
                    }
                    const float sh = surface.empty() ? 0.f : surface[0].h();
                    std::printf("  %ux%u %s, %d rows: pane %.0f px high, its 3D surface %.0f px\n", sz.w, sz.h, what, n, panes[0].h(), sh);
                    if (sz.w == 1920) { CHECKV(sh > 60.f && surface[0].y1 <= top + 0.5f, "%ux%u %s, %d rows: the 3D surface is %.0f px high", sz.w, sz.h, what, n, sh); }
                    const auto tp = ui->get_tour_panel();
                    CHECKV(tp.h > 0.f && tp.y + tp.h <= top - kFoot + 0.5f, "%ux%u %s, %d rows: the panel's list runs to y %.0f, under the rows", sz.w, sz.h, what, n, tp.y + tp.h);
                }
            }
        }
        wm.set_shown_layout(0);
        wm.set_radio_count(1);
        ui->set_running_strip_shown(false);
    }

    // ---- (d) long words, narrow window. Last: the chosen language stays with the process ----
    struct Words { const char* lang; const char* slow; const char* keep; const char* cancel; const char* restart; };
    const Words words[] = {
        {"de", " reagiert nur langsam.", "Weiter warten", "Abbrechen", "SDRplay-Dienst neu starten (Windows verlangt ggf. Administratorrechte)"},
        {"fr", " r\xC3\xA9pond lentement.", "Continuer d'attendre", "Annuler", "Red\xC3\xA9marrer le service SDRplay (Windows peut demander les droits d'administrateur)"},
    };
    const std::string longName = "SDRplay RSPduo Tuner 2 on the long cable in the loft, the second one";
    ui->set_bank_index(0);
    ui->set_view_index(0);
    for (const Words& wd : words) {
        const bool ok = slint::select_bundled_translation(wd.lang);
        CHECKV(ok, "the %s words are not bundled in this program", wd.lang);
        for (const Size& sz : {Size{1024, 640}, Size{1280, 720}}) {
            at = sz;
            const float W = static_cast<float>(sz.w), H = static_cast<float>(sz.h);
            for (const std::string& name : {std::string("SDRplay RSPduo"), longName}) {
                const bool isLong = name == longName;
                setRows(ui, 1, name);
                const Frame f = frame();
                save(f, std::string(wd.lang) + (isLong ? "-long-name" : "-rows1"));
                const auto row = boxes(ui, name + wd.slow, true);
                const auto keep = boxes(ui, wd.keep, false);
                const auto restart = boxes(ui, wd.restart, false);
                auto cancel = boxes(ui, wd.cancel, false);
                cancel.erase(std::remove_if(cancel.begin(), cancel.end(), [&](const Box& b) { return b.cy() < H - kStatus - kRow || b.cy() > H - kStatus; }), cancel.end());
                const auto text = Eh::find_by_element_id(ui, "SlowRadioBanners::words");
                CHECKV(row.size() == 1 && keep.size() == 1 && cancel.size() == 1 && restart.size() == 1 && text.size() == 1,
                       "%ux%u %s: row %zu, keep %zu, cancel %zu, restart %zu, words %zu", sz.w, sz.h, wd.lang, row.size(), keep.size(), cancel.size(), restart.size(), text.size());
                if (row.size() != 1 || keep.size() != 1 || cancel.size() != 1 || restart.size() != 1 || text.size() != 1) { continue; }
                const Box words1 = boxOf(text[0]);
                std::printf("  %s %ux%u%s: the sentence has %.0f px; the keys %.0f, %.0f, %.0f px, the last ends at x %.0f of %.0f\n", wd.lang, sz.w, sz.h, isLong ? " (long name)" : "",
                            words1.w(), keep[0].w(), cancel[0].w(), restart[0].w(), restart[0].x1, W);
                CHECKV(words1.w() >= 120.f && words1.x1 <= keep[0].x0 + 0.5f, "%ux%u %s: the sentence (x %.0f..%.0f) and Keep waiting (from %.0f)", sz.w, sz.h, wd.lang, words1.x0, words1.x1, keep[0].x0);
                CHECKV(keep[0].x1 <= cancel[0].x0 + 0.5f && cancel[0].x1 <= restart[0].x0 + 0.5f && restart[0].x1 <= W + 0.5f && keep[0].x0 >= row[0].x0 && near1(row[0].h(), kRow) && near1(row[0].x1, W),
                       "%ux%u %s: the keys are not whole and in order inside the row", sz.w, sz.h, wd.lang);
            }
        }
    }
    return testSummary("test_slint_main_slow");
}
