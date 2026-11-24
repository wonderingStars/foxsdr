// The first-launch tour's layer (LANE UI), rendered headlessly from ui/specimens/tour_specimen.slint: the dim, the lit hole, the caption card, the keys, and the guarantee that a click
// outside the caption closes the tour (and is consumed) while a click inside it does not.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "tour_specimen.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;


int main() {
    installHeadlessPlatform();
    auto ui = TourSpecimen::create();
    auto& g = ui->global<Tour>();
    std::vector<std::string> acts;
    g.on_act([&](slint::SharedString id, slint::SharedString) { acts.emplace_back(std::string(id)); });
    constexpr int W = 800, H = 600;
    Frame f0 = render(ui, W, H);
    const Rgb ground = f0.at(10, 10);     // the window's own ground

    // ---- a stop, lit at the control: the dim around it, the control as it was, the ring
    g.set_open(true); g.set_phase(3); g.set_step(2); g.set_shown(2); g.set_total(8); g.set_has_back(true); g.set_has_next(true); g.set_highlight(true);
    g.set_target(TourRect{100, 100, 200, 60});
    g.set_card(TourRect{100, 180, 380, 170});
    Frame f = render(ui, W, H);
    settle(milliseconds(30));
    f = render(ui, W, H);
    CHECK(!f.near(10, 10, ground, 6));                  // dimmed away from the ground
    CHECK(!f.near(600, 500, ground, 6));
    const Rgb hole = f0.at(200, 130);
    CHECK(f.near(200, 130, hole, 2));                    // the hole shows the control as it was
    // the ring: the accent colour on the border just outside the control (4 px pad, 2 px ring)
    int ring = 0;
    for (int x = 96; x < 304; ++x) { const Rgb c = f.at(x, 96); ring += (c.r > 200 && c.g > 120 && c.b < 90) ? 1 : 0; }
    CHECK(ring > 150);
    // the caption card is drawn where it was placed, and it has ink (text) in it
    CHECK(f.countInk(110, 190, 470, 340, f.at(112, 192), 30) > 200);

    // ---- clicks: outside the card closes (also on the lit control: the click is consumed there), inside the card does not
    acts.clear();
    click(ui->window(), 600, 450);
    CHECK(acts.size() == 1 && acts[0] == "escape");
    acts.clear();
    click(ui->window(), 200, 130);                        // on the control itself: the tour closes, nothing under it is operated
    CHECK(acts.size() == 1 && acts[0] == "escape");
    acts.clear();
    click(ui->window(), 300, 195);                        // on the card's title row: nothing
    CHECK(acts.empty());

    // ---- keys: Esc, Enter, Right, Left
    acts.clear();
    keyTap(ui->window(), u8"\x1b");
    keyTap(ui->window(), u8"\n");
    keyTap(ui->window(), slint::platform::key_codes::RightArrow);
    keyTap(ui->window(), slint::platform::key_codes::LeftArrow);
    CHECK(acts.size() == 4);
    if (acts.size() == 4) { CHECK(acts[0] == "escape"); CHECK(acts[1] == "enter"); CHECK(acts[2] == "enter"); CHECK(acts[3] == "back"); }

    // ---- no lit target (not yet known): the whole window is dimmed and the card is not drawn
    g.set_highlight(false);
    g.set_card(TourRect{0, 0, 0, 0});
    f = render(ui, W, H);
    CHECK(!f.near(200, 130, hole, 6));
    CHECK(!f.near(10, 10, ground, 6));

    // ---- the welcome card: five lines and three keys, inside its 480 px panel, all with ink
    g.set_phase(1); g.set_decoders(40);
    f = render(ui, W, H);
    CHECK(f.countInk(160, 96, 640, 130, f.at(165, 90), 30) > 100);
    // the same card, closed: nothing of it is left
    g.set_open(false);
    f = render(ui, W, H);
    CHECK(f.near(10, 10, ground, 2));
    CHECK(f.near(200, 130, hole, 2));

    f.savePng(shotDir() + "tour-specimen.png");
    return testSummary("test_slint_tour");
}
