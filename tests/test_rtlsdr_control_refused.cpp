// test_rtlsdr_control_refused.cpp - WHAT AN RTL-SDR SAYS WHEN ITS CONTROL WRITES ARE REFUSED AT ONCE WHILE THE STREAM STILL DELIVERS (lane C, 0.99.118).
//
// THE FIELD (a NESDR SMArt v5 in Czechia, 5 Dec 2026; 1,337 journal rows from 26 installs, mostly AMD PCs, 0.99.115-0.99.117): after the stream starts, every frequency,
// rate and gain write fails at once with Windows error 31 while the bulk stream is perfect. The person saw only "the radio refused that sample rate: ... (a control
// transfer failed (Windows error 31))", which does not say the dongle stopped answering or what to do. Only a write that TIMED OUT said "the radio did not answer over USB
// (if this stays, unplug it and plug it in again)".
//
// NO CAUSE IS KNOWN, and the evidence says a recovery that pauses the stream would not help (the rate writes that fail are made with the bulk reads already stopped), so this
// changes WORDS and a LOG LINE only. A PC that works today behaves exactly as today. This holds:
//   A  one refused write alone says what it said before;
//   B  a second refused write in a row, with the stream still delivering samples, says the radio did not answer over USB, with the advice;
//   C  a write that succeeded in between starts the count again;
//   D  a radio whose stream is not running does not get the words (nothing is delivering: nothing to contrast with);
//   E  the first refusal of an open writes ONE log line saying whether bulk reads were in flight (and the transport's own words, Windows error included), and no more;
//   F  a radio that left the bus (Windows error 433 or 1167) gets "unplug it and plug it in again, try another USB port, no hub", on both of its endings (no reopen
//      possible; the reopen waited and the radio never came back).
//
// AND (0.99.119, the same field: 15 of 61 AMD computers against 4 of 201 Intel) WHAT THE DRIVER DOES ABOUT IT. The wire rule of case G, "a demodulator read clears
// the stall", is what a 2019 reporter saw with librtlsdr on a Linux AMD board; it has NOT been measured on a computer of ours.
//   G  a refused demodulator write is followed by a read and sent once more: the tune succeeds, is counted, logged once per open and raised as a recovery;
//   H  a dongle that refuses every demodulator write for good is still refused, at one read and one write more per refused write;
//   I  a write that TIMED OUT is not tried again;
//   J  a refusal names the failing transfer of THIS operation, and the first-refusal detail says which request it was;
//   K  the tuner probes a bring-up expects to be refused are not named in a later bring-up failure;
//   L  each open writes one line of step milliseconds, and the bring-up's refusals are not "the first refused write";
//   M  closing a radio that is gone writes no first-refusal line.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "rtlsdr_fake_tuners.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_fake.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;
using Clock = std::chrono::steady_clock;

namespace {

bool has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

bool waitFor(const std::function<bool()>& pred, int ms) {
    const auto until = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < until) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return pred();
}

std::size_t drain(RtlSdrSource& src, std::size_t want, int ms) {
    std::vector<std::complex<float>> buf(4096);
    std::size_t total = 0;
    const auto until = Clock::now() + std::chrono::milliseconds(ms);
    while (total < want && Clock::now() < until) { total += src.read(buf.data(), buf.size()); }
    return total;
}

// A streaming R820T dongle: samples never run out.
std::unique_ptr<FakeUsbDevice> dongle() {
    auto f = std::make_unique<FakeUsbDevice>();
    f->answerIn(0, 0x0034, 0x0600, {0x69, 0x00, 0x02, 0x00, 0xA4});
    f->answerIn(0, 0x00a0, 0x0600, {0x00});
    f->bulkEndless = true;
    return f;
}

int logCount(const char* what) {
    int n = 0;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(what) != std::string::npos) { ++n; }
    }
    return n;
}

const char* const kAnswerWords = "did not answer over USB";
const char* const kPortWords = "try another USB port";

struct Opened {
    RtlSdrSource src;
    FakeUsbDevice* live = nullptr;
};

void openOn(Opened& o) {
    auto f = dongle();
    o.live = f.get();
    CHECK(o.src.openWithTransport(std::move(f), "fake R820T dongle"));
}

