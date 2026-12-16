// Real-hardware IQ source through SoapySDR: any vendor whose module is
// installed at runtime (SoapyUHD for the B200, SoapyRTLSDR, ...) appears
// here without cascade linking a single GPL driver — that runtime-module
// indirection is what keeps this tree MIT (see PLAN.md legal ground rules).
//
// A machine with the core SoapySDR library but ZERO vendor modules (this
// vcpkg tree, most CI boxes) is a fully supported configuration: enumerate()
// returns an empty list and open() fails gracefully with a reason. Nothing
// in this class treats "no hardware" as an error to crash over.
//
// Threading: ONE THREAD IN THE VENDOR STACK, EVER. Every call that enters the
// driver — open/closeDevice, start/stop, read(), every setter and query —
// takes devMutex_ for the duration of the driver call, so a GUI-thread retune
// can never run concurrently with the source thread parked inside
// readStream(), and teardown can never overlap either. This replaced the old
// contract ("setters are control-thread calls; read() runs on the source
// thread; members plain, not atomic, on purpose"), which sent two threads
// into the vendor module at once by design: SoapySDR makes no cross-thread
// guarantee for a device (its own setupStream doc: "The returned stream is
// not required to have internal locking, and may not be used concurrently
// from multiple threads"), UHD merely happened to survive it, and the three
// 0.62.0 field crashes were adjudicated to a libusb-state use-after-free
// consumed by exactly these unserialised control calls.
//
// What that costs: a control call can wait behind one bounded readStream(),
// so the read timeout is 20 ms (kReadTimeoutUs) — under a healthy driver a
// setter waits at most one read quantum. stop() no longer interrupts a
// parked read cross-thread (the SoapySDR stream contract forbids that
// concurrent use anyway); it waits the same bounded quantum, then
// deactivates with the stream unowned.
//
// EVERY devMutex_ ACQUISITION IS ITSELF BOUNDED (kControlLockWait, 1.5 s),
// not only stop()'s. kReadTimeoutUs is the bound the DRIVER promises, not one
// this code can enforce — field report 4214EAE4 proved a vendor readStream
// can simply ignore it and freeze every waiter forever, and a hang on the GUI
// thread is worse than a crash, because the user cannot even restart from it.
//
// BOUNDING THE LOCK IS ONLY HALF OF IT, and the missing half was a second
// field freeze on 0.70.0. Winning the lock and then calling a driver that
// never returns freezes the interface exactly as thoroughly as losing it: the
// symbolised report resolves to the one _Thrd_join call site in
// rtlsdrSupport.dll, inside SoapyRTLSDR::deactivateStream, which does
// rtlsdr_cancel_async and then joins its own async RX thread — a join that
// never came back, on the GUI thread, out of stopLocked(). So the VENDOR CALL
// on each escape path is bounded too, not just the wait for the lock: the
// calls in stopLocked() (deactivateStream) and teardownLocked() (closeStream,
// unmake) run on a worker that can be abandoned, and the caller waits
// kVendorCallWait for it. On a timeout the device is condemned exactly as a
// lock timeout condemns it, with the same words, and the call is left running.
// See DeviceLink below for what makes leaving it running safe.
//
// The verdict on losing the LOCK race differs by what the call is FOR, not
// just by whether it timed out: read() treats it as an ordinary retry (the source
// thread is not the injured party), a setter/query reports a soft failure
// without touching the device's health (it can lose this race against a
// perfectly healthy slow open()), and only the user's own escape paths —
// stop() and closeDevice() — condemn the device as dead. See the .cpp for the
// per-site reasoning; open()'s own timeout is the odd one out, since there it
// is the PREVIOUS device's driver holding the lock and this call never
// touched anything of its own to clean up.
//
// Lock-free mirrors: running_/sampleRateHz_/centerFrequencyHz_ are atomics
// and isOpen() reads an atomic mirror, so the per-frame GUI readouts never
// block behind a read in flight. Lock order is devMutex_ -> errorMutex_,
// never the reverse; no lock is ever taken inside a structured-exception
// guarded body (a fault would abandon it).
//
// The ERROR SLOT keeps its own lock: read() records failures from the source
// thread at the same time as the GUI reads lastError() and the source loop
// polls faulted() — a std::string written on one thread and read on another
// is UB, not a stale value. Those members (lastError_, faulted_, deviceDead_,
// consecutiveErrors_, and now name_) live under errorMutex_ and are reached
// only through setError/clearError/lastError/faulted/deviceDead/name.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "core/device_scan_plan.hpp"   // UsbVidPidSerial: the shape of the bus listing the typeless-uhd-row rule reads
#include "source/soapy_modules.hpp"

#include "source/device_source.hpp"
#include "source/iq_source.hpp"

// Forward declarations instead of <SoapySDR/Device.hpp>: the GUI includes
// this header for the Source menu, and it must not inherit the whole Soapy
// API surface (or its Config.h macros) just to name a device pointer.
namespace SoapySDR {
class Device;
class Stream;
}  // namespace SoapySDR

namespace cascade::source {

// One enumerated device, as the Source menu wants it: a human label to show
// and the exact kwargs markup string that reopens that same device later.
struct SoapyDeviceInfo {
    std::string label;  // e.g. "B200 mini", falls back to the driver key
    std::string args;   // "driver=uhd, serial=..." — feed straight to open()
};

// Self-paced hardware source (selfPaced() == true): samples arrive at the
// device's own rate, so read() blocks up to ~20 ms and returns 0 as the
// "nothing yet, retry" signal the IqSource contract defines.
// IT IMPLEMENTS DeviceSource, and that is the whole reason the Source panel
// can be written once. Everything the panel asks a radio - its gains and
// their ranges, its antennas, the rates it supports, whether it is dead -
// this class already answered; DeviceSource just names the same questions in
// a form a NATIVE driver (RtlSdrSource, HackRfSource) can answer too, so an
// RTL-SDR opened natively and one opened through a vendor module look
// identical on screen. Nothing was taken away to do it: every pre-existing
// method is still here, and the Soapy-only ones (enumerate, moduleSearchPaths,
// anyDeviceOpen, deadReason) are still reached through the concrete type.
//
// WHY THE DeviceSource ACCESSORS READ A CACHE RATHER THAN THE DRIVER. They
// are const and the GUI calls them every frame. A vendor call from a const
// getter would need the device lock, could time out, could fault, and would
// have nowhere to record any of that - so gains(), antennas(), antenna(),
// gainDb(), autoGain() and supportedSampleRatesHz() answer from values
// interrogated once at open() and updated by the setters from the driver's
// own READBACK. The panel therefore still never shows a value the hardware
// did not confirm, which is the promise the antenna combo has kept since it
// was added, and no per-frame draw can reach libusb.
class SoapySource : public DeviceSource {
public:
    SoapySource() = default;
    ~SoapySource() override;

