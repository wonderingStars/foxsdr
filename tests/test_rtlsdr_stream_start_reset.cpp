// test_rtlsdr_stream_start_reset.cpp - ONE REFUSED ENDPOINT RESET AT A STREAM START MUST NOT CLOSE AN OPEN RTL-SDR, AND A RESET THAT STAYS REFUSED SAYS WHY.
//
// 0.99.118 field reports: a radio that had been open and streaming was closed with "starting the stream: the radio would not reset its endpoint before
// streaming". The stream start makes two writes to the USB block's endpoint control register; one refusal of either was final, and the sentence dropped the
// transport's own words, so no report could say whether the write timed out, was refused or the device had gone.
//
// This opens the SHIPPING driver on a fake wire and holds, for a start() after a stop() and for a rate change's restart: a reset refused once, or timed out
// once, keeps the radio open and samples flow. A reset refused for good is still a fault, and its words carry the transport's.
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

// An open radio that has streamed and been stopped: where a person is when they press play again.
struct Rig {
    RtlSdrSource src;
    FakeUsbDevice* live = nullptr;
    Rig() {
        auto fk = std::make_unique<FakeUsbDevice>();
        fk->answerIn(0, 0x0034, 0x0600, kTunerAnswer);
        fk->answerIn(0, 0x00a0, 0x0600, {0x00});
        live = fk.get();
        live->bulkEndless = true;
        CHECK(src.openWithTransport(std::move(fk), "fake R820T dongle"));
        CHECK(src.start());
        CHECK(drain(src, 4096, 3000) == 4096);
    }
};

bool isEndpointReset(const FakeControl& c) { return c.value == cascade::source::kRegUsbEpaCtl; }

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
        r.src.stop();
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
        r.src.stop();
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
        r.src.stop();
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

    return testSummary("test_rtlsdr_stream_start_reset");
}
