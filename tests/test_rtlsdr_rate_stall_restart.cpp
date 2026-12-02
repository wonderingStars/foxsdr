// test_rtlsdr_rate_stall_restart.cpp - ONE STALLED TRANSFER DURING AN RTL-SDR RATE CHANGE MUST NOT CONDEMN THE RADIO (review of 0.99.118, drivers finding 2).
//
// A rate change is stop stream, chipRate, start stream, all inside the ONE control operation that controlLock() opens (Rtl2832u::beginOperation). Once one
// transfer in chipRate times out, the chip object fails every later transfer in that operation without reaching USB, so startStreamLocked()'s resetBuffer()
// failed at once and setSampleRateHz() called noteFault("restarting the stream after a rate change"): a radio whose bus answered again a moment later was
// latched dead and had to be picked again. At 0.99.117 the restart was tried and the stream came back. The restart must get its own try.
//
// This opens the SHIPPING driver on a fake wire, starts an endless stream, makes exactly ONE control transfer time out (FakeUsbDevice::controlHoldTransfers),
// and changes the rate. It holds that the radio is not faulted, the stream was started again, and samples flow again. A second case holds that a bus that is
// STILL silent for the restart is a fault (the radio is gone), so the fix does not hide a dead radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <functional>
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

std::size_t drain(RtlSdrSource& src, std::size_t want, int ms) {
    std::vector<std::complex<float>> buf(4096);
    std::size_t total = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (total < want && std::chrono::steady_clock::now() < until) { total += src.read(buf.data(), buf.size()); }
    return total;
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_rate_stall_restart\n");

    // A: ONE transfer in the rate change stalls, the bus then answers: the restart is tried, the radio lives.
    {
        RtlSdrSource src;
        auto fk = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fk);
        FakeUsbDevice* live = fk.get();
        live->bulkEndless = true;
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(drain(src, 4096, 3000) == 4096);
        const int startsBefore = live->streamStarts;
        live->controlTimeouts = 0;
        live->controlHoldMs = 500;           // a transfer held for the whole bound times out
        live->controlHoldTransfers = 1;      // exactly one; the bus answers again after it
        const bool landed = src.setSampleRateHz(1024000.0);
        std::printf("  one stalled transfer: setSampleRateHz %d, timeouts %d, faulted %d, stream starts %d -> %d\n", landed ? 1 : 0, live->controlTimeouts.load(),
                    src.faulted() ? 1 : 0, startsBefore, live->streamStarts);
        CHECK(live->controlTimeouts.load() == 1);       // the stall really happened
        CHECK(!src.faulted());                          // not condemned
        CHECK(!src.deviceDead());
        CHECK(live->streamStarts == startsBefore + 1);  // the restart was tried and worked
        CHECK(drain(src, 4096, 3000) == 4096);          // and samples flow again
        src.stop();
    }

    // B: the bus does NOT answer for the restart either: that is a fault, as before.
    {
        RtlSdrSource src;
        auto fk = std::make_unique<FakeUsbDevice>();
        dressAsR820T(*fk);
        FakeUsbDevice* live = fk.get();
        live->bulkEndless = true;
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(drain(src, 4096, 3000) == 4096);
        live->controlHoldMs = 500;           // every transfer stalls, for good
        live->controlHoldTransfers = -1;
        CHECK(!src.setSampleRateHz(1024000.0));
        std::printf("  bus silent for good: faulted %d, error: %s\n", src.faulted() ? 1 : 0, src.lastError());
        CHECK(src.faulted());
        live->controlHoldMs = 0;
        src.stop();
    }

    return testSummary("test_rtlsdr_rate_stall_restart");
}