    // Owns a raw device handle from Device::make(); copying would double-
    // unmake it, so ownership is unique and non-transferable.
    SoapySource(const SoapySource&) = delete;
    SoapySource& operator=(const SoapySource&) = delete;

    // Lists every device the installed runtime modules can see. Never
    // throws: with no modules (or a module that fails to probe) the result
    // is simply empty — that is the normal moduleless-machine answer, not
    // an error.
    //
    // RUNS IN A CHILD PROCESS. The vendor walk loads every SDR driver on the
    // machine and lets each one scan the USB bus, and on this bench that
    // faults about once in twenty scans (0xC0000005 inside libusb, on a
    // thread UHD spawns for itself — which no in-process guard can catch;
    // proved, see source/vendor_guard.hpp). Isolating it is the only thing
    // that works: the child dies, the parent reads an empty list and logs the
    // exit code, and the session survives. source/soapy_enum_proc.hpp has the
    // outcomes, the timeout and the retry; call enumerateIsolated() directly
    // if you need to tell "no devices" from "the probe died".
    static std::vector<SoapyDeviceInfo> enumerate();
    // The same scan with these drivers left out, which is safe to run while a
    // radio of theirs is open (2026-09-23) - see EnumOptions::skipDrivers and
    // core/device_scan_plan.hpp. Empty is exactly enumerate().
    //
    // `absentDrivers` are left out because nothing of theirs can be here
    // (EnumOptions::absentDrivers, 2026-09-25: UHD with no USRP on the USB
    // bus); unlike skipDrivers they do not turn the scan into a walk beside
    // an open radio.
    static std::vector<SoapyDeviceInfo> enumerate(const std::vector<std::string>& skipDrivers,
                                                  const std::vector<std::string>& absentDrivers =
                                                      std::vector<std::string>());

    // The walk itself, in THIS process, under the structured-exception guard
    // (source/vendor_guard.hpp). This is what the child process runs, and what
    // enumerate() falls back to when no child can be started at all.
    //
    // Not for general use: it carries the crash exposure described above. It
    // is public because the child helper is a separate translation unit, and
    // named so that a call site reads as the deliberate choice it has to be.
    static std::vector<SoapyDeviceInfo> enumerateInProcess();

    // THE SAME WALK, RESTRICTED TO ONE DRIVER, which is how a machine with one
    // faulting driver still gets a device list. Field report 650B88A1 (0.99.6,
    // and 0.96.3 before it): a libusb-based module faulted on every probe, so
    // every whole-bus child died and the user was told they had no radio at
    // all. Asking each driver in its own child costs one process per driver on
    // that machine and nothing on every other one, because it only runs after
    // the whole-bus probe has died - see source/soapy_enum_proc.hpp.
    //
    // `driver` is a name from driverNames(). Empty means the unrestricted walk.
    // The one driver's find function is asked with EMPTY kwargs, exactly as
    // the unrestricted walk asks it, so a driver lists the same devices either
    // way - never "driver=<name>", which some modules (SoapyRedPitaya) answer
    // by echoing an unprobed row back (hang report 40002A91C26F3C07).
    static std::vector<SoapyDeviceInfo> enumerateInProcess(const std::string& driver);

    // THE CHILD'S WHOLE-BUS WALK (0.99.33). It differs from the one above in
    // two ways and no others. It leaves the `skip` drivers out (case ignored),
    // which SoapySDR::Device::enumerate() cannot do - it asks every driver or
    // exactly one. And it calls onProbe(true, name) as each driver's probe
    // begins and onProbe(false, name) as it ends, so that the parent can say
    // which probes were still running if this process dies (field report
    // 91965660116CF497, where it could say nothing). Every find function still
    // runs AT ONCE on a thread of its own, exactly as SoapySDR's walk does
    // (Factory.cpp: std::launch::async per driver), so the scan takes as long
    // as it always did. `onProbe` is called from those threads concurrently.
    static std::vector<SoapyDeviceInfo> enumerateInProcessEach(
        const std::vector<std::string>& skip,
        const std::function<void(bool begin, const std::string& driver)>& onProbe);

    // CALLED ONCE THE VENDOR MODULES ARE MAPPED, before any find function
    // runs, by both walks above (enumerateInProcess with or without a driver,
    // and enumerateInProcessEach). Set only by the enumeration child
    // (source/soapy_enum_proc.cpp, runEnumerateHelper), which refreshes its
    // crash handler's module table there: a table snapshotted when the
    // handler was armed cannot name a vendor module or its libusb, so the
    // child's own report of a probe fault said "?" and a raw address
    // (2026-10-01, the 650B88A1735695DB group). Null - the default, and
    // always in the application - does nothing.
    static void setModulesLoadedHook(void (*hook)());

    // UNLOADS, FROM THIS PROCESS, ONLY THE VENDOR MODULES THAT REGISTERED one
    // of `drivers` (SoapySDR::getLoaderResult names each module's
    // registrations), so that what they do on unload runs: their static
    // destructors and DLL_PROCESS_DETACH. Called by the enumeration child
    // alone (endEnumerateHelperProcess), which otherwise ends WITHOUT
    // detaching any module - see that function for why. Runs on a worker
    // under the vendor guard and is waited for at most `wait`; a module that
    // faults or hangs in its unload is left to it, and the caller ends the
    // process regardless. Returns the module paths unloaded.
    static std::vector<std::string> unloadModulesRegistering(
        const std::vector<std::string>& drivers, std::chrono::milliseconds wait);

    // The driver names this machine has modules for, loaded but not probed:
    // listing them touches each module's registration, never its find
    // function, which is where the faults in the field reports live. Empty
    // when the runtime is missing or the load itself faulted.
    static std::vector<std::string> driverNames();

    // False when SoapySDR.dll cannot be loaded (missing or broken install).
    // The DLL is delay-loaded, so the app runs fine without it — only
    // hardware sources are unavailable. Every Soapy entry point checks this
    // first so a missing runtime yields a message, never a crash.
    static bool runtimeAvailable();

