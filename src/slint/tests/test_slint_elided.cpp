// The elided family (docs 6.62): a longer translation is elided where the layout gives a text less room than its words ask for, and THE TIP SAYS THE WHOLE OF IT - the way the clip sweep
// (tools/slint_clip_sweep.py) accounts for an elided text - while a text that fits adds nothing to the tip. Held here for the three components that carry the rule: ElidedHint, a Key
// squeezed below its words (its own tooltip follows the label), and a RailKey whose caption is elided. The tip is read from the TipState global the TipTimer writes.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "elided_specimen.h"

#include <chrono>
#include <cstdio>
#include <string>

using namespace foxsdr::slinttest;

namespace {

// Hovers (x, y) long enough for the 600 ms timer, answers whether a tip is shown and what it says, then moves away.
struct Tip {
    bool shown = false;
    std::string text;
};

Tip hover(slint::ComponentHandle<ElidedSpecimen>& ui, float x, float y) {
    slint::Window& win = ui->window();
    moveTo(win, 396, 256);   // rest where nothing listens, so the next hover starts clean
    settle(std::chrono::milliseconds(50));
    moveTo(win, x, y);
    settle(std::chrono::milliseconds(750));
    Tip t;
    t.shown = ui->global<TipState>().get_shown();
    t.text = std::string(ui->global<TipState>().get_text());
    moveTo(win, 396, 256);
    settle(std::chrono::milliseconds(50));
    return t;
}

}  // namespace

int main() {
    installHeadlessPlatform();
    auto ui = ElidedSpecimen::create();
    render(ui, 400, 260);
    settle(std::chrono::milliseconds(50));

    // an ElidedHint far too long for its box says itself; one that fits says nothing
    Tip t = hover(ui, 40, 17);
    CHECK(t.shown);
    CHECK(t.text == "A hint far too long for sixty pixels");
    t = hover(ui, 200, 47);
    CHECK(!t.shown);

    // a Key given less than its words ask for: the label, alone when it has no tooltip and before the tooltip when it has one
    t = hover(ui, 30, 85);
    CHECK(t.shown);
    CHECK(t.text == "A key label too long");
    t = hover(ui, 120, 85);
    CHECK(t.shown);
    CHECK(t.text == "Another long label  -  What it does");
    // a Key that hugs its label keeps its own tooltip exactly
    t = hover(ui, 215, 85);
    CHECK(t.shown);
    CHECK(t.text == "Own tip");

    // THE TIP OF AN ITEM THAT MOVED AWAY (drive fixes 3, item 7): a pointer that rests keeps `hovered` true when a layout moves the item from under it (a note appears above it); the tip
    // must not stay where the item was, over whatever is there now.
    {
        slint::Window& win = ui->window();
        moveTo(win, 396, 256);
        settle(std::chrono::milliseconds(50));
        moveTo(win, 360, 215);
        settle(std::chrono::milliseconds(750));
        std::printf("  mover tip shown=%d text=%s\n", int(ui->global<TipState>().get_shown()), std::string(ui->global<TipState>().get_text()).c_str());
        CHECK(ui->global<TipState>().get_shown());
        CHECK(std::string(ui->global<TipState>().get_text()) == "Moves  -  Moving tip");
        ui->set_mover_y(120.0f);   // the Key moves up; the pointer has not moved
        settle(std::chrono::milliseconds(300));
        const bool stuck = ui->global<TipState>().get_shown() && std::string(ui->global<TipState>().get_text()).find("Moving tip") != std::string::npos;
        std::printf("  tip of an item that moved away: %s\n", stuck ? "STAYS" : "closed");
        CHECK(!stuck);
        ui->set_mover_y(200.0f);
        moveTo(win, 396, 256);
        settle(std::chrono::milliseconds(100));
    }

    // A TIP THAT DOES NOT FIT BELOW ITS ITEM OPENS ABOVE IT (drive fixes 4, item 7): the status bar's DECODERS chip showed "of 81 fitted" over its own words, because the tip was
    // clamped into the window's bottom edge, on top of the chip it described. The Key "Edge" sits at the bottom (y 230 to 254 of 260); its tip is drawn above it.
    {
        const slint::Color mc = ui->global<Theme>().get_menu();
        const Rgb menu{mc.red(), mc.green(), mc.blue()};
        moveTo(ui->window(), 360.0f, 242.0f);
        settle(std::chrono::milliseconds(700));
        const Frame f = render(ui, 400, 260);
        const int over = f.countNear(331, 233, 389, 252, menu, 6);     // the tip's ground over the key's own face
        const int above = f.countNear(300, 190, 399, 227, menu, 6);    // the tip's ground above the key
        std::printf("  bottom-edge tip: menu-coloured pixels over the key %d, above it %d\n", over, above);
        CHECK(ui->global<TipState>().get_shown());
        CHECK(over == 0);
        CHECK(above > 200);
        moveTo(ui->window(), 5.0f, 5.0f);
        settle(std::chrono::milliseconds(500));
    }
    // a RailKey caption a little too long for the rail is set smaller and shows whole, so the tip is only the tooltip; one too long even then elides, and the tip says it first
    t = hover(ui, 42, 142);
    CHECK(t.shown);
    CHECK(t.text == "Tools");
    t = hover(ui, 132, 142);
    CHECK(t.shown);
    CHECK(t.text == "INSTRUMENTATION AND CONTROLS  -  Gear");

    // a SelectKey whose value does not fit says the value; a Section header whose name does not fit says the name before its tooltip
    t = hover(ui, 240, 122);
    CHECK(t.shown);
    CHECK(t.text == "A value far too long for the key");
    t = hover(ui, 40, 204);
    CHECK(t.shown);
    CHECK(t.text == "A section name far too long to fit  -  Does things");

    // and the pictures: nothing drew past the sixty pixels of the narrow hint (the ellipsis stays inside its box)
    Frame f = render(ui, 400, 260);
    const Rgb bg = rgb(0x15171b);
    CHECK(f.countInk(80, 8, 400, 26, bg, 20) == 0);
    f.savePng(shotDir() + "elided.png");
    return testSummary("test_slint_elided");
}
