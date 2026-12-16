// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/soapy_source.hpp"

#include "core/diag_log.hpp"
#include "usb/usb_device.hpp"
#include "core/radio_events.hpp"
#include "core/health_events.hpp"
#include "source/soapy_enum_proc.hpp"
#include "source/soapy_log_bridge.hpp"
#include "source/sdrplay_source.hpp"
#include "source/soapy_modules.hpp"
#include "source/vendor_guard.hpp"

#include <SoapySDR/Constants.h>
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Modules.hpp>
#include <SoapySDR/Registry.hpp>
#include <SoapySDR/Version.hpp>
#include <SoapySDR/Errors.hpp>
#include <SoapySDR/Formats.h>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Types.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <memory>
#include <thread>
#include <utility>

#ifdef _WIN32
// For the LoadLibrary probe in runtimeAvailable(). Included AFTER the SoapySDR
// headers: windows.h defines macros (min/max are suppressed by NOMINMAX in the
// build flags, but others remain) that have historically collided with library
// headers, so it goes last where it can only affect our own code.
#include <windows.h>
#endif

namespace cascade::source {
namespace rre = ::cascade::core::radioreport;

namespace {

// The driver key the args named, lower-cased, or "soapy" when they named
// none. Lower-cased because it is compared against the native drivers' own
// keys ("rtlsdr", "hackrf"), which are lower-case by construction, and a
// hand-typed "driver=RTLSDR" in a config is the same radio.
std::string driverKeyFromArgs(const std::string& args) {
    std::string key = cascade::source::argValue(args, "driver");
    if (key.empty()) { return "soapy"; }
    for (char& c : key) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return key;
}

// cascade is a single-VFO receiver front end: it always streams RX channel 0.
// Multi-channel devices (B210 etc.) still work — they just expose one chain.
constexpr std::size_t kChannel = 0;

// read() blocking bound. Was 100 ms; 20 ms since the device lock serialised the
// vendor stack: a control call (a retune from the GUI, a stop) now waits
// behind at most one bounded readStream(), so this bound IS the worst-case
// control latency. 20 ms is still far above what a healthy device needs to
// have samples ready (the pipeline reads 10 ms chunks; measured B200 read
// p50 is ~4 ms per 8192 samples) and comfortably inside the IqSource
// self-paced contract's "<= ~100 ms".
constexpr long kReadTimeoutUs = 20000;

// How long a GUI-thread control call will wait for the driver lock before it
// gives up and abandons the device. Generously longer than the 20 ms read
// quantum it normally queues behind - a healthy driver never comes close - and
// short enough that a user who has just clicked Stop does not think the
// application has died. See SoapySource::stop().
constexpr std::chrono::milliseconds kControlLockWait{1500};

// How long an escape path waits for ONE vendor call to come back before it
// gives up on the call itself - see runAbandonableVendorCall below, and the
// BOUNDING THE LOCK IS ONLY HALF OF IT note in the header.
//
// Same 1.5 s as the lock wait, and for the same reason: a healthy
// deactivateStream/closeStream/unmake is milliseconds (SoapyRTLSDR's cancels
// an async transfer and joins one thread), so this is orders of magnitude of
// headroom, while a user who has just clicked Stop must not be left wondering
// whether the application has died. The two bounds compose: an escape path
// that loses BOTH races - the lock, then the call - is back in the user's
// hands in at most 3 s, because the first abandonment condemns the device and
// every later call on the same path is skipped rather than attempted.
constexpr std::chrono::milliseconds kVendorCallWait{1500};

// THE GUI THREAD'S WORST CASE IN start() (hang reports 40002A91C26F3C07 and
// 9B804643C56308CF): the lock wait, then one activateStream waited for
// kVendorCallWait before it becomes the late call (see activateLocked). It
// must end inside the hang watchdog's 5000 ms (HangWatchdog::
// kDefaultThresholdMs): 1500 + 1500 < 5000.
static_assert(kControlLockWait + kVendorCallWait < std::chrono::milliseconds(5000),
              "start() must give the GUI thread back inside the hang watchdog's threshold");

const char* const kNoDeviceName = "SoapySDR: (no device)";

// The one wording for a driver that stopped answering, wherever we give up on
// it: a lost race for the lock (stop/closeDevice) and a call that never
// returned (runAbandonableVendorCall) are the same event to the person looking
// at the screen, so they must not read as two different faults.
const char* const kAbandonedMessage =
    "the radio's driver stopped responding and has been abandoned. Restart "
    "FoxSDR to use it again.";

// Escape-path vendor calls abandoned since process start. See
// SoapySource::driverCallsAbandoned().
std::atomic<unsigned long long> s_abandonedCalls{0};

// Process-wide count of devices this process still holds open, for the
// in-process enumeration gate (see anyDeviceOpen() in the header). Maintained
// solely by clearDeviceStateLocked()/open() via the per-instance counted_
// flag - and it counts RADIOS, not sources: one the dead-device policy
// abandoned without unmaking is still open, and stays counted for the life of
// the process. clearDeviceStateLocked says why.
std::atomic<int> s_openDevices{0};

// A stream error the device can plausibly come back from unaided. Overflow is
// the everyday one — the host fell behind, samples were dropped, the next read
// is fine again — and a corrupt packet likewise costs one buffer, not the
// radio. Every other negative code (SOAPY_SDR_STREAM_ERROR above all, which is
// what drivers return once the USB endpoint has gone) needs a reopen, so it
// counts toward the fault threshold instead.
bool transientStreamError(int ret) {
    return ret == SOAPY_SDR_OVERFLOW || ret == SOAPY_SDR_CORRUPTION;
}

// Hard errors are COUNTED, not latched on the first one: drivers do emit a
// lone spurious code around a retune, and faulting a live radio over that
// would be a worse bug than the one this fixes. Ten in a row costs at most a
// second at the 100 ms read bound before the pipeline is told.
constexpr int kMaxConsecutiveErrors = 10;

// Turns a block a driver just delivered into a block the DSP chain can be
// trusted with, returning whether anything had to be replaced.
//
// WHY HERE, IN THE HOT PATH. A NaN or an infinity from a driver — a
// half-initialised buffer, the CF32 converter fed a malformed packet, a device
// coming apart on the bus — is not recoverable further down: it latches the
// AGC gain, the squelch/S-meter EMA and the noise reducer's spectrum, and the
// receiver goes silent while the spectrum display stays alive. This is the
// hardware path's entry point, the counterpart of the sanitise
// source/iq_file_source does for a file.
//
// WHY IT IS AFFORDABLE, measured rather than assumed. A per-sample isfinite
// test over every sample was the design previously declined for this path, and
// it costs 26 us per 10 ms block at 2 Msps (0.26% of the real time that block
// represents; the pipeline reads kChunkSec = 10 ms at a time). What runs here
// instead is ONE float sum over the block: NaN and either infinity poison a
// sum they enter, and radio samples are bounded well inside float range — a
// 61.44 Msps block of 614400 samples of |x| <= 1 sums to at most ~1.2e6
// against a 3.4e38 ceiling — so a non-finite SUM means a non-finite SAMPLE,
// exactly, with no false positives to explain away. That pass costs 14 us per
// block, 0.14% of the block's real time, and because both the work and the
// budget scale with the sample count that fraction is the same at every rate.
// The per-sample scrub, three times the price of the detection, runs ONLY on
// a block that failed it.
bool sanitizeNonFinite(std::complex<float>* dst, std::size_t n) {
    // std::complex<float> is specified to be layout-compatible with an array
    // of two floats, so a block of them is 2n contiguous floats.
    float* p = reinterpret_cast<float*>(dst);
    const std::size_t floats = 2 * n;
    float sum = 0.0f;
    for (std::size_t i = 0; i < floats; ++i) {
        sum += p[i];
    }
    if (std::isfinite(sum)) {
        return false;
    }
    for (std::size_t i = 0; i < floats; ++i) {
        if (!std::isfinite(p[i])) {
            p[i] = 0.0f;  // silence, the only value that cannot mislead
        }
    }
    return true;
}

// what(): can legitimately be empty for some exception types; the GUI
// contract is "nonempty lastError on failure", so guarantee a floor here.
std::string describe(const std::exception& e, const char* context) {
    std::string msg = e.what();
    if (msg.empty()) {
        msg = "unknown error";
    }
    return std::string(context) + ": " + msg;
}

// THE ARGUMENTS A SAVED RADIO IS OPENED WITH. The row carries every key the search printed, and for an Ettus (UHD) radio some of them are display text,
// not the radio: `label` and `name` (the label embeds the USB address, which changes when the board re-enumerates) and `product`. UHD filters on every key
// it is given, so a stale one answers "No devices found" for a board that is on the bus. For driver=uhd with a serial the open drops ONLY those three and
// keeps everything else - `addr`, `resource`, `mgmt_addr`, `second_addr` and any key the user typed - because a network USRP opened without its address
// depends on UDP broadcast discovery, which firewalls often block. Any other driver, and a uhd row with no serial, passes through untouched. The saved
// row itself is never edited.
std::string reducedMakeArgs(const std::string& args) {
    try {
        SoapySDR::Kwargs kw = SoapySDR::KwargsFromString(args);
        const auto d = kw.find("driver");
        const auto sn = kw.find("serial");
        if (d == kw.end() || d->second != "uhd" || sn == kw.end() || sn->second.empty()) { return args; }
        kw.erase("label");
        kw.erase("name");
        kw.erase("product");
        return SoapySDR::KwargsToString(kw);
    } catch (...) {
        return args;
    }
}

// THE OPEN OF A SAVED UHD ROW WITH NO TYPE (LB2, 0.99.121; the rule and the reason are in core/device_scan_plan.hpp, withUsbB200Type).
//
// WHERE THIS RUNS, said once: SoapySource::open runs on the open's worker (engine.cpp, the std::async of every user-made open) and, for the saved radio at
// start-up, on the window's thread inside openDeviceSync - the thread that is about to spend seconds inside Device::make. The listing is therefore never taken
// on the calling thread: it runs on a thread of its own and the caller waits at most kUsbLookupWait for it (the same bound as every other wait in this file); a
// listing that has not answered by then, or that throws, leaves the row exactly as it was. And it is read only for the one shape the rule is about (driver=uhd,
// a serial, no type, no network key), which a row the program writes never has, so an ordinary open never lists anything.
constexpr std::chrono::milliseconds kUsbLookupWait{1500};

std::mutex g_usbListerMutex;
SoapySource::UsbSerialLister g_usbListerForTest;        // empty: the real listing
std::chrono::milliseconds g_usbLookupWait = kUsbLookupWait;

// The real listing: B200-family USB devices with their serial strings, WinUSB-bound or not (a device with another driver is in the second list), read-only,
// nothing opened. The ids are the ones core/device_scan_plan.hpp isB200FamilyUsbId accepts.
std::vector<cascade::gui::UsbVidPidSerial> listB200FamilyUsb() {
    const std::vector<usb::UsbId> ids = {{0x2500, 0x0020}, {0x2500, 0x0021}, {0x2500, 0x0022}, {0x2500, 0x0023}, {0x3923, 0x7813}, {0x3923, 0x7814}};
    std::vector<cascade::gui::UsbVidPidSerial> out;
    const auto add = [&out](const std::vector<usb::UsbDeviceInfo>& found) {
        for (const usb::UsbDeviceInfo& d : found) { out.push_back({d.vid, d.pid, d.serial}); }
    };
    add(usb::enumerateWinUsb(ids));
    add(usb::enumerateUnbound(ids));
    return out;
}

// THE B200-FAMILY USB LISTING, bounded: on a thread of its own, waited for at most the lookup wait. False when it did not answer in time or threw (`devices` is then
// empty and means nothing); true when it answered, with the devices it listed (possibly none). Read-only; nothing is opened. Used by the typeless row's open (before
// Device::make) and by the failed open's look at the bus (after it, KM2).
bool readB200UsbListing(std::vector<cascade::gui::UsbVidPidSerial>& devices) {
    devices.clear();
    try {
        SoapySource::UsbSerialLister lister;
        std::chrono::milliseconds wait;
        {
            std::lock_guard<std::mutex> lk(g_usbListerMutex);
            lister = g_usbListerForTest;
            wait = g_usbLookupWait;
        }
        if (!lister) { lister = listB200FamilyUsb; }
        struct Answer {
            std::mutex m;
            std::condition_variable cv;
            bool done = false;
            bool ok = false;
            std::vector<cascade::gui::UsbVidPidSerial> devices;
        };
        const auto answer = std::make_shared<Answer>();
        // Owned by the thread (shared_ptr and a copy of the function), so a listing that answers after the open gave up touches nothing of ours.
        std::thread([answer, lister]() noexcept {
            std::vector<cascade::gui::UsbVidPidSerial> found;
            bool ok = true;
            try { found = lister(); } catch (...) { found.clear(); ok = false; }
            {
                std::lock_guard<std::mutex> lk(answer->m);
                answer->devices = std::move(found);
                answer->ok = ok;
                answer->done = true;
            }
            answer->cv.notify_all();
        }).detach();
        std::unique_lock<std::mutex> lk(answer->m);
        if (!answer->cv.wait_for(lk, wait, [&answer] { return answer->done; })) { return false; }
        if (!answer->ok) { return false; }
        devices = answer->devices;
        return true;
    } catch (...) {
        devices.clear();
        return false;
    }
}

// What Device::make is given for `args` (already through reducedMakeArgs): `args` itself unless the row is a typeless uhd row whose serial is a B200 on the bus now.
std::string makeArgsWithUsbType(const std::string& args) {
    try {
        if (!cascade::gui::isTypelessUhdRowWithSerial(args)) { return args; }
        std::vector<cascade::gui::UsbVidPidSerial> devices;
        if (!readB200UsbListing(devices)) { return args; }
        const std::string typed = cascade::gui::withUsbB200Type(args, devices);
        if (typed != args) {
            // No serial, no address: the line says only what was decided.
            core::diagLogf("soapy: a saved UHD radio has no type and its serial is a B200 on the USB bus; opening it B200-only");
        }
        return typed;
    } catch (...) {
        return args;
    }
}

// A SAVED B200 THAT UHD "CANNOT FIND": THE SENTENCE THAT SAYS WHICH (lane KM2, 0.99.121; core/device_scan_plan.hpp uhdNoDevicesVerdict has the rule and the reason).
//
// Taken AFTER Device::make has thrown, never beside it: UHD's own search and open list the USB bus through libusb, and a second listing in the same process while they
// run is libusb issue 1793 (the B200 start-up crash, fixed in libusb 1.0.30). This listing is the program's own read-only walk (SetupAPI / sysfs), bounded by the same
// wait as the typeless row's, and only taken for the one shape the rule judges (UHD's "No devices found" for a saved row with a serial, no network key and type b200 or
// none), so every other failure costs no listing.
//   - a B200-family device with the saved serial IS on the bus: UHD found nothing to open on a board that is there, which is what another program holding it looks like
//     (a driver or firmware state can look the same: UHD's own words follow the sentence, so the person still reads them). It is the usb layer's "in use by another
//     program" sentence, the one the RTL-SDR gets, so the engine files it busy, waits it out in its tries and offers the hand-off;
//   - no such device on the bus (the listing answered): "no USRP B200 with serial <n> is connected", in the form the other native drivers use (airspy, hackrf, rx888...),
//     which the engine files absent and waits for the board to be plugged in;
//   - the listing did not answer, or no claim can be made (a B200 whose serial cannot be read, a row with no type that may be a network radio): nothing is added, and the
//     failure is worded and filed exactly as before.
std::string uhdNoDevicesSentence(const std::string& args, const std::string& error) {
    try {
        using cascade::gui::UhdNoDevicesVerdict;
        if (cascade::gui::uhdNoDevicesVerdict(args, error, /*listingAnswered=*/true, {}) == UhdNoDevicesVerdict::NotApplicable) { return {}; }
        std::vector<cascade::gui::UsbVidPidSerial> devices;
        const bool answered = readB200UsbListing(devices);
        switch (cascade::gui::uhdNoDevicesVerdict(args, error, answered, devices)) {
            case UhdNoDevicesVerdict::OnTheBus: return usb::kInUseError;
            case UhdNoDevicesVerdict::NotOnTheBus: return "no USRP B200 with serial " + cascade::gui::detail::rawArgOf(args, "serial") + " is connected";
            case UhdNoDevicesVerdict::NotApplicable:
            case UhdNoDevicesVerdict::Unknown: break;
        }
    } catch (...) {
    }
    return {};
}

// "2000000 S/s" - the rate as the user reads it on the counter, for the
// messages setSampleRateHz leaves about what the stream is doing now.
std::string rateWords(double hz) {
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%.0f S/s", hz);
    return buf;
}

// EVERY CALL THAT CROSSES INTO A VENDOR MODULE GOES THROUGH HERE.
//
// callGuardingVendorFaults takes a plain noexcept function pointer on purpose
// (see source/vendor_guard.hpp: its own frame must hold nothing that needs C++
// unwinding, or MSVC rejects the __try with C2712). That makes it awkward to
// call directly from a method that has locals, so this trampoline packs a
// stateless lambda's address into the ctx pointer and hands over a captureless
// forwarder. The body still runs on the CALLING thread, inside the __try, which
// is the whole point - a structured exception is delivered on the thread that
// raised it.
//
// The body must not throw: the forwarder is noexcept, so an escaping C++
// exception is a terminate(). Every body below therefore keeps the try/catch
// that was already there INSIDE itself and reports through captured state.
// Message building (which allocates) is deliberately left OUTSIDE the guarded
// body wherever it can be, so a fault path does the least work possible.
template <class Body>
bool guardedVendorCall(const Body& body) noexcept {
    return callGuardingVendorFaults(
        [](void* p) noexcept { (*static_cast<const Body*>(p))(); },
        const_cast<void*>(static_cast<const void*>(&body)));
}

// --- AN ESCAPE-PATH VENDOR CALL THAT CAN BE ABANDONED ----------------------
//
// THE DEFECT THIS EXISTS FOR, from a 0.70.0 field report. stopLocked() called
// deactivateStream on the GUI thread. For an RTL-SDR that is
// SoapyRTLSDR::deactivateStream: rtlsdr_cancel_async(dev), then
// _rx_async_thread.join(). The join never returned, and because it was made on
// the calling thread there was nothing left to give up - the interface froze
// permanently and the user killed the process. Bounding the WAIT FOR THE LOCK
// (which stop() already did) cannot help when this call is the one holding it.
//
// So the call runs on a worker thread and the caller waits kVendorCallWait for
// it. If it comes back, everything proceeds exactly as before - same guard,
// same return code, same exception text, one thread hop. If it does not, the
// caller stops waiting, condemns the device and returns to the user; the call
// stays parked in the driver for as long as it likes.
//
// WHAT THE ABANDONED CALL IS ALLOWED TO TOUCH is the whole design constraint.
// It outlives the SoapySource - AppWindow makes a fresh source per open and
// drops the old one, and the report's user was switching sources - so it may
// not name `this`, or any member, or any local of the caller's frame. It
// therefore owns everything it touches: one heap object, held by shared_ptr,
// carrying the device link (SoapySource::DeviceLink: the mutex and the two
// handles) and its own result slots and completion latch. The caller keeps a
// reference until it gives up; the worker keeps one until the driver returns,
// which may be never. Whichever ends last frees it.
//
// The caller HOLDS the link's mutex throughout, so the one-thread-in-the-
// vendor-stack contract is unbroken while the call is in flight. Once the call
// is abandoned that mutex is released with the call still running, and what
// keeps the promise from there is the dead-device latch: a condemned device is
// never called again by anything (see abandonWedgedDriverLocked).
struct VendorJob {
    // Kept alive BY VALUE for the worker; the fields the body reads live here.
    std::shared_ptr<SoapySource::DeviceLink> link;

