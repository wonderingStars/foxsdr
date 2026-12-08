// What the screen remembers of the spectrum and waterfall choices (../screenlook_logic.cpp): the saved text goes out and comes back, choice by choice; a damaged or foreign text keeps the
// defaults; the band zoom is put back once, when the list offers it, and not after the user has touched the zoom.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "screenlook_logic.hpp"
#include "spectrum_extras.hpp"
#include "test_check.hpp"

#include <cstdio>
#include <string>
#include <vector>

using namespace foxsdr::slintscreen;

namespace {

// Each of the nine, by itself and all together, through the text and back: a choice left out of the writer or the reader fails here by name.
void testEveryChoiceSurvivesTheText() {
    const ScreenChoices fresh;
    CHECK(fresh.traceMode == 1 && fresh.palette == 0 && fresh.speed == 0 && fresh.stamps == 0 && fresh.shape == 0 && fresh.peaks == 0 && fresh.tuneStepHz == 10000.0 && fresh.zoom.empty() && fresh.netKind.empty());
    const auto back = [&](const ScreenChoices& c) { return parseScreenChoices(screenChoicesText(c), ScreenChoices{}); };
    for (int v = 0; v < kTraceModeCount; ++v) { ScreenChoices c; c.traceMode = v; CHECK(back(c).traceMode == v); }
    for (int v = 0; v < foxsdr::slintextras::kPaletteCount; ++v) { ScreenChoices c; c.palette = v; CHECK(back(c).palette == v); }
    for (int v = 0; v < foxsdr::slintextras::kSpeedCount; ++v) { ScreenChoices c; c.speed = v; CHECK(back(c).speed == v); }
    for (int v = 0; v < kStampModeCount; ++v) { ScreenChoices c; c.stamps = v; CHECK(back(c).stamps == v); }
    for (int v = 0; v < kTraceShapeCount; ++v) { ScreenChoices c; c.shape = v; CHECK(back(c).shape == v); }
    for (int v = 0; v < kPeakChoiceCount; ++v) { ScreenChoices c; c.peaks = v; CHECK(back(c).peaks == v); }
    for (const double v : {1000.0, 6250.0, 12500.0, 25000.0, 100000.0}) { ScreenChoices c; c.tuneStepHz = v; CHECK(back(c).tuneStepHz == v); }
    for (const std::string& v : {std::string(), zoomKeyAroundTuned(200e3), zoomKeyOfBand("40 m Amateur"), zoomKeyOfBand("Marine; ship=1, coast")}) {
        ScreenChoices c; c.zoom = v; CHECK(back(c).zoom == v);
    }
    // (lane UB1) the type under "Network radios", also beside a band name that holds the separators (the zoom takes the rest of the text)
    for (const std::string& v : {std::string(), std::string("hpsdr2"), std::string("g33ddc")}) { ScreenChoices c; c.netKind = v; CHECK(back(c).netKind == v); }
    { ScreenChoices c; c.netKind = "sdriq"; c.zoom = zoomKeyOfBand("Marine; netkind=fobos"); CHECK(back(c).netKind == "sdriq" && back(c).zoom == c.zoom); }
    ScreenChoices all;
    all.traceMode = 2; all.palette = 11; all.speed = 3; all.stamps = 1; all.shape = 2; all.peaks = 2; all.tuneStepHz = 25000.0; all.zoom = zoomKeyAroundTuned(200e3); all.netKind = "hpsdr1";
    CHECK(back(all) == all);
    std::printf("  saved text: %s\n", screenChoicesText(all).c_str());
}

void testADamagedTextKeepsTheDefaults() {
    const ScreenChoices d;
    CHECK(parseScreenChoices("", d) == d);
    CHECK(parseScreenChoices("garbage;;;=;trace", d) == d);
    CHECK(parseScreenChoices("trace=9;map=99;speed=-1;stamps=3;shape=7;peaks=4;step=0", d) == d);
    CHECK(parseScreenChoices("trace=two;map=1.5;step=nan", d) == d);
    CHECK(parseScreenChoices("step=1e12", d) == d);
    CHECK(parseScreenChoices("netkind=;netkind=Two Words;netkind=abcdefghijklmnopqrstuvwxyz", d) == d);
    // one bad value does not cost its neighbours, and a key from a newer build is stepped over
    const ScreenChoices m = parseScreenChoices("trace=3;newer=9;map=99;shape=1", d);
    CHECK(m.traceMode == 3 && m.shape == 1 && m.palette == 0);
    // a band name long enough to be nonsense is not kept (the settings value is capped)
    ScreenChoices huge; huge.zoom = zoomKeyOfBand(std::string(2000, 'b'));
    CHECK(screenChoicesText(huge).size() <= 512);
}

void testTheZoomIsPutBackOnce() {
    const std::vector<std::string> before{std::string()};
    const std::vector<std::string> after{std::string(), zoomKeyOfBand("40 m Amateur"), zoomKeyAroundTuned(50e3), zoomKeyAroundTuned(200e3)};
    CHECK(zoomChoiceOf(after, zoomKeyAroundTuned(200e3)) == 3);
    CHECK(zoomChoiceOf(after, zoomKeyOfBand("40 m Amateur")) == 1);
    CHECK(zoomChoiceOf(after, zoomKeyOfBand("2 m Amateur")) == -1);
    CHECK(zoomChoiceOf(after, std::string()) == -1);   // the full span: nothing to put back
    ZoomRestore r;
    r.arm(zoomKeyAroundTuned(200e3));
    CHECK(r.pending());
    CHECK(r.due(1, before) == -1);                     // the list does not offer it yet
    CHECK(r.pending());
    CHECK(r.due(5, after) == 3);
    CHECK(!r.pending());
    CHECK(r.due(6, after) == -1);                      // once only
    ZoomRestore touched;
    touched.arm(zoomKeyAroundTuned(200e3));
    touched.cancel();                                  // the user zoomed by hand first
    CHECK(touched.due(5, after) == -1);
    ZoomRestore started;
    started.arm(zoomKeyOfBand("40 m Amateur"));
    CHECK(started.due(5000, after) == 1);              // a receiver started minutes later still gets it: the window runs from the first spectrum
    ZoomRestore late;
    late.arm(zoomKeyOfBand("40 m Amateur"));
    CHECK(late.due(5000, before) == -1);
    CHECK(late.due(5000 + ZoomRestore::kWindowTicks + 1, after) == -1);   // a band that turns up much later does not move the picture
    CHECK(!late.pending());
    ZoomRestore none;
    none.arm(std::string());
    CHECK(!none.pending());
}

}  // namespace

int main() {
    std::printf("test_slint_host_screenlook\n");
    testEveryChoiceSurvivesTheText();
    testADamagedTextKeepsTheDefaults();
    testTheZoomIsPutBackOnce();
    return testSummary("test_slint_host_screenlook");
}
