// rx888_fake_usb.hpp - an RX888 that lives in the test process, in both of
// the identities a real one has.
//
// THERE IS NO RX888 ON THIS BENCH, and there was none while the driver was
// written. That is not a gap to apologise for, it is the reason
// cascade::usb::UsbDevice is an interface at all: the only claim a driver can
// make without hardware is "these are the bytes I send", and the only way to
// prove it is to put something on the other end of the wire that records
// them.
//
// So this records EVERY control transfer - direction, request type, request
// number, value, index, payload, timeout - in order, and answers the one read
// the SDDC firmware answers (TESTFX3's four bytes of model and version). The
// bulk side is a queue of scripted buffers, so a test can hand the reader a
// known ramp and check that every sample of it comes out of read() once, in
// order.
//
// WHAT IT HAS THAT THE HACKRF'S FAKE DOES NOT, and why this file exists
// beside that one rather than extending it: AN RX888 IS TWO DEVICES. Out of a
// power cycle it is a Cypress FX3 bootloader (04B4:00F3) that implements
// exactly one vendor request - 0xA0, "write this block of RAM" - and after
// the host has written a firmware image and jumped to it, it disappears and
// comes back as a different USB device (04B4:00F1) that speaks the SDDC
// protocol. No other driver in this project has an open() that changes which
// device it is talking to half way through, so no other fake has to be able
// to BE both, to refuse the wrong requests in each, and to hand the test a
// device LIST that changes when the jump happens. FakeRx888Bus below is that
// list.
//
// It also has to be able to MISBEHAVE, because the interesting half of a
// driver is what it does when the radio stops: a device that vanishes
// mid-stream (readBulk answers negative), a pipe that never completes (the
// bounded join's whole reason for existing), a bootloader that refuses the
// image, and a control request that fails. Each of those is one flag here.
//
// IT KEEPS THE FIRMWARE'S TIME AND ORDER TOO (added 2026-11-24, after the first
// RX888 mk2 in the field could not be opened). The first version of this file
// answered every request at once, and the driver passed every test against it
// while no real radio could be opened at all. What the real firmware does, read
// from the vendor's published SDDC_FX3/USBhandler.c (MIT) and from Cypress's
// FX3 SDK 1.3.1 cyu3usb.c (CyU3PUsbGetEP0Data):
//
//   - ONE thread serves every vendor request. A request that carries data is
//     ANSWERED AS SOON AS ITS DATA HAS ARRIVED (the SDK acknowledges it inside
//     CyU3PUsbGetEP0Data), and the handler's own work is done AFTERWARDS. So
//     the cost of a slow handler is paid by the NEXT request, which waits.
//   - STARTADC's handler programs the clock chip and then sleeps 1000 ms
//     (USBhandler.c:264-273; the same instructions are in the image this
//     driver uploads). The request after it waits about a second.
//   - STOPFX3's sleeps 10 ms (:479-487). The tuner requests do I2C work whose
//     length is not known here; a test sets it.
//   - A request whose own timeout runs out first is NOT answered - it is
//     abandoned. WHAT THE RADIO DOES NEXT is `afterAbandon`, and the default
//     is what the field showed. On 24 Nov 2026, 16:05 UTC, a radio whose
//     TUNERSTDBY had been abandoned inside the sleep above REFUSED the first
//     request of the next open nine seconds later, in 18 ms: "a control
//     transfer failed (Windows error 31)". (The first reading of that
//     evidence, from the site's event rows alone, took it for a silence; the
//     report's own log line says otherwise.) The image explains a refusal:
//     the handler takes the abandoned request once the thread is free, waits
//     for data that never comes - at most 5000 ms, looking every 100 ms for a
//     new request (CyU3PUsbGetEP0Data, 0x40016AC4 in the image) - and reports
//     the request NOT HANDLED (the branch to `mov r7,#0` at 0x400052C8), which
//     is what makes the SDK stall endpoint 0. Whether the request AFTER the
//     refused one is served (a stall on endpoint 0 ends at the next request,
//     by the USB rules) has not been seen on a real radio, so RefusesAlways,
//     Silent and Recovers are here as the rivals.
//   - `answersAfterWork` is the rival of the whole timing model: a firmware
//     that finishes a handler's work BEFORE its request completes, so the
//     slow request itself waits and the next does not.
//   - A firmware whose control thread has stopped (the vendor's CheckStatus()
//     loops for ever after a failed system call, Support.c:127-144; an I2C
//     transfer has no bus timeout, i2cmodule.c:30) stays on the bus and answers
//     nothing: `controlThreadDead`.
//   - The tuner requests have an order: TUNERINIT fills the structure that
//     TUNERTUNE and the two R82XX arguments use. A request sent out of order,
//     with the wrong length, or one the mk2's firmware has no case for is
//     recorded in violations().
//
// TIME HERE IS VIRTUAL: a clock that moves only when a request waits or times
// out. Nothing sleeps, so the suite is no slower and no test can pass or fail
// by how busy the machine is.
//
// Everything is guarded, like the HackRF's fake and unlike the shared
// src/usb/usb_fake.hpp: Rx888Source's reader thread calls readBulk()
// concurrently with control transfers on the GUI thread, deliberately, so a
// transcript in a plain std::vector would be a data race in the harness.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "usb/usb_device.hpp"