    // A captureless function, so nothing of the caller's frame can be reached
    // through it. Results go into the slots below, which the caller reads only
    // after the latch says the worker is finished with them.
    void (*body)(VendorJob&) noexcept = nullptr;

    int ret = 0;
    bool threw = false;
    std::string message;
    // The one argument and the one readback a late-capable call carries (the
    // retune's frequency asked and frequency read back), so its body stays a
    // captureless function like every other.
    double arg = 0.0;
    double got = 0.0;

    // The stall restart's re-create (recreateStreamLocked): the stream to close, copied in by the caller, and the one the job set up, which the CALLER
    // publishes into the link under the lock when the job has completed. An abandoned job writes only here, never into the link.
    SoapySDR::Stream* oldStream = nullptr;
    SoapySDR::Stream* newStream = nullptr;

    // The stall restart's settings re-apply (restartStreamLocked): what to put back (copied in by the caller), what the driver read back, and one line
    // per setting the driver refused. The caller reads them only after the job completed.
    double restoreRate = 0.0;
    double restoreFreq = 0.0;
    double restoreRateBack = 0.0;
    bool restoreAutoGain = false;
    std::string restoreAntenna;
    std::vector<std::string> restoreGainNames;
    std::vector<double> restoreGainValues;
    std::vector<std::string> refused;

    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    bool faulted = false;  // the vendor guard absorbed a structured exception
    // When the driver let go, for the late call's "answered after" line.
    std::chrono::steady_clock::time_point returnedAt{};
};

enum class JobOutcome {
    Completed,  // the driver answered; ret/threw/message are readable
    Faulted,    // a structured exception was absorbed inside the driver
    Abandoned,  // it never came back - the caller must condemn the device
    // startVendorJob only - runAbandonableVendorCall never answers these:
    Pending,  // not back within the wait; the worker is detached and the
              // job's latch still says when it returns
    NotRun,   // no thread could be started, so nothing entered the driver
};

// The worker and the bounded wait, shared by the escape paths (which condemn
// a call that is not back - runAbandonableVendorCall below) and the
// late-capable control calls (which listen for its answer - see
// SoapySource::LateCall).
JobOutcome startVendorJob(const std::shared_ptr<VendorJob>& job,
                          std::chrono::milliseconds wait) noexcept {
    std::thread worker;
    try {
        worker = std::thread([job]() noexcept {
            const bool completed = guardedVendorCall([&job]() noexcept { job->body(*job); });
            const auto at = std::chrono::steady_clock::now();
            {
                std::lock_guard<std::mutex> lk(job->m);
                job->faulted = !completed;
                job->returnedAt = at;
                job->done = true;
            }
            job->cv.notify_all();
            // Nothing else, deliberately: a worker that returns after being
            // abandoned may be doing so during process teardown, and reaching
            // for the logger (or anything else with static lifetime) from here
            // would trade a fixed freeze for a shutdown crash.
        });
    } catch (...) {
        return JobOutcome::NotRun;
    }
    bool done = false;
    bool faulted = false;
    try {
        std::unique_lock<std::mutex> lk(job->m);
        done = job->cv.wait_for(lk, wait, [&job] { return job->done; });
        faulted = job->faulted;
    } catch (...) {
        done = false;  // an unwaitable latch is treated as a call that hung
    }
    if (!done) {
        worker.detach();
        return JobOutcome::Pending;
    }
    // Fast: the worker sets done as its last act, so this joins a thread that
    // is already on its way out. It is a real join, not a wait - the OS thread
    // is finished before the caller drops the lock the job's handles live
    // under.
    worker.join();
    return faulted ? JobOutcome::Faulted : JobOutcome::Completed;
}

JobOutcome runAbandonableVendorCall(const std::shared_ptr<VendorJob>& job) noexcept {
    switch (startVendorJob(job, kVendorCallWait)) {
        case JobOutcome::Completed:
            return JobOutcome::Completed;
        case JobOutcome::Faulted:
            return JobOutcome::Faulted;
        case JobOutcome::NotRun:
            // No thread, so NOTHING RAN. Reported as abandoned rather than run
            // inline: a machine that cannot start a thread is in no state to
            // be handed the call that froze the interface in the first place,
            // and the caller's verdict (condemn, release, tell the user) is
            // survivable where a freeze is not.
            return JobOutcome::Abandoned;
        case JobOutcome::Pending:
        case JobOutcome::Abandoned:
        default:
            s_abandonedCalls.fetch_add(1, std::memory_order_relaxed);
            return JobOutcome::Abandoned;
    }
}

// The caller-side half: build a job for one call on this link. Null on
// allocation failure, which the call sites treat as an abandoned call for the
// same reason a thread that will not start is treated as one.
std::shared_ptr<VendorJob> makeVendorJob(const std::shared_ptr<SoapySource::DeviceLink>& link,
                                         void (*body)(VendorJob&) noexcept) noexcept {
    try {
        auto job = std::make_shared<VendorJob>();
        job->link = link;
        job->body = body;
        return job;
    } catch (...) {
        return nullptr;
    }
}

// The settings the stall restart puts back, each in its own try so one the driver refuses does not cost the others. A refusal is recorded in the
// job (which setting, the driver's words); the caller logs it after the job completed. Writes only into its own job.
void reapplyBody(VendorJob& j) noexcept {
    SoapySDR::Device& d = *j.link->dev;
    const auto refuse = [&j](const std::string& setting, const char* words) noexcept {
        try { j.refused.push_back(setting + ": " + words); } catch (...) {}
    };
    if (j.restoreRate > 0.0) {
        try {
            d.setSampleRate(SOAPY_SDR_RX, kChannel, j.restoreRate);
            j.restoreRateBack = d.getSampleRate(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) { refuse("sample rate", e.what()); } catch (...) { refuse("sample rate", "non-standard exception"); }
    }
    if (j.restoreFreq > 0.0) {
        try { d.setFrequency(SOAPY_SDR_RX, kChannel, j.restoreFreq); }
        catch (const std::exception& e) { refuse("frequency", e.what()); } catch (...) { refuse("frequency", "non-standard exception"); }
    }
    if (!j.restoreAntenna.empty()) {
        try { d.setAntenna(SOAPY_SDR_RX, kChannel, j.restoreAntenna); }
        catch (const std::exception& e) { refuse("antenna", e.what()); } catch (...) { refuse("antenna", "non-standard exception"); }
    }
    if (j.restoreAutoGain) {
        try { d.setGainMode(SOAPY_SDR_RX, kChannel, true); }
        catch (const std::exception& e) { refuse("automatic gain", e.what()); } catch (...) { refuse("automatic gain", "non-standard exception"); }
    } else {
        for (std::size_t i = 0; i < j.restoreGainNames.size() && i < j.restoreGainValues.size(); ++i) {
            const std::string& gname = j.restoreGainNames[i];   // built before the call: no allocation inside a handler
            std::string label;
            try { label = "gain " + gname; } catch (...) {}
            try { d.setGain(SOAPY_SDR_RX, kChannel, gname, j.restoreGainValues[i]); }
            catch (const std::exception& e) { refuse(label, e.what()); }
            catch (...) { refuse(label, "non-standard exception"); }
        }
    }
}

// The two late-capable bodies. Each keeps its try/catch inside, like every
// body here, and reports through the job.
void retuneBody(VendorJob& j) noexcept {
    try {
        j.link->dev->setFrequency(SOAPY_SDR_RX, kChannel, j.arg);
        // Readback, not echo: the synthesiser lands where its step size
        // allows, and the display tracks the hardware.
        j.got = j.link->dev->getFrequency(SOAPY_SDR_RX, kChannel);
    } catch (const std::exception& e) {
        j.threw = true;
        j.message = describe(e, "setFrequency failed");
    } catch (...) {
        j.threw = true;
        j.message = "setFrequency failed: non-standard exception";
    }
}

void activateBody(VendorJob& j) noexcept {
    try {
        j.ret = j.link->dev->activateStream(j.link->stream);
    } catch (const std::exception& e) {
        j.threw = true;
        j.message = describe(e, "activateStream failed");
    } catch (...) {
        j.threw = true;
        j.message = "activateStream failed: non-standard exception";
    }
}

// What the user is told while a late call is out, and by every entry refused
// behind it. tests/test_soapy_source.cpp reads "not answered" in it.
std::string lateSentence(const char* what, std::chrono::milliseconds grace) {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "%s: the radio's driver has not answered yet - FoxSDR waits up to %lld s "
                  "for it and holds other changes until it does",
                  what, static_cast<long long>((grace.count() + 999) / 1000));
    return buf;
}

long long msBetween(std::chrono::steady_clock::time_point a,
                    std::chrono::steady_clock::time_point b) {
    return b > a ? static_cast<long long>(
                       std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count())
                 : 0LL;
}

}  // namespace

// THE LATE CALL. See setCenterFrequencyHz() in the header for the contract
// and kLateCallGrace for the number. Only ever touched under link_->mutex.
struct SoapySource::LateCall {
    enum class Kind { Retune, Activate };
    std::shared_ptr<VendorJob> job;
    Kind kind = Kind::Retune;
    const char* what = "";  // always a string literal, so it outlives everything
    std::chrono::steady_clock::time_point issued{};
};

SoapySource::~SoapySource() {
    closeDevice();
}

bool SoapySource::lateCallHoldsDriverLocked(long timeoutUs) noexcept {
    if (!late_) { return false; }
    VendorJob& j = *late_->job;
    bool done = false;
    try {
        std::unique_lock<std::mutex> lk(j.m);
        done = timeoutUs > 0
                   ? j.cv.wait_for(lk, std::chrono::microseconds(timeoutUs), [&j] { return j.done; })
                   : j.done;
    } catch (...) {
        done = false;
    }
    if (done) {
        reapLateCallLocked();
        return false;
    }
    if (std::chrono::steady_clock::now() - late_->issued >= lateGrace_) {
        giveUpLateCallLocked(/*graceRanOut=*/true);
    }
    return true;
}

void SoapySource::settleLateCallLocked() noexcept {
    if (!late_) { return; }
    bool done = false;
    try {
        std::lock_guard<std::mutex> lk(late_->job->m);
        done = late_->job->done;
    } catch (...) {
        done = false;
    }
    if (done) {
        reapLateCallLocked();
    } else {
        giveUpLateCallLocked(/*graceRanOut=*/false);
    }
}

void SoapySource::reapLateCallLocked() noexcept {
    const std::shared_ptr<LateCall> late = std::move(late_);
    late_.reset();
    if (!late) { return; }
    // The worker set done as its last write under j.m and touches none of
    // these fields again, so they are read here without the lock.
    VendorJob& j = *late->job;
    const long long ms = msBetween(late->issued, j.returnedAt);
    if (j.faulted) {
        if (late->kind == LateCall::Kind::Activate) {
            running_.store(false, std::memory_order_relaxed);
        }
        noteVendorFault(late->what);
        return;
    }
    // Answered, late: the fault the person met was the wait (other changes held).
    core::health::raiseRecovered(core::health::Recovered::LateCall);
    try {
        if (late->kind == LateCall::Kind::Retune) {
            if (j.threw) {
                core::diagWarnf("soapy: %s answered after %lld ms - %s", late->what, ms,
                                j.message.c_str());
                setError(j.message);
                return;
            }
            centerFrequencyHz_.store(j.got, std::memory_order_relaxed);
            core::diagWarnf("soapy: %s answered after %lld ms - now at %.0f Hz", late->what, ms,
                            j.got);
        } else {
            if (j.threw || j.ret != 0) {
                // THE FIELD CASE: SoapySDRPlay3's activateStream answering
                // sdrplay_api_AlreadyInitialised as NOT_SUPPORTED, seconds
                // late. The stream never started, and the reader has to be
                // told so the way it is told a stream died: faulted(), with
                // the driver's words. Not a vendor fault and not dead - the
                // driver answered, and teardown releases it normally.
                const std::string msg =
                    j.threw ? j.message
                            : std::string("activateStream failed: ") + SoapySDR::errToStr(j.ret);
                core::diagWarnf("soapy: %s answered after %lld ms - %s", late->what, ms,
                                msg.c_str());
                running_.store(false, std::memory_order_relaxed);
                std::lock_guard<std::mutex> lk(errorMutex_);
                lastError_ = msg;
                faulted_ = true;
                return;
            }
            core::diagWarnf("soapy: %s answered after %lld ms - the stream is running",
                            late->what, ms);
        }
    } catch (...) {
    }
    // The "not answered yet" sentence goes with the wait it described; any
    // fault or condemnation that arrived meanwhile keeps its own words.
    std::lock_guard<std::mutex> lk(errorMutex_);
    if (!faulted_ && !deviceDead_) { lastError_.clear(); }
}

void SoapySource::giveUpLateCallLocked(bool graceRanOut) noexcept {
    const std::shared_ptr<LateCall> late = std::move(late_);
    late_.reset();
    if (!late) { return; }
    // Counted with the escape paths' abandonments: from here it is one of
    // them - a call left running inside the module for good.
    s_abandonedCalls.fetch_add(1, std::memory_order_relaxed);
    if (late->kind == LateCall::Kind::Activate) {
        running_.store(false, std::memory_order_relaxed);
    }
    if (graceRanOut) {
        abandonWedgedDriverLocked(late->what, static_cast<long long>(lateGrace_.count()));
    } else {
        core::diagWarnf("soapy: %s was still unanswered when the radio was stopped",
                        late->what);
        abandonWedgedDriverLocked(late->what,
                                  msBetween(late->issued, std::chrono::steady_clock::now()));
    }
}

void SoapySource::refuseForLateCallLocked() {
    // Given up just now: the condemnation's own words stand.
    if (!late_ || deviceDead()) { return; }
    setError(lateSentence(late_->what, lateGrace_));
}

bool SoapySource::runtimeAvailable() {
#ifdef _WIN32
    // SoapySDR.dll is DELAY-LOADED (see the root CMakeLists): the process
    // starts even when it is absent, and the DLL is only pulled in on the
    // first call into it. That is what lets a broken or partial install show
    // a readable message instead of Windows' "The code execution cannot
    // proceed because SoapySDR.dll was not found" modal at launch, which the
    // user cannot act on and which kills the app before any of our code runs.
    //
    // Probing with LoadLibrary rather than calling a Soapy symbol matters: a
    // failed delay-load raises a structured exception that a C++ catch does
    // not handle, so we must never reach one. Every entry point below checks
    // here first. The handle is intentionally leaked - the module stays
    // loaded for the process lifetime anyway once anything uses it.
    static const bool available = []() {
        if (::LoadLibraryA("SoapySDR.dll") == nullptr) { return false; }
        // THE DRIVER'S OWN VOICE, from the first moment it can be heard: the
        // library is now loaded, and no vendor module has been, so nothing a
        // module says on the way in is lost. The 0.88.0 field crash reached
        // the store with a log that carried none of what SoapyRTLSDR had
        // logged about the stream it was about to lose. Safe to repeat, and
        // must come after the LoadLibrary probe because of the delay-load.
        installSoapyLogBridge();
        // THE MODULE SEARCH PATH, fixed here because this is the first moment
        // it can be: the library is loaded (so its ABI version can be asked
        // for) and no module has been loaded yet (the search path is read once,
        // when the first enumeration triggers loading). See soapy_modules.hpp
        // for what was wrong and why the application found no hardware at all
        // when installed.
        //
        // Guarded like every other crossing. A fault here still answers TRUE:
        // SoapySDR.dll did load, so the runtime IS available - only the search
        // path may be incomplete, and that presents as "no devices found" with
        // a diagnostic, not as a missing runtime.
        const bool completed = guardedVendorCall([]() noexcept {
            try {
                ensureVendorModulesVisible(SoapySDR::getABIVersion());
            } catch (...) {
            }
        });
        if (!completed) {
            core::diagWarnf(
                "soapy: fixing the vendor module search path faulted (code "
                "0x%08X) - hardware may not be found",
                static_cast<unsigned>(vendorGuardLastFaultCode()));
        }
        return true;
    }();
    return available;
#else
    // POSIX links it normally, but the module search path still has to cover
    // wherever the distribution put the vendor modules.
    //
    // GUARDED, like the Windows branch above and every other crossing in this
    // file (moduleSearchPaths, loadedModules, vendorInstalls, ...): a vendor
    // .so can fault during this touch exactly as a vendor .dll can, and
    // callGuardingVendorFaults's POSIX side still counts the crossing even
    // though it cannot recover from a SIGSEGV - see vendor_guard.cpp. This is
    // the reason test_soapy_enum_proc's durability block asserts exactly TWO
    // guarded calls when the runtime is present: one here, one for the walk
    // itself. Calling ensureVendorModulesVisible bare would leave the count
    // at one and, more to the point, leave this crossing uncounted alongside
    // every other one in this file being counted.
    static const bool ready = []() {
        installSoapyLogBridge();  // same reason as the Windows branch above
        guardedVendorCall([]() noexcept {
            try {
                ensureVendorModulesVisible(SoapySDR::getABIVersion());
            } catch (...) {
            }
        });
        return true;
    }();
    (void)ready;
    return true;
#endif
}

std::vector<std::string> SoapySource::moduleSearchPaths() {
    if (!runtimeAvailable()) { return {}; }
    std::vector<std::string> out;
    const bool completed = guardedVendorCall([&out]() noexcept {
        try {
            out = SoapySDR::listSearchPaths();
        } catch (...) {
            out.clear();
        }
    });
    if (!completed) {
        out.clear();
        core::diagWarnf("soapy: listSearchPaths faulted (code 0x%08X)",
                        static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    return out;
}

std::vector<std::string> SoapySource::loadedModules() {
    if (!runtimeAvailable()) { return {}; }
    std::vector<std::string> out;
    const bool completed = guardedVendorCall([&out]() noexcept {
        try {
            out = SoapySDR::listModules();
        } catch (...) {
            out.clear();
        }
    });
    if (!completed) {
        out.clear();
        core::diagWarnf("soapy: listModules faulted (code 0x%08X)",
                        static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    return out;
}

std::vector<VendorRoot> SoapySource::vendorInstalls() {
    if (!runtimeAvailable()) { return {}; }
    // getABIVersion() is the only part of this that crosses into SoapySDR.dll;
    // ensureVendorModulesVisible is our own code, and the guard's module-scoped
    // filter declines a fault raised there on purpose (vendor_guard.hpp rule 1)
    // - so wrapping the pair costs nothing and still covers the crossing.
    std::vector<VendorRoot> out;
    const bool completed = guardedVendorCall([&out]() noexcept {
        try {
            out = ensureVendorModulesVisible(SoapySDR::getABIVersion());
        } catch (...) {
            out.clear();
        }
    });
    if (!completed) {
        out.clear();
        core::diagWarnf("soapy: vendor install scan faulted (code 0x%08X)",
                        static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    return out;
}

std::vector<SoapyDeviceInfo> SoapySource::enumerate() {
    // THE WALK HAPPENS SOMEWHERE ELSE. See source/soapy_enum_proc.hpp: the
    // fault this path actually reproduces lands on a thread UHD spawned for
    // itself, and the only containment for that is a process boundary. The
    // outcome is deliberately discarded here - this signature promises a list
    // and nothing more - and every one of the four failure modes has already
    // written its own reason to the diagnostics log by the time this returns.
    return enumerateIsolated().devices;
}

std::vector<SoapyDeviceInfo> SoapySource::enumerate(const std::vector<std::string>& skipDrivers,
                                                    const std::vector<std::string>& absentDrivers) {
    EnumOptions options;
    options.skipDrivers = skipDrivers;
    options.absentDrivers = absentDrivers;
    return enumerateIsolated(options).devices;
}

bool SoapySource::anyDeviceOpen() {
    return s_openDevices.load(std::memory_order_relaxed) > 0;
}

std::vector<SoapyDeviceInfo> SoapySource::enumerateInProcess() {
    return enumerateInProcess(std::string());
}

namespace {

// One enumeration answer as a Source-menu row. Shared by both walks so the
// label rule cannot drift between them.
SoapyDeviceInfo rowFromKwargs(const SoapySDR::Kwargs& kw) {
    SoapyDeviceInfo info;
    // Modules put a display string under "label"; fall back to the driver key
    // so the menu never shows a blank row.
    const auto label = kw.find("label");
    if (label != kw.end() && !label->second.empty()) {
        info.label = label->second;
    } else {
        const auto driver = kw.find("driver");
        info.label = (driver != kw.end() && !driver->second.empty()) ? driver->second
                                                                      : "unknown device";
    }
    // The FULL kwargs, not just the driver key: serial/index keys are what pick
    // the same physical unit out of several identical ones.
    info.args = SoapySDR::KwargsToString(kw);
    return info;
}

std::string lowerCopy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
    }
    return s;
}

// See SoapySource::setModulesLoadedHook.
std::atomic<void (*)()> g_modulesLoadedHook{nullptr};

void runModulesLoadedHook() {
    if (void (*hook)() = g_modulesLoadedHook.load(std::memory_order_acquire)) { hook(); }
}

// WHETHER AN ARGS STRING NAMES SOAPYSDR'S "audio" DRIVER - SoapyAudio, which
// lists sound cards through RtAudio and, on Windows, loads every ASIO driver on
// the machine to do it. "driver" is matched as a key and "audio" as the whole
// value, ignoring case and the spaces round them; "driver=audiofoo" is another
// driver. Hand-parsed because open() has not yet proved SoapySDR.dll is there,
// and SoapySDR::KwargsFromString is a call into it.
bool namesSoundCardDriver(const std::string& args) {
    const auto trimmedLower = [](const std::string& s) {
        std::size_t a = 0;
        std::size_t b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t')) { ++a; }
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) { --b; }
        return lowerCopy(s.substr(a, b - a));
    };
    std::size_t pos = 0;
    while (pos <= args.size()) {
        std::size_t end = args.find(',', pos);
        if (end == std::string::npos) { end = args.size(); }
        const std::string field = args.substr(pos, end - pos);
        const std::size_t eq = field.find('=');
        if (eq != std::string::npos && trimmedLower(field.substr(0, eq)) == "driver" &&
            trimmedLower(field.substr(eq + 1)) == "audio") {
            return true;
        }
        if (end == args.size()) { break; }
        pos = end + 1;
    }
    return false;
}

}  // namespace

void SoapySource::setModulesLoadedHook(void (*hook)()) {
    g_modulesLoadedHook.store(hook, std::memory_order_release);
}

std::vector<std::string> SoapySource::unloadModulesRegistering(
    const std::vector<std::string>& drivers, std::chrono::milliseconds wait) {
    if (drivers.empty() || !runtimeAvailable()) { return {}; }
    // Owned by the worker as well as by this frame: a module that hangs in
    // its unload keeps the worker, and this frame stops waiting for it.
    struct Job {
        std::vector<std::string> drivers;
        std::vector<std::string> unloaded;
        std::vector<std::string> failed;
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        bool faulted = false;
    };
    std::shared_ptr<Job> job;
    std::thread worker;
    try {
        job = std::make_shared<Job>();
        job->drivers = drivers;
        worker = std::thread([job]() noexcept {
            std::vector<std::string> unloaded;
            std::vector<std::string> failed;
            const bool completed = guardedVendorCall([&job, &unloaded, &failed]() noexcept {
                try {
                    for (const std::string& path : SoapySDR::listModules()) {
                        bool registers = false;
                        for (const auto& entry : SoapySDR::getLoaderResult(path)) {
                            // Only a registration that took (an empty error):
                            // a module whose entry was refused never had its
                            // find function run.
                            if (entry.second.empty() &&
                                std::find(job->drivers.begin(), job->drivers.end(),
                                          entry.first) != job->drivers.end()) {
                                registers = true;
                            }
                        }
                        if (!registers) { continue; }
                        const std::string err = SoapySDR::unloadModule(path);
                        if (err.empty()) {
                            unloaded.push_back(path);
                        } else {
                            failed.push_back(path + ": " + err);
                        }
                    }
                } catch (...) {
                }
            });
            {
                std::lock_guard<std::mutex> lk(job->m);
                job->unloaded = std::move(unloaded);
                job->failed = std::move(failed);
                job->faulted = !completed;
                job->done = true;
            }
            job->cv.notify_all();
        });
    } catch (...) {
        rre::noteVendorCallFault(nullptr, "soapy", "moduleunload", "no thread for unloading a driver module; it is left loaded", true);
        core::diagWarnf("soapy: no thread for unloading the %s module - left loaded",
                        drivers.front().c_str());
        return {};
    }
    bool done = false;
    {
        std::unique_lock<std::mutex> lk(job->m);
        done = job->cv.wait_for(lk, wait, [&job] { return job->done; });
    }
    if (!done) {
        worker.detach();
        rre::noteVendorCallFault(nullptr, "soapy", "moduleunload", "unloading a driver module did not finish in time; it is left to finish", true);
        core::diagWarnf("soapy: unloading the %s module did not finish within %lld ms - left to it",
                        drivers.front().c_str(), static_cast<long long>(wait.count()));
        return {};
    }
    worker.join();
    if (job->faulted) {
        core::diagWarnf("soapy: unloading the %s module faulted (code 0x%08X) - contained",
                        drivers.front().c_str(),
                        static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    for (const std::string& f : job->failed) {
        rre::noteVendorCallFault(nullptr, "soapy", "moduleunload", "unloading a driver module failed", true);
        core::diagWarnf("soapy: unloading a module failed: %s", f.c_str());
    }
    for (const std::string& p : job->unloaded) {
        core::diagLogf("soapy: unloaded %s before the process ends", p.c_str());
    }
    return job->unloaded;
}

// THE HINT A FIND FUNCTION IS ASKED WITH (drive fixes 3, item 1). Empty, except for a driver named in kUsbOnlyEnv: UHD then looks for USB devices only
// (type "b200", the device type of every USB USRP), so its network broadcast - which makes Windows raise a firewall prompt - is not made.
static SoapySDR::Kwargs findHintFor(const std::string& driver) {
    SoapySDR::Kwargs hint;
    const char* env = std::getenv(kUsbOnlyEnv);
    if (env == nullptr || *env == '\0') { return hint; }
    const std::string list = "," + lowerCopy(env) + ",";
    if (list.find("," + lowerCopy(driver) + ",") != std::string::npos && lowerCopy(driver) == "uhd") { hint["type"] = "b200"; }
    return hint;
}

std::vector<SoapyDeviceInfo> SoapySource::enumerateInProcessEach(
    const std::vector<std::string>& skip,
    const std::function<void(bool begin, const std::string& driver)>& onProbe) {
    std::vector<SoapyDeviceInfo> out;
    if (!runtimeAvailable()) { return out; }
    // The same refusal as the walk below, for the same reason.
    if (anyDeviceOpen()) {
        core::diagWarnf(
            "soapy: in-process device scan refused while a radio is open - "
            "close the source and rescan");
        return out;
    }

    std::vector<std::string> skipLower;
    for (const std::string& s : skip) { skipLower.push_back(lowerCopy(s)); }

    struct Walk {
        std::vector<SoapyDeviceInfo>* out;
        const std::vector<std::string>* skip;
        const std::function<void(bool, const std::string&)>* onProbe;
    } walk{&out, &skipLower, &onProbe};

    const bool completed = callGuardingVendorFaults(
        [](void* p) noexcept {
            auto* w = static_cast<Walk*>(p);
            try {
                // What SoapySDR::Device::enumerate() does first (its one-shot
                // automaticLoadModules); loadModules() skips what is loaded.
                SoapySDR::loadModules();
                runModulesLoadedHook();
                // ONE THREAD PER DRIVER, all at once, in the registry's order -
                // SoapySDR's own walk, reproduced so that it can be told what
                // to leave out and can say what it is doing.
                std::vector<std::pair<std::string, std::future<SoapySDR::KwargsList>>> probes;
                for (const auto& entry : SoapySDR::Registry::listFindFunctions()) {
                    const std::string name = entry.first;
                    if (name.empty()) { continue; }
                    if (std::find(w->skip->begin(), w->skip->end(), lowerCopy(name)) !=
                        w->skip->end()) {
                        continue;
                    }
                    const SoapySDR::FindFunction find = entry.second;
                    const auto* onProbe = w->onProbe;
                    probes.emplace_back(
                        name, std::async(std::launch::async, [name, find, onProbe]() {
                            if (*onProbe) { (*onProbe)(true, name); }
                            // The end line is written however the probe
                            // leaves - a find function that THROWS has ended,
                            // and must not be reported as still running.
                            struct End {
                                const std::function<void(bool, const std::string&)>* cb;
                                const std::string* name;
                                ~End() {
                                    if (*cb) { (*cb)(false, *name); }
                                }
                            } end{onProbe, &name};
                            return find(findHintFor(name));
                        }));
                }
                for (auto& probe : probes) {
                    try {
                        for (SoapySDR::Kwargs kw : probe.second.get()) {
                            kw["driver"] = probe.first;
                            w->out->push_back(rowFromKwargs(kw));
                        }
                    } catch (const std::exception& ex) {
                        // Word for word what SoapySDR logs for the same case.
                        SoapySDR::logf(SOAPY_SDR_ERROR, "SoapySDR::Device::enumerate(%s) %s",
                                       probe.first.c_str(), ex.what());
                    } catch (...) {
                        SoapySDR::logf(SOAPY_SDR_ERROR,
                                       "SoapySDR::Device::enumerate(%s) unknown error",
                                       probe.first.c_str());
                    }
                }
            } catch (...) {
                w->out->clear();
            }
        },
        &walk);

    if (!completed) {
        out.clear();
        core::diagWarnf(
            "soapy: enumerate faulted inside a vendor module (code 0x%08X) - no devices "
            "listed; a driver install on this machine is faulty",
            static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    return out;
}

std::vector<std::string> SoapySource::driverNames() {
    if (!runtimeAvailable()) { return {}; }
    // LOADED, THEN LISTED, and no further. loadModules() brings each module's
    // registration into this process and listFindFunctions() reads the names
    // off the registry; neither calls a find function, which is where the
    // enumeration faults live. A module that faults as it LOADS still takes
    // this process down - it is a child, which is the point.
    std::vector<std::string> out;
    const bool completed = guardedVendorCall([&out]() noexcept {
        try {
            SoapySDR::loadModules();
            for (const auto& entry : SoapySDR::Registry::listFindFunctions()) {
                if (!entry.first.empty()) { out.push_back(entry.first); }
            }
        } catch (...) {
            out.clear();
        }
    });
    if (!completed) {
        out.clear();
        core::diagWarnf("soapy: driver list faulted (code 0x%08X)",
                        static_cast<unsigned>(vendorGuardLastFaultCode()));
    }
    return out;
}

std::vector<SoapyDeviceInfo> SoapySource::enumerateInProcess(const std::string& driver) {
    cascade::usb::noteUsbListing();   // the listing clock (usb/usb_device.hpp), for the RTL-SDR "stream stopped" line
    std::vector<SoapyDeviceInfo> out;
    if (!runtimeAvailable()) { return out; }  // no runtime: no devices, no crash

    // NEVER WHILE A RADIO IS OPEN (adjudicated fix #1 for the 0.62.0 field
    // crashes). The vendor walk opens and closes the very dongle a stream may
    // be using, through this process's libusb — the exact lifecycle overlap
    // fingerprinted as the corrupting event behind the freed-and-reused-lock
    // faults. The child-process scan never reaches this gate (a fresh process
    // has no device open); only the in-parent fallback does, and an empty
    // list with a logged reason is a far better answer there than a scan that
    // can corrupt the streaming device's driver state.
    if (anyDeviceOpen()) {
        core::diagWarnf(
            "soapy: in-process device scan refused while a radio is open - "
            "close the source and rescan");
        return out;
    }

    // THE ENTIRE VENDOR WALK RUNS INSIDE THE STRUCTURED-EXCEPTION GUARD.
    //
    // SoapySDR::Device::enumerate() loads every vendor module on the machine
    // and calls its find function, each of which scans the USB bus through
    // its own libusb. The catch (...) below is still here and still needed -
    // a module that THROWS is a real case - but under /EHsc it is blind to a
    // module that FAULTS.
    //
    // READ source/vendor_guard.hpp BEFORE TRUSTING THIS. The guard covers a
    // fault raised on THIS thread, inside this call. It does not cover the
    // libusb access violation this machine actually reproduces, which lands
    // on a discovery thread UHD spawned for itself - which is why this
    // function is the CHILD's job and not the application's.
    struct Walk {
        std::vector<SoapyDeviceInfo>* out;
        const std::string* driver;
    } walk{&out, &driver};

    const bool completed = callGuardingVendorFaults(
        [](void* p) noexcept {
            auto* w = static_cast<Walk*>(p);
            try {
                // Loaded FIRST, explicitly, so the hook runs between the load
                // and the probe. Device::enumerate() would load them itself
                // (its one-shot automaticLoadModules), and loadModules()
                // skips what is already loaded.
                SoapySDR::loadModules();
                runModulesLoadedHook();
                if (w->driver->empty()) {
                    for (const SoapySDR::Kwargs& kw : SoapySDR::Device::enumerate()) {
                        w->out->push_back(rowFromKwargs(kw));
                    }
                    return;
                }
                // ONE DRIVER IS ASKED EXACTLY AS THE WHOLE-BUS WALK ASKS IT:
                // its find function, with EMPTY kwargs. Not
                // Device::enumerate("driver=<name>"), which hands the driver
                // key itself to the find function (SoapySDR Factory.cpp) - and
                // to a module that reads that as "the user named me", which
                // SoapyRedPitaya does ("TODO perform a test connection"), it
                // means "list me unprobed". That made a phantom "redpitaya"
                // row at its built-in 192.168.1.100 on every scan beside an
                // open radio, and picking it froze the interface (hang report
                // 40002A91C26F3C07). A driver must list the same devices
                // whichever walk asked it.
                for (const auto& entry : SoapySDR::Registry::listFindFunctions()) {
                    if (entry.first != *w->driver) { continue; }
                    for (SoapySDR::Kwargs kw : entry.second(findHintFor(entry.first))) {
                        kw["driver"] = entry.first;
                        w->out->push_back(rowFromKwargs(kw));
                    }
                }
            } catch (...) {
                // "Never throws; empty on none/no modules": a probe failure in
                // some broken vendor module must not take the Source menu down
                // with it.
                w->out->clear();
            }
        },
        &walk);

    if (!completed) {
        // Partial results from a walk that faulted mid-list are not offered to
        // the user: a row built from half-written kwargs is a device that
        // cannot be opened. Empty plus a logged reason is the honest answer.
        out.clear();
        core::diagWarnf(
            "soapy: enumerate faulted inside a vendor module (code 0x%08X)%s%s - "
            "no devices listed; a driver install on this machine is faulty",
            static_cast<unsigned>(vendorGuardLastFaultCode()),
            driver.empty() ? "" : " while probing ", driver.c_str());
    }
    return out;
}

bool SoapySource::open(const std::string& args) {
    // One lock for the whole open, including the release of whatever was open
    // before - no other thread may be inside the driver while a device is
    // being made or unmade. Bounded like every other entry: a PREVIOUS
    // device's driver can legitimately hold this lock for seconds (a UHD
    // interrogation on the worker thread, or another thread's own slow
    // open()), so a timeout here means "busy", not "broken" - the failure is
    // reported and nothing about the previous device's state is touched,
    // because this call never got far enough to touch any of it.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError(
            "the previous device's driver is busy or not answering; try "
            "again");
        return false;
    }
    // A CONDEMNED LINK IS NOT REOPENABLE, and this gate is what makes the
    // abandonment message true rather than merely hopeful. Once a vendor call
    // has been left running (abandonWedgedDriverLocked), one of this process's
    // threads is still inside that module holding a device this code can never
    // unmake; making a second device through the same link would put a second
    // thread in there beside it, which is the 0.62.0 crash class. It costs
    // nothing in the application: AppWindow::openSoapy builds a FRESH
    // SoapySource for every open, so this only ever refuses an object that has
    // already been condemned - and the words are the ones the user was given
    // when it happened.
    //
    // Checked BEFORE the release below, because teardownLocked() is what
    // clears the fault latches and it must not be reached on this path.
    if (link_->abandoned) {
        setError(kAbandonedMessage);
        return false;
    }
    // Reopen semantics: whatever was open before must be fully released
    // first, or the old device handle (and its USB claim) would leak.
    stopLocked();
    teardownLocked();
    // ...AND THE RELEASE ITSELF CAN CONDEMN THE LINK, which is the reopen a
    // user actually performs: picking a second radio while the first one's
    // deactivateStream is wedged. The gate above cannot see that - the link
    // was healthy when this call started - and without this second check the
    // interrogation below would write a new device handle over the two a
    // wedged call is still reading, which is the race the freeze under it
    // would deserve. Same verdict, same words, no device made.
    if (link_->abandoned) {
        setError(kAbandonedMessage);
        return false;
    }
    // ONE CHIP, ONE ROUTE. The SoapySDR `sdrplay` and `miri` modules reach the
    // same silicon as this product's native SDRplay and Mirics drivers, inside
    // this process, and nothing they do is visible to those drivers - so the
    // decision the native routes already obey is made HERE, before the module
    // is asked to make anything: after the SDRplay API session is lost or a
    // worker was abandoned inside it, no such device is opened for the rest of
    // the process; and a Mirics device is not opened for a radio the SDRplay
    // API manages. This is the one place every receiver, patch, restore and
    // fallback open of a SoapySDR device passes through (rsp_rows.hpp holds
    // the rule and the field reports behind it). Empty for every other driver,
    // which it never even looks up. After the release above, like every other
    // refusal here: the previous device is already unmade.
    {
        const std::string refused = soapyMiricsRefusal(args);
        if (!refused.empty()) {
            setError(refused);
            return false;
        }
    }
    // A SOUND CARD IS NOT A RADIO, and asking for one here would run the
    // "audio" driver's find function in THIS process - the ASIO walk the device
    // scan keeps out of its child (neverAskedDrivers, soapy_enum_proc.cpp). The
    // Source list never offers such a row and a saved Source is refused before
    // it gets here (gui/app_window.cpp, isAudioDriver); a patch radio opens by
    // the args its saved patch carries, and reaches this call directly. Refused
    // after the release above, like every failed open, so nothing stays open.
    if (namesSoundCardDriver(args)) {
        setError(
            "SoapySDR's audio driver lists sound cards, not radios, and is never "
            "opened here - use the Sound card source for a sound card.");
        return false;
    }
    if (!runtimeAvailable()) {
        setError(
            "SoapySDR runtime not found (SoapySDR.dll). Reinstall, or use the "
            "signal generator / IQ file sources, which need no hardware.");
        return false;
    }
    // THE WHOLE DEVICE INTERROGATION IS ONE GUARDED CALL, not just
    // Device::make. Every line of it is a call into the vendor module - make,
    // getNumChannels, setupStream, the rate/frequency readback and the two key
    // strings - and every one of them reaches the same libusb surface that
    // faults. Guarding make alone would leave six unguarded crossings behind
    // it, which is the shape of defect this whole change exists to end.
    //
    // Outcome, not exception, crosses the boundary: the body records what
    // happened into `o` and the message is BUILT OUT HERE, where allocating is
    // safe and where a fault has already been ruled out.
    struct Open {
        SoapySource* self;
        const std::string* args;
        std::string makeArgs;  // what Device::make is given (see reducedMakeArgs); the message below still quotes `args`
        // SF3: makeArgs plus the larger USB receive transfers where the row is a USB B200 (core/device_scan_plan.hpp, withUsbB200Buffers), else empty. Make is
        // tried with these first and, if the driver refuses, once more with makeArgs alone - the open as it was before.
        std::string bufferedArgs;
        bool usbB200 = false;          // positively a USB B200: its transfer size sets how long a read waits (usbB200ReadWaitUs)
        std::size_t frameSamples = 0;  // the stream's samples per transfer, 0 for every other radio
        enum class Result { Ok, NullDevice, NoRxChannel, NullStream, Threw } result = Result::Ok;
        std::string threw;
        // Readbacks land here, not in the members: the mirrors are atomics
        // and name_ needs errorMutex_, and no lock may be taken inside the
        // structured-exception-guarded body (a fault would abandon it).
        // Committed after the guard returns, on the Ok path only.
        double rateHz = 0.0;
        double freqHz = 0.0;
        // "No range" defaults — see rangeLoHz_/rangeHiHz_ in the header. Left
        // exactly here when the query below fails or is never reached, which
        // commits them as "no range" on the Ok path same as everywhere else.
        double rangeLoHz = 0.0;
        double rangeHiHz = -1.0;
        std::string label;
        // WHAT THE DeviceSource ACCESSORS WILL ANSWER FROM, interrogated here
        // because this is the one moment a vendor call is already expected to
        // cost seconds and is already guarded. Every one of these queries is
        // ADVISORY in the same sense the frequency range is: a driver that
        // cannot answer one leaves it empty and the panel does without it,
        // rather than the whole open failing over a question about a slider.
        std::vector<GainInfo> gains;
        std::vector<double> gainDb;
        std::vector<std::string> antennas;
        std::string antenna;
        std::vector<double> rates;
        bool autoGainSupported = false;
        bool freqCorrectionSupported = false;
    } o{this, &args, makeArgsWithUsbType(reducedMakeArgs(args))};
    {
        o.usbB200 = cascade::gui::detail::isUsbB200Args(o.makeArgs);
        std::string buffered = cascade::gui::withUsbB200Buffers(o.makeArgs);
        if (buffered != o.makeArgs) { o.bufferedArgs = std::move(buffered); }
    }

    const bool completed = guardedVendorCall([&o]() noexcept {
        SoapySource* s = o.self;
        try {
            if (!o.bufferedArgs.empty()) {
                // A transport that cannot set up the transfers throws from make (UHD's B200 constructor submits them); SoapySDR keeps nothing of a make that threw,
                // so the second call is a fresh open. A failure that has nothing to do with the transfer size fails the same way again and reports itself below.
                try {
                    s->link_->dev = SoapySDR::Device::make(o.bufferedArgs);
                } catch (...) {
                    s->link_->dev = SoapySDR::Device::make(o.makeArgs);
                }
            } else {
                s->link_->dev = SoapySDR::Device::make(o.makeArgs);
            }
            if (s->link_->dev == nullptr) {
                // make() normally throws on failure, but a null return is
                // legal API-wise and must not turn into a null deref at
                // setupStream.
                o.result = Open::Result::NullDevice;
                return;
            }
            if (s->link_->dev->getNumChannels(SOAPY_SDR_RX) < 1) {
                o.result = Open::Result::NoRxChannel;
                return;
            }
            // CF32 everywhere: the DSP chain is complex<float>, and every Soapy
            // module provides CF32 via the built-in converter registry even
            // when the wire format is CS16/CS8, so no per-driver format logic.
            s->link_->stream = s->link_->dev->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32,
                                              std::vector<std::size_t>{kChannel});
            if (s->link_->stream == nullptr) {
                o.result = Open::Result::NullStream;
                return;
            }
            if (o.usbB200) { o.frameSamples = s->link_->dev->getStreamMTU(s->link_->stream); }
            // Cache the device's ACTUAL state, not assumptions: a fresh device
            // boots at whatever rate/frequency its driver defaults to, and the
            // display must agree with the hardware from the first frame.
            o.rateHz = s->link_->dev->getSampleRate(SOAPY_SDR_RX, kChannel);
            o.freqHz = s->link_->dev->getFrequency(SOAPY_SDR_RX, kChannel);

            // ADVISORY, and deliberately its OWN try/catch inside the guarded
            // body: a driver that cannot answer getFrequencyRange (or throws
            // asking) must not fail the whole open over a query the tune-
            // mismatch notice can simply do without - it just omits the range
            // sentence, exactly as it does for the generator and the IQ file,
            // which never call this at all. o.rangeLoHz/o.rangeHiHz keep their
            // "no range" defaults on any failure here.
            try {
                const SoapySDR::RangeList rl =
                    s->link_->dev->getFrequencyRange(SOAPY_SDR_RX, kChannel);
                if (!rl.empty()) {
                    // Overall span across every sub-band the driver reports -
                    // the documented reading (SoapySDR/Types.hpp): front's
                    // minimum to back's maximum.
                    o.rangeLoHz = rl.front().minimum();
                    o.rangeHiHz = rl.back().maximum();
                }
            } catch (...) {
                // Left at the "no range" defaults.
                rre::noteVendorCallFault(s, "soapy", "vendorcall", "the driver would not say its tuning range", true);
            }

            // THE PANEL'S OWN INTERROGATION, each part in its own try so one
            // unanswerable question cannot cost the others - a driver that
            // throws from getGainRange must still yield its antenna list.
            try {
                for (const std::string& g : s->link_->dev->listGains(SOAPY_SDR_RX, kChannel)) {
                    GainInfo info;
                    info.name = g;
                    const SoapySDR::Range r = s->link_->dev->getGainRange(SOAPY_SDR_RX, kChannel, g);
                    info.minDb = r.minimum();
                    info.maxDb = r.maximum();
                    // Soapy reports 0 for "continuous"; the panel's slider
                    // wants a step it can actually move by, and 0.1 dB is
                    // finer than any driver's own resolution.
                    info.stepDb = r.step() > 0.0 ? r.step() : 0.1;
                    o.gains.push_back(std::move(info));
                    o.gainDb.push_back(s->link_->dev->getGain(SOAPY_SDR_RX, kChannel, g));
                }
            } catch (...) {
                o.gains.clear();
                o.gainDb.clear();
            }
            try {
                o.autoGainSupported = s->link_->dev->hasGainMode(SOAPY_SDR_RX, kChannel);
            } catch (...) {
                o.autoGainSupported = false;
            }
            // The crystal correction (0.99.56): asked here, once, for the
            // same reason as the gain mode - the Source section asks every
            // frame which way this radio's correction is applied.
            try {
                o.freqCorrectionSupported =
                    s->link_->dev->hasFrequencyCorrection(SOAPY_SDR_RX, kChannel);
            } catch (...) {
                o.freqCorrectionSupported = false;
            }
            try {
                o.antennas = s->link_->dev->listAntennas(SOAPY_SDR_RX, kChannel);
                o.antenna = s->link_->dev->getAntenna(SOAPY_SDR_RX, kChannel);
            } catch (...) {
                o.antennas.clear();
                o.antenna.clear();
            }
            try {
                o.rates = s->link_->dev->listSampleRates(SOAPY_SDR_RX, kChannel);
            } catch (...) {
                o.rates.clear();
            }

            o.label = s->link_->dev->getHardwareKey();
            if (o.label.empty()) {
                o.label = s->link_->dev->getDriverKey();
            }
            if (o.label.empty()) {
                o.label = "device";
            }
            o.result = Open::Result::Ok;
        } catch (const std::exception& e) {
            o.result = Open::Result::Threw;
            o.threw = describe(e, "open failed");
        } catch (...) {
            o.result = Open::Result::Threw;
            o.threw = "open failed: non-standard exception";
        }
    });

    if (!completed) {
        // A FAULT MID-OPEN. The link may hold a half-made device and a
        // half-made stream, both belonging to a module that just raised an
        // access violation. They are ABANDONED rather than unmade - see the
        // dead-device policy above teardown() - and open() fails, which the
        // Source panel already renders from lastError().
        noteVendorFault("opening the device");
        abandonDeviceLocked();
        return false;
    }
    switch (o.result) {
        case Open::Result::Ok:
            // Commit the readbacks the guarded body parked in `o` — here,
            // where taking errorMutex_ for name_ is safe.
            sampleRateHz_.store(o.rateHz, std::memory_order_relaxed);
            usbFrameSamples_.store(o.frameSamples, std::memory_order_relaxed);
            centerFrequencyHz_.store(o.freqHz, std::memory_order_relaxed);
            rangeLoHz_.store(o.rangeLoHz, std::memory_order_relaxed);
            rangeHiHz_.store(o.rangeHiHz, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lk(infoMutex_);
                gainInfo_ = std::move(o.gains);
                gainDb_ = std::move(o.gainDb);
                antennas_ = std::move(o.antennas);
                antenna_ = std::move(o.antenna);
                // ASCENDING, and the fallback stated rather than left to an
                // empty combo. UHD answers listSampleRates with nothing at
                // all - a B200 takes any rate its master clock divides to, so
                // there is no list to give - and a Rate control with no rows
                // in it would be a regression on every device that has always
                // shown 1/2/4/8.
                rates_ = std::move(o.rates);
                std::sort(rates_.begin(), rates_.end());
                if (rates_.empty()) { rates_ = {1.0e6, 2.0e6, 4.0e6, 8.0e6}; }
                autoGainSupported_ = o.autoGainSupported;
                autoGain_ = false;
                freqCorrectionSupported_ = o.freqCorrectionSupported;
                driverKey_ = driverKeyFromArgs(args);
                usbB2xx_.store(driverKey_ == "uhd" && o.label.rfind("B2", 0) == 0, std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lk(errorMutex_);
                name_ = "SoapySDR: " + o.label;
            }
            // CONDEMNED MID-OPEN? stop()/closeDevice() time out against
            // the device lock - which this open has held throughout - and latch
            // the dead flags without it. That is the user pressing Stop
            // during a slow, HEALTHY interrogation. Returning true here
            // would hand back a device that faulted() already reports
            // dead, with clearError() (now latch-aware) leaving the state
            // contradictory forever. The driver just answered a full
            // interrogation, so it is provably not stalled: lift the
            // latch, release the device properly, and fail the open in
            // words that say what happened.
            if (deviceDead()) {
                {
                    std::lock_guard<std::mutex> lk(errorMutex_);
                    deviceDead_ = false;
                    faulted_ = false;
                    deadReason_ = DeadReason::None;
                    deadWhat_.clear();
                }
                stopLocked();
                teardownLocked();
                setError(
                    "the device was closed while it was still opening; "
                    "pick the source again to reopen it");
                return false;
            }
            openMirror_.store(true, std::memory_order_relaxed);
            counted_ = true;
            s_openDevices.fetch_add(1, std::memory_order_relaxed);
            clearError();
            return true;
        case Open::Result::NullDevice:
            setError("SoapySDR::Device::make returned no device for args: " + args);
            teardownLocked();
            return false;
        case Open::Result::NoRxChannel:
            setError("device has no RX channels (args: " + args + ")");
            teardownLocked();
            return false;
        case Open::Result::NullStream:
            setError("setupStream(RX, CF32) returned no stream (args: " + args + ")");
            teardownLocked();
            return false;
        case Open::Result::Threw:
        default:
            {
                // (KM2) the sentence that tells a held board from one that is not there goes FIRST, so the engine's classifier and the person read it before UHD's words.
                const std::string which = uhdNoDevicesSentence(args, o.threw);
                setError((which.empty() ? std::string() : which + ". ") + o.threw + " (args: " + args + ")");
            }
            teardownLocked();
            return false;
    }
}

// THE LOCK FOR STOP AND CLOSE. A stall restart holds the device lock across its steps; a stop or close that arrives during one asks it to give the lock
// back (escapeWaiters_, checked between its steps) and waits for it, instead of condemning a healthy radio after kControlLockWait ("restart FoxSDR").
// The wait is bounded (kRestartGiveBack) and only taken while a restart is really in flight.
// WHY 1500: a restart's steps are abandonable vendor jobs bounded by kVendorCallWait (1500 ms each; only the settings re-apply is not one) and it
// checks escapeWaiters_ between steps, so a waiter only ever waits behind ONE bounded step. The stop path's worst case is three terms: the lock wait
// (kControlLockWait), this give-back, and then its own bounded deactivate (kVendorCallWait): 1500 + 1500 + 1500 = 4.5 s, inside the hang watchdog's
// 5 s (HangWatchdog::kDefaultThresholdMs). The old 6000 made it 9 s and 3000 would still make it 6 s.
std::unique_lock<std::timed_mutex> SoapySource::lockForEscape() {
    static_assert(kControlLockWait + kRestartGiveBack + kVendorCallWait < std::chrono::milliseconds(5000),
                  "stop()/closeDevice() during a stall restart (lock wait + give-back + its own bounded deactivate) must give the GUI thread back inside the hang watchdog's threshold");
    escapeWaiters_.fetch_add(1, std::memory_order_relaxed);
    std::unique_lock<std::timed_mutex> lk(link_->mutex, kControlLockWait);
    if (!lk.owns_lock() && restarting_.load(std::memory_order_relaxed)) {
        lk = std::unique_lock<std::timed_mutex>(link_->mutex, kRestartGiveBack);
    }
    escapeWaiters_.fetch_sub(1, std::memory_order_relaxed);
    return lk;
}

void SoapySource::closeDevice() {
    // Same bounded wait, and the same escape-path verdict, as stop() below -
    // see the rationale there. On a timeout the link's handles are left
    // completely alone rather than cleared: they are writable ONLY under its
    // mutex, the
    // parked holder is inside the driver dereferencing them right now, and
    // clearing them here without the lock would be a data race on a live
    // handle. This deliberately LEAKS the device - the same documented
    // dead-device policy teardownLocked() applies below when a vendor call
    // itself faults - and the message says so, matching stop()'s wording so
    // the user sees one consistent abandonment reason regardless of which
    // control path gave up.
    std::unique_lock<std::timed_mutex> devLk = lockForEscape();
    if (!devLk.owns_lock()) {
        running_.store(false, std::memory_order_relaxed);
        core::diagWarnf(
            "soapy: the device driver did not answer within %lld ms of a "
            "close - abandoning it rather than freezing the interface; "
            "restart FoxSDR to use this radio again",
            static_cast<long long>(kControlLockWait.count()));
        std::lock_guard<std::mutex> lk(errorMutex_);
        deviceDead_ = true;
        faulted_ = true;
        // The holder of the lock is inside the driver right now: this is an
        // abandonment, not a fault, and no reopen may follow it.
        deadReason_ = DeadReason::Abandoned;
        try {
            lastError_ = kAbandonedMessage;
        } catch (...) {
        }
        return;
    }
    stopLocked();      // deactivate first; harmless no-op when not running
    teardownLocked();  // then release stream + device
    // lastError_ is deliberately NOT cleared: closeDevice() runs right after
    // failures, and the reason must still be readable afterwards.
}

bool SoapySource::deviceDead() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return deviceDead_;
}

SoapySource::DeadReason SoapySource::deadReason() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return deadReason_;
}

std::string SoapySource::faultedWhile() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    return deadReason_ == DeadReason::VendorFault ? deadWhat_ : std::string();
}

void SoapySource::noteVendorFault(const char* what) noexcept {
    const unsigned code = static_cast<unsigned>(vendorGuardLastFaultCode());
    core::diagWarnf(
        "soapy: %s faulted inside the device driver (code 0x%08X) - absorbed, "
        "the device is now abandoned and will not be called again",
        what, code);
    rre::noteDeviceFault(this, "soapy", what, "the driver faulted inside the call and the fault was absorbed; the radio was released without further driver calls");
    rre::noteVendorCallFault(this, "soapy", "vendorcall", std::string(what) + " faulted inside the device driver and was absorbed", false);
    std::lock_guard<std::mutex> lk(errorMutex_);
    // The LATCHES first, because they allocate nothing and they are what the
    // pipeline and every later call actually act on. A message we could not
    // build must not turn a survived fault back into a dead process.
    faulted_ = true;
    deviceDead_ = true;
    // A fault, unless a call has already been left running in this module -
    // an abandonment is the stronger verdict and keeps it (see deadReason()).
    if (deadReason_ != DeadReason::Abandoned) { deadReason_ = DeadReason::VendorFault; }
    try {
        deadWhat_ = what;
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "%s faulted inside the device driver (code 0x%08X). The "
                      "radio has been released without further driver calls; "
                      "reconnect it and pick the source again, or restart "
                      "FoxSDR.",
                      what, code);
        lastError_ = buf;
    } catch (...) {
    }
}

void SoapySource::clearDeviceStateLocked(bool deviceReleased) noexcept {
    // THE COUNT FOLLOWS THE RADIO, NOT THIS OBJECT. It answers one question -
    // does anything in this process still hold a device open (anyDeviceOpen(),
    // the gate on the in-process vendor walk) - and this used to answer it
    // with "did a SoapySource stop pointing at one", which are different
    // questions on every path the dead-device policy takes.
    //
    // A faulted or wedged device is dropped WITHOUT closeStream and WITHOUT
    // unmake, deliberately and permanently: the vendor module still owns that
    // radio, and in the wedged case one of our threads is still executing
    // inside it. Decrementing here told the rest of the process that nothing
    // was open at the exact moment that was least true - and what reads this
    // count then walks every vendor module's find(), opening and closing the
    // very dongle a stranded call is still inside, which is the lifecycle
    // overlap the 0.62.0 crashes were adjudicated to. So the decrement is
    // conditional on a release that actually happened, and a radio nobody
    // released stays counted until the process exits. That costs the
    // in-process enumeration FALLBACK for the rest of the session (the normal
    // scan runs in a child and is untouched, so the Source menu still
    // refreshes), and it is the same bargain the user is offered in words:
    // restart FoxSDR to use this radio again.
    if (counted_ && deviceReleased) {
        s_openDevices.fetch_sub(1, std::memory_order_relaxed);
        counted_ = false;
    }
    // THE HANDLES ARE NOT NULLED ON AN ABANDONED LINK, and that is the one
    // asymmetry in this function. A vendor call that never came back is still
    // running, on a thread that is still reading these two pointers out of the
    // link (see runAbandonableVendorCall); writing them from here would be a
    // data race on a live handle, and nulling them would not release anything
    // anyway - nothing may unmake a device a wedged call is still inside. The
    // link is frozen instead, and everything else below still says "closed",
    // which is what the rest of the object and the GUI act on.
    if (!link_->abandoned) {
        link_->dev = nullptr;
        link_->stream = nullptr;
    }
    openMirror_.store(false, std::memory_order_relaxed);
    running_.store(false, std::memory_order_relaxed);
    sampleRateHz_.store(0.0, std::memory_order_relaxed);
    centerFrequencyHz_.store(0.0, std::memory_order_relaxed);
    // Back to the "no range" sentinel — see rangeLoHz_/rangeHiHz_ in the
    // header. A stale range surviving a close would let a later query on an
    // unopened source (or a different device's answer) leak into the
    // mismatch notice.
    rangeLoHz_.store(0.0, std::memory_order_relaxed);
    rangeHiHz_.store(-1.0, std::memory_order_relaxed);
    // ...and everything else that described a device this object no longer
    // has. A stale gain range or antenna list surviving a close would be
    // drawn by the panel against whatever is open next.
    clearDeviceInfo();
    {
        std::lock_guard<std::mutex> lk(errorMutex_);
        name_ = kNoDeviceName;
    }
}

void SoapySource::clearDeviceInfo() noexcept {
    std::lock_guard<std::mutex> lk(infoMutex_);
    gainInfo_.clear();
    gainDb_.clear();
    antennas_.clear();
    antenna_.clear();
    rates_.clear();
    autoGainSupported_ = false;
    autoGain_ = false;
    freqCorrectionSupported_ = false;
    driverKey_ = "soapy";
    usbB2xx_.store(false, std::memory_order_relaxed);
}

void SoapySource::abandonDeviceLocked() noexcept {
    // No driver call of any kind. The fault latches and lastError_ are left
    // exactly as they are: they are the only record of why this happened.
    //
    // Nothing was released, so nothing is uncounted: this runs from an open()
    // that faulted with a half-built device in its hands, and that device is
    // being left to the module exactly as teardown leaves a faulted one.
    clearDeviceStateLocked(/*deviceReleased=*/false);
}

unsigned long long SoapySource::driverCallsAbandoned() {
    return s_abandonedCalls.load(std::memory_order_relaxed);
}

int SoapySource::openDeviceCount() {
    return s_openDevices.load(std::memory_order_relaxed);
}

void SoapySource::abandonWedgedDriverLocked(const char* what, long long waitedMs) noexcept {
    if (waitedMs < 0) { waitedMs = static_cast<long long>(kVendorCallWait.count()); }
    // THE LINK IS CONDEMNED FIRST, before anything that can fail. From this
    // store on, the handles are frozen (clearDeviceStateLocked stops nulling
    // them), the dead latches survive teardown, and open() refuses - so the
    // "restart FoxSDR to use this radio again" below is a promise this object
    // keeps, not a hope. The call it names is still running: nothing here
    // waits for it, and nothing after it will ever touch the driver again.
    link_->abandoned = true;
    // WORD FOR WORD what a lost race for the driver lock says (see stop() and
    // closeDevice()). To the user these are one event - "the radio stopped
    // answering and FoxSDR let it go" - and two wordings for it would read as
    // two different faults with two different remedies.
    core::diagWarnf(
        "soapy: %s did not return within %lld ms - abandoning it rather than "
        "freezing the interface; restart FoxSDR to use this radio again",
        what, waitedMs);
    std::lock_guard<std::mutex> lk(errorMutex_);
    // Latches before the message, as in noteVendorFault: a string we could not
    // allocate must not cost the latches that actually protect the device.
    deviceDead_ = true;
    faulted_ = true;
    deadReason_ = DeadReason::Abandoned;
    try {
        lastError_ = kAbandonedMessage;
    } catch (...) {
    }
}

// THE DEAD-DEVICE POLICY, which is the one genuinely contestable decision in
// this change, so here is the argument.
//
// Once a vendor call has raised an access violation, that module is in a state
// it no longer guarantees: it may hold its own locks and its own allocator may
// be torn (vendor_guard.hpp says exactly this about the enumeration trade).
// Calling BACK into it has three possible outcomes - it works, it faults again,
// or it BLOCKS FOREVER on a lock the faulting thread was holding. The guard
// covers the second. It cannot cover the third, and a hang on the GUI thread is
// strictly worse than a crash, because the user cannot even restart from it.
//
// So a device that has faulted once is never called again. teardown() drops the
// handle without closeStream and without unmake. That LEAKS the device object
// and its USB claim for the lifetime of the process, and the message says so:
// the radio is unusable until FoxSDR is restarted. That is the honest cost, and
// it buys the two things that matter more - the session survives (recordings,
// plugins, every other window), and switching to another source still works.
//
// The alternative, one more guarded unmake, was rejected on the hang: crash [3]
// of the three uploaded from 0.62.0 is a fault raised INSIDE teardown, so this
// is exactly the path where the module is provably mid-collapse.
void SoapySource::teardownLocked() noexcept {
    // A LATE CALL FIRST: taken if it has answered, given up if not (which
    // condemns the link, so everything below leaves the driver alone). Never
    // waited for - a close costs what it always did.
    settleLateCallLocked();
    // Whether the RADIO went back to the system, which only a completed
    // unmake achieves. Every other way out of this function - the dead-device
    // policy's silent drop, a fault, a call left running - leaves the module
    // holding the device, and the process-wide count has to say so
    // (clearDeviceStateLocked at the bottom, and anyDeviceOpen()).
    bool released = false;
    if (link_->dev != nullptr) {
        if (deviceDead()) {
            core::diagWarnf(
                "soapy: releasing a device whose driver already faulted - the "
                "handle is abandoned deliberately, no closeStream/unmake");
        } else {
            // BOTH OF THESE ARE ESCAPE-PATH CALLS, so both are bounded the way
            // stopLocked()'s deactivateStream is: teardown runs from
            // closeDevice() and from the destructor, on whatever thread is
            // closing the radio - the GUI thread, out of the Source panel -
            // and a closeStream or an unmake that never returns freezes it
            // exactly as thoroughly as the deactivateStream that produced the
            // 0.70.0 report. See runAbandonableVendorCall.
            if (link_->stream != nullptr) {
                const auto job = makeVendorJob(link_, [](VendorJob& j) noexcept {
                    try {
                        j.link->dev->closeStream(j.link->stream);
                    } catch (...) {
                        // Teardown must complete regardless; the handle is dead
                        // either way and unmake below still releases the device.
                    }
                });
                switch (job ? runAbandonableVendorCall(job) : JobOutcome::Abandoned) {
                    case JobOutcome::Completed:
                        break;
                    case JobOutcome::Faulted:
                        noteVendorFault("closing the device stream");
                        break;
                    case JobOutcome::Abandoned:
                        abandonWedgedDriverLocked("closing the device stream");
                        break;
                }
            }
            // Re-checked, not cached: closeStream may have just killed it -
            // by faulting, or by never coming back at all, and an unmake of a
            // device another thread is still inside is the one call this file
            // must never make.
            if (!deviceDead()) {
                const auto job = makeVendorJob(link_, [](VendorJob& j) noexcept {
                    try {
                        SoapySDR::Device::unmake(j.link->dev);
                    } catch (...) {
                    }
                });
                switch (job ? runAbandonableVendorCall(job) : JobOutcome::Abandoned) {
                    case JobOutcome::Completed:
                        // THE ONE PATH THAT GIVES THE RADIO BACK. A fault
                        // inside unmake leaves the module's ownership in a
                        // state it no longer guarantees, and an unmake still
                        // running is not an unmake that finished, so neither
                        // of those may claim it.
                        released = true;
                        break;
                    case JobOutcome::Faulted:
                        noteVendorFault("releasing the device");
                        break;
                    case JobOutcome::Abandoned:
                        abandonWedgedDriverLocked("releasing the device");
                        break;
                }
            }
        }
    }
    clearDeviceStateLocked(released);
    // The FAULT state goes with the stream that raised it — there is nothing
    // left to be faulted about. lastError_ deliberately does NOT: teardown
    // runs immediately after the failures whose reason the GUI still shows
    // (see closeDevice), and clearing it here would erase every one of them —
    // including the vendor-fault message noteVendorFault just wrote.
    //
    // AN ABANDONED LINK IS THE EXCEPTION, and it is what makes the abandonment
    // permanent. A fault leaves a device we have finished with; a wedged call
    // leaves one a thread is still inside, holding handles this process can
    // never reclaim. Clearing the latches there would let the very next
    // start() call activateStream on it, so they stay set for the life of the
    // object - and closeDevice() remains idempotent, because every path it
    // takes from here is a no-op.
    {
        std::lock_guard<std::mutex> lk(errorMutex_);
        faulted_ = link_->abandoned;
        deviceDead_ = link_->abandoned;
        // The reason follows the latch exactly: an abandoned link stays
        // Abandoned, and a device that is no longer dead has no reason.
        deadReason_ = link_->abandoned ? DeadReason::Abandoned : DeadReason::None;
        if (!link_->abandoned) { deadWhat_.clear(); }
        consecutiveErrors_ = 0;
    }
}

void SoapySource::setError(std::string msg) {
    std::lock_guard<std::mutex> lk(errorMutex_);
    lastError_ = std::move(msg);
}

void SoapySource::clearError() {
    std::lock_guard<std::mutex> lk(errorMutex_);
    // A CONDEMNED DEVICE STAYS CONDEMNED. The escape paths (stop() /
    // closeDevice() on a driver-lock timeout) latch deviceDead_ WITHOUT
    // holding the device lock, so they can fire while a healthy open() or
    // start() is mid-flight - and that call's success path lands here.
    // Clearing faulted_ then made faulted() read false for exactly the
    // window until something re-checked the dead latch, and erasing
    // lastError_ deleted the one message that tells the user why their
    // radio is gone. Only teardownLocked(), under the device lock, may
    // lift the latch.
    if (deviceDead_) { return; }
    lastError_.clear();
    faulted_ = false;
    consecutiveErrors_ = 0;
}

bool SoapySource::faulted() const {
    std::lock_guard<std::mutex> lk(errorMutex_);
    // deviceDead_ is ORed in rather than relied on to have set faulted_,
    // because clearError() clears faulted_ and does not clear the dead latch.
    // A dead device that reported itself healthy for one poll would let the
    // pipeline keep reading a handle nobody is allowed to touch.
    return faulted_ || deviceDead_;
}

const char* SoapySource::lastError() const {
    // The returned pointer outlives the lock, so it cannot point into
    // lastError_ — the source thread rewrites that string. A thread_local
    // snapshot gives each calling thread its own backing buffer, which is what
    // makes this safe for the two callers that genuinely differ: the GUI, and
    // the pipeline's source loop reading the fault message.
    static thread_local std::string snapshot;
    std::lock_guard<std::mutex> lk(errorMutex_);
    snapshot = lastError_;
    return snapshot.c_str();
}

const char* SoapySource::name() const {
    // Same snapshot scheme as lastError(): open() rewrites name_ on whatever
    // thread it runs on (a worker, for the Source menu path), and the GUI
    // draws the previous name in the same instant. A pointer into name_
    // itself would dangle mid-frame.
    static thread_local std::string snapshot;
    std::lock_guard<std::mutex> lk(errorMutex_);
    snapshot = name_;
    return snapshot.c_str();
}

bool SoapySource::start() {
    // Bounded like every setter/query below: a timeout here can mean nothing
    // worse than contention against a HEALTHY slow open() running on another
    // thread (a UHD interrogation takes seconds), and killing the device for
    // that would be a worse bug than the hang this whole change exists to
    // fix. So this returns the failure value and explains why, but does NOT
    // mark the device dead - only the user's own escape paths (stop(),
    // closeDevice()) may condemn it. Every setter/query in this file below
    // shares this exact reasoning; later ones do not repeat it.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr || link_->stream == nullptr) {
        // Documented before-open behavior: refuse with a reason, no crash.
        setError("start() called with no device open");
        return false;
    }
    if (running_.load(std::memory_order_relaxed)) {
        // A stream the stall detector gave up on is left "running" with the fault latched: Play must not answer true and do nothing. It answers false, and
        // lastError() is the fault's own sentence, which the window shows (review of fb3b2a89, 3.x: Play after the three-restart fault).
        if (faulted()) { return false; }
        return true;  // idempotent per the IqSource contract
    }
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) {
        // lastError() already carries the fault's own message, which is far
        // more use than "the device is dead" written over the top of it.
        return false;
    }

