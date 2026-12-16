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

#include "source/airspy_source.hpp"
#include "source/airspyhf_source.hpp"
#include "source/fobos_source.hpp"
#include "source/hackrf_source.hpp"
#include "source/hydrasdr_source.hpp"
#include "source/iq_file_source.hpp"
#include "source/mirisdr_source.hpp"
#include "source/pluto_source.hpp"
#include "source/raw_iq_net_source.hpp"
#include "source/rtl_tcp_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/rx888_source.hpp"
#include "source/sdrplay_source.hpp"
#include "source/siggen_source.hpp"
#include "source/soapy_source.hpp"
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

    // --- THE LINE FOR A USB RADIO WHOSE UNIT IS SHOWN (0.99.122, lane SF2): 0.85, exclusive ----------------------------
    {
        using cascade::sink::kSourceShareShortBelowUsb;
        using cascade::sink::sourceShareShort;
        CHECK(sourceShareShort(0.61, kSourceShareShortBelowUsb));     // a B200 on USB 2 at 10 MS/s
        CHECK(sourceShareShort(0.84, kSourceShareShortBelowUsb));
        CHECK(!sourceShareShort(0.85, kSourceShareShortBelowUsb));
        CHECK(!sourceShareShort(0.99, kSourceShareShortBelowUsb));
        CHECK(!sourceShareShort(0.0 - 1.0, kSourceShareShortBelowUsb));
        CHECK(!sourceShareShort(0.61));                                // every other radio keeps 0.6
    }

    // --- WHAT EACH SOURCE CLASS IS (source::RateSupply): a class added to the USB list must show its unit --------------
    {
        using cascade::source::RateSupply;
        const auto kind = [](const cascade::source::IqSource& s) { return s.rateSupply(); };
        // slow by design: never called short
        CHECK(kind(cascade::source::SigGenSource(2.0e6)) == RateSupply::NotARadio);
        CHECK(kind(cascade::source::IqFileSource()) == RateSupply::NotARadio);
        CHECK(kind(cascade::source::RawIqNetSource()) == RateSupply::NotARadio);
        // USB radios whose converter turns a fixed number of bytes into one counted sample at the programmed rate
        CHECK(kind(cascade::source::RtlSdrSource()) == RateSupply::UsbRadio);
        CHECK(kind(cascade::source::HackRfSource()) == RateSupply::UsbRadio);
        CHECK(kind(cascade::source::AirspySource()) == RateSupply::UsbRadio);
        CHECK(kind(cascade::source::AirspyHfSource()) == RateSupply::UsbRadio);
        CHECK(kind(cascade::source::Rx888Source()) == RateSupply::UsbRadio);
        CHECK(kind(cascade::source::MiriSdrSource()) == RateSupply::UsbRadio);
        // not shown, or across a network: the 0.6 line
        CHECK(kind(cascade::source::HydraSdrSource()) == RateSupply::Radio);
        CHECK(kind(cascade::source::SoapySource()) == RateSupply::Radio);
        CHECK(kind(cascade::source::PlutoSource()) == RateSupply::Radio);
        CHECK(kind(cascade::source::RtlTcpSource()) == RateSupply::Radio);
        CHECK(kind(cascade::source::SdrPlaySource()) == RateSupply::Radio);
        CHECK(kind(cascade::source::FobosSource()) == RateSupply::Radio);
    }

    return testSummary("test_audio_callback_stats");
}