    // Diagnostics for the "no devices found" case, which used to say nothing
    // at all. A user whose radio is missing needs to know WHERE the
    // application looked and WHAT it loaded; without that, "no devices" is
    // indistinguishable from a broken application, and for one release it
    // genuinely was one.
    //
    // All three are safe with no runtime present: they return empty.
    static std::vector<std::string> moduleSearchPaths();
    static std::vector<std::string> loadedModules();
    static std::vector<VendorRoot> vendorInstalls();

    // Opens the device described by a SoapySDR kwargs markup string (the
    // .args of an enumerate() entry, or hand-written like "driver=rtlsdr")
    // and sets up its RX CF32 stream on channel 0. Any previously open
    // device is torn down first, so reopen is safe. False + lastError() on
    // any failure; no partial state survives a failed open.
    bool open(const std::string& args) override;

    // Full teardown: deactivate, close stream, release the device handle.
    // Idempotent and safe on a never-opened instance. lastError() is left
    // untouched so a failure reason survives the cleanup that follows it.
    void closeDevice() override;

    // Atomic mirror of "dev_ != nullptr", so per-frame GUI checks never block
    // behind a driver call holding devMutex_.
    bool isOpen() const override { return openMirror_.load(std::memory_order_relaxed); }

    // The driver key this device was made with, as the kwargs said it
    // ("rtlsdr", "uhd", "hackrf"), lower-cased; "soapy" when the args named
    // no driver at all. Read out of the ARGS rather than asked of the device
    // because the Source section wants it to decide things about a device it
    // may not have opened yet - whether a saved Soapy radio has a native
    // driver that could take it over (gui::preferNativeFor) - and because a
    // dead device cannot be asked anything.
    const char* driverKey() const override;
    // A USRP B2xx through UHD (B200, B210, B200mini, B205mini: all USB) is the one device here whose unit has been measured on the radio.
    RateSupply rateSupply() const override { return usbB2xx_.load(std::memory_order_relaxed) ? RateSupply::UsbRadio : RateSupply::Radio; }

    // True while ANY SoapySource in this process holds an open device. The
    // in-process enumeration fallback checks this and refuses to run: walking
    // vendor find() routines opens and closes the very dongle a stream may be
    // using, through the same in-process libusb whose corrupted lock state the
    // 0.62.0 field crashes fingerprinted. The child-process scan is unaffected
    // (a fresh process never has a device open).
    //
    // A DEVICE THIS PROCESS DELIBERATELY NEVER RELEASED KEEPS THIS TRUE FOR
    // THE LIFE OF THE PROCESS, and that is the point rather than a leak in the
    // bookkeeping. The dead-device policy (see the .cpp) drops a faulted or
    // wedged device's handle WITHOUT closeStream or unmake, so the module
    // still owns that radio - and in the wedged case one of our own threads is
    // still executing inside it. Those are precisely the conditions under
    // which a vendor walk must not run, so the count follows the RADIO and not
    // this object's state: it goes down only when a device was actually
    // unmade. The user is told the same thing in words ("restart FoxSDR to use
    // this radio again"); this is that promise expressed as state.
    static bool anyDeviceOpen();

    // The number behind anyDeviceOpen(), exposed for the same reason
    // driverCallsAbandoned() is: a boolean cannot tell "the radio this test
    // abandoned is still held" from "some other device happens to be open", so
    // a test asserting the count did not lie would pass against the bug it
    // names. This is a delta a test can pin.
    static int openDeviceCount();

    // --- gain hooks for the Source panel (GUI wires these later) ----------
    // All are safe with no device open: empty list / false, never a throw.

    // Names of the device's RX amplification stages, RF-first (Soapy's
    // documented ordering), e.g. {"PGA"} on a B200.
    std::vector<std::string> listGainNames();

    // The same stages WITH THE RANGE THE DRIVER WILL ACCEPT, from
    // getGainRange, interrogated once at open (see the class comment for why
    // this is a cache). Empty with no device.
    //
    // WHAT THIS FIXED, because it is not cosmetic: the Source panel drew every
    // gain slider 0..60 dB for every device on every driver, which is right
    // for nothing. A B200's PGA spans 0..76 dB, so the top 16 dB of the radio
    // was unreachable from the panel; an RTL-SDR's VGA starts at -4.7 dB, so
    // the bottom of its range was unreachable too. SoapySDR clamps what it is
    // given, which is exactly why nothing ever complained.
    std::vector<GainInfo> gains() const override;

    // Sets one named gain element in dB. False if there is no device, the
    // name is unknown, or the driver refused the value. On success the
    // driver's own getGain readback is cached, so gainDb() reports what the
    // hardware took rather than what it was asked for.
    bool setGainDb(const std::string& name, double db) override;

    // The cached readback for one stage; 0.0 for an unknown name or no
    // device. See the class comment for why this does not ask the driver.
    double gainDb(const std::string& name) const override;

    // Whether the device has a hardware gain mode at all (Soapy's
    // hasGainMode), probed once at open. This is what greys the checkbox.
    bool autoGainSupported() const override;

    // Hardware AGC on/off. False when there is no device or the driver has
    // no gain mode (hasGainMode() false) — the GUI greys the checkbox then.
    bool setAutoGain(bool on) override;

    // The mode last SET successfully; false before any device is open.
    bool autoGain() const override;

    // The device's RX antenna ports, e.g. {"TX/RX", "RX2"} on a B200.
    //
    // This exists because its absence was a silent, complete failure. With no
    // way to choose a port the driver's default is used, which on a USRP B200
    // is RX2 — and an antenna connected to TX/RX then delivers nothing but
    // noise. Measured on this hardware at 1090 MHz: TX/RX gave 37 dB
    // peak-to-noise and decoded aircraft, RX2 gave 21 dB and decoded almost
    // nothing. Samples flow either way, the spectrum looks alive either way,
    // and there was no control and no readout to reveal which port was in use.
    std::vector<std::string> listAntennas();

    // The same list through the DeviceSource interface, from the cache filled
    // at open. Empty with no device, which is not an error.
    std::vector<std::string> antennas() const override;

    // Selects an RX antenna by name. False if there is no device, the name is
    // not one the driver lists, or it refused. On success the driver's own
    // getAntenna readback is cached (see antenna()).
    bool setAntenna(const std::string& name) override;

    // The port currently selected, as the DRIVER reported it - never a copy
    // of what was requested. Empty string when nothing is open. This is the
    // CACHED readback (see the class comment); antennaReadback() below asks
    // the device again.
    std::string antenna() const override;