namespace cascade::test {

// One control transfer as the device saw it.
struct Rx888ControlRecord {
    bool in = false;  // true for a device-to-host transfer
    std::uint8_t requestType = 0;
    std::uint8_t request = 0;
    std::uint16_t value = 0;
    std::uint16_t index = 0;
    unsigned timeoutMs = 0;
    // For an OUT, the payload the driver sent. For an IN, the bytes this fake
    // answered with - so a test can check what the driver was told as well as
    // what it asked.
    std::vector<std::uint8_t> data;
    // How long the firmware kept this request waiting before it took it, on
    // the fake's virtual clock, and whether the request's own timeout ran out
    // first (then it was never answered).
    unsigned waitedMs = 0;
    bool timedOut = false;
    // The firmware answered it with a refusal (a stalled endpoint 0) rather
    // than with nothing.
    bool refused = false;
};

// The sentence both real transports report for a control transfer that ran out
// of time (winusb_device.cpp and usbfs_device.cpp; tests/test_winusb_abandon.cpp
// holds the WinUSB one).
inline const char* rx888FakeTimeoutText() {
    return "a control transfer did not answer within its timeout";
}

// The sentence WinUSB's transport reports for a control transfer the device
// refused (a stalled endpoint 0): the first field radio's own log line of
// 24 Nov 2026, 16:05 UTC (winusb_device.cpp, lastErrorText).
inline const char* rx888FakeRefusedText() {
    return "a control transfer failed (Windows error 31)";
}

class FakeRx888Usb : public cascade::usb::UsbDevice {
public:
    enum class Identity {
        Bootloader,  // 04B4:00F3, only request 0xA0 exists
        Streamer,    // 04B4:00F1, the SDDC protocol
    };

    explicit FakeRx888Usb(Identity id, std::string devicePath)
        : identity_(id), path_(std::move(devicePath)) {}

    // --- what the firmware answers ---------------------------------------
    // TESTFX3's four bytes: model, firmware high, firmware low, and the
    // firmware's own count of vendor requests served.
    std::uint8_t model = 0x04;  // RX888r2
    std::uint16_t firmware = 0x0202;
    std::atomic<std::uint8_t> requestCount{0};

    // --- injected failures -------------------------------------------------
    // Control requests that fail outright, as a device that has been
    // unplugged between two transfers does.
    std::vector<std::uint8_t> failingRequests;
    // The bootloader refuses any write whose destination address is at or
    // past this. Zero means it refuses nothing.
    std::atomic<std::uint32_t> refuseWritesAtOrAbove{0};

    // --- the firmware's time and order (see the file header) ----------------
    // Virtual milliseconds the control thread is busy AFTER it has answered
    // each of these requests.
    std::atomic<unsigned> adcStartSleepMs{1000};  // USBhandler.c:264-273
    std::atomic<unsigned> stopSleepMs{10};        // USBhandler.c:479-487
    std::atomic<unsigned> tunerInitWorkMs{0};     // I2C work; not known for a real R828D
    std::atomic<unsigned> tunerTuneWorkMs{0};
    std::atomic<unsigned> tunerGainWorkMs{0};     // the two R82XX arguments: I2C work too
    // The control thread has stopped: on the bus, answering nothing.
    std::atomic<bool> controlThreadDead{false};
    // The thread stops after it has answered this request (0 = never): a
    // handler that never returns, in the answer-first model.
    std::atomic<std::uint8_t> dieAfterRequest{0};
    // The thread takes this request and never completes it (0 = never): the
    // same handler in the rival, work-first model (answersAfterWork).
    std::atomic<std::uint8_t> hangInsideRequest{0};
    // The theory of the first field report: a TUNERSTDBY before any TUNERINIT
    // stops the control thread. NOT what the vendor's source or its own host
    // show (the host sends exactly that at every start in HF); kept so a test
    // can prove the driver's HF path does not depend on which is true.
    std::atomic<bool> standbyBeforeInitHangs{false};
    // What an abandoned request does to the radio. See the file header.
    enum class AfterAbandon {
        RefusesNext,    // the next request is refused at once, then it serves again (the field's
                        // 18 ms refusal, and the USB rule for what follows it)
        RefusesAlways,  // every later request is refused at once
        Silent,         // it answers nothing afterwards
        Recovers,       // it gives up on the abandoned request and serves the next one
    };
    std::atomic<AfterAbandon> afterAbandon{AfterAbandon::RefusesNext};
    // THE RIVAL TIMING MODEL: a handler's work is done BEFORE its request
    // completes, so STARTADC itself takes the second and the request after it
    // waits for nothing.
    std::atomic<bool> answersAfterWork{false};
    // Real milliseconds slept per virtual second a request waited. Zero (the
    // default) keeps the clock wholly virtual; a test that has to see a
    // SECOND THREAD wait behind a request in flight sets it.
    std::atomic<unsigned> realMsPerVirtualSecond{0};
    // What endpointLayout() answers: the transport's own description of the
    // endpoints, which is how a USB 2 port is told from a USB 3 one.
    std::string endpointLayoutText;
    // The next N requests never reach the firmware at all - a USB link that
    // had gone idle and lost them - and are answered from then on.
    std::atomic<int> deafToFirstRequests{0};
    // How many bytes TESTFX3 answers with (the firmware sends four).
    std::atomic<unsigned> testFx3ReplyBytes{4};

