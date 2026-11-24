// The GEOMETRY PROOF of the first-launch tour (design G1, variant A): an invisible anchor placed as a CHILD of a real control hands
// the control's own rectangle to a global while its stop is current (ui/specimens/tour_anchor_specimen.slint). No testing API and no
// accessible-label lookup is used. Proven here for: a control from keys.slint (StopKey), a control that moves, a control inside a
// scrolling Flickable's `for` repeater, a control that grows.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"

#include "tour_anchor_specimen.h"

#include <chrono>
#include <cmath>
#include <cstdio>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;

namespace {
bool near(float a, float b) { return std::fabs(a - b) < 0.6f; }
#define SHOW(name) std::printf("      %s: ax %.1f ay %.1f aw %.1f ah %.1f writes %d\n", name, g.get_ax(), g.get_ay(), g.get_aw(), g.get_ah(), g.get_writes())
}

int main() {
    installHeadlessPlatform();
    auto ui = TourAnchorSpecimen::create();
    auto& g = ui->global<TourGeo>();
    render(ui, 640, 480);
    settle(milliseconds(30));

    // 1. a control from the library: the anchor child has the control's size and place
    g.set_stop(1);
    render(ui, 640, 480);
    SHOW("StopKey");
    CHECK(near(g.get_ax(), 20.f)); CHECK(near(g.get_ay(), 30.f)); CHECK(near(g.get_aw(), 92.f)); CHECK(near(g.get_ah(), 64.f));

    // 2. the control moves: the rectangle follows
    g.set_stop(2);
    render(ui, 640, 480);
    const float x2 = g.get_ax();
    SHOW("Key before");
    CHECK(near(x2, 140.f)); CHECK(near(g.get_ay(), 30.f)); CHECK(near(g.get_aw(), 90.f)); CHECK(near(g.get_ah(), 30.f));
    ui->set_shift(60.f);
    render(ui, 640, 480);
    SHOW("Key shifted");
    CHECK(near(g.get_ax(), 200.f));

    // 3. the control grows: the rectangle follows
    g.set_stop(3);
    render(ui, 640, 480);
    CHECK(near(g.get_aw(), 120.f)); CHECK(near(g.get_ah(), 40.f));
    ui->set_grow(30.f);
    render(ui, 640, 480);
    SHOW("grown");
    CHECK(near(g.get_aw(), 150.f)); CHECK(near(g.get_ah(), 70.f));

    // 4. a repeater row in a scrolling Flickable: the row's own rectangle, scroll included
    g.set_stop(11);
    render(ui, 640, 480);
    SHOW("row 1 at rest");
    CHECK(near(g.get_ax(), 300.f)); CHECK(near(g.get_ay(), 100.f + 70.f)); CHECK(near(g.get_aw(), 120.f));
    ui->set_scroll(40.f);
    render(ui, 640, 480);
    SHOW("row 1 scrolled by 40");
    CHECK(near(g.get_ay(), 100.f + 70.f - 40.f));
    g.set_stop(14);   // a row that starts below the viewport: its rectangle is reported where it IS (outside the Flickable's window): the host leaves such a stop out (G3)
    render(ui, 640, 480);
    SHOW("row 4 (out of view)");
    CHECK(near(g.get_ay(), 100.f + 280.f - 40.f));

    return testSummary("test_slint_tour_anchor");
}
