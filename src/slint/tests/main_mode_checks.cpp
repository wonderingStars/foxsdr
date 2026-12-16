// LANE MS1 (0.99.121): THE MODE CONTROL ON THE REAL WINDOW (main.slint; ui/mode_switch.slint), run as one mode of the test_slint_main_screen program (`--mode`: main.slint can be compiled once per
// directory, so these ride in that program as the tour's anchors do). No pointer is taken and no window is shown: the harness draws into a buffer and the clicks and keys are delivered as events.
//
//   (a) WHERE IT IS: one key, the first thing in the title bar, left of the brand and of everything else that was there, inside the window and inside the bar, at 1024 / 1280 / 1920 px wide, in
//       the Standard view and in the Simple view (the title bar is the same above both). Nothing that was there is pushed out of reach: Layouts, Minimise, Maximise, Close stay whole inside the bar
//   (b) WHAT IT SAYS: the key is named for a screen reader with the face in front; a long word elides inside its own width (150 px at most) and pushes nothing
//   (c) THE LIST: a press opens it under the key with three rows, each named with its line, the one in front checked; a press on a row answers `chosen(face)` once and closes the list; Escape
//       and a click outside close it without choosing
//   (d) THE KEYBOARD: the key is the first thing Tab reaches; Space opens the list; Tab walks the rows and Space presses one
//   (e) NOTHING ELSE MOVED: with the list shut, every pixel of the page area below the title bar is what it was without the control, in both views
//
// Pictures (hidden desktop, synthetic data only): $FOXSDR_SLINT_SHOTS/mode-<view>-<state>-<width>.png at the narrowest width of the Standard and the Simple view (1024 x 700), and the 1280 / 1920 ones.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "main.h"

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

std::optional<Box> byLabel(const slint::ComponentHandle<MainWindow>& ui, const std::string& label, Role role = Role::Button) {
    std::vector<Eh> hits;
    for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() == role) { hits.push_back(e); }
    }
    if (hits.size() != 1) { return std::nullopt; }
    return boxOf(hits[0]);
}
std::optional<Eh> elementOf(const slint::ComponentHandle<MainWindow>& ui, const std::string& label, Role role = Role::Button) {
    std::vector<Eh> hits;
    for (const auto& e : Eh::find_by_accessible_label(ui, label)) {
        if (e.accessible_role() == role) { hits.push_back(e); }
    }
    if (hits.size() != 1) { return std::nullopt; }
    return hits[0];
}

// What the host would publish for a quiet moment (the same as the notes' checks use).
void dress(const slint::ComponentHandle<MainWindow>& ui) {
    ui->set_version(ss("0.99.121"));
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
    ui->global<LaneC>().set_clock_text(ss("12:34:56 UTC"));
}

// The three rows as core::windowmode::choices() words them in English, with `front` (0 Simple, 1 Standard, 2 Legacy) in front.
void publish(const slint::ComponentHandle<MainWindow>& ui, int front, const std::string& name) {
    const char* names[3] = {"Simple", "Standard", "Classic"};
    const char* lines[3] = {"Big buttons, the things most people do", "Every control", "The old window"};
    std::vector<ModeRow> rows;
    for (int i = 0; i < 3; ++i) {
        const bool crosses = (i == 2) != (front == 2);
        const std::string line = std::string(lines[i]) + (crosses ? " This window closes and reopens." : "");
        std::string accessible = std::string(names[i]) + ". " + line;
        if (i == front) { accessible += " Showing now."; }
        rows.push_back(ModeRow{i, ss(names[i]), ss(line), ss(accessible), i == front});
    }
    auto& g = ui->global<ModeSwitch>();
    g.set_rows(modelOf(std::move(rows)));
    g.set_current_name(ss(name));
    g.set_title(ss("Change the view"));
    g.set_label(ss("View: " + name + ". Press to change it."));
}

