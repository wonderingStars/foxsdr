// test_rtlsdr_stream_start_reset.cpp - ONE REFUSED ENDPOINT RESET AT A STREAM START MUST NOT CLOSE AN OPEN RTL-SDR, AND A RESET THAT STAYS REFUSED SAYS WHY.
//
// 0.99.118 field reports: a radio that had been open and streaming was closed with "starting the stream: the radio would not reset its endpoint before
// streaming". The stream start makes two writes to the USB block's endpoint control register; one refusal of either was final, and the sentence dropped the
// transport's own words, so no report could say whether the write timed out, was refused or the device had gone.
//
// This opens the SHIPPING driver on a fake wire and holds, for a start() after a stop() and for a rate change's restart: a reset refused once, or timed out
// once, keeps the radio open and samples flow. A reset refused for good is still a fault, and its words carry the transport's.
//
// And the field's own order: the receiver is stopped with the radio open, the dongle leaves and comes back, the person presses play. A start whose reset stays
// refused on a radio that can be re-opened goes to the driver's re-open instead of closing the radio; only a dongle that does not come back is a fault.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "source/rtl2832u.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeControl;
using cascade::usb::FakeUsbDevice;

namespace {

const std::vector<std::uint8_t> kTunerAnswer = {0x69, 0x00, 0x02, 0x00, 0xA4};

std::size_t drain(RtlSdrSource& src, std::size_t want, int ms) {
    std::vector<std::complex<float>> buf(4096);
    std::size_t total = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (total < want && std::chrono::steady_clock::now() < until) { total += src.read(buf.data(), buf.size()); }
    return total;
}

// A fake R820T dongle whose stream never runs dry.
std::unique_ptr<FakeUsbDevice> goodFake() {
    auto fk = std::make_unique<FakeUsbDevice>();
    fk->answerIn(0, 0x0034, 0x0600, kTunerAnswer);
    fk->answerIn(0, 0x00a0, 0x0600, {0x00});
    fk->bulkEndless = true;
    return fk;
}

// An open radio that is streaming: stopped, it is where a person is when they press play again.
struct Rig {
    RtlSdrSource src;
    FakeUsbDevice* live = nullptr;
    Rig() {
        auto fk = goodFake();
        live = fk.get();
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(drain(src, 4096, 3000) == 4096);
    }
};

bool isEndpointReset(const FakeControl& c) { return c.value == cascade::source::kRegUsbEpaCtl; }

// Stop, and take what the ring still holds: samples read after this are the next stream's.
void stopAndEmpty(RtlSdrSource& src) {
    src.stop();
    std::vector<std::complex<float>> buf(4096);
    while (src.read(buf.data(), buf.size()) > 0) {}
}

// Refuses the next `times` writes to the endpoint control register (-1 = every one), as a stalled control transfer does.
std::shared_ptr<std::atomic<int>> refuseResets(FakeUsbDevice& f, int times) {
    auto seen = std::make_shared<std::atomic<int>>(0);
    f.refuseControlOut = [seen, times](const FakeControl& c) {
        if (!isEndpointReset(c)) { return false; }
        const int n = seen->fetch_add(1);
        return times < 0 || n < times;
    };
    return seen;
}

void holdsAlive(Rig& r, int startsBefore) {
    CHECK(!r.src.faulted());
    CHECK(!r.src.deviceDead());
    CHECK(r.live->streamStarts == startsBefore + 1);
    CHECK(drain(r.src, 4096, 3000) == 4096);
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_stream_start_reset\n");

    // A: start() after a stop(), the first reset write refused once.
    {
        Rig r;
        stopAndEmpty(r.src);
        const int starts = r.live->streamStarts;
        auto seen = refuseResets(*r.live, 1);
        const bool ok = r.src.start();
        std::printf("  A start, one refusal: %d, faulted %d, reset writes %d, error: %s\n", ok ? 1 : 0, r.src.faulted() ? 1 : 0, seen->load(), r.src.lastError());
        CHECK(ok);
        CHECK(seen->load() >= 3);   // the first one really was refused, and both writes were made again
        holdsAlive(r, starts);
        r.src.stop();
    }

    // B: start() after a stop(), one control transfer times out.
    {
        Rig r;
        stopAndEmpty(r.src);
        const int starts = r.live->streamStarts;
        r.live->controlTimeouts = 0;
        r.live->controlHoldMs = 500;
        r.live->controlHoldTransfers = 1;
        const bool ok = r.src.start();
        std::printf("  B start, one timeout: %d, faulted %d, timeouts %d, error: %s\n", ok ? 1 : 0, r.src.faulted() ? 1 : 0, r.live->controlTimeouts.load(), r.src.lastError());
        CHECK(r.live->controlTimeouts.load() == 1);
        CHECK(ok);
        holdsAlive(r, starts);
        r.src.stop();
    }

    // C: a rate change on a running stream, the restart's first reset write refused once.
    {
        Rig r;
        const int starts = r.live->streamStarts;
        auto seen = refuseResets(*r.live, 1);
        const bool ok = r.src.setSampleRateHz(1024000.0);
        std::printf("  C rate change, one refusal: %d, faulted %d, reset writes %d, error: %s\n", ok ? 1 : 0, r.src.faulted() ? 1 : 0, seen->load(), r.src.lastError());
        CHECK(ok);
        CHECK(seen->load() >= 3);
        holdsAlive(r, starts);
        r.src.stop();
    }

    // D: a rate change on a running stream, the restart's first reset write times out once.
    {
        Rig r;
        const int starts = r.live->streamStarts;
        auto seen = std::make_shared<std::atomic<int>>(0);
        // Held past the 500 ms control timeout and then failed, on the reset's own first write: the chip object reads that as a timeout, by the time it took.
        r.live->refuseControlOut = [seen](const FakeControl& c) {
            if (!isEndpointReset(c) || seen->fetch_add(1) != 0) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            return true;
        };
        const bool ok = r.src.setSampleRateHz(1024000.0);
        std::printf("  D rate change, one timeout: %d, faulted %d, reset writes %d, error: %s\n", ok ? 1 : 0, r.src.faulted() ? 1 : 0, seen->load(), r.src.lastError());
        CHECK(ok);
        CHECK(seen->load() >= 3);   // the timed-out one, then both writes of the second try
        holdsAlive(r, starts);
        r.src.stop();
    }

    // E: the reset is refused for good: still a fault, tried twice and no more, and the words carry the transport's.
    {
        Rig r;
        stopAndEmpty(r.src);
        auto seen = refuseResets(*r.live, -1);
        CHECK(!r.src.start());
        const std::string said = r.src.lastError();
        std::printf("  E start, refused for good: faulted %d, reset writes %d, error: %s\n", r.src.faulted() ? 1 : 0, seen->load(), said.c_str());
        CHECK(r.src.faulted());
        CHECK(r.src.faultedWhile() == "starting the stream");
        CHECK(seen->load() == 4);   // two writes, twice
        CHECK(said.find("would not reset its endpoint before streaming: ") != std::string::npos);
        CHECK(said.find("fake: the device stalled this transfer") != std::string::npos);
        r.src.stop();
    }

    // F: the person stops, the dongle leaves and comes back (or the handle dies in sleep), the person presses play: the radio is opened again and streams.
    {
        Rig r;
        CHECK(r.src.setSampleRateHz(1024000.0));
        stopAndEmpty(r.src);
        auto fresh = std::make_shared<std::atomic<FakeUsbDevice*>>(nullptr);
        auto opens = std::make_shared<std::atomic<int>>(0);
        r.src.setReopenForTest([fresh, opens](std::string&, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = true;
            opens->fetch_add(1);
            auto next = goodFake();
            fresh->store(next.get());
            return next;
        });
        r.src.setReopenBoundsForTest(3000, 20);
        r.live->failControlAfter = r.live->controlCalls;   // the old handle is dead: every control write on it is refused
        const bool ok = r.src.start();
        r.live = nullptr;                                  // the re-open frees the dead device
        const std::size_t got = drain(r.src, 4096, 8000);
        std::printf("  F start on a dead handle, radio back: %d, samples %zu, re-opens %d, faulted %d, error: %s\n", ok ? 1 : 0, got, opens->load(), r.src.faulted() ? 1 : 0, r.src.lastError());
        CHECK(ok);
        CHECK(got == 4096);
        CHECK(opens->load() == 1);
        CHECK(!r.src.faulted());
        CHECK(!r.src.deviceDead());
        CHECK(r.src.isOpen());
        CHECK(r.src.sampleRateHz() == 1024000.0);   // the settings were put back
        CHECK(std::string(r.src.lastError()).empty());
        stopAndEmpty(r.src);
        // and the next stop and play are ordinary ones
        CHECK(r.src.start());
        CHECK(drain(r.src, 4096, 3000) == 4096);
        CHECK(opens->load() == 1);
        r.src.stop();
    }

    // G: the same, but the dongle does not come back: the radio is closed, and the words say it left and what the transport said at the start.
    {
        Rig r;
        stopAndEmpty(r.src);
        r.src.setReopenForTest([](std::string&, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = false;
            return nullptr;
        });
        r.src.setReopenBoundsForTest(300, 20);
        r.live->failControlAfter = r.live->controlCalls;
        const bool ok = r.src.start();
        r.live = nullptr;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
        while (!r.src.faulted() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        const std::string said = r.src.lastError();
        std::printf("  G start on a dead handle, radio gone: %d, faulted %d, while '%s': %s\n", ok ? 1 : 0, r.src.faulted() ? 1 : 0, r.src.faultedWhile().c_str(), said.c_str());
        CHECK(ok);   // the radio is being looked for: the answer comes from that
        CHECK(r.src.faulted());
        CHECK(r.src.faultedWhile() == "starting the stream");
        CHECK(said.find("left the USB bus") != std::string::npos);
        CHECK(said.find("would not reset its endpoint before streaming: fake: control transfer failed") != std::string::npos);
        r.src.stop();
    }

    // THE OTHER TWO PLACES THAT RESET THE ENDPOINT (0.99.122, row 21): the reader's restart of a stalled stream, and the stream started again at the end of a re-open.
    // Each gets the same one other try the start has. Only resetBuffer() ever writes 0x0000 to the endpoint control register, so that write is the one refused.
    const auto isResetRelease = [](const FakeControl& c) { return isEndpointReset(c) && c.data.size() == 2 && c.data[0] == 0 && c.data[1] == 0; };

    // H: one read fails, and the restart's first reset is refused once (-1 in `times`: every time). The radio cannot be re-opened here, so a restart that
    // gives up closes it.
    for (const int times : {1, -1}) {
        Rig r;
        stopAndEmpty(r.src);
        auto armed = std::make_shared<std::atomic<bool>>(false);
        auto seen = std::make_shared<std::atomic<int>>(0);
        r.live->onBulkFail = [armed] { armed->store(true); };
        r.live->refuseControlOut = [armed, seen, times, isResetRelease](const FakeControl& c) {
            if (!armed->load() || !isResetRelease(c)) { return false; }
            const int n = seen->fetch_add(1);
            return times < 0 || n < times;
        };
        const int starts = r.live->streamStarts;
        r.live->failBulkReadsAt = {r.live->bulkReads + 2};
        CHECK(r.src.start());
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        std::vector<std::complex<float>> buf(4096);
        while (std::chrono::steady_clock::now() < until && !r.src.faulted() && !(times > 0 && r.live->streamStarts >= starts + 2)) {
            (void)r.src.read(buf.data(), buf.size());
        }
        stopAndEmpty(r.src);   // (the fake's counters are the reader's while it runs)
        const std::string said = r.src.lastError();
        std::printf("  H stream restart, reset refused %s: faulted %d, release writes %d, stream starts %d, error: %s\n", times > 0 ? "once" : "for good",
                    r.src.faulted() ? 1 : 0, seen->load(), r.live->streamStarts - starts, said.c_str());
        if (times > 0) {
            CHECK(!r.src.faulted());
            CHECK(seen->load() == 2);                 // the refused one, then the second try's
            CHECK(r.live->streamStarts == starts + 2);   // the start, and the restart
        } else {
            CHECK(r.src.faulted());
            CHECK(seen->load() == 2);                 // tried twice and no more
            CHECK(said.find("the stream would not restart: the radio would not reset its endpoint: ") != std::string::npos);
        }
    }

    // I: the dongle leaves while streaming and is opened again; the fresh handle refuses the first reset of the stream it starts. One re-open is enough.
    {
        Rig r;
        stopAndEmpty(r.src);
        auto opens = std::make_shared<std::atomic<int>>(0);
        auto seen = std::make_shared<std::atomic<int>>(0);
        r.src.setReopenForTest([opens, seen, isResetRelease](std::string&, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = true;
            auto next = goodFake();
            if (opens->fetch_add(1) == 0) {
                next->refuseControlOut = [seen, isResetRelease](const FakeControl& c) { return isResetRelease(c) && seen->fetch_add(1) == 0; };
            }
            return next;
        });
        r.src.setReopenBoundsForTest(3000, 20);
        r.live->failBulkAfter = r.live->bulkReads;    // the next read fails: every sample from here is the fresh handle's
        CHECK(r.src.start());
        r.live = nullptr;                             // the re-open frees the dead device
        const std::size_t got = drain(r.src, 4096 * 4, 8000);
        std::printf("  I re-open, the fresh handle's first reset refused: samples %zu, re-opens %d, release writes %d, faulted %d, error: %s\n", got, opens->load(), seen->load(), r.src.faulted() ? 1 : 0, r.src.lastError());
        CHECK(got == 4096 * 4);
        CHECK(opens->load() == 1);
        CHECK(seen->load() == 2);
        CHECK(!r.src.faulted());
        r.src.stop();
    }

    return testSummary("test_rtlsdr_stream_start_reset");
}
