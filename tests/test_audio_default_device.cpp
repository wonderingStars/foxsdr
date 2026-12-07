// "System default" opens the device that FOLLOWS Windows' default output (deep check 4, fix F2).
//
// THE FIELD: 50 of the 64 "the sound output stopped and the watchdog restarted it" reports were on Windows' MME host with "system default" chosen. PortAudio's
// default output on that host is a NUMBERED device, the one Windows preferred when PortAudio started. Measured on a real PC with silent streams (the report of
// deep check 4, section 8): a stream on the number stays on the old endpoint when the person changes the default, and dies for good when that endpoint goes
// away; a stream on the host's first output, the sound mapper, moved with the default both times and was never refused while any output existed.
//
// This pins the choice (sink/audio_default_device.hpp). The behaviour on real devices is not something a headless test can show: it was measured with
// D:/foxsdr-build/prep/session-2026-12-07/deep/scratch-4/repro-default-output.ps1 (FoxSDR's own session read from outside while the default was changed).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "sink/audio_default_device.hpp"
#include "test_check.hpp"

using cascade::sink::systemDefaultOutputChoice;

int main() {
    // MME: the host's first output (the sound mapper), not the numbered device PortAudio calls the default. The numbers are the ones a PC with one input
    // and four outputs gives: 0 input mapper, 1 the input, 2 OUTPUT MAPPER, 3..6 the numbered outputs, the default being number 0 = index 3.
    CHECK(systemDefaultOutputChoice(true, 3, 2) == 2);
    // The same when Windows preferred another number at start-up, and when the mapper happens to be the default already.
    CHECK(systemDefaultOutputChoice(true, 5, 2) == 2);
    CHECK(systemDefaultOutputChoice(true, 2, 2) == 2);
    // MME, and the walk found no device with output channels: PortAudio's own answer stands.
    CHECK(systemDefaultOutputChoice(true, 3, -1) == 3);
    // No default output at all stays "no device" (the caller refuses the open with "no default output device"), whatever the walk found.
    CHECK(systemDefaultOutputChoice(true, -1, 2) < 0);
    CHECK(systemDefaultOutputChoice(true, -1, -1) < 0);
    CHECK(systemDefaultOutputChoice(false, -1, 4) < 0);
    // Every other host API (WASAPI, ALSA, CoreAudio, ...): PortAudio's default, unchanged. Their first output device is just a device.
    CHECK(systemDefaultOutputChoice(false, 7, 5) == 7);
    CHECK(systemDefaultOutputChoice(false, 0, 0) == 0);
    CHECK(systemDefaultOutputChoice(false, 4, -1) == 4);
    return testSummary("test_audio_default_device");
}