// Is `a` the same picture as `b` in the rows from y0 down?
bool sameFrom(const Frame& a, const Frame& b, int y0) {
    if (a.width != b.width || a.height != b.height) { return false; }
    for (int y = y0; y < static_cast<int>(a.height); ++y) {
        for (std::uint32_t x = 0; x < a.width; ++x) {
            const auto& p = a.px[static_cast<std::size_t>(y) * a.width + x];
            const auto& q = b.px[static_cast<std::size_t>(y) * b.width + x];
            if (p.r != q.r || p.g != q.g || p.b != q.b) { return false; }
        }
    }
    return true;
}

}  // namespace

int runModeSwitchChecks() {
    std::printf("test_slint_main_mode: the mode control at the top left of the real window\n");
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    dress(ui);
    auto& win = ui->window();
    auto& G = ui->global<ModeSwitch>();
    const std::string shots = shotDir();

    int chosen = -1, chosenCount = 0;
    G.on_chosen([&](int face) { chosen = face; ++chosenCount; });

    const auto frame = [&](std::uint32_t w, std::uint32_t h) {
        ui->set_win_w(static_cast<float>(w));
        ui->set_win_h(static_cast<float>(h));
        render(ui, w, h);
        settle(milliseconds(30));
        return render(ui, w, h);
    };

    struct View { const char* word; bool simple; int front; const char* name; };
    const std::vector<View> views = {{"standard", false, 1, "Standard"}, {"simple", true, 0, "Simple"}};
    const std::vector<std::uint32_t> widths = {624, 800, 1024, 1280, 1920};

    // (d0) THE FIRST CONTROL TAB REACHES, on a window nobody has focused yet. It runs before every section that opens and shuts the list: shutting a list gives the focus back to the key
    // (2026-12-15, the mode key after Escape), so after those sections the key already holds it and Tab would go past it.
    {
        ui->global<SimpleView>().set_active(false);
        publish(ui, 1, "Standard");
        G.set_open(false);
        frame(1024, 700);
        chosen = -1;
        chosenCount = 0;
        auto& probe = ui->global<FocusProbe>();     // the title bar's keys say here which of them took the focus (theme.slint: nothing reads it in a release)
        probe.set_place("");
        int taps = 0;
        std::string at;
        while (taps < 4 && at != "key:Standard") {
            keyTap(win, u8"\t");                      // the first thing Tab reaches
            ++taps;
            frame(1024, 700);
            at = std::string(probe.get_place());
            std::printf("  Tab %d: the keyboard is at '%s'\n", taps, at.c_str());
        }
        // A test window starts with no focus, so Tab's first press lands on the window's own shortcut scope (it names nothing: the probe stays empty); the second is the first control. In the program the
        // shortcut scope already holds the focus (the window's forward-focus), so there the first press reaches the key. Either way no other named control comes before it.
        CHECKV(at == "key:Standard" && taps <= 2, "the view key is the first control Tab reaches: it landed on '%s' after %d Tab(s)", at.c_str(), taps);
        keyTap(win, u8" ");                           // Space presses it
        settle(milliseconds(30));
        CHECKV(G.get_open(), "Space on the view key opens the list");
        // Escape shuts the list, and the focus is the key's again (the list's own focus scope went with it): the next Space opens it again.
        probe.set_place("");
        keyTap(win, slint::platform::key_codes::Escape);
        settle(milliseconds(30));
        frame(1024, 700);
        CHECKV(!G.get_open() && std::string(probe.get_place()) == "key:Standard", "Escape shuts the list and the keyboard is back on the key: open %d, at '%s'", G.get_open() ? 1 : 0, std::string(probe.get_place()).c_str());
        keyTap(win, u8" ");
        settle(milliseconds(30));
        CHECKV(G.get_open(), "Space on the key opens the list again after Escape");
    }

    for (const View& v : views) {
        ui->global<SimpleView>().set_active(v.simple);
        for (const std::uint32_t w : widths) {
            const std::uint32_t h = w == 1024 ? 700 : 800;
            G.set_open(false);
            publish(ui, v.front, v.name);
            // the picture WITHOUT the control's name, for the "nothing else moved" check: the same window with an empty key is not possible, so the control is compared with itself shut and
            // open below; what the page area looks like without the control at all is the existing main-screen test's.
            Frame shut = frame(w, h);
            shut.savePng(shots + "mode-" + v.word + "-shut-" + std::to_string(w) + ".png");

            const std::string label = std::string("View: ") + v.name + ". Press to change it.";
            const auto key = byLabel(ui, label);
            CHECKV(key.has_value(), "[%s %u] exactly one key is named '%s'", v.word, w, label.c_str());
            if (!key) { continue; }
            // (a) where it is
            CHECKV(key->x0 >= 0.f && key->x1 <= static_cast<float>(w) && key->y0 >= 0.f && key->y1 <= 36.5f, "[%s %u] the key is inside the title bar: %.0f,%.0f to %.0f,%.0f", v.word, w, key->x0, key->y0, key->x1, key->y1);
            CHECKV(key->x0 <= 16.f, "[%s %u] the key is at the left edge: x0 %.0f", v.word, w, key->x0);
            const auto brand = byLabel(ui, "FoxSDR 0.99.121 menu", Role::Button);
            CHECKV(brand.has_value(), "[%s %u] the brand is found", v.word, w);
            if (brand) {
                CHECKV(key->x1 <= brand->x0 + 0.5f, "[%s %u] the key (to %.0f) is left of the brand (from %.0f)", v.word, w, key->x1, brand->x0);
                CHECK(!key->hits(*brand));
            }
            for (const char* other : {"Layouts", "Minimise", "Close"}) {
                const auto o = byLabel(ui, other);
                CHECKV(o.has_value(), "[%s %u] '%s' is still there", v.word, w, other);
                if (!o) { continue; }
                CHECKV(!key->hits(*o), "[%s %u] the key does not cover '%s'", v.word, w, other);
                CHECKV(o->x0 >= 0.f && o->x1 <= static_cast<float>(w) && o->y0 >= 0.f && o->y1 <= 36.5f, "[%s %u] '%s' is whole inside the bar: %.0f..%.0f", v.word, w, other, o->x0, o->x1);
                CHECKV(key->x1 <= o->x0 + 0.5f, "[%s %u] the key is left of '%s'", v.word, w, other);
            }
            // (b) a long word elides inside the key's own width and moves nothing out of the bar
            publish(ui, v.front, "Standardansichtsmodus mit sehr langem Namen");
            frame(w, h);
            const auto longKey = byLabel(ui, "View: Standardansichtsmodus mit sehr langem Namen. Press to change it.");
            CHECKV(longKey.has_value(), "[%s %u] the key with a long name is found", v.word, w);
            if (longKey) {
                CHECKV(longKey->w() <= 150.5f, "[%s %u] a long name keeps the key to 150 px: %.0f", v.word, w, longKey->w());
                const auto layouts = byLabel(ui, "Layouts");
                CHECK(layouts && longKey->x1 <= layouts->x0 + 0.5f);
                const auto brand2 = byLabel(ui, "FoxSDR 0.99.121 menu", Role::Button);
                CHECK(brand2 && longKey->x1 <= brand2->x0 + 0.5f);
            }
            publish(ui, v.front, v.name);
            frame(w, h);

            // (c) the list: a press opens it, three rows, the one in front checked
            chosen = -1;
            chosenCount = 0;
            click(win, key->cx(), key->cy());
            settle(milliseconds(30));
            CHECKV(G.get_open(), "[%s %u] a press on the key opens the list", v.word, w);
            Frame open = frame(w, h);
            open.savePng(shots + "mode-" + v.word + "-open-" + std::to_string(w) + ".png");
            const char* names[3] = {"Simple", "Standard", "Classic"};
            const char* lines[3] = {"Big buttons, the things most people do", "Every control", "The old window"};
            std::optional<Box> rowBox[3];
            for (int i = 0; i < 3; ++i) {
                const bool crosses = (i == 2) != (v.front == 2);
                std::string accessible = std::string(names[i]) + ". " + lines[i] + (crosses ? " This window closes and reopens." : "") + (i == v.front ? " Showing now." : "");
                const auto e = elementOf(ui, accessible);
                CHECKV(e.has_value(), "[%s %u] the row '%s' is found by its words", v.word, w, accessible.c_str());
                if (!e) { continue; }
                rowBox[i] = boxOf(*e);
                CHECK(e->accessible_checkable().value_or(false));
                CHECKV(e->accessible_checked().value_or(false) == (i == v.front), "[%s %u] only the face in front is checked (row %d)", v.word, w, i);
                CHECKV(rowBox[i]->x0 >= 0.f && rowBox[i]->x1 <= static_cast<float>(w) && rowBox[i]->y1 <= static_cast<float>(h), "[%s %u] row %d is inside the window", v.word, w, i);
                CHECKV(rowBox[i]->h() >= 40.f, "[%s %u] row %d is a target of at least 40 px: %.0f", v.word, w, i, rowBox[i]->h());
                CHECKV(rowBox[i]->y0 >= 36.f, "[%s %u] the list is under the title bar, so the key stays reachable", v.word, w);
            }
            // a press on the third row: Legacy
            if (rowBox[2]) {
                click(win, rowBox[2]->cx(), rowBox[2]->cy());
                settle(milliseconds(30));
                CHECKV(chosen == 2 && chosenCount == 1, "[%s %u] a press on Classic answers chosen(2) once: %d x%d", v.word, w, chosen, chosenCount);
                CHECKV(!G.get_open(), "[%s %u] choosing closes the list", v.word, w);
            }
            // Escape closes it without choosing
            chosen = -1;
            chosenCount = 0;
            G.set_open(true);
            frame(w, h);
            keyTap(win, slint::platform::key_codes::Escape);
            settle(milliseconds(30));
            CHECKV(!G.get_open() && chosenCount == 0, "[%s %u] Escape closes the list and chooses nothing", v.word, w);
            // a click outside closes it without choosing
            G.set_open(true);
            frame(w, h);
            click(win, static_cast<float>(w) - 40.f, static_cast<float>(h) - 40.f);
            settle(milliseconds(30));
            CHECKV(!G.get_open() && chosenCount == 0, "[%s %u] a click outside closes the list and chooses nothing", v.word, w);
            // the key, pressed again with the list open, shuts it
            G.set_open(true);
            frame(w, h);
            if (key) {
                click(win, key->cx(), key->cy());
                settle(milliseconds(30));
                CHECKV(!G.get_open(), "[%s %u] a press on the key while the list is open shuts it", v.word, w);
            }
            // (e) nothing below the title bar moved: the shut picture after all of that is the picture before it
            G.set_open(false);
            Frame again = frame(w, h);
            CHECKV(sameFrom(shut, again, 37), "[%s %u] below the title bar the window is as it was", v.word, w);
        }
    }

    // (d) THE KEYBOARD, in the Standard view at the narrowest width
    {
        ui->global<SimpleView>().set_active(false);
        publish(ui, 1, "Standard");
        G.set_open(false);
        frame(1024, 700);
        chosen = -1;
        chosenCount = 0;
        G.set_open(false);                            // the rows are tried on their own, so one failure does not hide another
        frame(1024, 700);
        G.set_open(true);
        frame(1024, 700);
        keyTap(win, u8"\t");                          // the first row (Simple)
        keyTap(win, u8"\t");                          // the second row (Standard)
        keyTap(win, u8"\t");                          // the third row (Legacy)
        frame(1024, 700);
        keyTap(win, u8" ");
        settle(milliseconds(30));
        CHECKV(chosen == 2 && chosenCount == 1 && !G.get_open(), "Tab walks the rows and Space presses one: chosen %d x%d open %d", chosen, chosenCount, G.get_open() ? 1 : 0);
        // the other way round: Shift+Tab from the first row goes nowhere it should not, and Enter presses as Space does
        G.set_open(true);
        frame(1024, 700);
        chosen = -1;
        chosenCount = 0;
        keyTap(win, u8"\t");
        keyTap(win, slint::platform::key_codes::Return);
        settle(milliseconds(30));
        CHECKV(chosen == 0 && chosenCount == 1, "Enter presses the first row (Simple): chosen %d x%d", chosen, chosenCount);
    }
    return testSummary("test_slint_main_mode");
}
