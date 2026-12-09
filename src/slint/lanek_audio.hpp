// lanek_audio.hpp - SCREEN LANE K's TWO SOUND PATHS (docs/multi-radio-records/screen-k.md): the sonification tone and the spoken readout, each on the Windows default output and nowhere else.
//
//   ToneOut        a waveOut device (Windows) or an ALSA PCM (Linux: FOXSDR_ALSA_DEVICE, else "default"; test_slint_host_toneout measures what it writes to a file-writing PCM) fed 50 ms blocks
//                  of the access lane's ToneRenderer from the window's tick (the tick refills the blocks the device has finished). On Windows the device is opened and closed on short-lived threads, and
//                  start() waits at most a quarter of a second for it: a sound system that does not answer cannot hold the window. Nobody has listened to the Linux one either.
//   makeSpeaker    SAPI 5 on the default voice and the default output, asynchronous (the call returns at once; a new utterance may purge the one still speaking).
//
// Neither is ever opened in a bounded run or a test (the publisher's `bounded`), and neither is a radio: a screen reader or a tone is the user's own choice, off until switched on.
// NOBODY HAS LISTENED to either (docs/multi-radio-records/screen-k.md): they are written from the Windows documentation and proven only up to the call that opens the device.
// With FOXSDR_CI_NULL_AUDIO=1 (sink/audio_silence.hpp) neither reaches the sound system: the tone starts with no device, and the speaker is the recording stand-in.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "core/access_sonify.hpp"
#include "core/access_speech.hpp"

namespace foxsdr::slintlanek {

class ToneOut {
public:
    ToneOut();
    ~ToneOut();
    ToneOut(const ToneOut&) = delete;
    ToneOut& operator=(const ToneOut&) = delete;
    // Opens the device on the first use; false when there is none or it refused (the reason in lastError()). On Windows an open that has not answered in a quarter of a second is true and running(): feed()
    // takes the answer when it comes, and a refusal then leaves running() false.
    bool start();
    void stop();
    bool running() const;
    // True while running with no device at all: the null-sound switch is on (sink/audio_silence.hpp).
    bool nullOutput() const;
    // Refills any finished block with the tone for `params` (call once a tick while running).
    void feed(const cascade::core::access::ToneParams& params);
    const std::string& lastError() const;

    // WHAT THE LAST FAILURE WAS, for the owner's count of refused sound outputs (core/health_events.hpp noteSoundFail takes the host API and one of five reasons, never the OS's text). Set at
    // the same places lastError() is: the output would not open, would not take 22.05 kHz stereo, or died while it played. The window maps it to its health word where it sees the
    // failure (lanek_publish.cpp); this unit stays free of the health ledger so that its Linux test builds without it.
    enum class Api { Mme, Alsa };
    enum class Reason { NoDevice, Busy, Format, Host, Other };
    struct Failure {
        Api api = Api::Mme;
        Reason reason = Reason::Other;
    };
    const Failure& lastFailure() const;

    // TEST SEAM (Windows): stands in for waveOutOpen on whatever thread the open runs on; what it returns is the MMRESULT (0 = opened). An output "opened" through it is silent: no sound call is made for
    // it. An empty function removes it.
    static void setOpenForTest(std::function<unsigned()> open);

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

// nullptr off Windows or when SAPI cannot be created.
std::unique_ptr<cascade::core::access::Speaker> makeDeviceSpeaker();

}  // namespace foxsdr::slintlanek