    // CRASH [1] OF THE THREE UPLOADED FROM 0.62.0 lands here: the user pressed
    // Play and activateStream faulted through SoapySDR -> rtlsdrSupport ->
    // rtlsdr -> libusb. Guarded on the worker that makes the call, so the
    // guard sees it there.
    //
    // On a fault this returns FALSE with faulted() now true. Pipeline::start
    // ignores this return by design ("a failed start is not fatal to the
    // pipeline") and spawns the source thread anyway; that thread's first
    // read() returns 0 on the fault latch and its faulted() poll turns this
    // into the pipeline fault the Source panel already renders as "Device
    // stopped: ...". So the user sees the driver crash instead of the
    // application disappearing, through the path that already existed for an
    // unplugged radio.
    //
    // ON A WORKER, AND LATE-CAPABLE - see activateLocked (hang reports
    // 40002A91C26F3C07 and 9B804643C56308CF). A start the driver has not
    // answered within kVendorCallWait is PENDING: true, running, reads answer
    // 0, and the answer is taken when it comes (see LateCall).
    resetSilenceLocked();
    stallRestarts_ = 0;
    bool pending = false;
    if (!activateLocked("starting the stream", &pending)) {
        return false;
    }
    if (pending) {
        running_.store(true, std::memory_order_relaxed);
        return true;
    }
    // CONDEMNED MID-START? The same race as open()'s commit: an escape
    // path timed out against the lock this call holds and latched the
    // dead flags. The verdict stands here - unlike open(), the user's
    // Stop raced a stream COMING UP, and honouring the stop is the only
    // reading that cannot leave a stream running that faulted() reports
    // dead. Deactivate what was just activated (guarded, driver is
    // answering) and refuse; the abandonment message survives because
    // clearError() is latch-aware.
    if (deviceDead()) {
        // Abandonable like every other deactivateStream in this file, and for
        // the same reason: this one runs on the thread that called start(),
        // which is the GUI thread out of the toolbar, and it is the exact call
        // that froze 0.70.0 (see stopLocked). A stop that had to condemn the
        // device must not be the thing that hangs honouring itself.
        const auto job = makeVendorJob(link_, [](VendorJob& j) noexcept {
            try {
                j.link->dev->deactivateStream(j.link->stream);
            } catch (...) {
            }
        });
        switch (job ? runAbandonableVendorCall(job) : JobOutcome::Abandoned) {
            case JobOutcome::Completed:
                break;
            case JobOutcome::Faulted:
                noteVendorFault("deactivating a condemned stream");
                break;
            case JobOutcome::Abandoned:
                abandonWedgedDriverLocked("deactivating a condemned stream");
                break;
        }
        return false;
    }
    running_.store(true, std::memory_order_relaxed);
    // Clears the fault too: a stream that just activated is a new one, and
    // leaving the previous stream's fault latched would have the pipeline
    // stop the moment it started.
    clearError();
    return true;
}