    // Requests the real firmware has no good answer to: sent out of order,
    // with the wrong length, or unknown to the mk2. Empty on every healthy run.
    std::vector<std::string> violations() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return violations_;
    }
    // The virtual clock, in milliseconds since the fake was made.
    std::uint64_t nowMs() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return nowMs_;
    }
    // Time passing with nothing sent: the nine seconds between two opens.
    void idle(unsigned ms) {
        std::lock_guard<std::mutex> lk(mutex_);
        nowMs_ += ms;
    }
    // TUNERSTDBY requests that arrived before any TUNERINIT.
    int standbyBeforeInitCount() const { return standbyBeforeInit_.load(); }
    bool tunerInitialised() const { return tunerInit_.load(); }
    bool adcStarted() const { return adcStarted_.load(); }
    std::uint32_t gpioWord() const { return gpioWord_.load(); }

    // What readBulk does once the scripted queue is empty.
    enum class Exhausted {
        Timeout,     // the honest answer of a radio that is simply slow: 0
        DeviceGone,  // the pipe has failed: negative, lastError() set
        Block,       // never completes, until releaseBlock is set
    };
    std::atomic<Exhausted> onExhausted{Exhausted::Timeout};
    std::atomic<bool> releaseBlock{false};

    // --- what the bootloader was given ------------------------------------
    // Set by the zero-length 0xA0 that transfers execution; the entry address
    // it carried is what a test compares against the image's.
    std::atomic<bool> jumped{false};
    std::atomic<std::uint32_t> jumpAddress{0};

    Identity identity() const { return identity_; }

    // --- scripted bulk data ------------------------------------------------
    void queueBulk(std::vector<std::uint8_t> buf) {
        std::lock_guard<std::mutex> lk(mutex_);
        bulk_.push_back(std::move(buf));
    }

    // --- what the driver did -----------------------------------------------
    std::vector<Rx888ControlRecord> controls() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return controls_;
    }
    std::size_t controlCount() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return controls_.size();
    }
    void clearControls() {
        std::lock_guard<std::mutex> lk(mutex_);
        controls_.clear();
    }

    // Every byte the bootloader was told to write, in order, with the address
    // each block went to. Kept separately from the transcript so a test can
    // reassemble the image the driver actually sent and compare it with the
    // one it was supposed to send, which is a different question from "were
    // the transfers shaped right".
    struct BootWrite {
        std::uint32_t address = 0;
        std::vector<std::uint8_t> data;
    };
    std::vector<BootWrite> bootWrites() const {
        std::lock_guard<std::mutex> lk(mutex_);
        return bootWrites_;
    }

    int beginBulkCalls() const { return beginBulkCalls_.load(); }
    int endBulkCalls() const { return endBulkCalls_.load(); }
    std::uint8_t lastBulkEndpoint() const { return lastEndpoint_.load(); }
    std::size_t lastBulkBufferBytes() const { return lastBufferBytes_.load(); }
    std::size_t lastBulkBufferCount() const { return lastBufferCount_.load(); }
    bool readBulkInFlight() const { return inFlight_.load(); }

    // --- cascade::usb::UsbDevice -------------------------------------------

    int controlOut(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                   std::uint16_t index, const std::uint8_t* data, std::size_t len,
                   unsigned timeoutMs) override {
        const std::uint64_t before = nowMs();
        const int ret = controlOutNow(requestType, request, value, index, data, len, timeoutMs);
        realWait(nowMs() - before);
        return ret;
    }

    int controlIn(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                  std::uint16_t index, std::uint8_t* data, std::size_t len,
                  unsigned timeoutMs) override {
        const std::uint64_t before = nowMs();
        const int ret = controlInNow(requestType, request, value, index, data, len, timeoutMs);
        realWait(nowMs() - before);
        return ret;
    }

    std::string endpointLayout() override { return endpointLayoutText; }

    int controlOutNow(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                      std::uint16_t index, const std::uint8_t* data, std::size_t len,
                      unsigned timeoutMs) {
        Rx888ControlRecord rec;
        rec.in = false;
        rec.requestType = requestType;
        rec.request = request;
        rec.value = value;
        rec.index = index;
        rec.timeoutMs = timeoutMs;
        if (data != nullptr && len > 0) { rec.data.assign(data, data + len); }
        if (identity_ == Identity::Streamer && !fails(request)) {
            // The running firmware: its one control thread takes the request
            // when it is free, or the request's own timeout runs out first.
            std::lock_guard<std::mutex> lk(mutex_);
            const Admit taken = admitLocked(rec);
            if (taken != Admit::Taken) {
                controls_.push_back(rec);
                lastError_ =
                    taken == Admit::Refused ? rx888FakeRefusedText() : rx888FakeTimeoutText();
                return -1;
            }
            const bool known = serveOutLocked(rec);
            controls_.push_back(rec);
            if (!known) {
                lastError_ = "fake: the firmware stalled an unknown vendor request";
                return -1;
            }
            if (rec.timedOut) {
                // answersAfterWork: the host gave up while the handler was
                // still working. The firmware finishes it all the same.
                lastError_ = rx888FakeTimeoutText();
                return -1;
            }
            requestCount.fetch_add(1);
            return static_cast<int>(len);
        }
        {
            std::lock_guard<std::mutex> lk(mutex_);
            controls_.push_back(rec);
        }
        if (fails(request)) {
            lastError_ = "fake: the device is gone";
            return -1;
        }

        if (identity_ == Identity::Bootloader) {
            // A BOOTLOADER KNOWS ONE REQUEST. Anything else is answered the
            // way a real one answers an unimplemented vendor request - a
            // stall, which the transport reports as a failure - so a driver
            // that sent an SDDC command to a bootloader would fail here
            // rather than quietly appearing to work.
            if (request != 0xA0) {
                lastError_ = "fake: the FX3 bootloader stalled an unknown vendor request";
                return -1;
            }
            const std::uint32_t address = (static_cast<std::uint32_t>(index) << 16) | value;
            if (len == 0) {
                jumpAddress.store(address);
                jumped.store(true);
                return 0;
            }
            const std::uint32_t refuse = refuseWritesAtOrAbove.load();
            if (refuse != 0 && address >= refuse) {
                lastError_ = "fake: the bootloader refused that address";
                return -1;
            }
            {
                std::lock_guard<std::mutex> lk(mutex_);
                BootWrite w;
                w.address = address;
                w.data.assign(data, data + len);
                bootWrites_.push_back(std::move(w));
            }
            return static_cast<int>(len);
        }

        requestCount.fetch_add(1);
        return static_cast<int>(len);
    }

    int controlInNow(std::uint8_t requestType, std::uint8_t request, std::uint16_t value,
                     std::uint16_t index, std::uint8_t* data, std::size_t len,
                     unsigned timeoutMs) {
        Rx888ControlRecord rec;
        rec.in = true;
        rec.requestType = requestType;
        rec.request = request;
        rec.value = value;
        rec.index = index;
        rec.timeoutMs = timeoutMs;

        if (fails(request) || identity_ == Identity::Bootloader) {
            {
                std::lock_guard<std::mutex> lk(mutex_);
                controls_.push_back(rec);
            }
            lastError_ = "fake: the device is gone";
            return -1;
        }

        std::lock_guard<std::mutex> lk(mutex_);
        const Admit taken = admitLocked(rec);
        if (taken != Admit::Taken) {
            controls_.push_back(rec);
            lastError_ = taken == Admit::Refused ? rx888FakeRefusedText() : rx888FakeTimeoutText();
            return -1;
        }
        if (request != 0xAC) {
            // The driver sends one read, TESTFX3. The firmware's other two
            // (raw I2C, its debug console) are requests it must never send.
            violations_.push_back("an IN request other than TESTFX3: 0x" + hex2(request));
            controls_.push_back(rec);
            lastError_ = "fake: the firmware stalled an unknown vendor request";
            return -1;
        }
        // SDDC_FX3/USBhandler.c:496-503, in that order.
        const std::uint8_t reply[4] = {model, static_cast<std::uint8_t>(firmware >> 8),
                                       static_cast<std::uint8_t>(firmware & 0xFF),
                                       requestCount.load()};
        const std::size_t n = std::min<std::size_t>(std::min<std::size_t>(len, sizeof(reply)),
                                                    testFx3ReplyBytes.load());
        if (data != nullptr && n > 0) { std::memcpy(data, reply, n); }
        const int answered = static_cast<int>(n);
        requestCount.fetch_add(1);
        if (data != nullptr && answered > 0) { rec.data.assign(data, data + answered); }
        controls_.push_back(rec);
        afterAnswerLocked(request, 0);
        return answered;
    }

    bool beginBulkStream(std::uint8_t endpoint, std::size_t bufferBytes,
                         std::size_t bufferCount) override {
        lastEndpoint_.store(endpoint);
        lastBufferBytes_.store(bufferBytes);
        lastBufferCount_.store(bufferCount);
        beginBulkCalls_.fetch_add(1);
        streaming_.store(true);
        return true;
    }

    // A HALTED ENDPOINT (0.99.120): while `halted` is set every read fails as WinUSB reports a stalled pipe, and resetPipe() clears it unless haltClears is
    // false (a pipe that stays broken). pipeResets counts every resetPipe() call.
    std::atomic<bool> halted{false};
    std::atomic<bool> haltClears{true};
    std::atomic<int> pipeResets{0};

    int readBulk(std::uint8_t* dst, std::size_t cap, unsigned timeoutMs) override {
        inFlight_.store(true);
        struct Clear {
            std::atomic<bool>* f;
            ~Clear() { f->store(false); }
        } clear{&inFlight_};

        if (!streaming_.load()) { return 0; }
        if (halted.load()) {
            lastError_ = "a bulk read failed (Windows error 31)";
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return -1;
        }
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!bulk_.empty()) {
                std::vector<std::uint8_t> buf = std::move(bulk_.front());
                bulk_.pop_front();
                const std::size_t n = std::min(cap, buf.size());
                if (dst != nullptr && n > 0) { std::memcpy(dst, buf.data(), n); }
                return static_cast<int>(n);
            }
        }
        switch (onExhausted.load()) {
            case Exhausted::DeviceGone:
                lastError_ = "fake: the device was removed";
                return -1;
            case Exhausted::Block: {
                // Never completes until the test lets it. Sliced rather than
                // a single long sleep so the test can end it promptly once it
                // has proved the bounded join did not wait for it.
                while (!releaseBlock.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                return 0;
            }
            case Exhausted::Timeout:
            default: {
                const unsigned slice = timeoutMs > 5 ? 5 : timeoutMs;
                std::this_thread::sleep_for(std::chrono::milliseconds(slice));
                return 0;
            }
        }
    }

    void endBulkStream() override {
        streaming_.store(false);
        endBulkCalls_.fetch_add(1);
    }

    bool streaming() const override { return streaming_.load(); }

    bool resetPipe(std::uint8_t endpoint) override {
        (void)endpoint;
        pipeResets.fetch_add(1);
        if (haltClears.load()) { halted.store(false); }
        return true;
    }

    const std::string& path() const override { return path_; }
    const std::string& lastError() const override { return lastError_; }