    // Asks the driver, now, and refreshes the cache. The live call the cached
    // antenna() used to be: kept because open() and setAntenna() need it, and
    // because "ask the radio again" is a real thing to want - but it is a
    // vendor call and must not be made from a draw.
    std::string antennaReadback();

    // THE DRIVER'S OWN BANDWIDTH AND SETTINGS (screen lane S5b, rows G1-15a and G1-15b). Everything is asked of the driver, never assumed: a driver with no
    // bandwidth control reports supported == false, and the settings list is whatever the driver's getSettingInfo returns (none for many). All of it runs under
    // the device lock, bounded and guarded like the antenna calls, and fails soft: false (or an empty list) with lastError() worded for the person.
    struct BandwidthInfo {
        bool supported = false;   // the driver lists at least one RX bandwidth range
        double currentHz = 0.0;   // the driver's own getBandwidth readback
        double loHz = 0.0;        // the smallest and the largest bandwidth any range of the driver allows
        double hiHz = 0.0;
    };
    enum class SettingType { Bool, Int, Float, String };
    struct SettingInfo {
        std::string key, name, description, units, value, defaultValue;
        SettingType type = SettingType::String;
        bool hasRange = false;
        double lo = 0.0, hi = 0.0;
        std::vector<std::string> options, optionNames;   // when the driver lists the values it accepts
    };
    BandwidthInfo bandwidthInfo();
    // Sets the RX bandwidth (hz > 0, finite, inside a range the driver lists) and reads it back; `appliedHz` (if given) gets what the driver says it now has.
    bool setBandwidthHz(double hz, double* appliedHz = nullptr);
    std::vector<SettingInfo> listSettings();
    // Writes one driver setting. The key must be one the driver lists and the value must fit the driver's own type, range and options (judged here, before the driver is called, so a refusal is worded);
    // the driver's own refusal (an exception) is returned as lastError(). `readback` (if given) gets the driver's readSetting after the write.
    bool writeSetting(const std::string& key, const std::string& value, std::string* readback = nullptr);

    // The rates the panel offers. listSampleRates from the driver, ascending,
    // interrogated at open; when the driver answers none (it advertises a
    // continuous range instead, as UHD does) this falls back to the 1/2/4/8
    // MS/s list the Rate combo has always shown, so the panel is never empty.
    std::vector<double> supportedSampleRatesHz() const override;

    // --- IqSource --------------------------------------------------------

    // Activates the RX stream. False without an open device (that is the
    // documented before-open no-op: no crash, lastError() explains).
    // Idempotent while running.
    bool start() override;

    // Deactivates the stream; idempotent, safe before open. The stream and
    // device stay set up, so start() again is cheap (no retune glitch).
    void stop() override;

    bool running() const override { return running_.load(std::memory_order_relaxed); }

    // Hardware delivers on its own clock; the pipeline loop must not pace
    // this source (IqSource pacing contract).
    bool selfPaced() const override { return true; }

    // Actual device readback captured after open/setSampleRateHz — the
    // driver may coerce a requested rate, and the DSP chain must run at the
    // rate the hardware really uses, not the one that was asked for.
    // 0.0 until a device is open.
    double sampleRateHz() const override { return sampleRateHz_.load(std::memory_order_relaxed); }

    // Forwards to the device, then re-reads the ACTUAL rate into
    // sampleRateHz(). False (with lastError) if there is no device, the
    // rate is not positive, or the driver refused it.
    //
    // ON A RUNNING STREAM THE CHANGE IS MADE ON A QUIESCENT DEVICE: the
    // stream is deactivated, the rate set, and the stream activated again,
    // all under the one device lock, and running() reads true throughout on
    // the success path. That is what every RTL-SDR application that does not
    // crash on a rate change does, and it is how the ADS-B preset (2.4 MS/s
    // onto a radio streaming at 2 MS/s) stopped killing the process on the
    // driver's own reader thread - see the .cpp for the field report. A rate
    // the driver rejects leaves the stream running at the old rate; only a
    // driver that also refuses to reactivate leaves it stopped, and
    // lastError() says which. Already at that rate (within 1 Hz of the last
    // readback): true, and the driver is not touched at all.
    bool setSampleRateHz(double hz) override;

    // Same actual-readback scheme as the sample rate. 0.0 until open.
    double centerFrequencyHz() const override {
        return centerFrequencyHz_.load(std::memory_order_relaxed);
    }
    // THE RETUNE AND THE STREAM START ARE LATE-CAPABLE (0.99.59, hang reports
    // 6F550354218029F0 and 9B804643C56308CF). Both run on a worker and the
    // caller waits kVendorCallWait. A driver that has not answered by then is
    // NOT condemned - SoapySDRPlay3's setFrequency and activateStream did
    // answer, seconds later, after the SDRplay API service was restarted under
    // a live stream - it becomes the LATE CALL: the retune returns false with
    // lastError() saying it is not answered yet, start() returns true with the
    // stream pending, every other entry is refused at once (read() answers 0)
    // so no second thread enters the driver, and the answer is taken when it
    // comes, by the next entry or by the read loop: a late retune lands in
    // centerFrequencyHz(), a late refused start becomes faulted() with the
    // driver's words. One still unanswered after kLateCallGrace, or when the
    // radio is stopped or closed, is given up exactly as an escape path gives
    // up a wedged call (abandoned, condemned, "restart FoxSDR").
    bool setCenterFrequencyHz(double hz) override;

    // THE DRIVER'S OWN CRYSTAL CORRECTION (0.99.56, IqSource). Whether the
    // driver has one (hasFrequencyCorrection on channel 0) is asked ONCE at
    // open() and cached, like the gain mode - the Source section asks every
    // frame. setFrequencyCorrectionPpm sends setFrequencyCorrection and then
    // retunes to the frequency already set, so the correction takes effect
    // now on a driver that only applies it at its next tune; false with
    // lastError() with no device, no correction, or a driver that threw.
    bool hasFrequencyCorrection() const override;
    bool setFrequencyCorrectionPpm(double ppm) override;

    // The device's tunable RX range (SoapySDR getFrequencyRange, overall
    // min/max across every sub-band the driver reports), queried once at
    // open() and cached — a retune must not pay for a vendor call it does
    // not need. False, with loHz/hiHz left untouched, when there is no
    // device open or the driver answered no range at all: the caller (the
    // tune-mismatch notice) treats that exactly like the signal generator
    // and the IQ file, which never call this because they have no tuner to
    // ask about.
    bool frequencyRangeHz(double& loHz, double& hiHz) const override;

