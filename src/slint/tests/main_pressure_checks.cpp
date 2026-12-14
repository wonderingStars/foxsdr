// THE "THIS COMPUTER IS SHORT" OFFER'S STRIP ON THE REAL WINDOW (lane TB1, 0.99.120; owner, 9 Dec 2026: tell the user, offer to close plugins nothing uses, the user decides). Run as
// `test_slint_main_screen --pressure` (main.slint can be compiled once per directory), the ctest test_slint_main_pressure:
//
//   (a) with the strip not shown the window is what it is without it: shown and hidden again give the same frame, pixel for pixel;
//   (b) shown, on the receiver and the map, at 1024 x 640 and 1280 x 720: the strip ends where the status bar begins, is as tall as the host asked (or 45 % of the window), is as wide as the
//       window less the icon rail, the page above it ends where it begins, and the rail and the status bar do not change by one pixel - the offer COVERS NOTHING;
//   (c) Close these and Keep everything running reach their callbacks; a click on a plugin's key reaches the tick callback with that plugin's id; with nothing ticked Close these does nothing;
//   (d) a tall list is cut at 45 % of the window and not past it.
//
// Pictures: with FOXSDR_H_PICTURES set to a folder the run saves its frames there (made-up data only).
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

constexpr float kStatus = 28.f;   // the status bar (Theme.status-h)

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
};
Box boxOf(const Eh& e) { const auto p = e.absolute_position(); const auto s = e.size(); return Box{p.x, p.y, p.x + s.width, p.y + s.height}; }
bool near1(float a, float b) { return std::fabs(a - b) < 0.5f; }

