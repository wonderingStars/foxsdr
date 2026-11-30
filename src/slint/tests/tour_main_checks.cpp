// The first-launch tour's EIGHT ANCHORS on the real main window (design G4, variant A): main.slint is rendered at several window sizes and for each stop 1..8 the anchor inside the real control hands
// its rectangle to the Tour global. Guard 3 of the proposal: this test FAILS when any of the eight controls (or its anchor) is missing, collapsed, or outside the window.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "render_harness.hpp"
#include "test_check.hpp"
#include "tour_publish.hpp"

#include "main.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <vector>

using namespace foxsdr::slinttest;
using std::chrono::milliseconds;

namespace {
slint::SharedString ss(const char* s) { return slint::SharedString(s); }
template <class T>
std::shared_ptr<slint::VectorModel<T>> model(std::vector<T> v) { return std::make_shared<slint::VectorModel<T>>(std::move(v)); }

struct R { float x, y, w, h; };
R rawOf(MainWindow& ui) { const auto r = ui.global<Tour>().get_raw(); return {r.x, r.y, r.w, r.h}; }

// THE REAL PUBLISHER ON THE REAL WINDOW, with a website switch the test moves: what the person has on the screen when the switch is off, when it is on, and when it goes off in the
// middle of the tour (another running copy switching the update check off is the way that happens in a real session). The window's own state is a stand-in: which bank is shown.
void checkThePublisherOnTheRealWindow(MainWindow& ui) {
    using namespace foxsdr::slinttour;
    bool site = false;
    int bank = 2;                                             // the person is on the TOOLS bank
    TourPublisher::Env e;
    e.ui = &ui;
    e.brandNewProfile = true;                                 // a new install: pending
    e.siteOn = [&site] { return site; };
    e.capture = [&bank] { Saved s; s.bank = bank; return s; };
    e.restore = [&bank](const RestoreStep& st) { if (st.kind == RestoreStep::Kind::Bank) { bank = st.value; } };
    e.prepare = [&bank](int stop) { if (stop == 1) { bank = 0; } return true; };
    e.radioFacts = [] { TourPublisher::RadioFacts f; f.scanSent = true; f.setupDone = true; f.deviceRows = 1; return f; };
    TourPublisher tourp(std::move(e));
    tourp.wire();
    auto& tour = ui.global<Tour>();
    long tickNo = 0;
    const auto ticks = [&](int count) { for (int i = 0; i < count; ++i) { tourp.tick(++tickNo); } };

    // off (or never answered, which reaches the publisher the same way): no card, no menu entry, and the menu's own call starts nothing
    ticks(40);
    CHECK(!tourp.active());
    CHECK(!tour.get_open());
    CHECK(!ui.get_modal_busy());
    CHECK(!tourp.entryAllowed());
    CHECK(!tourp.startByHand());
    CHECK(!tour.get_open());

    // on: the welcome card offers itself, and the window knows a sheet is up
    site = true;
    ticks(2);
    CHECK(tourp.active());
    CHECK(tour.get_open());
    CHECK(tour.get_phase() == 1);
    CHECK(ui.get_modal_busy());

    // to stop 1, which moves the window to the SIGNAL bank
    tour.invoke_act(ss("show"), ss(""));
    ticks(2);
    CHECK(tour.get_phase() == 2 && tour.get_radio() == 1);
    tour.invoke_act(ss("next"), ss(""));
    ticks(2);
    CHECK(tour.get_phase() == 3 && tour.get_step() == 1);
    CHECK(bank == 0);

    // OFF IN THE MIDDLE: closed at the next tick, nothing left on the screen, and the person's bank is back
    site = false;
    ticks(1);
    CHECK(!tourp.active());
    CHECK(!tour.get_open());
    CHECK(!ui.get_modal_busy());
    CHECK(bank == 2);
    CHECK(!tourp.entryAllowed());

    // and it does not offer itself a second time in this session when the switch comes back; the menu entry does come back
    site = true;
    ticks(40);
    CHECK(!tour.get_open());
    CHECK(tourp.entryAllowed());
}
}  // namespace