// The tune at `hz`, refused: the words it ends on.
std::string refusedTune(RtlSdrSource& src, double hz) {
    CHECK(!src.setCenterFrequencyHz(hz));
    return src.lastError();
}

void testRepeatedRefusalWhileDelivering() {
    std::printf("A, B: a second refused write in a row, with samples still flowing\n");
    Opened o;
    openOn(o);
    CHECK(o.src.start());
    CHECK(drain(o.src, 8192, 3000) >= 8192);
    o.live->failControlAfter = o.live->controlCalls;   // from here every control transfer fails at once (no timeout)
    const std::string first = refusedTune(o.src, 101.0e6);
    std::printf("  first : %s\n", first.c_str());
    CHECK(!has(first, kAnswerWords));   // A: one refusal says what it always said
    CHECK(drain(o.src, 4096, 3000) >= 4096);   // the stream goes on delivering
    const std::string second = refusedTune(o.src, 102.0e6);
    std::printf("  second: %s\n", second.c_str());
    CHECK(has(second, kAnswerWords));   // B
    CHECK(has(second, "unplug it and plug it in again"));
    o.src.stop();
}

void testASuccessStartsTheCountAgain() {
    std::printf("C: a write that worked in between\n");
    Opened o;
    openOn(o);
    CHECK(o.src.start());
    CHECK(drain(o.src, 8192, 3000) >= 8192);
    o.live->failControlAfter = o.live->controlCalls;
    (void) refusedTune(o.src, 101.0e6);
    o.live->failControlAfter = -1;   // the bus answers
    CHECK(o.src.setCenterFrequencyHz(102.0e6));
    CHECK(drain(o.src, 4096, 3000) >= 4096);
    o.live->failControlAfter = o.live->controlCalls;
    const std::string after = refusedTune(o.src, 103.0e6);
    std::printf("  refused once more after a success: %s\n", after.c_str());
    CHECK(!has(after, kAnswerWords));
    o.src.stop();
}

void testNotStreamingGetsNoWords() {
    std::printf("D: a radio that is open but not streaming\n");
    Opened o;
    openOn(o);   // never started
    o.live->failControlAfter = o.live->controlCalls;
    (void) refusedTune(o.src, 101.0e6);
    const std::string second = refusedTune(o.src, 102.0e6);
    std::printf("  second (no stream): %s\n", second.c_str());
    CHECK(!has(second, kAnswerWords));
}

void testTheFirstRefusalIsLoggedOnce() {
    std::printf("E: one log line for the first refusal of an open\n");
    Opened o;
    openOn(o);
    CHECK(o.src.start());
    CHECK(drain(o.src, 8192, 3000) >= 8192);
    cascade::core::DiagLog::instance().resetForTest();
    o.live->failControlAfter = o.live->controlCalls;
    (void) refusedTune(o.src, 101.0e6);
    (void) refusedTune(o.src, 102.0e6);
    (void) refusedTune(o.src, 103.0e6);
    std::string line;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find("first refused control write") != std::string::npos) { line = l; }
    }
    std::printf("  %s\n", line.empty() ? "(no line)" : line.c_str());
    CHECK(logCount("first refused control write") == 1);
    CHECK(has(line, "bulk reads in flight: yes"));
    CHECK(has(line, "fake: control transfer failed"));   // the transport's own words, whatever its error was
    o.src.stop();
}