    // readStream with a 20 ms timeout (kReadTimeoutUs — short so a control
    // call waiting on devMutex_ behind a parked read never stalls the GUI
    // noticeably). Returns the sample count delivered; 0 on timeout — the
    // contract-compliant "retry" signal for a self-paced source — and 0
    // immediately (no block) when no stream is open, so a pipeline pointed at
    // an unopened source spins safely instead of crashing. Also 0, after
    // waiting up to kControlLockWait, if devMutex_ itself cannot be acquired
    // (a control call is the one inside the driver right now) — the same
    // retry signal, not an error, because the source thread is not who is
    // blocking whom here.
    //
    // And 0 once more if the device was condemned WHILE this call was waiting
    // for the lock. The latches are tested before the lock as well, but that
    // test is stale by the time the lock is won: the thread that held it may
    // have spent the wait abandoning a wedged driver, and an abandoned link
    // keeps its handles (nothing may null them), so the null-handle test that
    // used to catch a torn-down device catches nothing here. Every setter and
    // query re-tests deviceDead() after taking the lock; this does too.
    //
    // Errors are CLASSIFIED rather than uniformly retried, because "retry
    // forever" is the wrong recovery for half of them:
    //   - timeout: not an error at all. Not even recorded — an idle device
    //     would otherwise park a permanent message in the GUI.
    //   - overflow / corruption: the host fell behind or one buffer was
    //     malformed. Recorded, retried, and treated as proof the device is
    //     alive (the fault counter resets).
    //   - any other error code: recorded and counted; kMaxConsecutiveErrors
    //     of them in a row raises faulted().
    //   - a driver EXCEPTION: recorded and faulted() immediately. A driver
    //     that throws out of a stream read has lost the device — that is how
    //     a USB SDR being unplugged presents.
    //
    // A delivered block is also checked for NaN and infinities, which are
    // replaced with silence before it is handed on; that is recorded like an
    // overflow (message, no fault) because the device answered and only the
    // samples were unusable. See sanitizeNonFinite in the .cpp for what the
    // check costs and why it is done per block rather than per sample.
    std::size_t read(std::complex<float>* dst, std::size_t n) override;
    // See IqSource::lastReadWasOverflow: set only by a read that answered exactly SOAPY_SDR_OVERFLOW, cleared at the entry of
    // every read. Touched only on the thread that calls read().
    bool lastReadWasOverflow() const override { return lastReadOverflow_; }

    // Set by read() when the stream is beyond retrying, per the classification
    // above; lastError() carries the reason. Cleared by a successful open() or
    // start(), and by teardown — a fault describes a live stream, and after a
    // reopen there is a new one. Safe from any thread.
    //
    // ALSO set by an absorbed VENDOR FAULT on any control call — start, stop,
    // a retune, a gain or antenna change, the open itself. Those used to kill
    // the process outright (three signatures uploaded from shipped 0.62.0);
    // they now come back here, which is what turns a driver access violation
    // into the same visible "Device stopped: ..." the user already gets when a
    // radio is unplugged, instead of the application vanishing.
    //
    // The pipeline's source loop polls this and stops with the message, which
    // is what turns a pulled radio into "Device stopped: ..." instead of a
    // frozen spectrum that looks like a hang.
    bool faulted() const override;

    // "SoapySDR: <label>" once open, "SoapySDR: (no device)" otherwise.
    // Snapshot-backed like lastError(): open() on a worker thread rewrites
    // name_ while the GUI draws it, so the pointer must not alias the member.
    const char* name() const override;

    // The pointer is backed by a per-THREAD snapshot taken under errorMutex_,
    // so it stays valid until the calling thread asks again — long enough for
    // every caller here, all of which copy it straight into a std::string.
    // It cannot point at lastError_ itself: that would hand out a buffer the
    // source thread rewrites.
    const char* lastError() const override;

    // True once a vendor call has raised a structured exception that the guard
    // absorbed (see the DEAD DEVICE POLICY note in the .cpp). The device is
    // then never called again: every setter refuses, and teardown releases the
    // handles WITHOUT calling back into the driver. Exposed so the GUI and the
    // tests can tell "this driver crashed" from "the driver said no".
    bool deviceDead() const override;

    // WHY it is dead, because the two ways it can be are not the same to a
    // caller deciding what to do next - and one caller now does (AppWindow's
    // automatic reopen, 0.90.1, after the NESDR SMArt v5 report of
    // 2026-09-09 whose absorbed rate-change fault left the radio dead until
    // FoxSDR was restarted).
    //
    //   VendorFault: a vendor call FAULTED on our own call frame and the guard
    //     absorbed it (noteVendorFault). Every thread of ours is out of the
    //     module; what is condemned is the driver's object. A fresh open of
    //     the same device is an ordinary open that may succeed or fail.
    //   Abandoned: a call was left RUNNING inside the module - an escape-path
    //     call that never came back (abandonWedgedDriverLocked), or a driver
    //     lock stop()/closeDevice() could not win (the parked holder is
    //     inside the driver right now). One of this process's threads is
    //     still in there; a reopen would put a second beside it, which is the
    //     0.62.0 crash class. Never reopened; "restart FoxSDR to use this
    //     radio again" stands.
    //   None: not dead (deviceDead() false).
    //
    // Abandoned wins: a fault absorbed AFTER a call was left running (say,
    // "deactivating a condemned stream") does not turn a wedged driver back
    // into a merely faulted one. Cleared with the dead latch, by the same
    // teardown, and only there.
    enum class DeadReason { None, VendorFault, Abandoned };
    DeadReason deadReason() const;

    // The `what` noteVendorFault recorded - "setting the sample rate",
    // "changing frequency", ... - for the reopen's own log line; empty unless
    // deadReason() is VendorFault. The same words open lastError(), but that
    // sentence goes on to tell the user what to do, and a log line quoting
    // all of it beside "reopening" would contradict itself.
    std::string faultedWhile() const override;

    // Escape-path vendor calls this PROCESS has abandoned because they did not
    // return within kVendorCallWait — deactivateStream, closeStream, unmake.
    // 0 on every healthy path.
    //
    // Counted for the same reason Pipeline counts abandoned source threads: a
    // timing assertion alone cannot tell an abandonment from a driver that
    // happened to answer quickly, so a test that only measures elapsed time
    // still passes when the bound is deleted. This number is the difference.
    static unsigned long long driverCallsAbandoned();