private:
    bool fails(std::uint8_t request) const {
        for (const std::uint8_t r : failingRequests) {
            if (r == request) { return true; }
        }
        return false;
    }

    static std::string hex2(unsigned v) {
        static const char* const kDigits = "0123456789abcdef";
        std::string out;
        out += kDigits[(v >> 4) & 0xF];
        out += kDigits[v & 0xF];
        return out;
    }

    void realWait(std::uint64_t virtualMs) {
        const unsigned scale = realMsPerVirtualSecond.load();
        if (scale == 0 || virtualMs == 0) { return; }
        std::this_thread::sleep_for(std::chrono::milliseconds(virtualMs * scale / 1000));
    }

    enum class Admit { Taken, TimedOut, Refused };

    // THE CONTROL THREAD'S QUEUE. Taken when the firmware takes the request
    // (its data stage completes, the host's transfer succeeds); TimedOut when
    // the request's own timeout runs out first; Refused when it meets the
    // stall an abandoned request left on endpoint 0. mutex_ held.
    Admit admitLocked(Rx888ControlRecord& rec) {
        auto ranOut = [&] {
            nowMs_ += rec.timeoutMs;
            rec.waitedMs = rec.timeoutMs;
            rec.timedOut = true;
            return Admit::TimedOut;
        };
        if (deafToFirstRequests.load() > 0) {
            deafToFirstRequests.fetch_sub(1);
            return ranOut();  // the firmware never saw it, so nothing is left unfinished
        }
        if (controlThreadDead.load() || dead_) { return ranOut(); }
        if (stalled_) {
            rec.refused = true;
            return Admit::Refused;
        }
        const AfterAbandon after = afterAbandon.load();
        std::uint64_t ready = busyUntilMs_;
        bool refuse = false;
        if (abandoned_) {
            // The thread, once free, took the abandoned request and is waiting
            // on it: for its data (an OUT) or for the host to take the answer
            // (an IN). It looks for a new request every 100 ms and gives up
            // after 5000 (0x40016AC4 in the image: the constant 5000, the
            // 100 ms wait, the early return of 0x51).
            const std::uint64_t arrive = std::max(nowMs_, busyUntilMs_);
            ready = std::max<std::uint64_t>(
                nowMs_, std::min<std::uint64_t>(arrive + 100, busyUntilMs_ + 5000));
            // An OUT that never got its data is reported NOT HANDLED and
            // endpoint 0 is stalled; an IN nobody took is not.
            refuse = abandonedOut_ &&
                     (after == AfterAbandon::RefusesNext || after == AfterAbandon::RefusesAlways);
        }
        if (ready > nowMs_) {
            const std::uint64_t wait = ready - nowMs_;
            if (rec.timeoutMs < wait) {
                abandoned_ = true;
                abandonedOut_ = !rec.in;
                if (after == AfterAbandon::Silent) { dead_ = true; }
                return ranOut();
            }
            nowMs_ = ready;
            rec.waitedMs = static_cast<unsigned>(wait);
        }
        busyUntilMs_ = nowMs_;
        if (refuse) {
            rec.refused = true;
            abandoned_ = false;
            if (after == AfterAbandon::RefusesAlways) { stalled_ = true; }
            return Admit::Refused;
        }
        abandoned_ = false;
        return Admit::Taken;
    }

    // What the firmware does with an OUT request it has taken. False for a
    // request it has no case for (it stalls the endpoint, USBhandler.c:544-549).
    // mutex_ held.
    bool serveOutLocked(Rx888ControlRecord& rec) {
        const std::size_t len = rec.data.size();
        auto wantLen = [&](std::size_t n, const char* name) {
            if (len != n) {
                violations_.push_back(std::string(name) + " with " + std::to_string(len) +
                                      " bytes of data instead of " + std::to_string(n));
            }
        };
        unsigned workMs = 0;
        switch (rec.request) {
            case 0xAD:  // GPIOFX3
                wantLen(4, "GPIOFX3");
                if (len >= 4) {
                    gpioWord_.store(static_cast<std::uint32_t>(rec.data[0]) |
                                    (static_cast<std::uint32_t>(rec.data[1]) << 8) |
                                    (static_cast<std::uint32_t>(rec.data[2]) << 16) |
                                    (static_cast<std::uint32_t>(rec.data[3]) << 24));
                }
                break;
            case 0xB2:  // STARTADC
                wantLen(4, "STARTADC");
                adcStarted_.store(true);
                workMs = adcStartSleepMs.load();
                break;
            case 0xB4:  // TUNERINIT
                wantLen(4, "TUNERINIT");
                tunerInit_.store(true);
                tunerStandby_ = false;
                workMs = tunerInitWorkMs.load();
                break;
            case 0xB5:  // TUNERTUNE
                wantLen(8, "TUNERTUNE");
                if (!tunerInit_.load() || tunerStandby_) {
                    violations_.push_back("TUNERTUNE before TUNERINIT");
                }
                workMs = tunerTuneWorkMs.load();
                break;
            case 0xB8:  // TUNERSTDBY
                wantLen(1, "TUNERSTDBY");
                if (!tunerInit_.load()) {
                    standbyBeforeInit_.fetch_add(1);
                    if (standbyBeforeInitHangs.load()) { dead_ = true; }
                }
                tunerStandby_ = true;
                break;
            case 0xB6:  // SETARGFX3: the argument number is wIndex
                wantLen(1, "SETARGFX3");
                if (rec.index >= 1 && rec.index <= 3) {
                    if (!tunerInit_.load() || tunerStandby_) {
                        violations_.push_back("a tuner argument (" + std::to_string(rec.index) +
                                              ") before TUNERINIT");
                    }
                    workMs = tunerGainWorkMs.load();
                } else if (rec.index != 10 && rec.index != 11) {
                    // The mk2 has cases for DAT31_ATT and AD8340_VGA only
                    // (USBhandler.c:395-436); anything else is left unhandled.
                    violations_.push_back("SETARGFX3 argument " + std::to_string(rec.index) +
                                          " that the mk2's firmware does not handle");
                }
                break;
            case 0xAA:  // STARTFX3
                wantLen(1, "STARTFX3");
                if (!adcStarted_.load()) { violations_.push_back("STARTFX3 before STARTADC"); }
                break;
            case 0xAB:  // STOPFX3
                wantLen(1, "STOPFX3");
                workMs = stopSleepMs.load();
                break;
            default:
                violations_.push_back("a vendor request the driver should never send: 0x" +
                                      hex2(rec.request));
                return false;
        }
        if (hangInsideRequest.load() != 0 && hangInsideRequest.load() == rec.request) {
            // Taken, and never completed: the request's own timeout runs out
            // and the thread is gone for good.
            const unsigned left = rec.timeoutMs > rec.waitedMs ? rec.timeoutMs - rec.waitedMs : 0;
            nowMs_ += left;
            rec.waitedMs = rec.timeoutMs;
            rec.timedOut = true;
            dead_ = true;
            return true;
        }
        if (answersAfterWork.load() && workMs > 0) {
            // The rival model: the work comes first and the request waits for
            // it. If its own timeout runs out the host gives up, and the
            // firmware finishes the work regardless.
            const unsigned left = rec.timeoutMs > rec.waitedMs ? rec.timeoutMs - rec.waitedMs : 0;
            if (left < workMs) {
                nowMs_ += left;
                rec.waitedMs = rec.timeoutMs;
                rec.timedOut = true;
                workMs -= left;
            } else {
                nowMs_ += workMs;
                rec.waitedMs += workMs;
                workMs = 0;
            }
        }
        afterAnswerLocked(rec.request, workMs);
        return true;
    }

    // The handler's own work, done after the request was answered. mutex_ held.
    void afterAnswerLocked(std::uint8_t request, unsigned workMs) {
        busyUntilMs_ = nowMs_ + workMs;
        const std::uint8_t die = dieAfterRequest.load();
        if (die != 0 && die == request) { dead_ = true; }
    }

    Identity identity_;
    mutable std::mutex mutex_;
    // The firmware model's state, under mutex_ except the atomics.
    std::uint64_t nowMs_ = 0;
    std::uint64_t busyUntilMs_ = 0;
    bool dead_ = false;
    bool abandoned_ = false;
    bool abandonedOut_ = false;
    bool stalled_ = false;
    bool tunerStandby_ = false;
    std::atomic<bool> tunerInit_{false};
    std::atomic<bool> adcStarted_{false};
    std::atomic<std::uint32_t> gpioWord_{0};
    std::atomic<int> standbyBeforeInit_{0};
    std::vector<std::string> violations_;
    std::vector<Rx888ControlRecord> controls_;
    std::vector<BootWrite> bootWrites_;
    std::deque<std::vector<std::uint8_t>> bulk_;
    std::string path_;
    std::string lastError_;
    std::atomic<bool> streaming_{false};
    std::atomic<bool> inFlight_{false};
    std::atomic<int> beginBulkCalls_{0};
    std::atomic<int> endBulkCalls_{0};
    std::atomic<std::uint8_t> lastEndpoint_{0};
    std::atomic<std::size_t> lastBufferBytes_{0};
    std::atomic<std::size_t> lastBufferCount_{0};
};