void testLeftTheBus() {
    std::printf("F: the radio left the bus (Windows error 433)\n");
    // F1: no reopen is possible (the test door): the fault says what to do.
    {
        Opened o;
        openOn(o);
        o.live->bulkQueue.push_back(std::vector<std::uint8_t>(2048, 0x80));
        CHECK(o.src.start());
        CHECK(drain(o.src, 1024, 3000) >= 1024);
        o.live->failBulkAfterText = "a bulk read failed (Windows error 433)";
        o.live->bulkEndless = false;
        o.live->failBulkAfter = o.live->bulkReads;
        CHECK(waitFor([&] { return o.src.faulted(); }, 4000));
        const std::string said = o.src.lastError();
        std::printf("  no reopen possible: %s\n", said.c_str());
        CHECK(has(said, "unplugged"));
        CHECK(has(said, kPortWords));
        CHECK(has(said, "hub"));
        o.src.stop();
    }
    // F2: a reopen is possible and the radio never comes back.
    {
        Opened o;
        openOn(o);
        o.live->bulkQueue.push_back(std::vector<std::uint8_t>(2048, 0x80));
        o.src.setReopenForTest([](std::string&, bool& present) -> std::unique_ptr<cascade::usb::UsbDevice> {
            present = false;
            return nullptr;
        });
        o.src.setReopenBoundsForTest(300, 50);
        CHECK(o.src.start());
        CHECK(drain(o.src, 1024, 3000) >= 1024);
        o.live->failBulkAfterText = "a bulk read failed (Windows error 1167)";
        o.live->bulkEndless = false;
        o.live->failBulkAfter = o.live->bulkReads;
        CHECK(waitFor([&] { return o.src.faulted(); }, 6000));
        const std::string said = o.src.lastError();
        std::printf("  the reopen waited: %s\n", said.c_str());
        CHECK(has(said, "unplugged"));
        CHECK(has(said, kPortWords));
        o.src.stop();
    }
    // The ordinary stalled stream (error 31) is NOT called a missing radio and gets no port advice.
    {
        Opened o;
        openOn(o);
        o.live->bulkQueue.push_back(std::vector<std::uint8_t>(2048, 0x80));
        CHECK(o.src.start());
        CHECK(drain(o.src, 1024, 3000) >= 1024);
        o.live->failBulkAfterText = "a bulk read failed (Windows error 31)";
        o.live->bulkEndless = false;
        o.live->failBulkAfter = o.live->bulkReads;
        o.live->failControlAfter = o.live->controlCalls;
        CHECK(waitFor([&] { return o.src.faulted(); }, 6000));
        const std::string said = o.src.lastError();
        std::printf("  error 31 (not gone): %s\n", said.c_str());
        CHECK(!has(said, kPortWords));
        o.src.stop();
    }
}

// --- 0.99.119: the read and the second try -----------------------------------

using cascade::usb::FakeControl;
namespace health = cascade::core::health;

bool isDemodWrite(const FakeControl& c) { return c.out && (c.index & 0xff00) == 0 && (c.index & 0x10) != 0; }
bool isDemodRead(const FakeControl& c) {
    return !c.out && c.requestType == cascade::usb::kRequestTypeVendorIn && (c.value & 0x00ff) == 0x20 && c.index < 0x100;
}
bool isI2cWrite(const FakeControl& c) { return c.out && c.index == faketuners::kI2cWriteIndex; }

std::string logLine(const char* what) {
    std::string line;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(what) != std::string::npos) { line = l; }
    }
    return line;
}

bool endsWith(const std::string& s, const char* tail) {
    const std::string t(tail);
    return s.size() >= t.size() && s.compare(s.size() - t.size(), t.size(), t) == 0;
}

struct Stall {
    bool streaming = false;      // EPA_CTL has been written 0x0000: the bulk endpoint is released
    int toCome = 0;              // stalls still to start, each at the next demodulator write
    std::size_t since = 0;       // while stalled: the transcript's length at the refused write (0 = not stalled)
    bool forGood = false;        // every demodulator write is refused, whatever is read
};
using TunerRegs = std::map<int, int>;