    // THE DEVICE LINK: the mutex that serialises entry into the vendor driver,
    // and the two handles that entry uses, in one object owned by a
    // shared_ptr.
    //
    // It is a separate object because AN ABANDONED DRIVER CALL OUTLIVES THE
    // SOURCE THAT STARTED IT. When an escape-path call does not come back
    // inside kVendorCallWait, it is left running on its worker thread — still
    // inside the vendor module, still using these two handles — and the
    // SoapySource can be destroyed a millisecond later (AppWindow::openDeviceSync
    // makes a fresh one per open and drops the old one; the field freeze this
    // exists for is a user switching sources). A worker that captured `this`
    // would then be reading freed memory, which is a worse defect than the
    // freeze it was added to prevent.
    //
    // So the worker captures a COPY OF THE SHARED POINTER instead, by value,
    // and the link outlives whichever of the two ends first. Nothing ever
    // unmakes an abandoned device, so the handles it names leak for the life
    // of the process — deliberately, and documented, exactly like the zombie
    // source thread Pipeline::quiesceSourceThreadLocked leaks one level up.
    //
    // Public only because the worker that runs a call is a free function in
    // the .cpp; nothing outside this class has any business touching one.
    struct DeviceLink {
        // Serialises every entry into the vendor driver (see the file header).
        // A TIMED mutex, so every entry point can give up rather than freeze.
        std::timed_mutex mutex;

        // Read and written ONLY under `mutex`, and — once a call using them
        // has been abandoned — read WITHOUT it by the worker still inside the
        // driver. That is safe because `abandoned` is the point after which
        // this object's fields are frozen: nothing may write them again.
        SoapySDR::Device* dev = nullptr;
        SoapySDR::Stream* stream = nullptr;

        // Set once, under `mutex`, when a call on these handles was abandoned.
        // From then on the device is condemned permanently: the dead-device
        // latches survive teardown, the handles are never nulled (a worker may
        // still be reading them) and never touched, and open() refuses. That
        // is what makes "restart FoxSDR to use this radio again" a promise
        // this object actually keeps rather than a hopeful message.
        bool abandoned = false;
    };

private:
    // The *Locked helpers assume devMutex_ is HELD by the caller — they exist
    // so open()/closeDevice() can run stop-then-teardown under one lock
    // without recursing into it. Public entry points take the lock, privates
    // never do.
    void stopLocked();

    // THE TWO STREAM TRANSITIONS, each in exactly one place. start() and
    // stopLocked() used to carry their own copies of these bodies; a sample-
    // rate change on a live stream needs both of them in sequence (see
    // setSampleRateHz), and three copies of a guarded vendor call is how one
    // of them ends up unguarded. Both assume the link's mutex is HELD.
    //
    // activateLocked: activateStream on a worker, the caller waiting
    // kVendorCallWait, LATE-CAPABLE (see setCenterFrequencyHz) - for start()
    // and the sample-rate change's restart alike. True when the driver
    // answered 0, or when it has not answered yet: then *pending (if given)
    // is set and the call is the late call, whose answer is taken later. False
    // with lastError() set when it threw or refused, or with the device
    // condemned (noteVendorFault) when it faulted. Does NOT touch running_ -
    // the caller decides what the transition means for its own state.
    //
    // deactivateLocked: deactivateStream on an abandonable worker (the 0.70.0
    // freeze), the caller waiting kVendorCallWait. Same true/false contract;
    // a call that never came back condemns the device through
    // abandonWedgedDriverLocked. Read deviceDead() after a false to tell a
    // driver that said no from a driver that is gone.
    //
    // `what` is the wording noteVendorFault / abandonWedgedDriverLocked put
    // in the log and in lastError() ("starting the stream", "stopping the
    // stream for a sample-rate change", ...), so the report says which of
    // the three sites the driver failed at.
    bool activateLocked(const char* what, bool* pending = nullptr);
    bool deactivateLocked(const char* what);
    // STREAM RESTART (the Soapy counterpart of the RTL-SDR reader's re-arm, kMaxStreamRearms = 3). Both run with the device lock held.
    // recreateStreamLocked: closeStream + setupStream, so a stream built for the old state is never reused. Needs the stream
    // DEACTIVATED. restartStreamLocked: deactivate, recreate, re-apply rate / frequency / antenna / gain, activate.
    bool recreateStreamLocked(std::string& why);
    bool restartStreamLocked(std::string& why);
    // Called from read() on every no-samples answer of the driver: the stall detector. A restart it runs raises restarting_ and sets restartFlagHeld, and
    // read() lowers restarting_ only AFTER it has released the device lock (a stop/close that waits for the lock must still see "restarting" until it
    // can take it: review of fb3b2a89, 3.2).
    void noteNoSamplesLocked(bool& restartFlagHeld);
    void resetSilenceLocked();
    std::unique_lock<std::timed_mutex> lockForEscape();
    static constexpr std::chrono::milliseconds kRestartGiveBack{1500};

    // Releases whatever half-built state exists, swallowing every Soapy
    // exception: teardown runs inside catch blocks and destructors, where a
    // second throw would terminate the process.
    //
    // Every call it makes into the driver is guarded, and it makes NONE at all
    // once deviceDead() - the handles are dropped and the driver is left
    // alone. Whatever happens, the object lands in the same closed state:
    // dev_ and stream_ null, not running, rate and frequency zero, name back
    // to "(no device)". lastError() survives; the fault latches do not.
    void teardownLocked() noexcept;

    // Drops the device and stream handles WITHOUT calling into the driver.
    // The abandonment half of the dead-device policy, used by teardown and by
    // an open() that faulted with a half-built device on its hands.
    void abandonDeviceLocked() noexcept;

    // Resets the mirrors and the open-device count on any path that lets go
    // of dev_ — the one place the bookkeeping lives so teardown and
    // abandonment cannot disagree about it.
    //
    // deviceReleased says whether the DRIVER let go of the radio (an unmake
    // that actually completed), which is a different question from whether
    // this object stopped pointing at it. Only the first decrements the
    // process-wide count: see anyDeviceOpen() for why a device the
    // dead-device policy abandoned has to keep being counted.
    void clearDeviceStateLocked(bool deviceReleased) noexcept;

    // Records an absorbed vendor fault: the message the GUI shows, the fault
    // latch the pipeline's source loop polls, and the dead-device latch.
    // noexcept because teardown and the destructor call it.
    void noteVendorFault(const char* what) noexcept;

