// test_rtlsdr_readback_cache.cpp - A BUSY RTL-SDR ANSWERS A GAIN READBACK WITH THE LAST THING IT REALLY HAD, NOT A ZERO OR THE OPEN'S DEFAULT (review of 0.99.118, drivers finding 6).
//
// gainDb() is a readback with a short lock wait (readbackLock, 50 ms) so that the control thread never waits out a control call that is stuck in a USB transfer. Past
// the wait it answered from the "wanted" values: for a stage nothing had asked for, 0 dB; for the aggregate with nothing asked, the open's 29.7 dB default. A panel
// that read the 0 wrote it back (a queued change recorded 0 dB as its "before", so an undone Cancel wrote 0 dB), and under load the sliders jumped to 0 or 29.7.
//
// Held here on the shipping driver over a fake R820T wire: a control call holds the device (a retune on a bus that is held for 500 ms); a gain readback taken meanwhile
// answers what the radio last really read, for the aggregate and for a stage, after a gain the person set (a value the radio quantised) and at open; and a value that
// WAS asked for and is queued still wins, as it did.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;

namespace {

const std::vector<std::uint8_t> kTunerAnswer = {0x69, 0x00, 0x02, 0x00, 0xA4};

void dressAsR820T(FakeUsbDevice& fake) {
    fake.answerIn(0, 0x0034, 0x0600, kTunerAnswer);
    fake.answerIn(0, 0x00a0, 0x0600, {0x00});
}

// Holds the device for about half a second from another thread (a tune on a bus that does not answer), and calls `during` once it is in there.
template <class During>
void whileBusy(RtlSdrSource& src, FakeUsbDevice& wire, During during) {
    wire.controlHoldMs = 500;
    wire.controlHoldTransfers = 1;
    std::thread holder([&src] { (void)src.setCenterFrequencyHz(101000000.0); });
    std::this_thread::sleep_for(std::chrono::milliseconds(120));   // the holder has the lock; the readback's own wait (50 ms) will run out
    during();
    holder.join();
    wire.controlHoldMs = 0;
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_readback_cache\n");

    // A: at open, nothing asked for: the stage and the aggregate read back what the radio really has, busy or not
    {
        RtlSdrSource src;
        auto fk = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fk);
        FakeUsbDevice* wire = fk.get();
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        // the person sets the AGGREGATE: the radio spreads it over its stages, and no stage was asked for by name
        CHECK(src.setGainDb("TUNER", 10.0));
        // ...then one STAGE, which the radio quantises: the aggregate it reads back is no longer the one asked for
        CHECK(src.setGainDb("MIXER", 7.0));
        const double freeLna = src.gainDb("LNA");
        const double freeAll = src.gainDb("TUNER");
        const double freeMixer = src.gainDb("MIXER");
        std::printf("  free readbacks: LNA %.2f, TUNER %.2f, MIXER %.2f\n", freeLna, freeAll, freeMixer);
        double busyLna = -1.0, busyAll = -1.0, busyMixer = -1.0;
        whileBusy(src, *wire, [&] {
            busyLna = src.gainDb("LNA");
            busyAll = src.gainDb("TUNER");
            busyMixer = src.gainDb("MIXER");
        });
        std::printf("  busy readbacks: LNA %.2f, TUNER %.2f, MIXER %.2f\n", busyLna, busyAll, busyMixer);
        CHECK_NEAR(busyLna, freeLna, 0.001);       // no stage was asked for by name: the real value, not 0.0
        CHECK_NEAR(busyAll, freeAll, 0.001);       // the aggregate after a stage was set: the real value, not the open's 29.7
        CHECK_NEAR(busyMixer, freeMixer, 0.001);   // asked for and applied: the same
        CHECK(wire->controlTimeouts.load() >= 1);  // the holder really was inside a stuck call
    }

    // B: a value that was asked for and is queued behind the busy call still wins (the panel shows what is on its way)
    {
        RtlSdrSource src;
        auto fk = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fk);
        FakeUsbDevice* wire = fk.get();
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        CHECK(src.setGainDb("VGA", 12.0));
        const double freeVga = src.gainDb("VGA");
        double busyVga = -1.0;
        whileBusy(src, *wire, [&] { busyVga = src.gainDb("VGA"); });
        CHECK_NEAR(busyVga, freeVga, 0.001);
        CHECK(freeVga > 0.0);
    }

    return testSummary("test_rtlsdr_readback_cache");
}