// THE BUS, which is the half of this file the other fakes do not need. It
// owns the devices, answers the driver's enumeration, and - this is the
// point - CHANGES WHAT IT LISTS when the bootloader is jumped, exactly as a
// real one does a second after the firmware lands. Nothing else in the suite
// can express "the device you were talking to is gone and a different one is
// here now", which is the one behaviour the firmware path exists to have.
class FakeRx888Bus {
public:
    static constexpr std::uint16_t kVid = 0x04B4;
    static constexpr std::uint16_t kPidBootloader = 0x00F3;
    static constexpr std::uint16_t kPidStreamer = 0x00F1;

    // A radio already running its firmware.
    void addStreamer(const std::string& serial) {
        Entry e;
        e.info.vid = kVid;
        e.info.pid = kPidStreamer;
        e.info.serial = serial;
        e.info.description = "RX888mk2";
        e.info.path = "\\\\?\\usb#vid_04b4&pid_00f1#" + serial;
        e.device = std::make_shared<FakeRx888Usb>(FakeRx888Usb::Identity::Streamer, e.info.path);
        entries_.push_back(std::move(e));
    }

    // A radio that has just been plugged in: a bootloader, plus the streamer
    // it BECOMES once the image is loaded and jumped. Only one of the two is
    // ever listed at a time.
    void addBootloader(const std::string& bootSerial, const std::string& runSerial) {
        Entry boot;
        boot.info.vid = kVid;
        boot.info.pid = kPidBootloader;
        boot.info.serial = bootSerial;
        boot.info.description = "WestBridge";
        boot.info.path = "\\\\?\\usb#vid_04b4&pid_00f3#" + bootSerial;
        boot.device =
            std::make_shared<FakeRx888Usb>(FakeRx888Usb::Identity::Bootloader, boot.info.path);

        Entry run;
        run.info.vid = kVid;
        run.info.pid = kPidStreamer;
        run.info.serial = runSerial;
        run.info.description = "RX888mk2";
        run.info.path = "\\\\?\\usb#vid_04b4&pid_00f1#" + runSerial;
        run.device = std::make_shared<FakeRx888Usb>(FakeRx888Usb::Identity::Streamer, run.info.path);
        // Hidden until the jump.
        run.becomesVisibleOnJumpOf = boot.device;
        boot.hiddenAfterOwnJump = true;

        entries_.push_back(std::move(boot));
        entries_.push_back(std::move(run));
    }