void SoapySource::stop() {
    // Serialised like every driver entry: a stop no longer interrupts a
    // parked read cross-thread (the SoapySDR stream contract forbids that
    // concurrent use) — it waits out at most one kReadTimeoutUs read quantum,
    // then deactivates with the stream unowned.
    //
    // BOUNDED, BECAUSE THAT "AT MOST ONE READ QUANTUM" IS A PROMISE THE DRIVER
    // MAKES AND NOT ONE THIS CODE CAN KEEP. The bound holds only while
    // readStream honours the 20 ms timeout it is given. A vendor module that
    // simply never returns makes every waiter wait for ever, and this waiter
    // is the GUI thread: Pipeline::stop() calls it straight out of the
    // toolbar. Field report 4214EAE4 (0.64.0) is that hang, captured on a
    // Mirics device after the user switched sources twice — the interface
    // frozen on this exact lock_guard, which is worse than a crash because
    // the user cannot even restart from it.
    //
    // So the wait is bounded. Losing the race costs a device left activated
    // in a driver that is not answering — which is the same abandonment the
    // dead-device policy above already performs deliberately, for the same
    // reason — and the user is told, instead of the window going white.
    std::unique_lock<std::timed_mutex> devLk = lockForEscape();
    if (!devLk.owns_lock()) {
        // running_ is atomic and is what the read loop actually tests, so
        // clearing it here still stops the source as soon as the driver
        // returns, whenever that is.
        running_.store(false, std::memory_order_relaxed);
        core::diagWarnf(
            "soapy: the device driver did not answer within %lld ms of a stop - "
            "abandoning it rather than freezing the interface; restart FoxSDR to "
            "use this radio again",
            static_cast<long long>(kControlLockWait.count()));
        {
            std::lock_guard<std::mutex> lk(errorMutex_);
            deviceDead_ = true;
            faulted_ = true;
            // As in closeDevice(): the lock's holder is inside the driver,
            // so this is an abandonment and no reopen may follow it.
            deadReason_ = DeadReason::Abandoned;
            try {
                lastError_ = kAbandonedMessage;
            } catch (...) {
            }
        }
        return;
    }
    stopLocked();
}