// A streaming R820T that stalls as the field's does. USB-block writes are always accepted. `regs` receives what the tuner ACCEPTED.
std::unique_ptr<FakeUsbDevice> stallingDongle(const std::shared_ptr<Stall>& s, const std::shared_ptr<TunerRegs>& regs) {
    auto f = faketuners::r820tDongle();
    f->bulkEndless = true;
    f->streamAccountText = "auto-clear-stall: ok; auto-suspend off: ok; pipe reset: ok";
    FakeUsbDevice* raw = f.get();
    const auto absentTuners = f->refuseControlOut;
    f->refuseControlOut = [s, raw, absentTuners](const FakeControl& c) {
        if (absentTuners && absentTuners(c)) { return true; }
        if (c.index == 0x0110 && c.value == cascade::source::kRegUsbEpaCtl && c.data.size() == 2 && c.data[0] == 0 && c.data[1] == 0) {
            s->streaming = true;
            return false;
        }
        if (!s->streaming) { return false; }
        if (s->forGood) { return isDemodWrite(c); }
        if (s->since != 0) {
            for (std::size_t i = s->since; i < raw->controls.size(); ++i) {
                if (isDemodRead(raw->controls[i])) {
                    s->since = 0;   // a demodulator read has been served
                    return false;
                }
            }
            return isDemodWrite(c) || isI2cWrite(c);
        }
        if (s->toCome > 0 && isDemodWrite(c)) {
            --s->toCome;
            s->since = raw->controls.size();
            return true;
        }
        return false;
    };
    f->onControlOut = [regs](const FakeControl& c) {
        if (!isI2cWrite(c) || c.value != faketuners::kR820t || c.data.size() < 2) { return; }
        for (std::size_t i = 1; i < c.data.size(); ++i) { (*regs)[c.data[0] + static_cast<int>(i) - 1] = c.data[i]; }
    };
    return f;
}

void openWire(Opened& o, std::unique_ptr<FakeUsbDevice> f) {
    o.live = f.get();
    CHECK(o.src.openWithTransport(std::move(f), "fake R820T dongle"));
}

void startAndDrain(Opened& o) {
    CHECK(o.src.start());
    CHECK(drain(o.src, 8192, 3000) >= 8192);
}

void testARefusedDemodWriteIsReadThenTriedAgain() {
    std::printf("G: a stall that a demodulator read clears\n");
    // The healthy twin: what the tuner holds after this tune on a wire that never stalls.
    auto healthyRegs = std::make_shared<TunerRegs>();
    TunerRegs healthy;
    {
        Opened twin;
        openWire(twin, stallingDongle(std::make_shared<Stall>(), healthyRegs));
        startAndDrain(twin);
        CHECK(twin.src.setCenterFrequencyHz(101.0e6));
        CHECK(twin.src.demodRecoveredForTest() == 0);
        twin.src.stop();
        healthy = *healthyRegs;   // before the twin closes: closing puts the tuner in standby, which writes registers too
    }
    auto stall = std::make_shared<Stall>();
    auto regs = std::make_shared<TunerRegs>();
    Opened o;
    openWire(o, stallingDongle(stall, regs));
    startAndDrain(o);
    cascade::core::DiagLog::instance().resetForTest();
    health::clearRaisedRecoveredForTest();
    stall->toCome = 1;
    const bool tuned = o.src.setCenterFrequencyHz(101.0e6);
    std::printf("  tune: %d %s\n", tuned ? 1 : 0, tuned ? "" : o.src.lastError());
    CHECK(tuned);
    CHECK(o.src.centerFrequencyHz() == 101.0e6);
    CHECK(*regs == healthy);   // the tuner holds the new frequency
    CHECK(o.src.demodRecoveredForTest() == 1);
    CHECK(logCount("demodulator write refused, accepted after a read (1 so far)") == 1);
    CHECK((health::raisedRecoveredForTest() & (1ull << static_cast<unsigned>(health::Recovered::TunerRetry))) != 0);
    // The first refusal is described although the change succeeded.
    CHECK(logCount("first refused control write") == 1);
    const std::string detail = logLine("refusal detail");
    std::printf("  %s\n", detail.c_str());
    CHECK(has(detail, "demod page 1 reg 0x01;"));
    CHECK(has(detail, "read after: ok;"));
    CHECK(has(detail, "second try: accepted;"));
    CHECK(endsWith(detail, "stream-start pipe reset: ok"));   // and the line was not cut
    // A second stall: counted, not logged again.
    stall->toCome = 1;
    CHECK(o.src.setCenterFrequencyHz(102.0e6));
    CHECK(o.src.demodRecoveredForTest() == 2);
    CHECK(logCount("accepted after a read") == 1);
    CHECK(logCount("first refused control write") == 1);
    o.src.stop();
}