    // A bootloader that takes the image, jumps, and is never seen again -
    // which is what an RX888 looks like when WinUSB has been bound to the
    // bootloader's USB identity and not to the running radio's.
    void addBootloaderWithNoRadioBehindIt(const std::string& bootSerial) {
        Entry boot;
        boot.info.vid = kVid;
        boot.info.pid = kPidBootloader;
        boot.info.serial = bootSerial;
        boot.info.description = "WestBridge";
        boot.info.path = "\\\\?\\usb#vid_04b4&pid_00f3#" + bootSerial;
        boot.device =
            std::make_shared<FakeRx888Usb>(FakeRx888Usb::Identity::Bootloader, boot.info.path);
        boot.hiddenAfterOwnJump = true;
        entries_.push_back(std::move(boot));
    }

    // A bootloader that is still listed for the first `polls` enumerations
    // after the jump and then goes, with no radio behind it.
    void addLingeringBootloaderWithNoRadioBehindIt(const std::string& bootSerial, int polls) {
        addBootloaderWithNoRadioBehindIt(bootSerial);
        entries_.back().lingerPolls = polls;
    }

    // A bootloader that takes the image and the jump and simply stays.
    void addStuckBootloader(const std::string& bootSerial) {
        addBootloaderWithNoRadioBehindIt(bootSerial);
        entries_.back().hiddenAfterOwnJump = false;
    }