    // Records a vendor call that never came back: marks the link abandoned
    // (permanently — see DeviceLink::abandoned), condemns the device with the
    // same words a driver-lock timeout uses, and logs. The call itself is
    // still running when this returns; that is the point.
    //
    // Caller holds the link's mutex, like every other *Locked helper.
    // waitedMs is how long the call was given, for the log line: negative
    // means the escape paths' kVendorCallWait; a late call given up passes
    // its own age (kLateCallGrace, or how long it had been out at a stop).
    void abandonWedgedDriverLocked(const char* what, long long waitedMs = -1) noexcept;

    // THE LATE CALL - see setCenterFrequencyHz() above. Defined in the .cpp,
    // because it holds the worker's job, which only the .cpp can name. Read
    // and written only under link_->mutex; at most one at a time, because
    // nothing enters the driver while one is out.
    struct LateCall;
    std::shared_ptr<LateCall> late_;
    std::chrono::milliseconds lateGrace_ = kLateCallGrace;

    // True while a late call still holds the driver, so the caller must stay
    // out of it. Waits up to timeoutUs for it first (read() passes its own
    // read quantum; control calls pass 0 and never wait). One that has
    // answered is taken here - its result applied - and false is returned;
    // one past lateGrace_ is given up (the device is condemned) and true is
    // returned. The caller re-reads deviceDead() after a false, because the
    // answer may have been a fault.
    bool lateCallHoldsDriverLocked(long timeoutUs) noexcept;
    // The escape paths' version, at the top of stopLocked() and
    // teardownLocked(): an answered late call is taken, one still out is given
    // up at once - never waited for, so a stop or a close costs what it cost
    // before this existed.
    void settleLateCallLocked() noexcept;
    void reapLateCallLocked() noexcept;
    void giveUpLateCallLocked(bool graceRanOut) noexcept;
    // The refusal every other entry gives while a late call is out.
    void refuseForLateCallLocked();

    // The only writers of the error slot. Every failure path goes through
    // setError so no site can forget the lock; clearError also resets the
    // fault state, which is why open()/start() call it on success.
    //
    // clearError deliberately does NOT clear the dead-device latch: only
    // teardown does, because only teardown has actually let go of the handle.
    void setError(std::string msg);
    void clearError();

    // The mutex that serialises every entry into the vendor driver, and the
    // handles that entry uses — see DeviceLink above for why they live behind
    // a shared_ptr instead of being members here, and the file header for the
    // serialisation contract itself. Every acquisition in the .cpp uses the
    // shared kControlLockWait bound; what happens on a lost race differs by
    // call site, and is explained there.
    //
    // NEVER REASSIGNED, hence const: an abandoned worker holds its own copy of
    // this pointer, so a source that swapped in a fresh link could be inside a
    // new device while a wedged call is still inside the old one. One link per
    // SoapySource, for the whole life of the object; a condemned one stays
    // condemned and AppWindow makes a new SoapySource for the next open.
    const std::shared_ptr<DeviceLink> link_ = std::make_shared<DeviceLink>();

    // Lock-free mirrors for the per-frame GUI readouts (see the file header).
    // Written under devMutex_ at the points the driver state actually changed.
    std::atomic<bool> openMirror_{false};
    std::atomic<bool> running_{false};
    std::atomic<double> sampleRateHz_{0.0};
    std::atomic<std::size_t> usbFrameSamples_{0};  // a USB B200's samples per receive transfer (open), 0 for any other radio
    std::atomic<double> centerFrequencyHz_{0.0};
    // "No range" is lo > hi, not a separate bool — one sentinel pair instead
    // of a flag that could disagree with it. Reset to this exact pair by
    // clearDeviceStateLocked on every path that lets go of the device, and
    // written only on a successful open (see frequencyRangeHz).
    std::atomic<double> rangeLoHz_{0.0};
    std::atomic<double> rangeHiHz_{-1.0};

    // WHAT THE DeviceSource ACCESSORS ANSWER FROM. Interrogated once inside
    // open()'s guarded body and committed with the other readbacks; updated
    // by setGainDb/setAutoGain/setAntenna from the driver's own readback.
    // Cleared by clearDeviceStateLocked with everything else that describes a
    // device this object no longer has.
    //
    // Its own small mutex rather than errorMutex_: these are read from the
    // GUI thread on every frame it draws the Source section, and errorMutex_
    // is taken by the source thread on every read() that records a failure.
    // Sharing one would put a per-frame draw behind a per-sample error path
    // for no reason; the lock order devMutex_ -> infoMutex_ matches
    // devMutex_ -> errorMutex_ and the two leaves are never both held.
    mutable std::mutex infoMutex_;
    std::vector<GainInfo> gainInfo_;
    std::vector<double> gainDb_;  // parallel to gainInfo_, the last readback
    std::vector<std::string> antennas_;
    std::string antenna_;
    std::vector<double> rates_;
    bool autoGainSupported_ = false;
    bool autoGain_ = false;
    bool freqCorrectionSupported_ = false;  // hasFrequencyCorrection, at open
    // Lower-cased driver key parsed out of the open args ("rtlsdr", "uhd");
    // "soapy" when the args named none. Under infoMutex_ like the rest, but
    // driverKey() has to return a const char*, so the string must outlive the
    // call - it is only ever assigned on open() and cleared on teardown, both
    // on the same thread as any driverKey() caller can be (the GUI), which is
    // why returning .c_str() is sound here and would not be for lastError().
    std::string driverKey_ = "soapy";
    std::atomic<bool> usbB2xx_{false};

    // Fills gainInfo_/gainDb_/antennas_/antenna_/rates_/autoGainSupported_
    // from `o` after open()'s guarded body has returned, and clears them on
    // every path that lets go of a device.
    void clearDeviceInfo() noexcept;

    // Whether THIS source is counted in the process-wide open-device count —
    // set exactly at the successful-open commit, cleared exactly once on the
    // path that actually RELEASED the device, so a half-made device that gets
    // abandoned mid-open can never unbalance the count and one this process
    // never unmade goes on being counted (see anyDeviceOpen()).
    bool counted_ = false;