void SoapySource::stopLocked() {
    // A late call is settled before anything else, as in teardownLocked(): a
    // late START that has answered decides whether there is a stream to stop
    // at all, and one still out is given up rather than waited for.
    settleLateCallLocked();
    if (!running_.load(std::memory_order_relaxed)) {
        return;  // idempotent, and a safe no-op before open
    }
    // Mark stopped before touching the device: even if deactivation faults,
    // this object's state machine must land in "stopped". That ordering is
    // what makes a fault below safe — running_ is already correct when it
    // arrives, so nothing has to be repaired on the way out.
    running_.store(false, std::memory_order_relaxed);
    if (deviceDead()) {
        return;  // never call a driver that has already faulted
    }
    // THE 0.70.0 FIELD FREEZE IS THIS CALL - see deactivateLocked for the
    // stack and for why it runs where it can be abandoned. running_ is
    // already false above, so a call that has to be left behind still leaves
    // the object in "stopped" - the only thing it costs is the device, which
    // is condemned rather than freed. stop() is void, so the only reporting
    // channels are lastError() and faulted(), which the pipeline polls, and
    // the helper writes both; the teardown that usually follows sees
    // deviceDead() and lets the handle go without touching the driver again.
    (void)deactivateLocked("stopping the stream");
}

bool SoapySource::activateLocked(const char* what, bool* pending) {
    if (pending != nullptr) { *pending = false; }
    // ONE ACTIVATION PATH, for start() and a sample-rate change's restart: on
    // a worker, the caller waiting kVendorCallWait, and LATE-CAPABLE.
    //
    // Two field hangs are this call made inline on the GUI thread. Hang report
    // 40002A91C26F3C07 (0.99.58): AppWindow::finishDeviceOpen ->
    // Pipeline::setSource -> start() into SoapyRedPitaya, whose activateStream
    // is a TCP connect to its default 192.168.1.100:1001 and a five-second
    // select() - nothing answered, ever. Hang report 9B804643C56308CF
    // (0.99.56): SoapySDRPlay3's activateStream is sdrplay_api_Init, which
    // answered sdrplay_api_AlreadyInitialised FIVE SECONDS later after the
    // SDRplay service had been restarted.
    //
    // So not back within kVendorCallWait is not a failure and does not condemn
    // the radio: the activation is PENDING (true, with *pending set; the
    // caller's stream counts as running and reads answer 0) and becomes the
    // LATE CALL, whose answer is taken when it comes - a refusal becomes
    // faulted() with the driver's words. A driver that never answers (the Red
    // Pitaya) is given up after kLateCallGrace, or at once by stop()/close,
    // exactly as an escape path gives up a wedged call. Either way the GUI
    // thread is back within kControlLockWait + kVendorCallWait (static_assert
    // above), inside the hang watchdog's threshold.
    //
    // CRASH [1] OF THE THREE UPLOADED FROM 0.62.0 is a fault in this call
    // (SoapySDR -> rtlsdrSupport -> rtlsdr -> libusb): guarded on the worker
    // that makes it, so the guard sees it there.
    const auto activation = makeVendorJob(link_, &activateBody);
    if (!activation) {
        setError(std::string(what) + " was not attempted: out of memory");
        return false;
    }
    const auto issued = std::chrono::steady_clock::now();
    switch (startVendorJob(activation, kVendorCallWait)) {
        case JobOutcome::Completed:
            break;
        case JobOutcome::Faulted:
            noteVendorFault(what);
            return false;
        case JobOutcome::NotRun:
            setError(std::string(what) +
                     " was not attempted: no thread could be started for it");
            return false;
        case JobOutcome::Pending:
        case JobOutcome::Abandoned:
        default: {
            auto late = std::make_shared<LateCall>();
            late->job = activation;
            late->kind = LateCall::Kind::Activate;
            late->what = what;  // every caller passes a string literal
            late->issued = issued;
            late_ = std::move(late);
            // CONDEMNED WHILE IT WAITED (an escape path lost the race for the
            // lock this call holds): the verdict stands, and the call still
            // inside the driver is given up with it.
            if (deviceDead()) {
                giveUpLateCallLocked(/*graceRanOut=*/false);
                return false;
            }
            core::diagWarnf(
                "soapy: %s not answered within %lld ms - waiting up to %lld ms in all for the "
                "driver; other changes are held until it answers",
                what, static_cast<long long>(kVendorCallWait.count()),
                static_cast<long long>(lateGrace_.count()));
            refuseForLateCallLocked();  // the "not answered yet" sentence
            if (pending != nullptr) { *pending = true; }
            return true;
        }
    }
    if (activation->threw) {
        setError(std::move(activation->message));
        return false;
    }
    if (activation->ret != 0) {
        // errToStr is a pure code->string lookup: no device handle, no
        // hardware, nothing a vendor module can reach. Deliberately outside
        // the guarded body, where allocating a message is safe.
        rre::noteControlRefused(this, "soapy", rre::Control::Other, std::string("activateStream failed: ") + SoapySDR::errToStr(activation->ret));
        setError(std::string("activateStream failed: ") + SoapySDR::errToStr(activation->ret));
        return false;
    }
    return true;
}

