// bulk_read_recovery.hpp - WHAT A NATIVE DRIVER DOES ABOUT ONE FAILED BULK READ WHILE ITS RADIO IS STILL THERE (0.99.120).
//
// Mirics, Airspy HF+ and RX888 gave their stream up on the first failed read, so one passing USB error closed a radio that was working a moment before and
// was listed again a few seconds later. (RTL-SDR, HackRF, Airspy and HydraSDR already restart a failed stream in their own drivers, because theirs is
// restarted with their own start commands; these three are cleared at the pipe, which is all that is known to be safe for them.)
//
// WHAT MICROSOFT SAYS, and only that: WinUsb_ReadPipe answers ERROR_GEN_FAILURE (31) for "an error condition" on the pipe (it does not say a stall);
// WinUsb_ResetPipe "resets the data toggle and clears the stall condition on a pipe"; the kernel guidance cancels the pending transfers before the reset and
// sends no new one until it has finished. That is a description of Windows, not proof about any radio: no radio of these three kinds was used to write this.
//
// THE RULE. The ring comes down, the pipe is reset ONCE, the ring is queued again on the reader's own thread. The recovery is over when samples arrive; it has
// FAILED when kMaxFailedReads reads fail on the way, or kDataWaitMs pass with nothing, or the pipe will not reset, or the ring will not queue. At most
// kMaxRecoveries are made without kForgiveAfterMs of stream between them. A transport that says the device LEFT is never retried.
//
// Nothing here loops or sleeps: the driver's own read loop carries on, looking at `run` between reads as it always did, so a stop() is held up by no more than
// the ring's bounded teardown. The caller is the stream's reader thread and nobody else (UsbDevice's rule: no thread may be inside readBulk when the ring
// comes down, and this one is the only reader).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "usb/usb_device.hpp"

namespace cascade::source {

class BulkReadRecovery {
public:
    // Plain integers, not chrono constants: nothing here is a wait.
    static constexpr int kMaxFailedReads = 3;
    static constexpr int kDataWaitMs = 1000;
    static constexpr int kMaxRecoveries = 3;
    static constexpr int kForgiveAfterMs = 60000;

    BulkReadRecovery(cascade::usb::UsbDevice& dev, std::uint8_t endpoint, std::size_t bufferBytes, std::size_t bufferCount, const std::atomic<bool>& run,
                     const char* tag)
        : dev_(dev), endpoint_(endpoint), bytes_(bufferBytes), count_(bufferCount), run_(run), tag_(tag) {}

    // readBulk answered negative with `error`. True: carry on reading. False: the radio is faulted with fault().
    bool failed(const std::string& error) {
        if (saysGone(error)) {
            fault_ = error;
            if (open_) { outcome(false); }
            return false;
        }
        if (open_) {
            if (++failedSince_ < kMaxFailedReads && msSince(since_) < kDataWaitMs) { return true; }
            return giveUp("clearing the pipe did not help");
        }
        if (spent_ > 0 && msSince(backAt_) >= kForgiveAfterMs) { spent_ = 0; }
        first_ = error;
        if (spent_ >= kMaxRecoveries) { return giveUp("it keeps failing after the pipe was cleared"); }
        ++spent_;
        open_ = true;
        failedSince_ = 0;
        since_ = Clock::now();
        dev_.endBulkStream();
        if (!run_.load(std::memory_order_relaxed)) { return true; }   // a stop: the driver's own teardown does the rest
        if (!dev_.resetPipe(endpoint_)) { return giveUp("the pipe would not clear"); }
        if (!run_.load(std::memory_order_relaxed)) { return true; }
        if (!dev_.beginBulkStream(endpoint_, bytes_, count_)) { return giveUp("the stream would not restart: " + dev_.lastError()); }
        return true;
    }

    // readBulk answered `got` >= 0. `recovered` is set when these are the first samples after a clear (the driver counts one lost transfer). False: the pipe was
    // cleared and nothing came back; the radio is faulted with fault().
    bool delivered(int got, bool& recovered) {
        recovered = false;
        if (!open_) { return true; }
        if (got > 0) {
            open_ = false;
            recovered = true;
            backAt_ = Clock::now();
            core::diagWarnf("%s: a read failed (%s); the pipe was cleared and samples are back after %lld ms", tag_, first_.c_str(), msSince(since_));
            outcome(true);
            return true;
        }
        if (msSince(since_) < kDataWaitMs) { return true; }
        return giveUp("no samples came back after the pipe was cleared");
    }

    // The driver's fault detail: the failed read's own error, word for word what these drivers reported before (it travels in a report;
    // what was tried is a log line here).
    const std::string& fault() const { return fault_; }

private:
    using Clock = std::chrono::steady_clock;

    static long long msSince(Clock::time_point then) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - then).count());
    }

    // Does this transport error say the device left the bus? Windows 1167 / 433, Linux ENODEV / ESHUTDOWN, the transport's own words, the stand-ins'.
    static bool saysGone(const std::string& text) {
        static const char* const kGone[] = {"Windows error 1167", "Windows error 433", "(errno 19)", "(errno 108)", "no longer present", "gone", "removed",
                                            "not connected"};
        for (const char* g : kGone) {
            if (text.find(g) != std::string::npos) { return true; }
        }
        return false;
    }

    bool giveUp(const std::string& why) {
        open_ = false;
        fault_ = first_;
        core::diagWarnf("%s: a read failed (%s) and %s", tag_, first_.c_str(), why.c_str());
        outcome(false);
        return false;
    }

    // THE OUTCOME is what is reported, never the attempt (the rule of the other native drivers' restarts): the one place the two words are raised here
    // (tests/test_health_paths.cpp holds it).
    static void outcome(bool ok) { core::health::raiseRecovered(ok ? core::health::Recovered::StreamBack : core::health::Recovered::StreamFail); }

    cascade::usb::UsbDevice& dev_;
    const std::uint8_t endpoint_;
    const std::size_t bytes_;
    const std::size_t count_;
    const std::atomic<bool>& run_;
    const char* const tag_;
    bool open_ = false;        // a clear was made and samples have not come back yet
    int spent_ = 0;            // clears made since the last forgiving stretch of stream
    int failedSince_ = 0;      // failed reads since the clear
    Clock::time_point since_{};
    Clock::time_point backAt_{};
    std::string first_;
    std::string fault_;
};

}  // namespace cascade::source