// Run by test_slint_main_screen's main() when it is given --tour-anchors (the ctest test_slint_tour_main): this file has no main() of its own (see CMakeLists.txt).
int runTourAnchorChecks() {
    installHeadlessPlatform();
    auto ui = MainWindow::create();
    ui->set_version(ss("0.99.113"));
    std::vector<SectionRow> rows;
    const char* names[8] = {"Patch", "Source", "Radio", "Audio filters", "Sinks", "Transmit", "Recorder", "Frequency correction"};
    for (int i = 0; i < 8; ++i) { rows.push_back({ss(names[i]), ss(""), ChipTone::Neutral, i == 1, LampState::Off, false}); }
    ui->set_sections(model(std::move(rows)));
    ui->global<WorkspaceModel>().set_can_add(true);
    auto& tour = ui->global<Tour>();

    struct Size { int w, h; };
    const Size sizes[] = {{1440, 900}, {1024, 640}, {1600, 900}, {2560, 1440}};
    for (const Size& s : sizes) {
        ui->set_win_w(static_cast<float>(s.w));
        ui->set_win_h(static_cast<float>(s.h));
        ui->set_view_index(0);
        ui->set_bank_index(0);
        ui->set_rail_folded(false);
        render(ui, s.w, s.h);
        settle(milliseconds(250));   // the rail's 160 ms width animation
        for (int stop = 1; stop <= 8; ++stop) {
            tour.set_raw(TourRect{0, 0, 0, 0});
            tour.set_stop(stop);
            if (stop == 5) { ui->set_bank_index(1); } else if (stop == 1) { ui->set_bank_index(0); }
            render(ui, s.w, s.h);
            const R r = rawOf(*ui);
            const bool ok = r.w >= 8.f && r.h >= 8.f && r.x >= -0.5f && r.y >= -0.5f && r.x <= s.w && r.y <= s.h;   // reported; its VISIBLE part is cut to the window / panel by the host
            if (!ok) { std::printf("      stop %d at %dx%d: raw %.0f,%.0f %.0fx%.0f\n", stop, s.w, s.h, static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h)); }
            CHECK(ok);
            if (stop == 2) { CHECK(r.w > 80.f && r.w < 110.f); }      // the START dome is 92 wide
            if (stop == 3) { CHECK(r.w > s.w * 0.4f); CHECK(r.h > s.h * 0.3f); }   // spectrum and waterfall: the big area
            if (stop == 8) { CHECK(r.y > s.h * 0.85f); }              // the status bar's key sits at the bottom of the window
            if (stop == 6) { CHECK(r.y > 100.f && r.y < 260.f && r.h < 60.f); }   // the PATCH tab is in the tab row under the receiver strip
        }
        // a stop whose control is not there reports nothing: Add a radio is gone at eight radios (can-add false) and its anchor with it
        ui->global<WorkspaceModel>().set_can_add(false);
        tour.set_raw(TourRect{0, 0, 0, 0});
        tour.set_stop(7);
        render(ui, s.w, s.h);
        CHECK(rawOf(*ui).w == 0.f);
        ui->global<WorkspaceModel>().set_can_add(true);
        tour.set_stop(0);
    }
    // the panel folded: the Source row has no width (the host unfolds the rail before the stop; a folded panel is unusable and the stop would be left out)
    ui->set_win_w(1440.f); ui->set_win_h(900.f);
    ui->set_rail_folded(true);
    render(ui, 1440, 900);
    settle(milliseconds(250));
    tour.set_raw(TourRect{0, 0, 0, 0});
    tour.set_stop(1);
    render(ui, 1440, 900);
    CHECK(rawOf(*ui).x + rawOf(*ui).w <= 1440.f + 1);
    ui->set_rail_folded(false);
    checkThePublisherOnTheRealWindow(*ui);
    return testSummary("test_slint_tour_main");
}
