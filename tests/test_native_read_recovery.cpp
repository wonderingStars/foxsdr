// test_native_read_recovery.cpp - ONE FAILED BULK READ DOES NOT CLOSE A RADIO THAT IS STILL THERE (0.99.120).
//
// Mirics, Airspy HF+ and RX888 gave their stream up on the first failed read. The rule now (source/bulk_read_recovery.hpp): the ring is taken down, the pipe is
// cleared once and the ring is queued again on the reader's own thread; data must be back within a second and no more than three reads may fail on the way, and
// at most three such recoveries are made without a minute of good stream between them. Otherwise the transport fault, as before. A transport that says the
// device left is never retried. (RTL-SDR, HackRF, Airspy and HydraSDR already restart a failed stream: their own tests.)
//
// For each of the three drivers, on its stand-in:
//   1  a pipe that halts and is cleared by one reset: no fault, samples again, one transfer counted as lost, one line in the log.
//   2  a pipe that stays broken: the transport fault, with the read's own error, after one reset, well inside the bound.
//   3  a device that has left: the fault at once, with no reset.
//   4  a pipe that clears and then delivers nothing: the fault once the second is up.
//   5  a radio that halts again and again: three recoveries, the fourth is the fault.
//   6  a stop that arrives while a recovery is under way: the reader is joined, never abandoned.
//
// No radio is opened. SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "airspyhf_fake_usb.hpp"
#include "core/diag_log.hpp"
#include "mirisdr_fake_usb.hpp"
#include "rx888_fake_usb.hpp"
#include "source/airspyhf_protocol.hpp"
#include "source/airspyhf_source.hpp"
#include "source/bulk_read_recovery.hpp"
#include "source/mirisdr_source.hpp"
#include "source/msi2500.hpp"
#include "source/rx888_protocol.hpp"
#include "source/rx888_source.hpp"
#include "test_check.hpp"