bool SoapySource::deactivateLocked(const char* what) {
    // THE 0.70.0 FIELD FREEZE IS THIS CALL. The stack was symbolised to the
    // one _Thrd_join call site in rtlsdrSupport.dll, inside a function that
    // calls rtlsdr_cancel_async, _Thrd_id and _Thrd_join in that order -
    // SoapyRTLSDR::deactivateStream cancelling its async transfer and then
    // joining its own RX thread. That join never returned. Called inline on
    // the GUI thread, as it was, there is nothing left to give up: the
    // interface froze for good and the user killed the process.
    //
    // So it runs where it can be abandoned, and this thread waits
    // kVendorCallWait for it.
    const auto job = makeVendorJob(link_, [](VendorJob& j) noexcept {
        try {
            j.ret = j.link->dev->deactivateStream(j.link->stream);
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "deactivateStream failed");
        } catch (...) {
            j.threw = true;
            j.message = "deactivateStream failed: non-standard exception";
        }
    });
    switch (job ? runAbandonableVendorCall(job) : JobOutcome::Abandoned) {
        case JobOutcome::Completed:
            break;
        case JobOutcome::Faulted:
            noteVendorFault(what);
            return false;
        case JobOutcome::Abandoned:
            // Same destination by a different road: whatever follows sees
            // deviceDead() and never touches the driver again, which is the
            // only safe thing to do with a device that still has one of our
            // threads inside it.
            abandonWedgedDriverLocked(what);
            return false;
    }
    if (job->threw) {
        setError(std::move(job->message));
        return false;
    }
    if (job->ret != 0) {
        rre::noteControlRefused(this, "soapy", rre::Control::Other, std::string("deactivateStream failed: ") + SoapySDR::errToStr(job->ret));
        setError(std::string("deactivateStream failed: ") + SoapySDR::errToStr(job->ret));
        return false;
    }
    return true;
}

bool SoapySource::recreateStreamLocked(std::string& why) {
    // closeStream + setupStream as ONE ABANDONABLE JOB, like teardown's closeStream: a closeStream that never returns on a stalled device must cost
    // the reader thread one bounded wait, not the lock for good. Runs with the stream DEACTIVATED and the device lock held. A stream that cannot be made
    // again leaves link_->stream null, which read() answers with 0 and which the caller turns into a fault with this sentence.
    // THE JOB WRITES ONLY INTO ITSELF (review of fb3b2a89, 3.4): the old stream is copied in here, the new one is published into the link below, under the
    // lock, once the job has completed. An abandoned job's worker may return long after, and a link's handles are frozen from the abandonment on.
    const auto job = makeVendorJob(link_, [](VendorJob& j) noexcept {
        try {
            if (j.oldStream != nullptr) {
                try {
                    j.link->dev->closeStream(j.oldStream);
                } catch (...) {
                }
            }
            j.newStream = j.link->dev->setupStream(SOAPY_SDR_RX, SOAPY_SDR_CF32, std::vector<std::size_t>{kChannel});
            if (j.newStream == nullptr) { j.ret = -1; }
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "setupStream failed");
        } catch (...) {
            j.threw = true;
            j.message = "setupStream failed: non-standard exception";
        }
    });
    if (job) { job->oldStream = link_->stream; }
    switch (job ? runAbandonableVendorCall(job) : JobOutcome::Abandoned) {
        case JobOutcome::Completed:
            // The old stream is closed (or its close refused) and the new one made or not: either way the link now holds the new answer, null included.
            link_->stream = job->newStream;
            break;
        case JobOutcome::Faulted:
            noteVendorFault("re-creating the stream");
            why = lastError();
            return false;
        case JobOutcome::Abandoned:
        default:
            abandonWedgedDriverLocked("re-creating the stream");
            why = lastError();
            return false;
    }
    if (job->threw) { why = job->message; return false; }
    if (job->ret == -1) { why = "setupStream(RX, CF32) returned no stream"; return false; }
    return true;
}

bool SoapySource::restartStreamLocked(std::string& why) {
    // THE STATE TO PUT BACK, copied out before the guarded body (no lock may be taken inside it).
    const double rate = sampleRateHz_.load(std::memory_order_relaxed);
    const double freq = centerFrequencyHz_.load(std::memory_order_relaxed);
    std::string antenna;
    std::vector<std::string> gainNames;
    std::vector<double> gainValues;
    bool autoGain = false;
    {
        std::lock_guard<std::mutex> lk(infoMutex_);
        antenna = antenna_;
        autoGain = autoGain_;
        for (std::size_t i = 0; i < gainInfo_.size() && i < gainDb_.size(); ++i) {
            gainNames.push_back(gainInfo_[i].name);
            gainValues.push_back(gainDb_[i]);
        }
    }
    // A STOP OR CLOSE THAT ARRIVES DURING THE RESTART cancels it (escapeWaiters_, raised by stop()/closeDevice() while they wait for the lock): the steps
    // below are checked between, so the lock comes back within one step and the radio is stopped normally, not condemned.
    // AFTER EVERY STEP the device is re-tested as well (review of fb3b2a89, 3.1): a stop that gave up waiting has condemned it, and a restart must then
    // neither go on into the driver nor activate nor say it succeeded.
    const auto cancelled = [this]() { return escapeWaiters_.load(std::memory_order_relaxed) > 0; };
    const auto interrupted = [this, &why, &cancelled]() {
        if (deviceDead()) { why = lastError(); return true; }
        if (cancelled()) { why = "cancelled by a stop"; return true; }
        return false;
    };
    if (interrupted()) { return false; }
    // The driver answering "no" to the deactivate is not the end: the stream is rebuilt anyway, which is the point of a restart.
    (void)deactivateLocked("stopping a stalled stream");
    if (interrupted()) { return false; }
    if (!recreateStreamLocked(why)) { return false; }
    if (interrupted()) { return false; }
    // THE RE-APPLY IS AN ABANDONABLE JOB like every other step (review of fb3b2a89, 3.1): bounded by kVendorCallWait, writing only into its own job object;
    // what it read back and what the driver refused are published here, under the lock, once it has completed.
    const auto reapply = makeVendorJob(link_, &reapplyBody);
    if (reapply) {
        reapply->restoreRate = rate;
        reapply->restoreFreq = freq;
        reapply->restoreAntenna = antenna;
        reapply->restoreAutoGain = autoGain;
        reapply->restoreGainNames = gainNames;
        reapply->restoreGainValues = gainValues;
    }
    switch (reapply ? runAbandonableVendorCall(reapply) : JobOutcome::Abandoned) {
        case JobOutcome::Completed:
            break;
        case JobOutcome::Faulted:
            noteVendorFault("re-applying the settings");
            why = lastError();
            return false;
        case JobOutcome::Abandoned:
        default:
            abandonWedgedDriverLocked("re-applying the settings");
            why = lastError();
            return false;
    }
    for (const std::string& line : reapply->refused) {
        core::diagWarnf("source: the driver refused to put back the %s after the restart", line.c_str());   // "<setting>: <the driver's words>"
    }
    if (reapply->restoreRateBack > 0.0) { sampleRateHz_.store(reapply->restoreRateBack, std::memory_order_relaxed); }
    if (interrupted()) { return false; }
    bool pending = false;
    if (!activateLocked("restarting a stalled stream", &pending)) {
        why = lastError();
        return false;
    }
    // Condemned while the activation was in flight (the escape wait ran out inside it): the stream was not restarted, as far as anyone is told.
    if (deviceDead()) { why = lastError(); return false; }
    return true;
}

void SoapySource::resetSilenceLocked() {
    silentFor_ = std::chrono::milliseconds(0);
    haveLastSilent_ = false;
    silenceReported_ = false;
}

// THE STALL DETECTOR (field: 20 and 22 Nov 2026, a B200 shown open with zero samples per second; the cause of those was probably a STOPPED receiver, which this
// must never mistake for a stall). It runs from read() with the device lock held, on every read that answered without samples, and only for a stream this
// object says is running. SILENCE IS ACCUMULATED PER SILENT READ, each adding the time since the previous silent read capped at kSilenceStep, so a gap in
// which no read was made (a sleep, a late retune, a long lock hold) adds one step and not the gap. Silence of kStallWindow restarts the stream, at most
// kMaxStallRestarts times, for the one driver with field evidence (uhd); samples reset everything and, after 60 s of steady samples, the restart budget.
// Every other driver keeps 0.99.112's behaviour (wait): one log line and one radio-journal note when the silence passes the window, no restart, no fault.
void SoapySource::noteNoSamplesLocked(bool& restartFlagHeld) {
    if (!running_.load(std::memory_order_relaxed)) {
        // An inactive stream answers TIMEOUT by SoapySDR's contract: not a stall, and nothing here may activate it.
        resetSilenceLocked();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (haveLastSilent_) {
        const auto step = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSilentAt_);
        silentFor_ += std::min(step, kSilenceStep);
    }
    lastSilentAt_ = now;
    haveLastSilent_ = true;
    if (silentFor_ < stallWindow_) { return; }
    // A stop or close is waiting for the lock this thread holds: it gets it first, and no restart is started under it.
    if (escapeWaiters_.load(std::memory_order_relaxed) > 0) { return; }
    std::string model;
    {
        std::lock_guard<std::mutex> lk(errorMutex_);
        model = name_;
    }
    if (model.rfind("SoapySDR: ", 0) == 0) { model.erase(0, 10); }
    const long long secs = std::chrono::duration_cast<std::chrono::seconds>(silentFor_).count();
    if (driverKey_ != "uhd") {
        if (silenceReported_) { return; }
        silenceReported_ = true;
        core::diagWarnf("source: the %s stream has delivered nothing for %lld s; waiting for it (not restarted: only a UHD stream is)", model.c_str(), secs);
        rre::noteStreamTrouble(this, "soapy", rre::StreamTrouble{static_cast<double>(std::max<long long>(secs, 1)), 0, 0, 0, 0, secs * 1000});
        return;
    }
    if (stallRestarts_ >= kMaxStallRestarts) {
        std::string msg = "the radio delivered no samples for " + std::to_string(secs) + " s and restarting its stream " + std::to_string(kMaxStallRestarts) +
                          " times did not bring them back - power-cycle the radio, then pick it again";
        core::diagWarnf("source: %s: %s", model.c_str(), msg.c_str());
        std::lock_guard<std::mutex> lk(errorMutex_);
        lastError_ = msg;
        faulted_ = true;
        rre::noteDeviceFault(this, "soapy", "reading samples", lastError_);
        return;
    }
    ++stallRestarts_;
    core::diagWarnf("source: %s: the stream delivered nothing for %lld s; restarting the stream (attempt %d of %d)", model.c_str(), secs, stallRestarts_,
                    kMaxStallRestarts);
    restarting_.store(true, std::memory_order_relaxed);
    restartFlagHeld = true;   // read() lowers it after the device lock is released, never before (a waiter's second wait depends on it)
    const auto t0 = std::chrono::steady_clock::now();
    std::string why;
    const bool back = restartStreamLocked(why);
    if (afterRestartHook_) { afterRestartHook_(); }
    lastStallRestartAt_ = std::chrono::steady_clock::now();
    resetSilenceLocked();
    lastRestartMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(lastStallRestartAt_ - t0).count();
    if (back) {
        core::health::raiseRecovered(core::health::Recovered::StreamRestart);
        core::diagLogf("source: %s: the stream was restarted in %lld ms", model.c_str(), static_cast<long long>(lastRestartMs_));
        return;
    }
    if (why == "cancelled by a stop") {
        // The user stopped or closed the radio while it restarted: not a fault of the radio, and the stop that asked is about to run.
        --stallRestarts_;
        core::diagLogf("source: %s: the stream restart was cancelled by a stop", model.c_str());
        return;
    }
    std::string msg = "the radio delivered no samples and its stream would not restart: " + why;
    std::lock_guard<std::mutex> lk(errorMutex_);
    // A driver fault inside a restart step was filed by noteVendorFault already: one fault, one report (review of fb3b2a89, minor item).
    const bool alreadyFiled = deviceDead_ && deadReason_ == DeadReason::VendorFault;
    if (!deviceDead_) { lastError_ = msg; }
    faulted_ = true;
    running_.store(false, std::memory_order_relaxed);
    if (!alreadyFiled) { rre::noteDeviceFault(this, "soapy", "reading samples", msg); }
}

void SoapySource::condemnForTest() {
    std::lock_guard<std::mutex> lk(errorMutex_);
    deviceDead_ = true;
    faulted_ = true;
    deadReason_ = DeadReason::Abandoned;
    try {
        lastError_ = kAbandonedMessage;
    } catch (...) {
    }
}

bool SoapySource::deactivateUnderneathForTest() {
    std::unique_lock<std::timed_mutex> lk(link_->mutex, kControlLockWait);
    if (!lk.owns_lock() || link_->dev == nullptr || link_->stream == nullptr) { return false; }
    try {
        link_->dev->deactivateStream(link_->stream);
    } catch (...) {
        return false;
    }
    return true;
}

std::size_t SoapySource::read(std::complex<float>* dst, std::size_t n) {
    lastReadOverflow_ = false;   // set again below only for a transient OVERFLOW answer
    if (dst == nullptr || n == 0) {
        return 0;
    }
    {
        // Already faulted: do not touch the driver again. Some drivers block
        // for the full timeout on every call against a handle whose device
        // has gone, which would make the pipeline's shutdown crawl. The source
        // loop polls faulted() and leaves; this is the belt to that braces.
        // Checked BEFORE the device lock so a faulted spin never contends it.
        std::lock_guard<std::mutex> lk(errorMutex_);
        // BOTH latches, not just faulted_. clearError() (a successful
        // start()/open() commit) clears faulted_ and deliberately cannot
        // clear deviceDead_ - so after a stop()-timeout condemned the
        // device while a healthy activate was mid-flight, faulted_ alone
        // reads false here and this gate was the one place that let the
        // "never called again" promise be broken.
        if (faulted_ || deviceDead_) { return 0; }
    }
    // The lock is held across the bounded readStream — that is the whole
    // serialisation contract (see the header): while samples are being read,
    // no control call can enter the driver, and while a control call is in
    // the driver, this thread waits here instead of entering beside it.
    // Bounded like every other entry point, but with the read contract's OWN
    // classification: contention this long means a control call (a retune, a
    // stop) is the one inside the driver right now, which is not this
    // device's fault and not an error at all - the timed-out read just
    // becomes a slightly later "nothing yet, retry" than usual. Nothing is
    // recorded and the device is not marked dead; that verdict belongs only
    // to the user's own escape paths (stop()/closeDevice()).
    //
    // restarting_ IS LOWERED BY THIS GUARD, which is declared BEFORE the lock so that it is destroyed AFTER the lock is released (review of fb3b2a89, 3.2):
    // a stop/close whose first wait ran out while the restart's last lines were still running under the lock must still see "restarting" and take its
    // second wait, or it condemns a healthy radio.
    struct RestartFlag {
        std::atomic<bool>& flag;
        bool held = false;
        ~RestartFlag() { if (held) { flag.store(false, std::memory_order_relaxed); } }
    } restartFlag{restarting_};
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        return 0;
    }
    if (link_->dev == nullptr || link_->stream == nullptr) {
        // Before open (or after a teardown that won the lock first) there is
        // nothing to wait on: return the retry signal immediately.
        return 0;
    }
    // A LATE CALL STILL IN THE DRIVER: no read beside it. Waited for for one
    // read quantum - the same bound a healthy readStream is given, so the
    // source loop is paced rather than spun - and taken here if it answers,
    // which is how a late answer reaches a radio nobody is touching.
    if (lateCallHoldsDriverLocked(kReadTimeoutUs)) {
        return 0;
    }
    // ...and an answer just taken may be a start the driver refused, which
    // latched faulted() after the pre-lock test above ran.
    if (faulted()) {
        return 0;
    }
    // CONDEMNED WHILE THIS CALL WAS QUEUED FOR THE LOCK, which the latch test
    // above cannot see: it ran before the wait, and the thread that held the
    // lock may have spent that wait abandoning a wedged driver. Every setter
    // and query in this file re-tests deviceDead() after taking the lock; this
    // was the one entry point that did not, and it relied on the null test
    // above to stand in for it - which an ABANDONED link defeats by design.
    // Its handles are frozen deliberately (a stranded worker is still reading
    // them), so they stay non-null forever, and the read would go straight
    // into a module this process has promised never to call again, on a stream
    // whose deactivate is still parked inside it. 0 is the right answer here:
    // the same "nothing, retry" the source loop already handles, and faulted()
    // - set by every path that condemns a device - is what tells it to stop.
    if (deviceDead()) {
        return 0;
    }
    // NOT ROUTED THROUGH THE VENDOR GUARD, and that is a decision rather than
    // an omission. vendor_guard.hpp states the limit of the trade in terms:
    // absorbing a fault is right for a QUERY made on the user's behalf, and it
    // "is NOT a licence to wrap the streaming path the same way - a fault in a
    // running stream means the device is gone, and the pipeline has a real
    // fault path for it". Three further reasons hold here specifically:
    // readStream runs ~10 times a second forever, so absorbing would mean
    // calling back into a torn module in a hot loop; every absorbed fault
    // writes a crash report (guard rule 2), so a faulting stream would produce
    // a report storm rather than one report; and none of the three signatures
    // uploaded from 0.62.0 is in this path - all three are control calls.
    void* buffs[1] = {dst};
    int flags = 0;
    long long timeNs = 0;
    try {
        const int ret = link_->dev->readStream(link_->stream, buffs, n, flags, timeNs,
                                               cascade::gui::usbB200ReadWaitUs(usbFrameSamples_.load(std::memory_order_relaxed), sampleRateHz_.load(std::memory_order_relaxed), kReadTimeoutUs));
        // THE COUNT IS THE MODULE'S WORD, AND IT IS BOUNDED BY OURS. The buffer
        // holds n samples and SoapySDR's contract is that the answer is at most
        // n. A module that answers more has already written past the end of
        // the caller's buffer; taking the number at face value then made it
        // worse - sanitizeNonFinite below would scan, and rewrite, elements
        // past the end, and every caller processes `got` samples out of a
        // buffer sized for n. So an over-long answer is a broken contract:
        // none of it is read or used, the device is faulted through the path
        // a driver that throws takes (the pipeline stops with the reason and
        // the radio is not read again), and 0 is returned - not n, because
        // the first n samples came from a module whose state is suspect.
        // Hardening only: nothing here claims to explain any field crash.
        if (ret > 0 && static_cast<std::size_t>(ret) > n) {
            noteRead(SOAPY_SDR_STREAM_ERROR, 0u);
            core::diagWarnf(
                "soapy: readStream returned %d samples for a request of %zu - the module wrote "
                "past the caller's buffer; the device is faulted and will not be read again",
                ret, n);
            std::lock_guard<std::mutex> lk(errorMutex_);
            lastError_ =
                "the radio's driver returned more samples than it was asked for, so its output "
                "cannot be trusted and FoxSDR stopped reading it - reconnect the radio and pick "
                "the source again, or restart FoxSDR";
            faulted_ = true;
            return 0;
        }
        noteRead(ret, ret > 0 ? static_cast<std::size_t>(ret) : 0u);
        if (ret > 0) {
            const std::size_t got = static_cast<std::size_t>(ret);
            const bool scrubbed = sanitizeNonFinite(dst, got);
            std::lock_guard<std::mutex> lk(errorMutex_);
            consecutiveErrors_ = 0;  // samples arrived: the device is alive
            resetSilenceLocked();
            if (stallRestarts_ > 0 && std::chrono::steady_clock::now() - lastStallRestartAt_ >= std::chrono::seconds(60)) { stallRestarts_ = 0; }
            if (scrubbed) {
                // Classified like an overflow: recorded so the GUI can show
                // it, and NOT counted toward the fault threshold. The device
                // answered — a block of it was unusable, which is a reason to
                // silence that block, not to stop the radio.
                rre::noteVendorCallFault(this, "soapy", "nonfinite", "the device delivered non-finite samples; that block was replaced with silence", true);
                lastError_ =
                    "device delivered non-finite samples; that block was "
                    "replaced with silence";
            }
            return got;
        }
        // A timeout is the bounded block expiring with nothing ready — the
        // contract's normal "retry" answer, not a failure. Deliberately NOT
        // recorded: an idle device would otherwise leave a permanent
        // "readStream failed" in the GUI. (A literal 0 is not a documented
        // return, but it means no samples either way, so it lands here.)
        if (ret == SOAPY_SDR_TIMEOUT || ret == 0) {
            noteNoSamplesLocked(restartFlag.held);
            return 0;
        }
        // EVERY OTHER ANSWER WITHOUT SAMPLES IS SILENCE TOO (OVERFLOW, CORRUPTION, and a hard error before it is counted into a fault): a stalled stream
        // need not answer TIMEOUT (review of fb3b2a89, 3.3).
        noteNoSamplesLocked(restartFlag.held);
        {
            std::lock_guard<std::mutex> lk(errorMutex_);
            // THE STALL DETECTOR MAY HAVE LATCHED A FAULT ON THIS VERY READ, with its own sentence ("restart FoxSDR", "power-cycle"): that sentence is the one
            // the person must see, not "readStream failed: OVERFLOW" written over it.
            if (faulted_ || deviceDead_) { return 0; }
            lastError_ = std::string("readStream failed: ") + SoapySDR::errToStr(ret);
            if (transientStreamError(ret)) {
                lastReadOverflow_ = (ret == SOAPY_SDR_OVERFLOW);   // a corruption answer is transient too, but it is not this
                consecutiveErrors_ = 0;
            } else if (++consecutiveErrors_ >= kMaxConsecutiveErrors) {
                faulted_ = true;
                rre::noteDeviceFault(this, "soapy", "reading samples", lastError_);
            }
        }
        return 0;
    } catch (const std::exception& e) {
        // A driver that THROWS out of a stream read has lost the device: this
        // is what a USB SDR being unplugged mid-capture does, and it is
        // exactly the case that used to be swallowed here. Reporting it as a
        // bare 0 made it indistinguishable from an idle radio, so the pipeline
        // retried forever and the user watched a frozen spectrum.
        noteRead(SOAPY_SDR_STREAM_ERROR, 0u);
        std::lock_guard<std::mutex> lk(errorMutex_);
        lastError_ = describe(e, "readStream failed");
        faulted_ = true;
        rre::noteDeviceFault(this, "soapy", "reading samples", lastError_);
        return 0;
    } catch (...) {
        std::lock_guard<std::mutex> lk(errorMutex_);
        lastError_ = "readStream failed: non-standard exception";
        faulted_ = true;
        rre::noteDeviceFault(this, "soapy", "reading samples", lastError_);
        return 0;
    }
}

