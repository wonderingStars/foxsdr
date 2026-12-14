// test_rtlsdr_stop_bound.cpp - RtlSdrSource::stop() ALWAYS RETURNS WITHIN A STATED BOUND (lane RS1, 0.99.120).
//
// THE FIELD FACT (FoxSDR 0.99.118, one freeze report, 7 Dec 2026): the engine's control thread sat 8 s inside std::thread::join, inside RtlSdrSource::stop, with the
// radio handed from the receiver to the patch page. The join is reached only after the reader's loop has been left (the bounded wait on its exit promise answered),
// so what took the time was the reader THREAD ending (Windows cancels the bulk reads a thread queued when the thread ends, and a slow cancel holds the thread's end),
// and the join that waited for it had no bound. The same function then ends the USB stream (WinUsb_AbortPipe is a synchronous call with no timeout of ours), the other
// call in stop() that can wait for ever. This file holds, on the shipping driver over the fake wire (usb_fake.hpp):
//   A  the reader THREAD'S END held (a thread_local destructor that sleeps on the reader's own thread: the stand-in for the kernel's cancel at thread end):
//      stop() returns inside kStopBound, the radio is not condemned, the next start() says it is still stopping and then works;
//   B  the USB stream's END held (FakeUsbDevice::onEndBulk sleeps: the stand-in for a WinUsb_AbortPipe that does not return): the same;
//   C  the READ held (FakeUsbDevice::blockReads: a reader parked inside the transport; there is no callback in this driver, the reader polls the wire and writes a ring):
//      stop() returns at the loop's own bound and the radio is condemned with words that say what to do;
//   D  a control transfer HUNG while stop() lands (a retune in flight on a bus that has stopped answering): stop() returns inside the bound;
//   E  the SOURCE DESTROYED while a late end is still running (the lifetime: nothing the late helper touches is freed under it);
//   F  fifty ordinary start / stop pairs: every stop is quick, nothing faults, samples flow after every start.
// A, B and E are RED on the code before the fix (stop() waits as long as the held end lasts).
//
// Run on the hidden desktop; no radio, no window, no sound.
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

#include "core/diag_log.hpp"
#include "source/rtlsdr_source.hpp"
#include "test_check.hpp"
#include "usb/usb_device.hpp"
#include "usb/usb_fake.hpp"

using cascade::source::RtlSdrSource;
using cascade::usb::FakeUsbDevice;
using Clock = std::chrono::steady_clock;
using Ms = std::chrono::milliseconds;