namespace {

using cascade::test::FakeAirspyHfUsb;
using cascade::test::FakeMiriSdrUsb;
using cascade::test::FakeRx888Bus;
using cascade::test::FakeRx888Usb;
using Clock = std::chrono::steady_clock;

int logLines(const char* needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

template <typename Fn>
bool waitFor(Fn fn, int ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < deadline) {
        if (fn()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return fn();
}

// --- the three radios -------------------------------------------------------------------------------------------------------------------------------------
struct Mirics {
    static constexpr const char* kName = "Mirics";
    cascade::source::MiriSdrSource src;
    FakeMiriSdrUsb* fake = nullptr;
    Mirics() {
        auto owned = std::make_unique<FakeMiriSdrUsb>();
        fake = owned.get();
        auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        cascade::usb::UsbDeviceInfo d;
        d.vid = 0x1DF7;
        d.pid = 0x2500;
        d.path = "\\\\?\\usb#vid_1df7&pid_2500#fake";
        d.description = "MSi2500";
        src.setTransportForTest({d}, [holder](const std::string&, std::string&) { return std::move(*holder); });
    }
    std::size_t transferBytes() const { return cascade::source::msi2500::kTransferBytes; }
    void gone() { fake->onExhausted.store(FakeMiriSdrUsb::Exhausted::DeviceGone); }
};

struct AirspyHf {
    static constexpr const char* kName = "Airspy HF+";
    cascade::source::AirspyHfSource src;
    FakeAirspyHfUsb* fake = nullptr;
    AirspyHf() {
        auto owned = std::make_unique<FakeAirspyHfUsb>();
        fake = owned.get();
        auto holder = std::make_shared<std::unique_ptr<cascade::usb::UsbDevice>>(std::move(owned));
        cascade::usb::UsbDeviceInfo d;
        d.vid = 0x03EB;
        d.pid = 0x800C;
        d.path = "\\\\?\\usb#vid_03eb&pid_800c#fake";
        d.serial = "AIRSPYHF SN:123456789ABCDEF0";
        src.setTransportForTest({d}, [holder](const std::string&, std::string&) { return std::move(*holder); });
    }
    std::size_t transferBytes() const { return cascade::source::airspyhf::kTransferBufferBytes; }
    void gone() { fake->onExhausted.store(FakeAirspyHfUsb::Exhausted::DeviceGone); }
};

struct Rx888 {
    static constexpr const char* kName = "RX888";
    FakeRx888Bus bus;
    std::shared_ptr<FakeRx888Usb> fake;
    cascade::source::Rx888Source src;
    Rx888() {
        bus.addStreamer("SDDC0011");
        fake = bus.deviceFor(0x00F1);
        src.setTransportForTest([this] { return bus.list(); }, [this](const std::string& path, std::string& error) { return bus.open(path, error); });
    }
    std::size_t transferBytes() const { return cascade::source::rx888::kTransferBufferBytes; }
    void gone() { fake->onExhausted.store(FakeRx888Usb::Exhausted::DeviceGone); }
};

// One transfer from the radio, and the samples it becomes.
template <typename Radio>
bool oneTransferArrives(Radio& r) {
    r.fake->queueBulk(std::vector<std::uint8_t>(r.transferBytes(), 0x11));
    std::vector<std::complex<float>> out(65536);
    std::size_t got = 0;
    waitFor(
        [&] {
            got += r.src.read(out.data(), out.size());
            return got > 0 || r.src.faulted();
        },
        3000);
    for (std::size_t n = r.src.read(out.data(), out.size()); n > 0; n = r.src.read(out.data(), out.size())) { got += n; }
    return got > 0;
}

template <typename Radio>
std::unique_ptr<Radio> streaming() {
    auto r = std::make_unique<Radio>();
    CHECK(r->src.open(""));
    CHECK(r->src.start());
    CHECK(oneTransferArrives(*r));
    cascade::core::DiagLog::instance().resetForTest();
    return r;
}

template <typename Radio>
void oneHaltIsCleared() {
    std::printf("1  %s: a halted pipe is cleared and the stream goes on\n", Radio::kName);
    auto r = streaming<Radio>();
    const int begins = r->fake->beginBulkCalls();
    const int resets = r->fake->pipeResets.load();
    const std::uint64_t dropped = r->src.droppedTransfers();
    r->fake->halted = true;
    CHECK(waitFor([&] { return !r->fake->halted.load() || r->src.faulted(); }, 2000));
    CHECK(oneTransferArrives(*r));
    if (r->src.faulted()) { std::printf("      faulted: %s\n", r->src.lastError()); }
    CHECK(!r->src.faulted());
    CHECK(r->fake->pipeResets.load() == resets + 1);
    CHECK(r->fake->beginBulkCalls() == begins + 1);
    CHECK(r->src.droppedTransfers() == dropped + 1);
    CHECK(logLines("the pipe was cleared and samples are back") == 1);
    r->src.closeDevice();
}

template <typename Radio>
void aPipeThatStaysBroken() {
    std::printf("2  %s: a pipe that stays broken is the transport fault\n", Radio::kName);
    auto r = streaming<Radio>();
    const int resets = r->fake->pipeResets.load();
    r->fake->haltClears = false;
    const auto began = Clock::now();
    r->fake->halted = true;
    CHECK(waitFor([&] { return r->src.faulted(); }, 3000));
    CHECK(Clock::now() - began < std::chrono::milliseconds(2500));
    CHECK(r->src.deviceDead());
    CHECK(r->src.faultedWhile() == "reading samples");
    CHECK(std::string(r->src.lastError()).find("Windows error 31") != std::string::npos);
    CHECK(r->fake->pipeResets.load() == resets + 1);
    CHECK(logLines("the pipe was cleared and samples are back") == 0);
    r->src.closeDevice();
}

template <typename Radio>
void aDeviceThatLeft() {
    std::printf("3  %s: a device that has left is not retried\n", Radio::kName);
    auto r = streaming<Radio>();
    const int resets = r->fake->pipeResets.load();
    const int begins = r->fake->beginBulkCalls();
    r->gone();
    CHECK(waitFor([&] { return r->src.faulted(); }, 2000));
    CHECK(r->fake->pipeResets.load() == resets);
    CHECK(r->fake->beginBulkCalls() == begins);
    r->src.closeDevice();
}

template <typename Radio>
void clearedButSilent() {
    std::printf("4  %s: a pipe that clears and delivers nothing is the transport fault\n", Radio::kName);
    auto r = streaming<Radio>();
    const auto began = Clock::now();
    r->fake->halted = true;
    CHECK(waitFor([&] { return r->src.faulted(); }, 4000));
    const auto took = Clock::now() - began;
    CHECK(took >= std::chrono::milliseconds(900));
    CHECK(took < std::chrono::milliseconds(3500));
    CHECK(std::string(r->src.lastError()).find("Windows error 31") != std::string::npos);
    r->src.closeDevice();
}

template <typename Radio>
void againAndAgain() {
    std::printf("5  %s: three recoveries, and the fourth halt is the fault\n", Radio::kName);
    auto r = streaming<Radio>();
    for (int i = 1; i <= 3; ++i) {
        r->fake->halted = true;
        CHECK(waitFor([&] { return !r->fake->halted.load() || r->src.faulted(); }, 2000));
        CHECK(oneTransferArrives(*r));
        CHECK(!r->src.faulted());
    }
    const int resets = r->fake->pipeResets.load();
    r->fake->halted = true;
    CHECK(waitFor([&] { return r->src.faulted(); }, 2000));
    CHECK(r->fake->pipeResets.load() == resets);
    r->src.closeDevice();
}

template <typename Radio>
void stopDuringARecovery() {
    std::printf("6  %s: a stop during a recovery joins the reader\n", Radio::kName);
    auto r = streaming<Radio>();
    const unsigned long long abandoned = decltype(r->src)::readersAbandoned();
    r->fake->halted = true;   // clears at the reset; then nothing arrives, so the recovery is still open
    CHECK(waitFor([&] { return !r->fake->halted.load(); }, 2000));
    const auto began = Clock::now();
    r->src.stop();
    CHECK(Clock::now() - began < std::chrono::milliseconds(900));
    CHECK(decltype(r->src)::readersAbandoned() == abandoned);
    CHECK(!r->src.faulted());
    CHECK(r->src.start());
    CHECK(oneTransferArrives(*r));
    CHECK(!r->src.faulted());
    r->src.closeDevice();
}

// --- 7 to 11: A STREAM THAT SAYS NOTHING (0.99.120, lane SH1) ----------------------------------------------------------------------------------------------
// The journal of 0.99.115-0.99.118 has 68 one-minute windows from Airspy HF+ radios with a gap of a second or more, no failed read in any of them and up to
// 94 percent of the samples missing: reads that only timed out. A silent stream was never looked at: the reader went on reading nothing for as long as the
// radio kept quiet. The bound below is the test's (150 ms); the product's is BulkReadRecovery::kSilentAfterMs, 3 seconds.
struct SilenceBound {
    explicit SilenceBound(int ms) { cascade::source::BulkReadRecovery::setSilentAfterMsForTest(ms); }
    ~SilenceBound() { cascade::source::BulkReadRecovery::setSilentAfterMsForTest(-1); }
};

template <typename Radio>
void aStreamThatGoesQuietIsRestarted() {
    std::printf("7  %s: a stream that goes quiet is cleared and restarted, and carries on when samples come back\n", Radio::kName);
    SilenceBound bound(150);
    auto r = streaming<Radio>();
    const int begins = r->fake->beginBulkCalls();
    const int resets = r->fake->pipeResets.load();
    const std::uint64_t dropped = r->src.droppedTransfers();
    // nothing is queued: every read times out
    CHECK(waitFor([&] { return r->fake->pipeResets.load() > resets || r->src.faulted(); }, 2500));
    CHECK(!r->src.faulted());
    CHECK(r->fake->pipeResets.load() == resets + 1);
    CHECK(r->fake->beginBulkCalls() == begins + 1);
    CHECK(oneTransferArrives(*r));
    CHECK(!r->src.faulted());
    CHECK(r->src.droppedTransfers() == dropped + 1);
    CHECK(logLines("the pipe was cleared and samples are back") == 1);
    // ... and the line says what happened: nothing failed to read, the radio
    // was quiet. A field log is read for exactly this difference.
    CHECK(logLines("a read failed") == 0);
    CHECK(logLines("delivered nothing") == 1);
    r->src.closeDevice();
}

template <typename Radio>
void aStreamThatStaysQuiet() {
    std::printf("8  %s: a stream that stays quiet is restarted three times and then the fault, in plain words\n", Radio::kName);
    SilenceBound bound(150);
    auto r = streaming<Radio>();
    const int resets = r->fake->pipeResets.load();
    const auto began = Clock::now();
    CHECK(waitFor([&] { return r->src.faulted(); }, 6000));
    const auto took = Clock::now() - began;
    const std::string said = r->src.lastError();
    std::printf("      %s (%lld ms)\n", said.c_str(), static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(took).count()));
    CHECK(took >= std::chrono::milliseconds(450));    // three restarts, each given the bound to deliver: not at once
    CHECK(took < std::chrono::milliseconds(4000));    // and not for ever
    CHECK(r->src.deviceDead());
    CHECK(r->src.faultedWhile() == "reading samples");
    CHECK(said.find("delivered nothing") != std::string::npos);
    CHECK(said.find("3 restarts") != std::string::npos);
    CHECK(r->fake->pipeResets.load() == resets + 3);
    CHECK(logLines("the pipe was cleared and samples are back") == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(r->fake->pipeResets.load() == resets + 3);   // no further tries once it is the fault: no loop
    r->src.closeDevice();
}

template <typename Radio>
void shortGapsAreNotSilence() {
    std::printf("9  %s: gaps shorter than the bound are left alone\n", Radio::kName);
    SilenceBound bound(400);
    auto r = streaming<Radio>();
    const int resets = r->fake->pipeResets.load();
    const int begins = r->fake->beginBulkCalls();
    for (int i = 0; i < 16; ++i) {   // a transfer every 120 ms for two seconds
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        CHECK(oneTransferArrives(*r));
    }
    CHECK(!r->src.faulted());
    CHECK(r->fake->pipeResets.load() == resets);
    CHECK(r->fake->beginBulkCalls() == begins);
    r->src.closeDevice();
}

template <typename Radio>
void stopDuringSilence() {
    std::printf("10 %s: a stop while a silent stream is being restarted joins the reader and is not undone\n", Radio::kName);
    SilenceBound bound(150);
    auto r = streaming<Radio>();
    const unsigned long long abandoned = decltype(r->src)::readersAbandoned();
    const int resets = r->fake->pipeResets.load();
    CHECK(waitFor([&] { return r->fake->pipeResets.load() > resets; }, 2500));   // the first restart is under way
    const auto began = Clock::now();
    r->src.stop();
    CHECK(Clock::now() - began < std::chrono::milliseconds(900));
    CHECK(decltype(r->src)::readersAbandoned() == abandoned);
    CHECK(!r->src.faulted());
    const int after = r->fake->pipeResets.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(r->fake->pipeResets.load() == after);   // the stopped radio is not restarted behind the person's back
    CHECK(!r->src.running());
    CHECK(r->src.start());
    CHECK(oneTransferArrives(*r));
    CHECK(!r->src.faulted());
    r->src.closeDevice();
}

template <typename Radio>
void all() {
    oneHaltIsCleared<Radio>();
    aPipeThatStaysBroken<Radio>();
    aDeviceThatLeft<Radio>();
    clearedButSilent<Radio>();
    againAndAgain<Radio>();
    stopDuringARecovery<Radio>();
    aStreamThatGoesQuietIsRestarted<Radio>();
    aStreamThatStaysQuiet<Radio>();
    shortGapsAreNotSilence<Radio>();
    stopDuringSilence<Radio>();
}

}  // namespace

int main() {
    all<Mirics>();
    all<AirspyHf>();
    all<Rx888>();
    return testSummary("test_native_read_recovery");
}