    // See the error-slot note in the file header: everything below is written
    // from the source thread and read from the control thread. name_ moved in
    // here because open() now runs on a worker thread while the GUI draws it.
    mutable std::mutex errorMutex_;
    std::string name_ = "SoapySDR: (no device)";
    std::string lastError_;
    bool faulted_ = false;
    bool deviceDead_ = false;
    // Why deviceDead_ is set - see deadReason(). Written on every path that
    // sets or clears the dead latch and nowhere else, so the two cannot
    // disagree: None whenever deviceDead_ is false.
    DeadReason deadReason_ = DeadReason::None;
    std::string deadWhat_;  // see faultedWhile()
    int consecutiveErrors_ = 0;

public:
    // STREAM HEALTH, written down once a minute. The 0.88.0 field crash
    // (signature 235E46B5D39DED8D) reached the store with a log that said
    // nothing about the radio for the whole minute before the driver's own
    // reader thread died: the only hint that USB delivery had been faltering
    // was the SOUND path's starvation counter. The read loop is the one place
    // that sees every timeout, overflow and error the driver answers, so it
    // keeps the tally and, on the minute, writes one line - always for the
    // first minute after a start (so a healthy radio leaves one line proving
    // it), and after that only when something was not nominal.
    //
    // streamHealthLine() is public for two callers: the read loop on its own
    // thread, and a test that wants the summary without waiting a minute.
    // The counters are touched only from the thread that calls read(), so
    // they need no lock; a test drives read() itself and then asks.
    struct StreamHealth {
        std::uint64_t reads = 0;
        std::uint64_t withSamples = 0;
        std::uint64_t samples = 0;
        std::uint64_t timeouts = 0;
        std::uint64_t overflows = 0;
        std::uint64_t errors = 0;
        std::int64_t longestGapMs = 0;
        bool windowOpen = false;
        std::chrono::steady_clock::time_point windowStart{};
        std::chrono::steady_clock::time_point lastSamples{};
    };
    static constexpr std::chrono::milliseconds kStreamHealthWindow{60000};
    // The line for the window so far, and the window starts again. Empty when
    // no read has happened since the last line.
    std::string streamHealthLine();
    // Tests only: shorten the minute so the read loop's own reporting can be
    // seen without waiting for it.
    void setStreamHealthWindowForTest(std::chrono::milliseconds w) { healthWindow_ = w; }
    // HOW LONG A RUNNING STREAM MAY DELIVER NOTHING before it is restarted, and how many restarts one stall gets.
    static constexpr std::chrono::milliseconds kStallWindow{5000};
    static constexpr int kMaxStallRestarts = 3;
    // Tests only: a stall window a test can wait out.
    void setStallWindowForTest(std::chrono::milliseconds w) { stallWindow_ = w; }
    // How many times the stream has been restarted for a stall since it last delivered steadily (tests read it).
    int stallRestartsForTest() const { return stallRestarts_; }
    long long lastRestartMsForTest() const { return lastRestartMs_; }
    bool restartingForTest() const { return restarting_.load(std::memory_order_relaxed); }
    // Tests only: called by the stall restart right after the restart's last step, with the device lock still held and restarting_ still raised (the window
    // between the end of a restart and read() letting go of the lock). A test blocks here to hold the lock deterministically.
    void setAfterRestartHookForTest(std::function<void()> h) { afterRestartHook_ = std::move(h); }
    // DEVELOPER-ONLY (tools/uhd_rate_hw, tests): deactivate the stream underneath the source, leaving it believing it runs, so the next reads are real
    // silence on real hardware. Not on any shipped path.
    bool deactivateUnderneathForTest();
    // Tests only: condemn the device exactly as a stop that gave up waiting does (dead, faulted, Abandoned, the abandoned sentence), without a call in the driver.
    void condemnForTest();
    // Tests only: the stream handle the link holds now (read WITHOUT the lock: only meaningful on a link whose handles are frozen).
    const void* linkStreamForTest() const { return link_ ? static_cast<const void*>(link_->stream) : nullptr; }

    // THE USB LISTING THE OPEN OF A TYPELESS UHD ROW READS (LB2, 0.99.121; core/device_scan_plan.hpp withUsbB200Type). Tests only: replaces the read-only SetupAPI /
    // sysfs listing with a stand-in (an empty function restores the real one), and sets how long the open waits for the listing before it opens the row as it is.
    using UsbSerialLister = std::function<std::vector<cascade::gui::UsbVidPidSerial>()>;
    static void setUsbSerialListerForTest(UsbSerialLister lister);
    static void setUsbLookupWaitForTest(std::chrono::milliseconds wait);

    // HOW LONG A LATE CALL IS LISTENED FOR before it is given up (see
    // setCenterFrequencyHz). Nothing ever blocks on this: it is the age past
    // which the next entry, or the read loop, stops treating "not yet" as
    // "later". Sized from the field case, not guessed: SoapySDRPlay3's
    // setFrequency is sdrplay_api_Update - whose IPC answered in 5009 ms in
    // the same report's log - and then up to 500 x sleep_for(1 ms), which is
    // 7.8 s at Windows' default 15.625 ms timer; about 13 s in all. 20 s
    // keeps that answer with room; the native SDRplay driver's kControlGrace
    // (10 s) covers sdrplay_api_Update alone, without the wait loop.
    static constexpr std::chrono::milliseconds kLateCallGrace{20000};
    // Tests only: a grace a test can wait out.
    void setLateCallGraceForTest(std::chrono::milliseconds g) { lateGrace_ = g; }

private:
    void noteRead(int ret, std::size_t got);
    // STALL DETECTOR STATE (guarded by the device lock, which read() and every restart hold): when the current run of read answers
    // without samples began, and how many restarts have been spent on it.
    // Silence is ACCUMULATED per silent read (a gap with no reads adds one capped step), see noteNoSamplesLocked.
    static constexpr std::chrono::milliseconds kSilenceStep{250};
    std::chrono::milliseconds silentFor_{0};
    std::chrono::steady_clock::time_point lastSilentAt_{};
    bool haveLastSilent_ = false;
    bool silenceReported_ = false;
    long long lastRestartMs_ = 0;
    // A restart in flight, and a stop/close asking it to give the lock back (see stop(), closeDevice()).
    std::atomic<bool> restarting_{false};
    std::function<void()> afterRestartHook_;
    // Stop/close calls waiting for the device lock: a restart gives the lock back at its next step, and none starts while one waits.
    std::atomic<int> escapeWaiters_{0};
    int stallRestarts_ = 0;
    std::chrono::steady_clock::time_point lastStallRestartAt_{};
    std::chrono::milliseconds stallWindow_ = kStallWindow;
    StreamHealth health_;
    bool lastReadOverflow_ = false;   // see lastReadWasOverflow()
    // Set by the read loop's own write, and only by it, so a caller that took
    // the summary early (a test) does not use up the first minute's line.
    bool healthEverWritten_ = false;
    std::chrono::milliseconds healthWindow_ = kStreamHealthWindow;
};

}  // namespace cascade::source
