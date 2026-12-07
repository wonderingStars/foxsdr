// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// WHICH PORTAUDIO DEVICE "THE SYSTEM DEFAULT" OPENS (deep check 4 of the 7 Dec 2026 fault feed, fix F2).
//
// THE FIELD. 64 `audio` issue reports said "the sound output stopped and the watchdog restarted it"; 57 of them on
// Windows' MME host, 50 of those on "system default". Nothing in FoxSDR had stopped the sound.
//
// THE CAUSE, MEASURED ON A REAL PC (Windows 11 22631, four working outputs, streams of zeros, the endpoint each stream
// was on read from outside the program; D:/foxsdr-build/prep/session-2026-12-07/deep/REPORT-DEEP-4.md section 8).
// PortAudio's MME host lists the SOUND MAPPER first and then Windows' numbered wave-out devices, and names as its
// default output the NUMBER Windows preferred at the moment PortAudio started (pa_win_wmme.c, DRVM_MAPPER_PREFERRED_GET).
// A stream opened on a number is tied to the endpoint that had that number at that moment:
//   * the person changes the default output in Windows: the stream stays on the old endpoint (no error, no log line);
//   * that endpoint goes away (a monitor's sound when the display sleeps, a headset, a USB device, a driver restart):
//     every write is refused (MMSYSERR_NODRIVER, 6) and never accepted again, PortAudio ends the stream, and the
//     watchdog re-opens it and files a report - and FoxSDR then stays on the fallback endpoint after the first is back.
// A stream opened on the SOUND MAPPER, beside it in the same process through the same changes: moved to the new
// default within a second, moved back when the default was put back, and never had a write refused while any output
// existed. That is what "system default" means, so that is what it opens.
//
// (With NO working output at all both kinds are refused, a new open answers "device ID out of range", and the watchdog
// is still the right response: it retries until a device exists. That was reproduced too.)
//
// Pure, so that it is tested without a sound device (tests/test_audio_default_device.cpp); AudioOut::openLocked hands
// it the facts of the PortAudio list.
#pragma once

namespace cascade::sink {

// hostIsMme        the host API of PortAudio's default output device is Windows MME
// hostDefault      PortAudio's default output device (its index), or negative when there is none
// hostFirstOutput  the first device of that host API that has output channels (on MME: the sound mapper), or negative
//                  when the walk found none
// Returns the device index to open for "the system default"; negative means there is no device (the caller refuses).
inline int systemDefaultOutputChoice(bool hostIsMme, int hostDefault, int hostFirstOutput) {
    if (hostDefault < 0) { return hostDefault; }
    return (hostIsMme && hostFirstOutput >= 0) ? hostFirstOutput : hostDefault;
}

}  // namespace cascade::sink
