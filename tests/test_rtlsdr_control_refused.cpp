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
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <complex>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/diag_log.hpp"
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

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_rtlsdr_control_refused\n");
    testRepeatedRefusalWhileDelivering();
    testASuccessStartsTheCountAgain();
    testNotStreamingGetsNoWords();
    testTheFirstRefusalIsLoggedOnce();
    testLeftTheBus();
    return testSummary("test_rtlsdr_control_refused");
}
