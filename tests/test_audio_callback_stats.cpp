// THE SOUND OUTPUT'S CALLBACK TIMING, AND THE RULE FOR A RADIO THAT SENDS TOO LITTLE (0.99.121, lane SB1).
//
// Field group 25B7DE ("audio buffer too shallow, PC fell behind", 14 reports from 0.99.120): in ten of the fourteen every
// thread the program owns was healthy in every minute logged, and the sink still counted 1 to 7 starved callbacks. The
// only part of the chain the log could not see was the device's own callback: how often it came, how large a request it
// made, and whether PortAudio flagged an underflow. These tests hold the counters that now carry that into the minute's
// log line (sink::AudioOut::takeCallbackStats), and the pure rule (sink::sourceShareShort) for the other group: a radio
// that delivered a fraction of its nominal rate (Pluto at 30.72 MS/s delivering about 2 MS/s), where a deeper buffer
// cannot help and "this computer fell behind" is false.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdint>
#include <thread>
#include <vector>

#include "sink/audio_out.hpp"
#include "test_check.hpp"

using cascade::sink::AudioOut;

int main() {
    // --- the counters: callbacks, frames, the largest request, the longest gap -------------------------------
    {
        AudioOut out;
        std::vector<float> dst(4800 * 2);
        AudioOut::pullBlock(&out, dst.data(), 480);
        std::this_thread::sleep_for(std::chrono::milliseconds(70));   // a late callback
        AudioOut::pullBlock(&out, dst.data(), 1024);
        AudioOut::pullBlock(&out, dst.data(), 480);
        const auto s = out.takeCallbackStats();
        CHECK(s.callbacks == 3);
        CHECK(s.frames == 480u + 1024u + 480u);
        CHECK(s.largestRequestFrames == 1024u);
        // the first callback has no predecessor: only the two later ones have a gap, and the longest is the sleep
        CHECK(s.longestGapUs >= 60000u);
        CHECK(s.longestGapUs < 5000000u);
        CHECK(s.deviceUnderflows == 0);

        // A TAKE STARTS THE NEXT MINUTE OVER
        const auto again = out.takeCallbackStats();
        CHECK(again.callbacks == 0);
        CHECK(again.frames == 0);
        CHECK(again.longestGapUs == 0);
        CHECK(again.largestRequestFrames == 0);
    }

    // --- PortAudio's underflow flag, counted from the trampoline's flags ------------------------------------------
    {
        AudioOut out;
        out.noteDeviceFlagsForTest(true);
        out.noteDeviceFlagsForTest(false);
        out.noteDeviceFlagsForTest(true);
        CHECK(out.takeCallbackStats().deviceUnderflows == 2);
        CHECK(out.takeCallbackStats().deviceUnderflows == 0);
    }

    // --- A RE-OPEN IS NOT A LATE CALLBACK: the gap across a closed stream is not counted -------------------
    {
        AudioOut out;
        std::vector<float> dst(480 * 2);
        AudioOut::pullBlock(&out, dst.data(), 480);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        out.noteOpenForTest();                                       // the stream was opened again in between
        AudioOut::pullBlock(&out, dst.data(), 480);
        CHECK(out.takeCallbackStats().longestGapUs < 60000u);
    }

    // --- THE SHORTFALL RULE: pure --------------------------------------------------------------------------------
    {
        using cascade::sink::sourceShareShort;
        CHECK(sourceShareShort(0.02));     // the Pluto at 30.72 MS/s
        CHECK(sourceShareShort(0.37));     // an RX888 at 8 MS/s
        CHECK(sourceShareShort(0.59));
        CHECK(!sourceShareShort(0.60));    // the line is 0.6 of nominal, exclusive
        CHECK(!sourceShareShort(0.90));    // a healthy radio, whose clock is a little off
        CHECK(!sourceShareShort(1.00));
        CHECK(!sourceShareShort(1.40));    // a backlog catching up
        CHECK(!sourceShareShort(0.0 - 1.0));   // "not judged" is a negative share
        CHECK(sourceShareShort(0.0));      // a radio that delivered nothing in a minute it was running
    }

    return testSummary("test_audio_callback_stats");
}