// The tally behind streamHealthLine(), taken on every read. Classification
// follows the read loop's own: samples, the bounded block expiring (a timeout
// or a literal 0), the transient codes the loop forgives (overflow and
// corruption), and everything else - including a driver that threw - as an
// error. The gap is the longest stretch inside the window during which no
// read returned samples, measured whenever samples do arrive and again at
// the moment the line is written, so a stall still in progress is counted.
void SoapySource::noteRead(int ret, std::size_t got) {
    const auto now = std::chrono::steady_clock::now();
    if (!health_.windowOpen) {
        health_.windowOpen = true;
        health_.windowStart = now;
        health_.lastSamples = now;
    }
    ++health_.reads;
    if (ret > 0) {
        ++health_.withSamples;
        health_.samples += got;
        const auto gap = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - health_.lastSamples).count();
        if (gap > health_.longestGapMs) { health_.longestGapMs = gap; }
        health_.lastSamples = now;
    } else if (ret == SOAPY_SDR_TIMEOUT || ret == 0) {
        ++health_.timeouts;
    } else if (transientStreamError(ret)) {
        ++health_.overflows;
    } else {
        ++health_.errors;
    }
    if (now - health_.windowStart < healthWindow_) { return; }

    // ON THE MINUTE. The first line after a start is written whatever it
    // says, so a healthy radio leaves a line that proves it; after that only
    // a minute with something to report is written, because a line every
    // minute forever would bury the rest of the log.
    const bool nominal = health_.timeouts == 0 && health_.overflows == 0 &&
                         health_.errors == 0 && health_.longestGapMs < 250;
    const bool first = !healthEverWritten_;
    const bool worrying = health_.errors > 0 || health_.longestGapMs >= 1000;
    const rre::StreamTrouble trouble{std::chrono::duration<double>(now - health_.windowStart).count(), health_.samples, health_.errors, health_.overflows,
                                     health_.timeouts, static_cast<long long>(health_.longestGapMs)};
    const std::string line = streamHealthLine();
    if (line.empty()) { return; }
    if (worrying) {
        core::diagWarnf("%s", line.c_str());
        rre::noteStreamTrouble(this, "soapy", trouble);
        healthEverWritten_ = true;
    } else if (first || !nominal) {
        core::diagLogf("%s", line.c_str());
        healthEverWritten_ = true;
    }
}

std::string SoapySource::streamHealthLine() {
    if (!health_.windowOpen || health_.reads == 0) { return std::string(); }
    const auto now = std::chrono::steady_clock::now();
    // A stall still in progress at the moment of writing is part of the story.
    const auto openGap = std::chrono::duration_cast<std::chrono::milliseconds>(
                             now - health_.lastSamples).count();
    if (openGap > health_.longestGapMs) { health_.longestGapMs = openGap; }
    const auto windowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              now - health_.windowStart).count();
    char buf[192];
    std::snprintf(buf, sizeof(buf),
                  "source: stream health - reads %llu, with samples %llu, timeouts %llu, "
                  "overflows %llu, errors %llu, longest gap %lld ms, %llu samples in %lld s",
                  static_cast<unsigned long long>(health_.reads),
                  static_cast<unsigned long long>(health_.withSamples),
                  static_cast<unsigned long long>(health_.timeouts),
                  static_cast<unsigned long long>(health_.overflows),
                  static_cast<unsigned long long>(health_.errors),
                  static_cast<long long>(health_.longestGapMs),
                  static_cast<unsigned long long>(health_.samples),
                  static_cast<long long>((windowMs + 500) / 1000));
    health_ = StreamHealth{};
    return std::string(buf);
}

bool SoapySource::setSampleRateHz(double hz) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::Rate, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setSampleRateHz() called with no device open");
        return false;
    }
    if (!(hz > 0.0)) {  // negated compare so NaN also lands here
        setError("setSampleRateHz() requires a positive rate");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }

    // ALREADY THERE: nothing to do, and above all no stream restart to pay
    // for. The last readback is the device's rate (open() and every
    // successful change below store what the driver reported, not what was
    // asked), so a preset re-applied at the rate the radio is already running
    // costs no driver call at all. Within 1 Hz, because a readback is a
    // double the driver computed from its own clock division and a caller
    // hands back the integer it displayed.
    const double before = sampleRateHz_.load(std::memory_order_relaxed);
    if (before > 0.0 && std::fabs(hz - before) < 1.0) {
        return true;
    }

    // CRASH [4], the one this register did not have: signature 235E46B5D39DED8D
    // again, but from 0.88.0 and on a thread of the DRIVER'S. A NESDR SMArt v5
    // restored at 2,000,000 S/s; fourteen seconds later the ADS-B window
    // opened and applied its preset, 1090 MHz and 2,400,000 S/s - this call,
    // on a live stream. The audio ring faltered for a minute (2162 priming
    // callbacks, 64 starved), and 45 s after the change the process died in
    // ntdll's RtlEnterCriticalSection on a lock libusb had already freed,
    // called from librtlsdr's async read loop, on SoapyRTLSDR's own reader
    // thread: stack bottom ucrtbase's thread start, no cascade.exe frame
    // anywhere. The vendor guard covers a fault on a thread we made; it
    // cannot absorb one on a thread we did not, so that report was fatal.
    //
    // WHY A LIVE RATE CHANGE DOES THAT, from SoapyRTLSDR's source.
    // setSampleRate calls rtlsdr_set_sample_rate on the device WHILE its
    // rx_async_operation thread is inside rtlsdr_read_async with bulk
    // transfers in flight, and merely sets resetBuffer for the next read.
    // deactivateStream cancels the async read and JOINS that thread;
    // activateStream resets the device buffer and starts a fresh thread with
    // fresh transfers. So a rate change made BETWEEN the two lands on a
    // quiescent device with nothing in flight - which is what every RTL-SDR
    // application that survives a rate change does, and what this now does.
    //
    // All of it under the one device lock already held: the source thread's
    // next read() queues behind it, and the deactivate-set-activate sequence
    // is one transition to everything outside this call. running_ is left
    // TRUE across the quiescent window on purpose - to the pipeline the
    // stream never stopped - and is cleared only on the paths below where the
    // stream really did not come back.
    const bool wasRunning = running_.load(std::memory_order_relaxed);
    const auto t0 = std::chrono::steady_clock::now();
    if (wasRunning) {
        if (!deactivateLocked("stopping the stream for a sample-rate change")) {
            if (deviceDead()) {
                // Faulted or abandoned: the existing rules applied (the
                // device is condemned, lastError says so) and the rate was
                // never touched. The stream is gone with the device.
                running_.store(false, std::memory_order_relaxed);
                return false;
            }
            // The driver answered and said no. It has not been told a new
            // rate, and nothing here can claim to know whether its stream
            // still runs, so the honest report is the driver's own words plus
            // the state this object still holds.
            setError(std::string("sample rate not changed: ") + lastError() +
                     "; the stream is still running at " + rateWords(before));
            return false;
        }
    }

    struct Rate {
        SoapySource* self;
        double want;
        double got = 0.0;
        bool threw = false;
        std::string message;
    } r{this, hz};

    const bool completed = guardedVendorCall([&r]() noexcept {
        try {
            r.self->link_->dev->setSampleRate(SOAPY_SDR_RX, kChannel, r.want);
            // Readback, not echo: drivers coerce to the nearest supported rate
            // and the DSP chain must follow the hardware's real clock.
            r.got = r.self->link_->dev->getSampleRate(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            r.threw = true;
            r.message = describe(e, "setSampleRate failed");
        } catch (...) {
            r.threw = true;
            r.message = "setSampleRate failed: non-standard exception";
        }
    });
    if (!completed) {
        // sampleRateHz_ is NOT updated. Same reasoning as the retune below: a
        // rate we never read back is a rate we do not know, and the DSP chain
        // running at a number the hardware may not be using is worse than it
        // running at the last one that was actually confirmed. And the stream
        // stays down: a device that has just faulted is never called again,
        // so there is no reactivate to attempt.
        noteVendorFault("setting the sample rate");
        running_.store(false, std::memory_order_relaxed);
        return false;
    }
    if (r.threw) {
        // A REJECTED RATE MUST NOT SILENTLY STOP THE RADIO. SoapyRTLSDR throws
        // for a rate the dongle cannot make; the user asked for a preset, not
        // for silence, so the stream goes back up at the rate it had. Only a
        // driver that refuses that too leaves it stopped - and then the
        // message says so, because a false return alone cannot.
        if (!wasRunning) {
            setError(std::move(r.message));
            return false;
        }
        if (activateLocked("restarting the stream after a rejected sample rate")) {
            setError(r.message + "; the stream is still running at " + rateWords(before));
            return false;
        }
        running_.store(false, std::memory_order_relaxed);
        if (!deviceDead()) {
            setError(r.message + "; and the stream could not be restarted (" +
                     lastError() + ") - it is stopped");
        }
        return false;
    }
    sampleRateHz_.store(r.got, std::memory_order_relaxed);
    resetSilenceLocked();  // a new rate is a new stream: the silence count starts again
    // A restart the driver has not answered yet is PENDING (see
    // activateLocked): the stream stays running, reads answer 0 until the
    // answer is taken, and a late refusal stops it as faulted().
    bool restartPending = false;
    if (wasRunning) {
        if (!activateLocked("restarting the stream after a sample-rate change", &restartPending)) {
            // The rate DID change - the readback above is the device's clock
            // now, and sampleRateHz() has to say so or the DSP chain runs at
            // the wrong number the moment someone presses Play. The stream is
            // the casualty, and lastError names it; a condemned device has
            // already written its own message and keeps it.
            running_.store(false, std::memory_order_relaxed);
            if (!deviceDead()) {
                setError(std::string("sample rate changed to ") + rateWords(r.got) +
                         " but the stream could not be restarted (" + lastError() +
                         ") - it is stopped");
            }
            return false;
        }
    }
    // THE LINE THE FIELD REPORT WAS MISSING. Its ring showed the restore and
    // the ADS-B window opening, and then a minute of the sound path faltering
    // with nothing in between to say the radio's clock had just been changed
    // under a live stream.
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    if (wasRunning) {
        core::diagLogf("source: sample rate %.0f -> %.0f S/s (stream %s, %lld ms)", before, r.got,
                       restartPending ? "restart pending the driver's answer" : "restarted", ms);
    } else {
        core::diagLogf("source: sample rate %.0f -> %.0f S/s (stream idle)", before, r.got);
    }
    return true;
}

bool SoapySource::setCenterFrequencyHz(double hz) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::Frequency, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setCenterFrequencyHz() called with no device open");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }

    // CRASH [2] OF THE THREE, and the most frequent of them: three reports from
    // one user, RTL-SDR Blog V4, who simply changed frequency. Guarded on the
    // worker that makes the call (retuneBody).
    //
    // HANG [1] OF 0.99.56 (6F550354218029F0): an SDRplay RSP1A through
    // SoapySDRPlay3, the SDRplay API service restarted under the live stream,
    // and this call made on the GUI thread - sdrplay_api_Update, then up to 500
    // sleeps for a callback that no longer came - froze the window until the
    // driver gave up and returned. So it runs on a worker, the caller waits
    // kVendorCallWait, and an answer not back by then is LATE, not lost: the
    // device is not condemned, the next entries are refused without waiting,
    // and the readback lands in centerFrequencyHz() when it comes (LateCall).
    const auto job = makeVendorJob(link_, &retuneBody);
    if (!job) {
        setError("the retune was not attempted: out of memory");
        return false;
    }
    job->arg = hz;
    const auto issued = std::chrono::steady_clock::now();
    const JobOutcome outcome = startVendorJob(job, kVendorCallWait);
    if (outcome == JobOutcome::NotRun) {
        setError("the retune was not attempted: no thread could be started for it");
        return false;
    }
    if (outcome == JobOutcome::Pending || outcome == JobOutcome::Abandoned) {
        auto late = std::make_shared<LateCall>();
        late->job = job;
        late->kind = LateCall::Kind::Retune;
        late->what = "retuning the device";
        late->issued = issued;
        late_ = std::move(late);
        // Condemned while it waited (an escape path lost the race for the
        // lock this call holds): the call still inside is given up with it.
        if (deviceDead()) {
            giveUpLateCallLocked(/*graceRanOut=*/false);
            return false;
        }
        core::diagWarnf(
            "soapy: retuning the device not answered within %lld ms - waiting up to %lld ms in "
            "all for the driver; other changes are held until it answers",
            static_cast<long long>(kVendorCallWait.count()),
            static_cast<long long>(lateGrace_.count()));
        refuseForLateCallLocked();  // the "not answered yet" sentence
        return false;
    }
    if (outcome == JobOutcome::Faulted) {
        // centerFrequencyHz_ IS DELIBERATELY LEFT ALONE. The requested value is
        // not written in, and neither is a readback that never completed: after
        // a fault the synthesiser's real state is unknown, and the least wrong
        // number to show is the last one the hardware actually confirmed.
        // AppWindow::retuneSourceHz already reads back from the source rather
        // than trusting what it asked for (it feeds pluginRunner_.retune from
        // centerFrequencyHz()), so the whole UI keeps agreeing with itself, and
        // faulted() puts "Device stopped: ..." on screen next to it - which is
        // what stops the readout being quietly wrong.
        noteVendorFault("retuning the device");
        return false;
    }
    if (job->threw) {
        setError(std::move(job->message));
        return false;
    }
    centerFrequencyHz_.store(job->got, std::memory_order_relaxed);
    return true;
}

bool SoapySource::hasFrequencyCorrection() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return freqCorrectionSupported_;
}

bool SoapySource::setFrequencyCorrectionPpm(double ppm) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::Ppm, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setFrequencyCorrectionPpm() called with no device open");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }
    if (!hasFrequencyCorrection()) {
        setError("this radio's driver has no frequency correction of its own");
        return false;
    }

    struct Trim {
        SoapySource* self;
        double ppm;
        double centre;
        double got = 0.0;
        bool threw = false;
        std::string message;
    } t{this, ppm, centerFrequencyHz_.load(std::memory_order_relaxed)};

    const bool completed = guardedVendorCall([&t]() noexcept {
        try {
            t.self->link_->dev->setFrequencyCorrection(SOAPY_SDR_RX, kChannel, t.ppm);
            // RETUNED TO WHERE IT ALREADY IS: SoapyRTLSDR applies a new
            // correction at once, but a driver may only fold it in at its
            // next setFrequency, and a correction that waits for the user's
            // next tune is a live change that did not happen.
            if (t.centre > 0.0) {
                t.self->link_->dev->setFrequency(SOAPY_SDR_RX, kChannel, t.centre);
            }
            t.got = t.self->link_->dev->getFrequency(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            t.threw = true;
            t.message = describe(e, "setFrequencyCorrection failed");
        } catch (...) {
            t.threw = true;
            t.message = "setFrequencyCorrection failed: non-standard exception";
        }
    });
    if (!completed) {
        noteVendorFault("setting the frequency correction");
        return false;
    }
    if (t.threw) {
        setError(std::move(t.message));
        return false;
    }
    centerFrequencyHz_.store(t.got, std::memory_order_relaxed);
    return true;
}

bool SoapySource::frequencyRangeHz(double& loHz, double& hiHz) const {
    // Lock-free, like centerFrequencyHz() — this is read on the GUI thread
    // from every retune (see AppWindow::noteTuneMismatch) and must never wait
    // behind a control call or a parked read.
    const double lo = rangeLoHz_.load(std::memory_order_relaxed);
    const double hi = rangeHiHz_.load(std::memory_order_relaxed);
    if (!(hi >= lo)) { return false; }  // the "no range" sentinel (lo > hi)
    loHz = lo;
    hiHz = hi;
    return true;
}

