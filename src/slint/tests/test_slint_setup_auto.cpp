// The rule for RADIO SETUP opening by itself (setup_auto.hpp): the first three launches, no usable radio, never over another sheet or a tour, once a launch, never after "don't show".
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <string>

#include "setup_auto.hpp"

namespace {
int g_checks = 0, g_failed = 0;
}
#define CHECK(c)                                                                                  \
    do {                                                                                          \
        ++g_checks;                                                                               \
        if (!(c)) { ++g_failed; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); }       \
    } while (0)

using namespace foxsdr::slintsetup;

int main() {
    // the file: what is written is read back; anything unreadable is a fresh memory (a damaged file must not keep the page opening for ever, and the count then stops at three anyway)
    {
        Memory m;
        m.launches = 2;
        m.dontShow = true;
        const Memory r = fromText(toText(m));
        CHECK(r.launches == 2 && r.dontShow);
        CHECK(fromText("").launches == 0 && !fromText("").dontShow);
        CHECK(fromText("not a memory").launches == 0);
        CHECK(fromText("launches -4\n").launches == 0);
        CHECK(fromText("launches seven\ndontShow 1\n").launches == 0 && fromText("launches seven\ndontShow 1\n").dontShow);
        CHECK(fromText("launches 999999999999999999999\n").launches == kAutoLaunches + 1);
        CHECK(fromText("launches 2\r\ndontShow 0\r\n").launches == 2);
        // on disk: no folder or no file is a fresh memory; what is written is read back
        CHECK(read("").launches == 0);
        const std::string dir = std::string("setup_auto_test_dir");
        CHECK(write(dir, m));
        CHECK(read(dir).launches == 2 && read(dir).dontShow);
        CHECK(!write("", m));
    }
    // the count: one a launch, and it stops once the page can no longer open by itself
    {
        Memory m;
        for (unsigned i = 1; i <= kAutoLaunches; ++i) { m = countLaunch(m); CHECK(m.launches == i); }
        m = countLaunch(m);
        CHECK(m.launches == kAutoLaunches + 1);
        m = countLaunch(m);
        CHECK(m.launches == kAutoLaunches + 1);
    }
    Moment ok;
    ok.memory.launches = 1;
    ok.programLaunches = 1;
    ok.foundNoRadio = true;
    CHECK(openByItself(ok));
    { Moment m = ok; m.memory.launches = 3; m.programLaunches = 3; CHECK(openByItself(m)); }
    { Moment m = ok; m.memory.launches = 4; CHECK(!openByItself(m)); }              // the fourth start of the new window
    { Moment m = ok; m.programLaunches = 40; CHECK(!openByItself(m)); }             // an install that has been used for a long time is not on its first launches
    { Moment m = ok; m.programLaunches = 0; CHECK(openByItself(m)); }               // no count kept (Usage off): the window's own count decides
    { Moment m = ok; m.memory.launches = 0; CHECK(!openByItself(m)); }              // the launch was not counted: nothing to go on
    { Moment m = ok; m.memory.dontShow = true; CHECK(!openByItself(m)); }
    { Moment m = ok; m.foundNoRadio = false; CHECK(!openByItself(m)); }             // a radio is usable, or the answer is not in
    { Moment m = ok; m.otherSheetUp = true; CHECK(!openByItself(m)); }
    { Moment m = ok; m.tourMayStillCome = true; CHECK(!openByItself(m)); }
    { Moment m = ok; m.tourSeen = true; CHECK(!openByItself(m)); }
    { Moment m = ok; m.done = true; CHECK(!openByItself(m)); }
    // AFTER THE FIRST-TIME SETUP, "no radio at all" is not news (0.99.122; the Classic window's rule): a person who said they have no radio yet was shown the page again.
    // A radio that IS there and cannot be used still opens it, and a profile that never saw the setup behaves as before.
    for (unsigned launch = 1; launch <= kAutoLaunches; ++launch) {
        Moment m = ok;
        m.memory.launches = launch;
        m.programLaunches = launch;
        m.noRadioOnUsb = true;
        m.setupShown = true;
        CHECK(!openByItself(m));
        m.noRadioOnUsb = false;   // a radio is there
        CHECK(openByItself(m));
        m.noRadioOnUsb = true;
        m.setupShown = false;     // the setup was never seen here
        CHECK(openByItself(m));
    }
    std::printf("test_slint_setup_auto: %d checks, %d failed\n", g_checks, g_failed);
    return g_failed == 0 ? 0 : 1;
}