void testADongleThatRefusesForGoodCostsOneReadAndOneWriteMore() {
    std::printf("H: every demodulator write refused for good\n");
    auto stall = std::make_shared<Stall>();
    Opened o;
    openWire(o, stallingDongle(stall, std::make_shared<TunerRegs>()));
    startAndDrain(o);
    cascade::core::DiagLog::instance().resetForTest();
    stall->forGood = true;
    o.live->clear();
    const std::string said = refusedTune(o.src, 101.0e6);
    std::printf("  %s\n", said.c_str());
    CHECK(has(said, "would not tune there"));
    CHECK(has(said, "writing a demodulator register"));
    // Every refused write is: the write, one demodulator read, the same write once more. Nothing else reads the demodulator.
    const std::vector<FakeControl>& wire = o.live->controls;
    int refused = 0;
    bool shapeHolds = true;
    for (std::size_t i = 0; i < wire.size();) {
        if (isDemodWrite(wire[i])) {
            if (i + 2 < wire.size() && isDemodRead(wire[i + 1]) && wire[i + 2].text() == wire[i].text()) {
                ++refused;
                i += 3;
                continue;
            }
            shapeHolds = false;
        } else if (isDemodRead(wire[i])) {
            shapeHolds = false;
        }
        ++i;
    }
    std::printf("  %d refused demodulator writes, each read then tried once: %d\n", refused, shapeHolds ? 1 : 0);
    CHECK(refused > 0);
    CHECK(shapeHolds);
    CHECK(o.src.demodRecoveredForTest() == 0);
    CHECK(logCount("accepted after a read") == 0);
    CHECK(has(logLine("refusal detail"), "second try: refused;"));
    // Nothing is sent after the second refused write: an accepted transfer there would end the count of refused operations, and the person would not be told
    // to unplug it. The second refused tune in a row, with samples still flowing, says it.
    CHECK(drain(o.src, 4096, 3000) >= 4096);
    const std::string again = refusedTune(o.src, 102.0e6);
    std::printf("  second in a row: %s\n", again.c_str());
    CHECK(has(again, kAnswerWords));
    // A rate change stops the reads itself: the first-refusal line says so and keeps the transport's words whole.
    Opened r;
    auto stallRate = std::make_shared<Stall>();
    openWire(r, stallingDongle(stallRate, std::make_shared<TunerRegs>()));
    startAndDrain(r);
    cascade::core::DiagLog::instance().resetForTest();
    stallRate->forGood = true;
    CHECK(!r.src.setSampleRateHz(1024000.0));
    const std::string first = logLine("first refused control write");
    std::printf("  %s\n", first.c_str());
    CHECK(has(first, "bulk reads in flight: no (stopped)"));
    CHECK(endsWith(first, "fake: the device stalled this transfer"));
    o.src.stop();
    r.src.stop();
}

void testATimedOutWriteIsNotTriedAgain() {
    std::printf("I: a write that timed out\n");
    Opened o;
    openWire(o, stallingDongle(std::make_shared<Stall>(), std::make_shared<TunerRegs>()));
    startAndDrain(o);
    o.live->controlHoldTransfers = 1;
    o.live->controlHoldMs = 500;
    const int before = o.live->controlCalls;
    const int timedOutBefore = o.live->controlTimeouts.load();
    (void) refusedTune(o.src, 101.0e6);
    o.live->controlHoldMs = 0;
    std::printf("  transfers after the tune: %d\n", o.live->controlCalls - before);
    CHECK(o.live->controlCalls - before == 1);
    CHECK(o.live->controlTimeouts.load() - timedOutBefore == 1);
    CHECK(o.src.demodRecoveredForTest() == 0);
    o.src.stop();
}

void testTheRefusalNamesThisOperationsTransfer() {
    std::printf("J: the words are of this operation, not of the first failure since the open\n");
    Opened o;
    openOn(o);
    auto mode = std::make_shared<int>(0);   // 1: refuse tuner writes; 2: refuse demodulator writes
    o.live->refuseControlOut = [mode](const FakeControl& c) { return (*mode == 1 && isI2cWrite(c)) || (*mode == 2 && isDemodWrite(c)); };
    cascade::core::DiagLog::instance().resetForTest();
    *mode = 1;
    const std::string first = refusedTune(o.src, 101.0e6);
    CHECK(has(first, "writing a register block"));
    const std::string detail = logLine("refusal detail");
    std::printf("  %s\n", detail.c_str());
    CHECK(has(detail, "I2C address 0x34;"));
    CHECK(has(detail, "read after: not sent;"));
    CHECK(has(detail, "second try: refused;"));
    CHECK(endsWith(detail, "stream-start pipe reset: unknown"));
    *mode = 2;
    const std::string second = refusedTune(o.src, 102.0e6);
    std::printf("  %s\n", second.c_str());
    CHECK(has(second, "writing a demodulator register"));
    CHECK(!has(second, "writing a register block"));
}