    // The fake with this serial, for a bus that holds two radios of one kind.
    std::shared_ptr<FakeRx888Usb> deviceWithSerial(const std::string& serial) const {
        for (const Entry& e : entries_) {
            if (e.info.serial == serial && e.device) { return e.device; }
        }
        return nullptr;
    }

    // A device on the bus that is not one of ours, to prove the driver's
    // filter is a filter.
    void addStranger(std::uint16_t vid, std::uint16_t pid) {
        Entry e;
        e.info.vid = vid;
        e.info.pid = pid;
        e.info.serial = "stranger";
        e.info.path = "\\\\?\\usb#stranger";
        entries_.push_back(std::move(e));
    }

    // What the driver's enumeration sees, right now.
    std::vector<cascade::usb::UsbDeviceInfo> list() const {
        std::vector<cascade::usb::UsbDeviceInfo> out;
        for (const Entry& e : entries_) {
            if (e.hiddenAfterOwnJump && e.device && e.device->jumped.load()) {
                if (e.lingerPolls <= 0) { continue; }
                --e.lingerPolls;
            }
            if (e.becomesVisibleOnJumpOf && !e.becomesVisibleOnJumpOf->jumped.load()) { continue; }
            out.push_back(e.info);
        }
        return out;
    }

    // What the driver's opener gets for a path.
    std::unique_ptr<cascade::usb::UsbDevice> open(const std::string& path, std::string& error) {
        for (const Entry& e : entries_) {
            if (e.info.path == path && e.device) {
                opened_.push_back(e.device);
                return std::make_unique<Handle>(e.device);
            }
        }
        error = "fake: no such device";
        return nullptr;
    }

