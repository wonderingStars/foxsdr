// VEHICLE MODE ON THE SCREEN (CV1c, ui/vehicle.slint in the real main window), rendered headless.
//
// What this holds:
//   A. the notice shows the whole text and its tick; START is dead until the tick (a click on it asks nothing); the tick and CANCEL ask the host.
//   B. the vehicle screen at the smallest window (1024 x 640) and at 1920 x 1080: every key is at least 72 px high and 96 wide, inside the window, over no other key,
//      and asks the host for its own action; the one-line notice is on the screen.
//   C. NOTHING UNDER THE VEHICLE SCREEN CAN BE PRESSED: a grid of clicks over the whole window reaches no control of the desk (STOP, bias tee, views, the rail, the
//      transmit page's gestures).
//   D. night: with the Night Watch skin the vehicle screen is red - no part of it is green or blue.
// Pictures are left in $FOXSDR_SLINT_SHOTS.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "vehicle_specimen.h"

#ifndef SLINT_FEATURE_EXPERIMENTAL
#define SLINT_FEATURE_EXPERIMENTAL 1
#endif
#include <slint-testing.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;

namespace {

#define CHECKV(cond, ...)                         \
    do {                                          \
        const bool ok_ = static_cast<bool>(cond); \
        CHECK(ok_);                               \
        if (!ok_) { std::printf("      "); std::printf(__VA_ARGS__); std::printf("\n"); } \
    } while (0)

slint::SharedString ss(const std::string& s) { return slint::SharedString(s); }

const char* const kNotice =
    "FoxSDR is not a certified navigation, collision-avoidance or distress-alerting system. Use it only beside the vessel's or aircraft's approved equipment, never instead of it.";
const char* const kLine = "Not a certified system: use beside approved equipment.";

struct Box { float x = 0, y = 0, w = 0, h = 0; bool found = false; bool enabled = true; };

using Ui = slint::ComponentHandle<MainWindow>;
using Role = slint::language::AccessibleRole;

Box element(const Ui& ui, const std::string& label, Role role) {
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() != role) { continue; }
        const auto p = e.absolute_position();
        const auto s = e.size();
        Box b{p.x, p.y, s.width, s.height, true, true};
        if (const auto en = e.accessible_enabled()) { b.enabled = *en; }
        return b;
    }
    return Box{};
}

int textCount(const Ui& ui, const std::string& label) {
    int n = 0;
    for (const auto& e : slint::testing::ElementHandle::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() == Role::Text) { ++n; }
    }
    return n;
}