void testTheProbesAreNotNamedInALaterBringUpFailure() {
    std::printf("K: an R828D (the R820T probe is refused) whose tuner will not initialise\n");
    auto f = faketuners::r828dDongle();
    FakeUsbDevice* raw = f.get();
    const auto absentTuners = f->refuseControlOut;
    f->refuseControlOut = [raw, absentTuners](const FakeControl& c) {
        // From the transfer after the tuner's first register write, every transfer fails in different words from the probe's.
        if (isI2cWrite(c) && c.value == faketuners::kR828d && c.data.size() > 1 && raw->failControlAfter < 0) { raw->failControlAfter = raw->controlCalls; }
        return absentTuners && absentTuners(c);
    };
    RtlSdrSource src;
    CHECK(!src.openWithTransport(std::move(f), "fake R828D dongle"));
    const std::string said = src.lastError();
    std::printf("  %s\n", said.c_str());
    CHECK(has(said, "the tuner would not initialise"));
    CHECK(has(said, "fake: control transfer failed"));
    CHECK(!has(said, "stalled this transfer"));
}

void testEachOpenWritesItsStepTimes() {
    std::printf("L: one line of step milliseconds per open\n");
    cascade::core::DiagLog::instance().resetForTest();
    {
        Opened o;
        openWire(o, faketuners::r828dDongle());   // its R820T probe is refused: not "the first refused write"
        CHECK(logCount("RTL-SDR open ms:") == 1);
        const std::string line = logLine("RTL-SDR open ms:");
        std::printf("  %s\n", line.c_str());
        CHECK(has(line, "handle=- write="));
        CHECK(has(line, "/n probe="));       // a fake with no USB strings
        CHECK(has(line, "/y bias="));        // the EEPROM was read
        CHECK(has(line, "/y rate="));        // the bias tee was written
        CHECK(has(line, "/y,y,y tune="));    // bandwidth, gain, IF: whole, so the line was not cut
        CHECK(logCount("first refused control write") == 0);
    }
    cascade::core::DiagLog::instance().resetForTest();
    {
        auto f = faketuners::r820tDongle();
        const auto absentTuners = f->refuseControlOut;
        f->refuseControlOut = [absentTuners](const FakeControl& c) {
            return (c.index == 0x0210 && c.value == cascade::source::kRegSysGpo) || (absentTuners && absentTuners(c));
        };
        Opened o;
        openWire(o, std::move(f));
        const std::string line = logLine("RTL-SDR open ms:");
        std::printf("  bias tee refused: %s\n", line.c_str());
        CHECK(has(line, "/n rate="));
        CHECK(logCount("first refused control write") == 0);
    }
}

void testClosingAGoneRadioReportsNothing() {
    std::printf("M: closing a radio that is gone\n");
    Opened o;
    openOn(o);
    cascade::core::DiagLog::instance().resetForTest();
    o.live->failControlAfter = o.live->controlCalls;
    o.src.closeDevice();
    CHECK(logCount("first refused control write") == 0);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_rtlsdr_control_refused\n");
    testRepeatedRefusalWhileDelivering();
    testASuccessStartsTheCountAgain();
    testNotStreamingGetsNoWords();
    testTheFirstRefusalIsLoggedOnce();
    testLeftTheBus();
    testARefusedDemodWriteIsReadThenTriedAgain();
    testADongleThatRefusesForGoodCostsOneReadAndOneWriteMore();
    testATimedOutWriteIsNotTriedAgain();
    testTheRefusalNamesThisOperationsTransfer();
    testTheProbesAreNotNamedInALaterBringUpFailure();
    testEachOpenWritesItsStepTimes();
    testClosingAGoneRadioReportsNothing();
    return testSummary("test_rtlsdr_control_refused");
}