std::vector<Box> byLabel(const Ui& ui, const std::string& label, bool text) {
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

void dress(const Ui& ui) {
    ui->set_version(ss("0.99.120"));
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

PressureRow head(const std::string& text) {
    PressureRow r{};
    r.kind = 0;
    r.label = ss(text);
    return r;
}
PressureRow item(const std::string& id, const std::string& name, const std::string& note, bool ticked) {
    PressureRow r{};
    r.kind = 1;
    r.id = ss(id);
    r.label = ss(name);
    r.note = ss(note);
    r.ticked = ticked;
    return r;
}

// What the host would hand the strip for `unused` plugins nothing uses and one that is in use.
void setOffer(const Ui& ui, int unused, bool inUse, bool ticked = true) {
    std::vector<PressureRow> rows;
    float want = 62.f;
    if (unused > 0) {
        rows.push_back(head("Running, and nothing is using them"));
        want += 22.f;
    }
    for (int i = 1; i <= unused; ++i) {
        rows.push_back(item("plugin-" + std::to_string(i), "Decoder number " + std::to_string(i), "about " + std::to_string(60 - i * 5) + " % of one processor, set to keep running", ticked));
        want += 26.f;
    }
    if (inUse) {
        rows.push_back(head("In use"));
        rows.push_back(item("shown-one", "The decoder with a window", "about 12 % of one processor, in use: window open", false));
        want += 22.f + 26.f;
    }
    ui->set_pressure_title(ss("This computer is short of processor time."));
    ui->set_pressure_body(ss("Some plugins that nothing is using are running and take processor time. Nothing changes unless you press a key. A plugin you close is only stopped, not removed: start it again from the plugin list."));
    ui->set_pressure_close(ss("Close these"));
    ui->set_pressure_keep(ss("Keep everything running"));
    ui->set_pressure_can_close(ticked && unused > 0);
    ui->set_pressure_rows(modelOf(std::move(rows)));
    ui->set_pressure_want_h(want);
    ui->set_pressure_shown(true);
}

}  // namespace

int runPressureStripChecks() {
    std::printf("test_slint_main_pressure: the offer to close plugins is a strip of the layout and covers nothing\n");
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    dress(ui);
    ui->set_pages(modelOf(std::vector<PageTab>{mapPage()}));
    const char* picDir = std::getenv("FOXSDR_H_PICTURES");

    std::vector<std::string> ticks;
    int closes = 0, keeps = 0;
    ui->on_pressure_tick([&](slint::SharedString id) { ticks.push_back(std::string(id)); });
    ui->on_pressure_close_these([&] { ++closes; });
    ui->on_pressure_keep_all([&] { ++keeps; });

    struct Size { std::uint32_t w, h; };
    const Size sizes[] = {{1024, 640}, {1280, 720}};
    Size at{1024, 640};
    const auto frame = [&] {
        ui->set_win_w(static_cast<float>(at.w)); ui->set_win_h(static_cast<float>(at.h));
        render(ui, at.w, at.h);
        moveTo(ui->window(), 200.f, 4.f);
        settle();
        return render(ui, at.w, at.h);
    };
    const auto save = [&](const Frame& f, const std::string& name) {
        if (picDir) { f.savePng(std::string(picDir) + "/" + std::to_string(at.w) + "x" + std::to_string(at.h) + "-" + name + ".png"); }
    };

    for (const Size& sz : sizes) {
        at = sz;
        const float W = static_cast<float>(sz.w), H = static_cast<float>(sz.h);
        for (const int view : {0, 3}) {   // the receiver, then the map
            ui->set_bank_index(0);
            ui->set_view_index(view);
            const std::string tag = view == 0 ? "receiver" : "map";
            ui->set_pressure_shown(false);
            const Frame base = frame();
            save(base, tag + "-off");

            setOffer(ui, 3, true);
            const Frame f = frame();
            save(f, tag + "-offer");
            const float want = 62.f + 22.f + 3 * 26.f + 22.f + 26.f;
            const float expect = std::min(want, std::max(110.f, std::min(H * 0.45f, H - 440.f)));
            const auto title = byLabel(ui, "This computer is short of processor time.", true);
            CHECKV(title.size() == 1, "%ux%u %s: the strip is not found (%zu)", sz.w, sz.h, tag.c_str(), title.size());
            if (title.size() != 1) { continue; }
            const float floor = H - kStatus;
            CHECKV(near1(title[0].y1, floor) && near1(title[0].h(), expect) && near1(title[0].x1, W),
                   "%ux%u %s: the strip is y %.0f..%.0f x %.0f..%.0f; wanted %.0f tall ending at %.0f and at the window's right edge", sz.w, sz.h, tag.c_str(), title[0].y0, title[0].y1, title[0].x0, title[0].x1, expect, floor);
            CHECKV(title[0].x0 > 20.f && title[0].x0 < 200.f, "%ux%u %s: the strip starts at x %.0f, not beside the rail", sz.w, sz.h, tag.c_str(), title[0].x0);
            const float top = title[0].y0;
            const float bottom = bottomOf(ofType(ui, view == 3 ? "PageBody" : "WaterfallView"));
            CHECKV(near1(bottom, top), "%ux%u %s: the page ends at y %.0f; the strip begins at %.0f", sz.w, sz.h, tag.c_str(), bottom, top);
            CHECKV(sameRegion(base, f, 0, static_cast<int>(title[0].x0), 0, static_cast<int>(H)), "%ux%u %s: the icon rail changed", sz.w, sz.h, tag.c_str());
            CHECKV(sameRegion(base, f, 0, static_cast<int>(W), static_cast<int>(floor), static_cast<int>(H)), "%ux%u %s: the status bar changed", sz.w, sz.h, tag.c_str());

            // the keys
            const auto close = byLabel(ui, "Close these", false);
            const auto keep = byLabel(ui, "Keep everything running", false);
            CHECKV(close.size() == 1 && keep.size() == 1, "%ux%u %s: the two keys are not found (%zu, %zu)", sz.w, sz.h, tag.c_str(), close.size(), keep.size());
            if (close.size() == 1 && keep.size() == 1) {
                closes = keeps = 0;
                click(ui->window(), close[0].cx(), close[0].cy());
                click(ui->window(), keep[0].cx(), keep[0].cy());
                CHECKV(closes == 1 && keeps == 1, "%ux%u %s: Close these gave %d calls, Keep everything running %d", sz.w, sz.h, tag.c_str(), closes, keeps);
            }
            // a plugin's key
            const auto one = byLabel(ui, "Decoder number 1", false);
            if (one.size() == 1 && one[0].y1 <= floor && one[0].y0 >= top) {
                ticks.clear();
                click(ui->window(), one[0].cx(), one[0].cy());
                CHECKV(ticks.size() == 1 && ticks[0] == "plugin-1", "%ux%u %s: a click on a plugin's key gave %zu tick calls (%s)", sz.w, sz.h, tag.c_str(), ticks.size(), ticks.empty() ? "" : ticks[0].c_str());
            } else {
                CHECKV(false, "%ux%u %s: a plugin's key is not found inside the strip (%zu)", sz.w, sz.h, tag.c_str(), one.size());
            }
            // nothing ticked: Close these does nothing
            setOffer(ui, 3, true, false);
            frame();
            const auto close2 = byLabel(ui, "Close these", false);
            if (close2.size() == 1) {
                closes = 0;
                click(ui->window(), close2[0].cx(), close2[0].cy());
                CHECKV(closes == 0, "%ux%u %s: with nothing ticked Close these gave %d calls", sz.w, sz.h, tag.c_str(), closes);
            }
            // (d) a tall list is cut at 45 % of the window
            setOffer(ui, 12, true);
            const Frame tall = frame();
            save(tall, tag + "-offer-tall");
            const auto t2 = byLabel(ui, "This computer is short of processor time.", true);
            CHECKV(t2.size() == 1 && t2[0].h() <= H * 0.45f + 0.5f, "%ux%u %s: a tall list made the strip %.0f tall (limit %.0f)", sz.w, sz.h, tag.c_str(), t2.empty() ? -1.f : t2[0].h(), H * 0.45f);

            // (a) hidden again: the very frame it was
            ui->set_pressure_shown(false);
            const Frame again = frame();
            CHECKV(sameRegion(base, again, 0, static_cast<int>(W), 0, static_cast<int>(H)), "%ux%u %s: hiding the strip did not give the frame back", sz.w, sz.h, tag.c_str());
        }
    }
    return testSummary("test_slint_main_pressure");
}