    // The fake behind a path, for a test that wants to script or inspect it.
    // Shared, so a test keeps its inspection handle after the driver has
    // closed and destroyed its own.
    std::shared_ptr<FakeRx888Usb> deviceFor(std::uint16_t pid) const {
        for (const Entry& e : entries_) {
            if (e.info.pid == pid && e.device) { return e.device; }
        }
        return nullptr;
    }

    std::size_t openCount() const { return opened_.size(); }

private:
    // The driver owns a unique_ptr to a UsbDevice and destroys it at close;
    // the test wants to keep reading the transcript afterwards. So what the
    // driver gets is a thin forwarding handle and the fake itself outlives
    // it - which is also how the abandonment path is safe to exercise here:
    // a leaked handle refers to an object the bus still owns.
    class Handle : public cascade::usb::UsbDevice {
    public:
        explicit Handle(std::shared_ptr<FakeRx888Usb> d) : d_(std::move(d)) {}

        int controlOut(std::uint8_t rt, std::uint8_t r, std::uint16_t v, std::uint16_t i,
                       const std::uint8_t* data, std::size_t len, unsigned t) override {
            return d_->controlOut(rt, r, v, i, data, len, t);
        }
        int controlIn(std::uint8_t rt, std::uint8_t r, std::uint16_t v, std::uint16_t i,
                      std::uint8_t* data, std::size_t len, unsigned t) override {
            return d_->controlIn(rt, r, v, i, data, len, t);
        }
        bool beginBulkStream(std::uint8_t ep, std::size_t bytes, std::size_t count) override {
            return d_->beginBulkStream(ep, bytes, count);
        }
        int readBulk(std::uint8_t* dst, std::size_t cap, unsigned t) override {
            return d_->readBulk(dst, cap, t);
        }
        void endBulkStream() override { d_->endBulkStream(); }
        bool streaming() const override { return d_->streaming(); }
        bool resetPipe(std::uint8_t ep) override { return d_->resetPipe(ep); }
        std::string endpointLayout() override { return d_->endpointLayout(); }
        const std::string& path() const override { return d_->path(); }
        const std::string& lastError() const override { return d_->lastError(); }

    private:
        std::shared_ptr<FakeRx888Usb> d_;
    };

    struct Entry {
        cascade::usb::UsbDeviceInfo info;
        std::shared_ptr<FakeRx888Usb> device;
        bool hiddenAfterOwnJump = false;
        mutable int lingerPolls = 0;
        std::shared_ptr<FakeRx888Usb> becomesVisibleOnJumpOf;
    };

    std::vector<Entry> entries_;
    std::vector<std::shared_ptr<FakeRx888Usb>> opened_;
};

}  // namespace cascade::test