namespace {

// THE BOUND this lane states: 1000 ms for the reader to leave its loop + 1500 ms for the stream's end and the thread's end together, 2500 ms in all. The margin is a
// loaded machine's: the checks below allow 3300 ms; the held ends are 5000 ms and more, so an unbounded wait cannot hide inside the margin.
constexpr long long kStopBoundMs = 3300;

const std::vector<std::uint8_t> kTunerAnswer = {0x69, 0x00, 0x02, 0x00, 0xA4};

struct Radio {
    std::unique_ptr<RtlSdrSource> src;
    FakeUsbDevice* live = nullptr;
    std::shared_ptr<std::vector<std::string>> journal;
};

Radio openRadio() {
    Radio r;
    r.src = std::make_unique<RtlSdrSource>();
    auto fk = std::make_unique<FakeUsbDevice>();
    fk->answerIn(0, 0x0034, 0x0600, kTunerAnswer);
    fk->answerIn(0, 0x00a0, 0x0600, {0x00});
    r.journal = std::make_shared<std::vector<std::string>>();
    fk->journal = r.journal;
    r.live = fk.get();
    CHECK(r.src->openWithTransport(std::move(fk), "fake R820T dongle"));
    r.live->bulkEndless = true;
    return r;
}

long long msSince(Clock::time_point t0) { return std::chrono::duration_cast<Ms>(Clock::now() - t0).count(); }

// Samples come off the radio: read() until `want` arrive or `waitMs` pass.
std::size_t drain(RtlSdrSource& src, std::size_t want, int waitMs) {
    std::vector<std::complex<float>> buf(4096);
    std::size_t got = 0;
    const auto until = Clock::now() + Ms(waitMs);
    while (got < want && Clock::now() < until) { got += src.read(buf.data(), buf.size()); }
    return got;
}

bool waitFor(const std::atomic<bool>& flag, int waitMs) {
    const auto until = Clock::now() + Ms(waitMs);
    while (!flag.load() && Clock::now() < until) { std::this_thread::sleep_for(Ms(10)); }
    return flag.load();
}

// A start() that is refused while the late end of the last stop is still running, and that works once it has finished: tried until `waitMs` pass.
bool startsWithin(RtlSdrSource& src, int waitMs) {
    const auto until = Clock::now() + Ms(waitMs);
    for (;;) {
        if (src.start()) { return true; }
        if (Clock::now() >= until) { return false; }
        std::this_thread::sleep_for(Ms(50));
    }
}

// THE KERNEL'S CANCEL AT A THREAD'S END, as a destructor on the reader's own thread: it runs after readerLoop and after the exit promise, as the thread ends.
struct HeldThreadEnd {
    int ms = 0;
    std::atomic<bool>* ended = nullptr;
    ~HeldThreadEnd() {
        std::this_thread::sleep_for(Ms(ms));
        if (ended != nullptr) { ended->store(true); }
    }
};

// Makes the reader's thread carry a HeldThreadEnd: the fake's onBeginBulk runs on the thread that begins the stream, and a failed first read makes the READER restart
// the stream, so the hook runs on the reader's thread. (Same device as tests/test_rtlsdr_stream_stop_line.cpp.)
void holdReaderThreadEnd(Radio& r, int ms, std::atomic<bool>& ended, std::atomic<bool>& armed) {
    r.live->failBulkReadsAt = {1};
    const std::thread::id here = std::this_thread::get_id();
    std::atomic<bool>* endedP = &ended;
    std::atomic<bool>* armedP = &armed;
    r.live->onBeginBulk = [here, ms, endedP, armedP](FakeUsbDevice&) {
        if (std::this_thread::get_id() == here) { return; }
        thread_local HeldThreadEnd hold{ms, endedP};
        (void)hold;
        armedP->store(true);
    };
}

// A: the reader THREAD ends late.
void testTheThreadEndHeld() {
    std::printf("A: the reader thread's end held 5000 ms\n");
    static std::atomic<bool> ended{false};
    static std::atomic<bool> armed{false};
    ended = false;
    armed = false;
    Radio r = openRadio();
    holdReaderThreadEnd(r, 5000, ended, armed);
    CHECK(r.src->start());
    CHECK(waitFor(armed, 4000));
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    const auto t0 = Clock::now();
    r.src->stop();
    const long long ms = msSince(t0);
    std::printf("  stop() took %lld ms (bound %lld)\n", ms, kStopBoundMs);
    CHECK(ms < kStopBoundMs);
    CHECK(!ended.load());   // stop() did not wait for the thread
    CHECK(!r.src->faulted());   // the radio was not condemned for a slow thread end
    {
        // The log says which end was late (the next freeze report then answers what this one could not).
        bool said = false;
        for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
            // (Which end it names depends on the stand-in: a thread_local destructor runs under the loader lock, which a thread being STARTED waits for, so here the
            // helper had not started yet. The line must be there and say how late.)
            if (l.find("RTL-SDR stop was still in ") != std::string::npos && l.find(" after its loop was left") != std::string::npos) { said = true; }
            if (l.find("stop was still in") != std::string::npos) { std::printf("  logged: %s\n", l.c_str()); }
        }
        CHECK(said);
    }
    // The next start says why not, in plain words, while the late end runs.
    CHECK(!r.src->start());
    const std::string why = r.src->lastError();
    std::printf("  start() meanwhile: %s\n", why.c_str());
    CHECK(why.find("still stopping") != std::string::npos);
    // ... and works once it has finished.
    CHECK(waitFor(ended, 9000));
    CHECK(startsWithin(*r.src, 4000));
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    CHECK(!r.src->faulted());
    const auto t1 = Clock::now();
    r.src->stop();
    CHECK(msSince(t1) < 1500);
}

// B: the USB stream's END hangs (the abort of the pipe does not return).
void testTheStreamEndHeld() {
    std::printf("B: the stream's end held 6000 ms\n");
    static std::atomic<bool> released{false};
    released = false;
    Radio r = openRadio();
    auto first = std::make_shared<std::atomic<bool>>(true);
    r.live->onEndBulk = [first] {
        if (first->exchange(false)) {
            std::this_thread::sleep_for(Ms(6000));
            released = true;
        }
    };
    CHECK(r.src->start());
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    const auto t0 = Clock::now();
    r.src->stop();
    const long long ms = msSince(t0);
    std::printf("  stop() took %lld ms (bound %lld)\n", ms, kStopBoundMs);
    CHECK(ms < kStopBoundMs);
    CHECK(!released.load());
    {
        bool said = false;
        for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (l.find("RTL-SDR stop was still in the USB stream's end") != std::string::npos) { said = true; }
        }
        CHECK(said);
    }
    CHECK(!r.src->start());
    const std::string why = r.src->lastError();
    std::printf("  start() meanwhile: %s\n", why.c_str());
    CHECK(why.find("still stopping") != std::string::npos);
    CHECK(waitFor(released, 9000));
    CHECK(startsWithin(*r.src, 4000));
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    CHECK(!r.src->faulted());
    r.src->stop();
}