struct Calls {
    int tick = 0, confirm = 0, cancel = 0, receive = 0, night = 0, quieter = 0, louder = 0, mute = 0, zoomIn = 0, zoomOut = 0, centre = 0, autostart = 0, leave = 0, panned = 0;
    bool lastTick = false;
    int total() const { return tick + confirm + cancel + receive + night + quieter + louder + mute + zoomIn + zoomOut + centre + autostart + leave; }
};

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    auto& win = ui->window();
    auto& m = ui->global<VehicleModel>();

    Calls c;
    m.on_tick_changed([&](bool on) { ++c.tick; c.lastTick = on; });
    m.on_confirm([&] { ++c.confirm; });
    m.on_cancel([&] { ++c.cancel; });
    m.on_receive_clicked([&] { ++c.receive; });
    m.on_night_clicked([&] { ++c.night; });
    m.on_volume_step([&](int d) { if (d < 0) { ++c.quieter; } else { ++c.louder; } });
    m.on_mute_clicked([&] { ++c.mute; });
    m.on_zoom_step([&](int d) { if (d < 0) { ++c.zoomOut; } else { ++c.zoomIn; } });
    m.on_centre_clicked([&] { ++c.centre; });
    m.on_autostart_clicked([&] { ++c.autostart; });
    m.on_exit_clicked([&] { ++c.leave; });
    m.on_map_panned([&](float, float) { ++c.panned; });

    m.set_notice(ss(kNotice));
    m.set_notice_line(ss(kLine));
    m.set_tick_label(ss("I understand."));
    m.set_frequency(ss("162.0250 MHz"));
    m.set_mode(ss("NFM"));
    m.set_source(ss("Signal generator"));
    m.set_status(ss("RECEIVING"));
    m.set_status_tone(0);
    m.set_receive_wanted(true);
    m.set_autostart_enabled(true);
    m.set_map_scale_text(ss("10 km"));
    m.set_map_scale_frac(0.18f);
    m.set_map_attribution(ss("Map data (test credit)"));

    int w = 1024, h = 640;
    const auto show = [&] {
        ui->set_win_w(static_cast<float>(w));
        ui->set_win_h(static_cast<float>(h));
        render(ui, w, h);
        settle(milliseconds(30));
        return render(ui, w, h);
    };
    const auto press_ = [&](const Box& b) {
        click(win, b.x + b.w / 2, b.y + b.h / 2);
        settle(milliseconds(20));
        render(ui, w, h);
    };

    // ---- closed: nothing of vehicle mode is on the window ----
    show();
    CHECKV(!element(ui, "LEAVE VEHICLE MODE", Role::Button).found && textCount(ui, kLine) == 0, "vehicle mode shows while it is off");
    CHECK(!ui->get_modal_busy());

    // ---- A. the notice ----
    m.set_notice_open(true);
    m.set_ticked(false);
    Frame f = show();
    (void)f.savePng(shotDir() + "vehicle-notice-1024.png");
    CHECK(ui->get_modal_busy());
    CHECKV(textCount(ui, kNotice) >= 1, "the notice's text is not on the sheet");
    const Box start = element(ui, "START VEHICLE MODE", Role::Button);
    const Box tick = element(ui, "I understand.", Role::Checkbox);
    const Box cancel = element(ui, "CANCEL", Role::Button);
    CHECKV(start.found && tick.found && cancel.found, "start %d tick %d cancel %d", start.found ? 1 : 0, tick.found ? 1 : 0, cancel.found ? 1 : 0);
    CHECKV(!start.enabled, "START is enabled without the tick");
    CHECKV(start.h >= 72 && tick.h >= 72 && cancel.h >= 72, "touch sizes: start %.0f tick %.0f cancel %.0f", start.h, tick.h, cancel.h);
    CHECKV(start.y + start.h <= h && tick.y >= 0, "the sheet does not fit 640 px");
    if (start.found) { press_(start); }
    CHECKV(c.confirm == 0, "a click on the dead START asked for confirm");
    if (tick.found) { press_(tick); }
    CHECKV(c.tick == 1 && c.lastTick, "the tick: %d asks, last %d", c.tick, c.lastTick ? 1 : 0);
    m.set_ticked(true);
    show();
    const Box start2 = element(ui, "START VEHICLE MODE", Role::Button);
    CHECKV(start2.found && start2.enabled, "START stays dead with the tick on");
    if (start2.found) { press_(start2); }
    CHECKV(c.confirm == 1, "START asked %d times", c.confirm);
    if (cancel.found) { press_(element(ui, "CANCEL", Role::Button)); }
    CHECKV(c.cancel == 1, "CANCEL asked %d times", c.cancel);
    m.set_notice_open(false);

    // ---- B. the screen, at two sizes ----
    m.set_active(true);
    for (const auto& size : {std::pair<int, int>{1024, 640}, std::pair<int, int>{1920, 1080}}) {
        w = size.first;
        h = size.second;
        f = show();
        (void)f.savePng(shotDir() + "vehicle-day-" + std::to_string(w) + ".png");
        CHECKV(textCount(ui, kLine) >= 1, "%dx%d: the one-line notice is not on the vehicle screen", w, h);
        // the map's scale and its credit are above the keys, not under them
        const Box stopKey = element(ui, "STOP RECEIVE", Role::Button);
        for (const char* words : {"10 km", "Map data (test credit)"}) {
            const Box t = element(ui, words, Role::Text);
            CHECKV(t.found && stopKey.found && t.y + t.h <= stopKey.y - 4, "%dx%d: '%s' is not above the keys (found %d, ends %.0f, keys start %.0f)", w, h, words, t.found ? 1 : 0, t.y + t.h, stopKey.y);
        }
        struct Key { const char* label; int* count; };
        Calls before = c;
        const Key keys[] = {{"STOP RECEIVE", &c.receive}, {"QUIETER", &c.quieter}, {"LOUDER", &c.louder}, {"MUTE", &c.mute}, {"NIGHT RED", &c.night},
                            {"ZOOM OUT", &c.zoomOut}, {"ZOOM IN", &c.zoomIn}, {"CENTRE", &c.centre}, {"START WITH WINDOWS", &c.autostart}, {"LEAVE VEHICLE MODE", &c.leave}};
        std::vector<Box> boxes;
        for (const Key& k : keys) {
            const Box b = element(ui, k.label, Role::Button);
            CHECKV(b.found, "%dx%d: no key '%s'", w, h, k.label);
            if (!b.found) { continue; }
            CHECKV(b.h >= 72 && b.w >= 96, "%dx%d: '%s' is %.0f x %.0f", w, h, k.label, b.w, b.h);
            CHECKV(b.x >= 0 && b.y >= 0 && b.x + b.w <= w + 0.5f && b.y + b.h <= h + 0.5f, "%dx%d: '%s' leaves the window (%.0f,%.0f %.0fx%.0f)", w, h, k.label, b.x, b.y, b.w, b.h);
            for (const Box& o : boxes) {
                CHECKV(b.x + b.w <= o.x + 0.5f || o.x + o.w <= b.x + 0.5f || b.y + b.h <= o.y + 0.5f || o.y + o.h <= b.y + 0.5f, "%dx%d: '%s' overlaps another key", w, h, k.label);
            }
            boxes.push_back(b);
            const int had = *k.count, all = c.total();
            press_(b);
            CHECKV(*k.count == had + 1 && c.total() == all + 1, "%dx%d: '%s' asked %d of its own, %d in all", w, h, k.label, *k.count - had, c.total() - all);
        }
        (void)before;
    }

    // ---- C. nothing under the screen can be pressed ----
    int under = 0;
    ui->on_stop_clicked([&] { ++under; });
    ui->on_bias_tee_clicked([&] { ++under; });
    ui->on_view_selected([&](int) { ++under; });
    ui->on_bank_selected([&](int) { ++under; });
    ui->on_section_clicked([&](int) { ++under; });
    ui->on_mode_selected([&](int) { ++under; });
    ui->on_nudge([&](int, int) { ++under; });
    ui->on_brand_clicked([&] { ++under; });
    ui->on_close_clicked([&] { ++under; });
    ui->on_status_clicked([&](int) { ++under; });
    ui->on_spectrum_clicked([&](float, bool) { ++under; });
    ui->on_waterfall_clicked([&](float, bool) { ++under; });
    ui->on_gain_auto_clicked([&] { ++under; });
    ui->on_squelch_auto_clicked([&] { ++under; });
    w = 1920;
    h = 1080;
    show();
    for (float y = 4; y < h; y += 37) {
        for (float x = 4; x < w; x += 53) { click(win, x, y); }
    }
    settle(milliseconds(30));
    render(ui, w, h);
    CHECKV(under == 0, "%d presses reached a control under the vehicle screen", under);

    // the same grid with the screen closed DOES reach the desk: the grid is able to find a control
    m.set_active(false);
    show();
    under = 0;
    for (float y = 4; y < h; y += 37) {
        for (float x = 4; x < w - 160; x += 53) { click(win, x, y); }
    }
    settle(milliseconds(30));
    CHECKV(under > 0, "the grid reaches nothing even on the desk, so it proves nothing");

    // ---- D. night is red ----
    m.set_active(true);
    ui->global<Theme>().set_skin(ui->global<NightWatch>().get_value());
    m.set_night(true);
    m.set_autostart_note(ss(""));
    w = 1024;
    h = 640;
    f = show();
    (void)f.savePng(shotDir() + "vehicle-night-1024.png");
    int notRed = 0;
    for (const auto& p : f.px) {
        if (static_cast<int>(p.g) > static_cast<int>(p.r) + 24 || static_cast<int>(p.b) > static_cast<int>(p.r) + 24) { ++notRed; }
    }
    CHECKV(notRed == 0, "%d pixels of the night screen are greener or bluer than red", notRed);

    return testSummary("test_slint_vehicle");
}
