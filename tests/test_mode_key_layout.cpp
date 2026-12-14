// test_mode_key_layout.cpp - the Legacy rail's mode key: where it sits, that it is first, that the title moves right of it, and that a rail too narrow loses the key and not the title.
#include <cstdio>

#include "gui/mode_key_layout.hpp"
#include "gui/win_frame.hpp"

namespace {
int g_fail = 0;
void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++g_fail; }
}
}  // namespace

int main() {
    using cascade::gui::modeKeyBox;
    namespace fr = cascade::gui::frame;
    for (const float m : {22.0f, 27.5f, 33.0f, 44.0f}) {
        const auto b = modeKeyBox(0.0f, 0.0f, 1280.0f, m);
        check(b.fits, "a 1280 px rail carries the key");
        check(b.x0 >= m * 1.1f && b.x0 <= m * 1.2f, "the key is the first thing, clear of the top-left screw");
        check(b.x1 > b.x0 + 3.0f * (b.y1 - b.y0), "the key is wide enough to hold a word");
        check(b.y0 >= 0.0f && b.y1 <= m, "the key sits inside the rail's height");
        check(b.titleX > b.x1, "the engraved name starts right of the key (nothing is covered)");
        const auto narrow = modeKeyBox(0.0f, 0.0f, m * 6.0f, m);
        check(!narrow.fits, "a rail too narrow loses the key");
        check(narrow.titleX == m * 1.15f, "...and the title stays where it always was");
    }
    check(!modeKeyBox(0.0f, 0.0f, 1280.0f, 8.0f).fits, "a rail too short for any key draws none");
    // The caption: the key is a control, never a drag handle; the rest of the rail still is.
    fr::CaptionLayout l;
    l.railHeight = 22.0f;
    l.keys = fr::Rect{1200.0f, 3.0f, 1270.0f, 19.0f};
    l.control = fr::Rect{26.0f, 3.0f, 100.0f, 19.0f};
    check(fr::hitZone(50.0f, 10.0f, 1280.0f, 800.0f, 0.0f, l, false) == fr::Zone::Client, "over the mode key a press reaches the key");
    check(fr::hitZone(600.0f, 10.0f, 1280.0f, 800.0f, 0.0f, l, false) == fr::Zone::Caption, "the rest of the rail is still the caption");
    check(fr::hitZone(1220.0f, 10.0f, 1280.0f, 800.0f, 0.0f, l, false) == fr::Zone::Client, "the three right keys are still keys");
    check(fr::hitZone(10.0f, 10.0f, 1280.0f, 800.0f, 0.0f, l, false) == fr::Zone::Caption, "left of the mode key is still the caption");
    fr::CaptionLayout none;
    none.railHeight = 22.0f;
    check(fr::hitZone(50.0f, 10.0f, 1280.0f, 800.0f, 0.0f, none, false) == fr::Zone::Caption, "with no control rect nothing changes (the old rule)");
    if (g_fail == 0) { std::printf("ALL PASSED\n"); }
    return g_fail == 0 ? 0 : 1;
}