// --- the DeviceSource accessors, all from the cache -------------------------
//
// None of these takes the device lock and none of them makes a vendor call:
// see the class comment in the header. They are what the Source panel reads
// on every frame it draws, and a per-frame draw must never be able to reach
// libusb, time out, or condemn a radio.

const char* SoapySource::driverKey() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return driverKey_.c_str();
}

std::vector<GainInfo> SoapySource::gains() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return gainInfo_;
}

double SoapySource::gainDb(const std::string& name) const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    for (std::size_t i = 0; i < gainInfo_.size() && i < gainDb_.size(); ++i) {
        if (gainInfo_[i].name == name) { return gainDb_[i]; }
    }
    return 0.0;
}

bool SoapySource::autoGainSupported() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return autoGainSupported_;
}

bool SoapySource::autoGain() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return autoGain_;
}

std::vector<std::string> SoapySource::antennas() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return antennas_;
}

std::string SoapySource::antenna() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return antenna_;
}

std::vector<double> SoapySource::supportedSampleRatesHz() const {
    std::lock_guard<std::mutex> lk(infoMutex_);
    return rates_;
}

std::vector<std::string> SoapySource::listGainNames() {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return {};
    }
    if (link_->dev == nullptr) {
        return {};  // no device, no gain stages - not an error
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return {};
    }
    if (deviceDead()) { return {}; }
    std::vector<std::string> out;
    const bool completed = guardedVendorCall([this, &out]() noexcept {
        try {
            out = link_->dev->listGains(SOAPY_SDR_RX, kChannel);
        } catch (...) {
            out.clear();
        }
    });
    if (!completed) {
        out.clear();
        noteVendorFault("listing the gain stages");
    }
    return out;
}

bool SoapySource::setGainDb(const std::string& name, double db) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::Gain, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setGainDb() called with no device open");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }

    struct Gain {
        SoapySource* self;
        const std::string* name;
        double db;
        // WHAT THE DRIVER ACTUALLY TOOK, read straight back inside the same
        // guarded body. Soapy clamps silently, and a panel that shows the
        // request rather than the readback claims a gain the radio never had -
        // the same lie the antenna combo was fixed for. Seeded with the
        // request so a driver that cannot answer getGain still leaves
        // something coherent behind.
        double readback;
        bool threw = false;
        std::string message;
    } g{this, &name, db, db};

    const bool completed = guardedVendorCall([&g]() noexcept {
        try {
            g.self->link_->dev->setGain(SOAPY_SDR_RX, kChannel, *g.name, g.db);
            try {
                g.readback = g.self->link_->dev->getGain(SOAPY_SDR_RX, kChannel, *g.name);
            } catch (...) {
                // Left at the request: an unanswerable readback must not fail
                // a set the driver accepted.
                rre::noteVendorCallFault(g.self, "soapy", "vendorcall", "the driver would not read the gain back", true);
            }
        } catch (const std::exception& e) {
            g.threw = true;
            g.message = describe(e, "setGain failed");
        } catch (...) {
            g.threw = true;
            g.message = "setGain failed: non-standard exception";
        }
    });
    if (!completed) {
        // False, and the Source panel's gain slider stops agreeing with a
        // device it can no longer reach — which is the truth.
        noteVendorFault("setting the gain");
        return false;
    }
    if (g.threw) {
        setError(std::move(g.message));
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(infoMutex_);
        for (std::size_t i = 0; i < gainInfo_.size() && i < gainDb_.size(); ++i) {
            if (gainInfo_[i].name == name) { gainDb_[i] = g.readback; }
        }
    }
    return true;
}

bool SoapySource::setAutoGain(bool on) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::AutoGain, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setAutoGain() called with no device open");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }

    struct Agc {
        SoapySource* self;
        bool on;
        bool hasMode = true;
        bool threw = false;
        std::string message;
    } a{this, on};

    const bool completed = guardedVendorCall([&a]() noexcept {
        try {
            if (!a.self->link_->dev->hasGainMode(SOAPY_SDR_RX, kChannel)) {
                a.hasMode = false;
                return;
            }
            a.self->link_->dev->setGainMode(SOAPY_SDR_RX, kChannel, a.on);
        } catch (const std::exception& e) {
            a.threw = true;
            a.message = describe(e, "setGainMode failed");
        } catch (...) {
            a.threw = true;
            a.message = "setGainMode failed: non-standard exception";
        }
    });
    if (!completed) {
        noteVendorFault("setting the gain mode");
        return false;
    }
    if (a.threw) {
        setError(std::move(a.message));
        return false;
    }
    if (!a.hasMode) {
        // Distinct from a driver fault: the hardware simply has no AGC, and
        // the GUI uses this to grey out the checkbox.
        setError("device has no automatic gain mode");
        // ...and it is recorded, because autoGainSupported() answers from
        // here: the probe at open() may say a device HAS a gain mode and this
        // call is the one that finds out otherwise. AppWindow has always used
        // the return of setAutoGain(false) as the probe; now both agree.
        {
            std::lock_guard<std::mutex> lk(infoMutex_);
            autoGainSupported_ = false;
            autoGain_ = false;
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(infoMutex_);
        autoGainSupported_ = true;
        autoGain_ = on;
    }
    return true;
}

std::vector<std::string> SoapySource::listAntennas() {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return {};
    }
    if (link_->dev == nullptr) {
        return {};  // no device, no ports - not an error
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return {};
    }
    if (deviceDead()) { return {}; }

    struct Ports {
        SoapySource* self;
        std::vector<std::string> out;
        bool threw = false;
        std::string message;
    } p{this};

    const bool completed = guardedVendorCall([&p]() noexcept {
        try {
            p.out = p.self->link_->dev->listAntennas(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            p.threw = true;
            p.message = describe(e, "listAntennas failed");
        } catch (...) {
            p.threw = true;
            p.message = "listAntennas failed: non-standard exception";
        }
    });
    if (!completed) {
        noteVendorFault("listing the antenna ports");
        return {};
    }
    if (p.threw) {
        setError(std::move(p.message));
        return {};
    }
    return std::move(p.out);
}

bool SoapySource::setAntenna(const std::string& name) {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        rre::noteControlRefused(this, "soapy", rre::Control::Antenna, "the radio's driver is busy or not answering; try again");
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setAntenna() called with no device open");
        return false;
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return false;
    }
    if (deviceDead()) { return false; }

    struct Port {
        SoapySource* self;
        const std::string* name;
        bool known = false;
        // What the driver reports AFTER the change, read back inside the same
        // guarded body so antenna() answers the hardware and not the request.
        std::string readback;
        bool threw = false;
        std::string message;
    } p{this, &name};

    const bool completed = guardedVendorCall([&p]() noexcept {
        try {
            // Checked against the driver's own list first. Soapy drivers vary
            // in what they do with an unknown antenna name - some throw, some
            // ignore it silently - and a silently ignored port change is
            // precisely the failure this whole method exists to end.
            const std::vector<std::string> avail =
                p.self->link_->dev->listAntennas(SOAPY_SDR_RX, kChannel);
            if (std::find(avail.begin(), avail.end(), *p.name) == avail.end()) {
                return;  // known stays false
            }
            p.known = true;
            p.self->link_->dev->setAntenna(SOAPY_SDR_RX, kChannel, *p.name);
            p.readback = p.self->link_->dev->getAntenna(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            p.threw = true;
            p.message = describe(e, "setAntenna failed");
        } catch (...) {
            p.threw = true;
            p.message = "setAntenna failed: non-standard exception";
        }
    });
    if (!completed) {
        noteVendorFault("selecting the antenna port");
        return false;
    }
    if (p.threw) {
        setError(std::move(p.message));
        return false;
    }
    if (!p.known) {
        setError("device has no RX antenna called \"" + name + "\"");
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(infoMutex_);
        antenna_ = p.readback.empty() ? name : p.readback;
    }
    return true;
}

std::string SoapySource::antennaReadback() {
    // Bounded, soft-failure - see start() above.
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return {};
    }
    if (link_->dev == nullptr) {
        return {};
    }
    // A LATE CALL IS OUT (see LateCall): nothing else enters the driver
    // beside it, and the refusal costs no wait.
    if (lateCallHoldsDriverLocked(0)) {
        refuseForLateCallLocked();
        return {};
    }
    if (deviceDead()) { return {}; }

    struct Which {
        SoapySource* self;
        std::string out;
        bool threw = false;
        std::string message;
    } w{this};

    const bool completed = guardedVendorCall([&w]() noexcept {
        try {
            w.out = w.self->link_->dev->getAntenna(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            w.threw = true;
            w.message = describe(e, "getAntenna failed");
        } catch (...) {
            w.threw = true;
            w.message = "getAntenna failed: non-standard exception";
        }
    });
    if (!completed) {
        noteVendorFault("reading the antenna port");
        return {};
    }
    if (w.threw) {
        setError(std::move(w.message));
        return {};
    }
    {
        std::lock_guard<std::mutex> lk(infoMutex_);
        antenna_ = w.out;
    }
    return std::move(w.out);
}

// ============================================================================
// THE DRIVER'S OWN BANDWIDTH AND SETTINGS (screen lane S5b, rows G1-15a/b)
// ============================================================================
namespace {
// Text from a driver is shown on the screen and carried in facts: no control characters, no longer than a line.
std::string tidyDriverText(std::string s, std::size_t maxLen = 160) {
    for (char& c : s) {
        if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) { c = ' '; }
    }
    if (s.size() > maxLen) { s.resize(maxLen); }
    return s;
}
}  // namespace

SoapySource::BandwidthInfo SoapySource::bandwidthInfo() {
    BandwidthInfo out;
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return out;
    }
    if (link_->dev == nullptr) { return out; }   // no device: nothing to report, not an error
    if (lateCallHoldsDriverLocked(0)) { refuseForLateCallLocked(); return out; }
    if (deviceDead()) { return out; }

    struct Job {
        SoapySource* self;
        BandwidthInfo info;
        bool threw = false;
        std::string message;
    } j{this};
    const bool completed = guardedVendorCall([&j]() noexcept {
        try {
            const std::vector<SoapySDR::Range> ranges = j.self->link_->dev->getBandwidthRange(SOAPY_SDR_RX, kChannel);
            bool first = true;
            for (const SoapySDR::Range& r : ranges) {
                if (!(r.maximum() > 0.0) || !std::isfinite(r.minimum()) || !std::isfinite(r.maximum())) { continue; }
                j.info.loHz = first ? r.minimum() : std::min(j.info.loHz, r.minimum());
                j.info.hiHz = first ? r.maximum() : std::max(j.info.hiHz, r.maximum());
                first = false;
            }
            j.info.supported = !first;
            if (j.info.supported) { j.info.currentHz = j.self->link_->dev->getBandwidth(SOAPY_SDR_RX, kChannel); }
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "reading the bandwidth failed");
        } catch (...) {
            j.threw = true;
            j.message = "reading the bandwidth failed: non-standard exception";
        }
    });
    if (!completed) { noteVendorFault("reading the bandwidth"); return BandwidthInfo{}; }
    if (j.threw) { rre::noteVendorCallFault(this, "soapy", "vendorcall", j.message); setError(std::move(j.message)); return BandwidthInfo{}; }
    return j.info;
}

bool SoapySource::setBandwidthHz(double hz, double* appliedHz) {
    if (!(hz > 0.0) || !std::isfinite(hz)) {
        setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Bandwidth, "the bandwidth must be a positive number of Hz", /*userRange=*/true));
        return false;
    }
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("setBandwidthHz() called with no device open");
        return false;
    }
    if (lateCallHoldsDriverLocked(0)) { refuseForLateCallLocked(); return false; }
    if (deviceDead()) { return false; }

    struct Job {
        SoapySource* self;
        double hz;
        double readback = 0.0;
        bool supported = true, inRange = true;
        double lo = 0.0, hi = 0.0;
        bool threw = false;
        std::string message;
    } j{this, hz};
    const bool completed = guardedVendorCall([&j]() noexcept {
        try {
            const std::vector<SoapySDR::Range> ranges = j.self->link_->dev->getBandwidthRange(SOAPY_SDR_RX, kChannel);
            bool any = false;
            bool within = false;
            for (const SoapySDR::Range& r : ranges) {
                if (!(r.maximum() > 0.0)) { continue; }
                j.lo = any ? std::min(j.lo, r.minimum()) : r.minimum();
                j.hi = any ? std::max(j.hi, r.maximum()) : r.maximum();
                any = true;
                if (j.hz >= r.minimum() && j.hz <= r.maximum()) { within = true; }
            }
            j.supported = any;
            j.inRange = within;
            if (!any || !within) { return; }
            j.self->link_->dev->setBandwidth(SOAPY_SDR_RX, kChannel, j.hz);
            j.readback = j.self->link_->dev->getBandwidth(SOAPY_SDR_RX, kChannel);
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "setBandwidth failed");
        } catch (...) {
            j.threw = true;
            j.message = "setBandwidth failed: non-standard exception";
        }
    });
    if (!completed) { noteVendorFault("setting the bandwidth"); return false; }
    if (j.threw) { setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Bandwidth, std::move(j.message))); return false; }
    if (!j.supported) { setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Bandwidth, "this driver has no bandwidth setting")); return false; }
    if (!j.inRange) {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "the driver accepts bandwidths from %.0f to %.0f Hz", j.lo, j.hi);
        setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Bandwidth, buf, /*userRange=*/true));
        return false;
    }
    if (appliedHz != nullptr) { *appliedHz = j.readback; }
    return true;
}

std::vector<SoapySource::SettingInfo> SoapySource::listSettings() {
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return {};
    }
    if (link_->dev == nullptr) { return {}; }   // no device, no settings - not an error
    if (lateCallHoldsDriverLocked(0)) { refuseForLateCallLocked(); return {}; }
    if (deviceDead()) { return {}; }

    struct Job {
        SoapySource* self;
        std::vector<SettingInfo> out;
        bool threw = false;
        std::string message;
    } j{this};
    const bool completed = guardedVendorCall([&j]() noexcept {
        try {
            const SoapySDR::ArgInfoList infos = j.self->link_->dev->getSettingInfo();
            for (const SoapySDR::ArgInfo& a : infos) {
                if (j.out.size() >= 64 || a.key.empty() || a.key.size() > 100) { continue; }
                SettingInfo s;
                s.key = tidyDriverText(a.key, 100);
                s.name = tidyDriverText(a.name.empty() ? a.key : a.name, 100);
                s.description = tidyDriverText(a.description, 200);
                s.units = tidyDriverText(a.units, 20);
                s.defaultValue = tidyDriverText(a.value, 100);
                switch (a.type) {
                    case SoapySDR::ArgInfo::BOOL: s.type = SettingType::Bool; break;
                    case SoapySDR::ArgInfo::INT: s.type = SettingType::Int; break;
                    case SoapySDR::ArgInfo::FLOAT: s.type = SettingType::Float; break;
                    default: s.type = SettingType::String; break;
                }
                if (a.range.maximum() > a.range.minimum() && std::isfinite(a.range.minimum()) && std::isfinite(a.range.maximum())) {
                    s.hasRange = true;
                    s.lo = a.range.minimum();
                    s.hi = a.range.maximum();
                }
                for (std::size_t i = 0; i < a.options.size() && i < 32; ++i) {
                    s.options.push_back(tidyDriverText(a.options[i], 60));
                    s.optionNames.push_back(tidyDriverText(i < a.optionNames.size() ? a.optionNames[i] : a.options[i], 60));
                }
                try {
                    s.value = tidyDriverText(j.self->link_->dev->readSetting(a.key), 100);
                } catch (...) {
                    s.value = s.defaultValue;   // a setting that cannot be read back shows the driver's own default
                }
                j.out.push_back(std::move(s));
            }
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "getSettingInfo failed");
        } catch (...) {
            j.threw = true;
            j.message = "getSettingInfo failed: non-standard exception";
        }
    });
    if (!completed) { noteVendorFault("listing the driver settings"); return {}; }
    if (j.threw) { rre::noteVendorCallFault(this, "soapy", "vendorcall", j.message); setError(std::move(j.message)); return {}; }
    return std::move(j.out);
}

bool SoapySource::writeSetting(const std::string& key, const std::string& value, std::string* readback) {
    std::unique_lock<std::timed_mutex> devLk(link_->mutex, kControlLockWait);
    if (!devLk.owns_lock()) {
        setError("the radio's driver is busy or not answering; try again");
        return false;
    }
    if (link_->dev == nullptr) {
        setError("writeSetting() called with no device open");
        return false;
    }
    if (lateCallHoldsDriverLocked(0)) { refuseForLateCallLocked(); return false; }
    if (deviceDead()) { return false; }

    struct Job {
        SoapySource* self;
        const std::string* key;
        const std::string* value;
        bool known = false;
        std::string refusal;   // our own judgement of the value against the driver's type, range and options
        std::string readback;
        bool threw = false;
        std::string message;
    } j{this, &key, &value};
    const bool completed = guardedVendorCall([&j]() noexcept {
        try {
            const SoapySDR::ArgInfoList infos = j.self->link_->dev->getSettingInfo();
            const SoapySDR::ArgInfo* hit = nullptr;
            for (const SoapySDR::ArgInfo& a : infos) {
                if (a.key == *j.key) { hit = &a; break; }
            }
            if (hit == nullptr) { return; }
            j.known = true;
            const std::string& v = *j.value;
            if (!hit->options.empty()) {
                if (std::find(hit->options.begin(), hit->options.end(), v) == hit->options.end()) {
                    j.refusal = "that is not one of the values the driver accepts for this setting";
                    return;
                }
            } else if (hit->type == SoapySDR::ArgInfo::BOOL) {
                if (v != "true" && v != "false") { j.refusal = "this setting is on or off"; return; }
            } else if (hit->type == SoapySDR::ArgInfo::INT || hit->type == SoapySDR::ArgInfo::FLOAT) {
                char* end = nullptr;
                const double d = std::strtod(v.c_str(), &end);
                if (v.empty() || end == v.c_str() || *end != '\0' || !std::isfinite(d)) { j.refusal = "this setting is a number"; return; }
                if (hit->type == SoapySDR::ArgInfo::INT && d != std::floor(d)) { j.refusal = "this setting is a whole number"; return; }
                if (hit->range.maximum() > hit->range.minimum() && (d < hit->range.minimum() || d > hit->range.maximum())) {
                    char buf[120];
                    std::snprintf(buf, sizeof(buf), "the driver accepts %g to %g for this setting", hit->range.minimum(), hit->range.maximum());
                    j.refusal = buf;
                    return;
                }
            }
            j.self->link_->dev->writeSetting(*j.key, v);
            j.readback = j.self->link_->dev->readSetting(*j.key);
        } catch (const std::exception& e) {
            j.threw = true;
            j.message = describe(e, "writeSetting failed");
        } catch (...) {
            j.threw = true;
            j.message = "writeSetting failed: non-standard exception";
        }
    });
    if (!completed) { noteVendorFault("writing a driver setting"); return false; }
    if (j.threw) { setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Other, std::move(j.message))); return false; }
    if (!j.known) { setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Other, "the driver has no setting called \"" + tidyDriverText(key, 60) + "\"", /*userRange=*/true)); return false; }
    if (!j.refusal.empty()) { setError(rre::noteControlRefusedText(this, "soapy", rre::Control::Other, j.refusal)); return false; }
    if (readback != nullptr) { *readback = tidyDriverText(j.readback, 100); }
    return true;
}

void SoapySource::setUsbSerialListerForTest(UsbSerialLister lister) {
    std::lock_guard<std::mutex> lk(g_usbListerMutex);
    g_usbListerForTest = std::move(lister);
}

void SoapySource::setUsbLookupWaitForTest(std::chrono::milliseconds wait) {
    std::lock_guard<std::mutex> lk(g_usbListerMutex);
    g_usbLookupWait = wait;
}

}  // namespace cascade::source