// C: the READ never returns (a reader parked inside the transport): the loop's own bound, then the radio is condemned.
void testTheReadHeld() {
    std::printf("C: the read held (reader parked in the transport)\n");
    Radio r = openRadio();
    CHECK(r.src->start());
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    r.live->blockReads.store(true);
    std::this_thread::sleep_for(Ms(100));
    const auto t0 = Clock::now();
    r.src->stop();
    const long long ms = msSince(t0);
    std::printf("  stop() took %lld ms\n", ms);
    CHECK(ms >= 900);
    CHECK(ms < kStopBoundMs);
    CHECK(r.src->faulted());
    CHECK(!r.src->start());
    const std::string why = r.src->lastError();
    std::printf("  start() after: %s\n", why.c_str());
    CHECK(why.find("restart FoxSDR") != std::string::npos);
    r.live->blockReads.store(false);   // let the abandoned reader go; it ends on its own copy of the link
    std::this_thread::sleep_for(Ms(300));
}

// D: a control transfer hangs while stop() lands: a retune in flight on a bus that has stopped answering.
void testTheControlTransferHung() {
    std::printf("D: control transfers hung while stop() lands\n");
    Radio r = openRadio();
    CHECK(r.src->start());
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    r.live->controlHoldMs.store(60000);   // every control transfer is held to its own timeout
    std::thread retune([&r] { (void)r.src->setCenterFrequencyHz(101.5e6); });
    std::this_thread::sleep_for(Ms(60));   // the retune is inside the device now
    const auto t0 = Clock::now();
    r.src->stop();
    const long long ms = msSince(t0);
    std::printf("  stop() took %lld ms (bound %lld)\n", ms, kStopBoundMs);
    CHECK(ms < kStopBoundMs);
    retune.join();
    r.live->controlHoldMs.store(0);
    r.src->stop();
}

// E: THE LIFETIME. The source is destroyed while the late end of a stop is still running; the late helper holds the link and nothing else, so nothing is freed under it,
// and the helper ends by itself afterwards. (Under AddressSanitizer a use after free here is a stop, not a silent pass.)
void testTheSourceDestroyedUnderALateEnd(bool streamEnd) {
    std::printf("E: the source destroyed under a late %s end\n", streamEnd ? "stream" : "thread");
    static std::atomic<bool> ended{false};
    static std::atomic<bool> armed{false};
    ended = false;
    armed = false;
    Radio r = openRadio();
    std::shared_ptr<std::vector<std::string>> journal = r.journal;
    if (streamEnd) {
        auto first = std::make_shared<std::atomic<bool>>(true);
        r.live->onEndBulk = [first] {
            if (first->exchange(false)) {
                std::this_thread::sleep_for(Ms(5000));
                ended = true;
            }
        };
    } else {
        holdReaderThreadEnd(r, 5000, ended, armed);
    }
    CHECK(r.src->start());
    if (!streamEnd) { CHECK(waitFor(armed, 4000)); }
    CHECK(drain(*r.src, 2048, 2000) >= 2048);
    const auto t0 = Clock::now();
    r.src->stop();
    const long long ms = msSince(t0);
    std::printf("  stop() took %lld ms\n", ms);
    CHECK(ms < kStopBoundMs);
    CHECK(!ended.load());
    r.src.reset();   // the owner lets go of the radio while the late end is still running
    CHECK(waitFor(ended, 9000));
    std::this_thread::sleep_for(Ms(400));   // the helper's last steps, over a link it still holds
}

// F: ordinary stops stay quick and the radio stays good.
void testOrdinaryStops() {
    std::printf("F: fifty ordinary start / stop pairs\n");
    Radio r = openRadio();
    long long worst = 0;
    int bad = 0;
    for (int i = 0; i < 50; ++i) {
        if (!r.src->start()) { ++bad; break; }
        if (drain(*r.src, 1024, 2000) < 1024) { ++bad; }
        const auto t0 = Clock::now();
        r.src->stop();
        const long long ms = msSince(t0);
        if (ms > worst) { worst = ms; }
    }
    std::printf("  worst stop() %lld ms, %d bad\n", worst, bad);
    CHECK(bad == 0);
    CHECK(worst < 1000);
    CHECK(!r.src->faulted());
}

}  // namespace

int main() {
    std::printf("test_rtlsdr_stop_bound\n");
    testTheThreadEndHeld();
    testTheStreamEndHeld();
    testTheReadHeld();
    testTheControlTransferHung();
    testTheSourceDestroyedUnderALateEnd(false);
    testTheSourceDestroyedUnderALateEnd(true);
    testOrdinaryStops();
    return testSummary("test_rtlsdr_stop_bound");
}
