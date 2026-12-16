// airspy_source.hpp - FoxSDR's own Airspy R2 / Mini driver: a DeviceSource
// that speaks the vendor protocol in src/source/airspy_protocol.hpp over the
// WinUSB transport in src/usb/usb_device.hpp, with no libairspy, no libusb and
// no SoapySDR module anywhere in the path.
//
// WHY A NATIVE DRIVER AT ALL is argued in usb_device.hpp, and the three rules
// that header states are what this file is built on - enumeration never opens
// a device, WE own every thread, every wait is bounded. The shape below is the
// HackRF driver's, deliberately and almost line for line: same reader-thread
// ownership, same ReaderLink behind a shared_ptr, same bounded join with
// abandonment, same stream-health line. Two drivers that solve the same
// problem differently are two drivers to reason about separately, and the
// argument was already paid for once.
//
// THE THREAD, AND WHY IT OUTLIVES THIS OBJECT. One reader thread pulls
// completed bulk transfers, unpacks and converts them and writes them into a
// ring; read() drains the ring on the pipeline's source thread. Stopping it is
// signal, join, then endBulkStream() - in that order, because the transport's
// ring is freed by endBulkStream and a readBulk still in flight would be
// reading memory it has just released. The join is BOUNDED
// (kReaderJoinWait): a reader that has not come back by then is abandoned
// rather than waited for, because a hang on the GUI thread is worse than a
// leak. An abandoned reader must still have somewhere valid to run, so
// everything it touches lives in a ReaderLink behind a shared_ptr that the
// thread captures BY VALUE, and the abandoning path deliberately leaks the
// UsbDevice rather than destroying it under a thread that is still inside it.
//
// WHAT IS DIFFERENT FROM THE HACKRF, and all of it is the radio's doing:
//
//  1. THE AIRSPY'S SAMPLES ARE REAL, NOT I/Q. A 12-bit real ADC at twice the
//     advertised rate; the host translates by fs/4, half-band filters and
//     decimates by two. The conversion is in airspy_protocol.hpp with its
//     derivation; what matters here is that the rate this source reports is
//     the COMPLEX rate and it is half the ADC's.
//  2. THE RATES ARE A LIST THE DEVICE READS OUT, not a formula. open() asks
//     the firmware (GET_SAMPLERATES) and supportedSampleRatesHz() answers with
//     exactly what it said; setSampleRateHz coerces to the nearest of them and
//     programs it BY INDEX. An R2 answers 10 and 2.5 MS/s, a Mini answers its
//     own set; this driver does not know which in advance and does not need to.
//  3. THE SAMPLES ARRIVE PACKED. Three bytes per two samples, so 12 bits of
//     ADC cost 12 bits of USB rather than 16. Enabled at open.
//  4. THERE ARE THREE GAIN MODES (0.99.41), one at a time as the reference
//     application offers them: two of libairspy's curated walks up all three
//     registers at once (LINEARITY, SENSITIVITY) and Free - the three
//     registers (LNA, MIXER, VGA) by hand. gains() lists only the chosen
//     mode's. And unlike the HackRF there IS an AGC - two of them, one per
//     stage, switched separately in Free mode.
//  5. SOFTWARE DECIMATION (0.99.41, airspy_decimator.hpp) divides the
//     delivered rate by 1..64 on the reader thread, and every rate this
//     source reports is the DELIVERED one.
//
// WHAT IS NOT HERE. The SPI flash, the Si5351C, direct R820T register access,
// the GPIO direction registers, the Microsoft OS descriptor request: a
// receiver driver has no business writing a radio's firmware storage or
// driving its tuner behind the firmware's back. The one GPIO this file does
// touch is the bias tee, because that is where libairspy puts it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <complex>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "dsp/spsc_ring.hpp"
#include "source/airspy_decimator.hpp"
#include "source/airspy_protocol.hpp"
#include "source/device_source.hpp"
#include "usb/usb_device.hpp"

namespace cascade::source {

// --- the device profile ---------------------------------------------------

// WHAT DIFFERS BETWEEN TWO RADIOS THAT SPEAK THIS PROTOCOL, and nothing else.
//
// The HydraSDR RFOne (hydrasdr_source.hpp) is an Airspy R2 on the wire: the same
// vendor requests under the same numbers, the same twelve-bit packed stream, the
// same gain registers and tables. It differs in a handful of constants - USB
// ids, the width of SET_FREQ's payload, which request switches the bias tee,
// its tuning range, and whether it has receive ports to choose between - and a
// second 2,800-line driver for those would be two copies to keep in step. So
// this class is parameterised by one of these, and the Airspy's own is the
// default: `AirspySource()` is byte for byte the driver it always was, and
// tests/test_airspy_source.cpp is the proof.
//
// A profile is a static object (airspyProfile(), hydraSdrProfile()), never
// built at run time, so a reference to it outlives every reader thread.
enum class BiasTeeVia : std::uint8_t {
    GpioWrite,       // libairspy: GPIO_WRITE to port 1 pin 13 (airspy_protocol.hpp kBiasTPortPin)
    RfBiasRequest,   // the HydraSDR host: SET_RF_BIAS_CMD, the state in the index word
};

struct DeviceProfile {
    const char* driverKey;      // DeviceSource::driverKey(), and the prefix of every log line
    const char* productName;    // the word in every sentence about it: "Airspy", "HydraSDR"
    const char* genericModel;   // what modelFrom answers when nothing names the board
    const char* namePrefix;     // name() is this followed by the label: "Airspy: " or ""
    const char* noDeviceName;   // name() with nothing open
    std::uint16_t usbVid;
    std::uint16_t usbPid;
    std::size_t freqPayloadBytes;   // SET_FREQ's payload: 4 (uint32) or 8 (uint64)
    double minFrequencyHz;
    double maxFrequencyHz;
    BiasTeeVia biasTee;
    // The receive ports, by the names the radio's own software gives them. One
    // entry means one port and no request to choose: an Airspy's "RX".
    const char* const* ports;
    std::size_t portCount;
    // A firmware version string must begin with this (empty: no check). The
    // HydraSDR host refuses a device that does not say HydraSDR.
    const char* firmwarePrefix;
    // What GET_SAMPLERATES gets replaced with when the firmware does not answer
    // it. libairspy has one; the HydraSDR host has none, and a profile without
    // one refuses to open a radio that cannot say what rates it runs at.
    const std::uint32_t* fallbackRatesHz;
    std::size_t fallbackRateCount;
    // Which board a bus description or a firmware string names.
    std::string (*modelFrom)(const std::string& text);
};

// The Airspy R2 / Mini's.
const DeviceProfile& airspyProfile();

// --- enumeration ----------------------------------------------------------

// Every Airspy bound to WinUSB, as the Source section wants them. NEVER OPENS
// A DEVICE (usb_device.hpp rule 1): the label and the args are built from what
// SetupAPI already knows.
//
// On a non-Windows build this is empty and says so in the log: the transport
// is WinUSB, and a Linux Airspy is reached through SoapySDR until a libusb
// backend exists behind the same interface.
std::vector<NativeDeviceInfo> enumerateAirspy();

// The pure half of the above: which of a list of USB devices are Airspys, and
// what each one's label and args string is. Separated out because it is the
// only part that can be proven without a radio on the bench, and because the
// args string it produces is the string open() has to take back.
std::vector<NativeDeviceInfo> airspyDevicesFrom(
    const std::vector<cascade::usb::UsbDeviceInfo>& devices);

// The same, for any profile: the rows for the devices that carry ITS usb id,
// each labelled with the model its description names and opened by serial (or
// by place in the walk when it has none). airspyDevicesFrom is this with the
// Airspy's; hydraSdrDevicesFrom is this with the HydraSDR's.
std::vector<NativeDeviceInfo> devicesFromProfile(
    const DeviceProfile& profile, const std::vector<cascade::usb::UsbDeviceInfo>& devices);

// The VID/PID list enumerateAirspy() asks the transport for. One entry: the
// whole family shares 0x1D50:0x60A1.
std::vector<cascade::usb::UsbId> airspyUsbIds();

// WHICH AIRSPY THIS IS, from a string, and why it is not read off the board id.
//
// The brief this driver was written to said the model comes from the board id.
// IT DOES NOT, and the reference says so plainly: airspy.h:78-82 has exactly
// two board ids, AIRSPY_BOARD_ID_PROTO_AIRSPY = 0 and INVALID = 0xFF, and
// airspy.c:1994-2007 maps the first to the single name "AIRSPY". An R2 and a
// Mini both answer 0, and they share a product id as well, so nothing that can
// be read before or after opening the device NAMES the model except the
// strings it carries: the USB product description SetupAPI already has
// (enumeration, no device opened) and the firmware version string open() reads
// back. Both spell "MINI" on a Mini.
//
// So this is a substring test over whichever of those two strings is
// available, and it answers "Airspy" when neither says. Inventing a board-id
// table that the reference does not have would have been a plausible-sounding
// wrong answer of exactly the kind that costs a debugging session.
std::string airspyModelFrom(const std::string& text);

// --- the driver -----------------------------------------------------------

class AirspySource : public DeviceSource {
public:
    // --- the bounded waits ------------------------------------------------
    //
    // Every one of these is named rather than written at its call site because
    // tests/test_shutdown_budget.cpp discovers `constexpr std::chrono`
    // constants under src/ and refuses to go green until each is classified in
    // its kKnownWaits table. A guard that ignores what it has not been
    // introduced to is not a guard.
    //
    // THEY ARE CLASS MEMBERS RATHER THAN NAMESPACE CONSTANTS, which is the one
    // place this file departs from hackrf_source.hpp's layout, and it is not a
    // preference: that header declares kBulkReadWait, kReadWait,
    // kReaderJoinWait and kStreamHealthWindow at cascade::source scope, and
    // gui/app_window.hpp includes every driver header at once. Four identically
    // named constants in one namespace is a redefinition, so these live here -
    // where rtlsdr_source.hpp already put its own kStreamHealthWindow for the
    // same reason. The budget's scan finds a class-static perfectly well.

    // How long readBulk blocks for a completed transfer before answering
    // "nothing yet". At 20 MS/s of real samples a 147456-byte packed transfer
    // is 4.9 ms of signal, so this expires only when the radio has genuinely
    // stopped delivering - and it is what bounds how long the reader thread
    // takes to notice it has been asked to stop.
    static constexpr std::chrono::milliseconds kBulkReadWait{100};

    // How long read() waits for the reader to put something in the ring before
    // returning the IqSource contract's "nothing yet, retry" zero. The
    // pipeline's self-paced loop then backs off a millisecond and asks again.
    static constexpr std::chrono::milliseconds kReadWait{20};

    // The bound on joining the reader thread (see the file header).
    // Comfortably more than kBulkReadWait, because the ordinary exit costs at
    // most one of those; anything past it is a reader that is not coming back.
    static constexpr std::chrono::milliseconds kReaderJoinWait{1000};

    // The stream-health window, matching SoapySource::kStreamHealthWindow. Not
    // a wait: nothing sleeps or blocks on it. It is how much streaming the
    // reader tallies before it writes one "source: stream health ..." line.
    static constexpr std::chrono::milliseconds kStreamHealthWindow{60000};

    // How many times in a row the reader will RE-ARM the stream after a failed
    // bulk read before it calls the radio dead. A re-arm is libairspy's own
    // start sequence again (receiver off, clear the halt on 0x81, receiver
    // on, queue the ring), and it is what clears a halted pipe. libairspy
    // itself stops streaming on the first failed transfer and leaves the
    // application to notice; this driver did the same and put "unplug it and
    // plug it back in" on screen for a radio that was working (field reports,
    // 0.99.27/0.99.28). Three, because a pipe that is still failing after the
    // third clean restart is not a transient, and every attempt is a warning
    // line in the log. The count starts again after kRearmForgiveAfter of
    // clean streaming, so one halt an hour does not use up the session.
    static constexpr int kMaxStreamRearms = 3;
    // Not a wait - nothing sleeps on it; it is how long samples must flow
    // after a re-arm before the budget above is refilled.
    static constexpr std::chrono::milliseconds kRearmForgiveAfter{2000};

    AirspySource() : AirspySource(airspyProfile()) {}
    ~AirspySource() override;

    // Owns a device handle and a thread; copying either would be a
    // double-close or a double-join.
    AirspySource(const AirspySource&) = delete;
    AirspySource& operator=(const AirspySource&) = delete;

    // TESTS ONLY, and per instance rather than per process so two tests can
    // never see each other's transport. `devices` is what this object's open()
    // will enumerate instead of asking WinUSB, and `opener` is what it will
    // call instead of openWinUsb(). There is no Airspy on the bench this
    // driver was written on: the fake that implements cascade::usb::UsbDevice
    // and answers byte-for-byte as the firmware does IS the proof, so the seam
    // that admits it is part of the design and not a back door bolted on.
    using UsbOpenFn =
        std::function<std::unique_ptr<cascade::usb::UsbDevice>(const std::string& path,
                                                               std::string& error)>;
    void setTransportForTest(std::vector<cascade::usb::UsbDeviceInfo> devices, UsbOpenFn opener);

    // --- DeviceSource ----------------------------------------------------

    const char* driverKey() const override { return profile_.driverKey; }

    // Takes a NativeDeviceInfo::args string: "serial=<hex>" picks a device by
    // the serial SetupAPI reported (case-insensitive, and a suffix match, so
    // the short form a user reads off another tool's listing still finds it),
    // "index=N" picks the Nth in enumeration order. An empty string takes the
    // first.
    //
    // A successful open has done five things: opened the pipe, read the board
    // id, firmware version and part-id/serial back off the device, READ THE
    // RATE LIST OUT OF THE FIRMWARE (there is no other way to know what this
    // model can do), turned packing on, and put the radio into a KNOWN STATE -
    // the first rate the firmware listed, 100 MHz, both AGCs off, LNA/MIXER/VGA
    // at 8, bias tee off. The last of those is not cosmetic: an Airspy
    // remembers what the last application left it at, including a bias tee
    // feeding 4.5 V into somebody's antenna, and a driver that inherits that
    // state silently cannot report what the radio is doing. Nothing is
    // streamed until start().
    bool open(const std::string& args) override;

    // Stops the stream, releases the device. Idempotent, safe on a
    // never-opened instance, and safe to call from the destructor.
    // lastError() survives it, so a failure reason outlives the cleanup.
    void closeDevice() override;

    bool isOpen() const override { return openMirror_.load(std::memory_order_relaxed); }

    // THREE GAIN MODES, ONE AT A TIME - the way Airspy's own application
    // offers them ("Gain: Sensitive/Linear/Free", SDRsharp - The Guide v2.1,
    // Airspy R2/Mini panel). Up to 0.99.39 this driver listed all five gains
    // below at once, the Source section drew five sliders, and moving one of
    // the two table sliders silently rewrote the other three while the other
    // table slider kept showing a number that no longer described the radio -
    // "the Sensitive, Linear and Free options cannot be selected, they are
    // sort of mixed together" (an R2 owner, 2026-09-26).
    //
    //   Linearity    LINEARITY   0..21   libairspy's linearity table (airspy.c:1829)
    //   Sensitivity  SENSITIVITY 0..21   libairspy's sensitivity table (airspy.c:1863)
    //   Free         LNA 0..14, MIXER 0..15, VGA 0..15, each by hand
    //                (airspy.c:1691, :1721, :1751), with the LNA's and the
    //                mixer's own AGC switchable separately (:1775, :1802)
    //
    // gains() lists ONLY THE CHOSEN MODE'S gains, so every consumer that walks
    // the list - the Source section, the RECEIVER card, the deck's knob, the
    // browser, the plugin API - shows only controls that are live. Each mode
    // keeps its own values while another is in use (a linearity 14 is still
    // 14 when the user comes back to it), and switching mode programs the
    // radio with that mode's values.
    //
    // THE UNITS ARE THE HARDWARE'S OWN STEPS, NOT DECIBELS: libairspy takes an
    // index for every one of them (airspy.h:182-206) and publishes no mapping
    // to dB, and an invented decibel scale would be a number on screen that
    // nothing in the world produced.
    //
    // setGainDb accepts all five names whatever the mode, and a name from
    // another mode SWITCHES to it (the browser and saved sessions name gains
    // they last saw): LINEARITY -> Linearity, SENSITIVITY -> Sensitivity,
    // LNA / MIXER / VGA -> Free. gainDb reports each mode's own stored value.
    enum class GainMode { Linearity, Sensitivity, Free };
    bool setGainMode(GainMode mode);
    GainMode gainMode() const {
        return static_cast<GainMode>(gainMode_.load(std::memory_order_relaxed));
    }

    // EVERYTHING ABOVE AT ONCE, for putting a remembered radio back: every
    // mode's values and both AGC switches stored (clamped), then the chosen
    // mode programmed ONCE - not the three modes in turn, which is what a
    // restore through setGainDb would send.
    struct GainState {
        GainMode mode = GainMode::Free;
        int linearity = 10;
        int sensitivity = 10;
        int lna = 8;
        int mixer = 8;
        int vga = 8;
        bool lnaAgc = false;
        bool mixerAgc = false;
    };
    bool setGainState(const GainState& state);
    GainState gainState() const;

    std::vector<GainInfo> gains() const override;
    bool setGainDb(const std::string& name, double db) override;
    double gainDb(const std::string& name) const override;

    // The two AGCs of Free mode, one each (SET_LNA_AGC, SET_MIXER_AGC -
    // airspy.c:1775, :1802). A stage whose AGC is on keeps its manual value
    // for when the AGC is switched off again, and that value is not sent to
    // the radio while the AGC drives the stage. Setting one switches to Free:
    // neither table mode has an AGC (both switch them off first, airspy.c:1840).
    bool setLnaAgc(bool on);
    bool setMixerAgc(bool on);
    bool lnaAgc() const { return lnaAgc_.load(std::memory_order_relaxed); }
    bool mixerAgc() const { return mixerAgc_.load(std::memory_order_relaxed); }

    // The DeviceSource "auto gain" is Free mode with BOTH AGCs on - half an
    // AGC is a configuration the generic switch cannot describe. Off switches
    // both AGCs off and leaves the mode alone.
    bool autoGainSupported() const override { return true; }
    bool setAutoGain(bool on) override;
    bool autoGain() const override {
        return gainMode() == GainMode::Free && lnaAgc() && mixerAgc();
    }

    // --- DECIMATION (0.99.41) ----------------------------------------------
    //
    // The reference application's software decimation (see
    // airspy_decimator.hpp): the converter's complex stream divided by 1, 2,
    // 4 ... 64 on the reader thread, before the ring. It is a divider on the
    // OUTPUT, so sampleRateHz() and supportedSampleRatesHz() report
    // decimated rates - the rate the pipeline, the spectrum's span, a
    // recording's header and every decoder must use - and
    // hardwareSampleRateHz() the one the radio runs at.
    //
    // Only factors that leave EVERY rate the board lists a whole number of
    // hertz are offered (decimationChoices()): the receiver's resampler needs
    // an exact integer rate, and an R2's 2.5 MS/s / 64 is 39062.5. So an R2
    // offers up to 32 and a Mini (6 and 3 MS/s) up to 64. setDecimation
    // refuses anything else with a reason. On a running stream the change is
    // made with the radio quiet, exactly as a rate change is.
    bool setDecimation(unsigned factor);
    unsigned decimation() const { return decimation_.load(std::memory_order_relaxed); }
    std::vector<unsigned> decimationChoices() const;
    double hardwareSampleRateHz() const {
        return hardwareRateHz_.load(std::memory_order_relaxed);
    }

    // The receive ports: an Airspy has one, "RX"; a HydraSDR RFOne has three,
    // "ANT", "CABLE1" and "CABLE2", which SET_RF_PORT chooses between (the
    // profile's list; hydrasdr_protocol.hpp). The bias tee is NOT an antenna: it
    // is power on the same connector, and putting it in this list would make it
    // selectable by something that thinks it is choosing where to listen. See
    // setBiasT.
    //
    // With one port there is nothing to send: setAntenna answers for the name
    // alone, as it always has. With several, a change is ONE control transfer
    // and the readback is the port the radio acknowledged.
    std::vector<std::string> antennas() const override;
    bool setAntenna(const std::string& name) override;
    std::string antenna() const override;

    // WHAT THE DEVICE SAID, ascending, in Hz - and these are COMPLEX rates
    // (airspy_protocol.hpp has the three places in the reference that prove
    // it). Empty before a successful open, because until the firmware has been
    // asked there is no honest answer. The reference's own fallback list when
    // the request fails is {10 MS/s, 2.5 MS/s} (airspy.c:902-906) and this
    // driver uses the same one for the same reason.
    std::vector<double> supportedSampleRatesHz() const override;

    bool frequencyRangeHz(double& loHz, double& hiHz) const override;

    bool deviceDead() const override;
    std::string faultedWhile() const override;

    // --- IqSource --------------------------------------------------------

    // libairspy's airspy_start_rx, step for step (airspy.c:1192-1218):
    // RECEIVER_MODE off, clear the halt on the RX pipe, RECEIVER_MODE RX, and
    // only THEN queue the bulk ring (create_io_threads -> prepare_transfers,
    // :549-559) and start the reader. The ring must NOT go first: the firmware
    // disables bulk endpoint 0x81 on every receiver-mode change and enables it
    // only on RX (airspyone_firmware airspy_m0/airspy_rx.c set_receiver_mode),
    // so reads queued before RX are reads against a disabled endpoint - and on
    // real R2s they came back as Windows error 31 on the very first read.
    // Idempotent while running; false with lastError() when there is no
    // device.
    bool start() override;

    // The reader is told to stop FIRST, then RECEIVER_MODE off, then the
    // reader is joined (bounded, see the file header) and the ring torn down.
    // In that order because OFF disables the endpoint under the reads still
    // queued on it and they fail - which is expected, and must not be taken
    // for a dead radio (libairspy's airspy_stop_rx raises stop_requested
    // before it sends OFF for the same reason, airspy.c:1220-1235).
    // Idempotent, safe before open.
    void stop() override;

    bool running() const override { return running_.load(std::memory_order_relaxed); }

    // The radio paces this source: the pipeline must not clock it.
    bool selfPaced() const override { return true; }
    RateSupply rateSupply() const override { return RateSupply::UsbRadio; }   // two real ADC samples a sample, then the decimation: the listed rate over it

    double sampleRateHz() const override { return sampleRateHz_.load(std::memory_order_relaxed); }

    // COERCED TO THE NEAREST RATE THE DEVICE LISTED, never refused and never
    // approximated: the hardware has a menu, not a divider, so there is no
    // such thing as an unsupported-but-close rate to fail on. The readback
    // then reports what was actually programmed, which is the DeviceSource
    // contract and what stops a panel showing 8 MS/s a radio never had.
    //
    // SEARCHES ONLY THE CURRENT DECIMATION (0.99.44 repair). This is the
    // generic path every IqSource shares - a Source-list pick's fixed default
    // rate, a fault-recovery reopen at the previous rate, a saved config being
    // restored - and none of those is a caller asking for a SPECIFIC rate on
    // purpose. Searching every decimation here (0.99.43's attempt) fired on
    // exactly those generic asks too: a radio remembered at decimation 8 that
    // a plain open's 2 MS/s default nudged to decimation 1, so the very next
    // gain or mode change (which remembers the radio's CURRENT decimation,
    // gui/airspy_panel.hpp's airspyRemember) silently overwrote the saved /8.
    // A caller that wants a rate no matter the decimation calls
    // setSampleRateHzExplicit instead - see its own comment.
    //
    // ON A RUNNING STREAM the change is made with the radio QUIET: receiver
    // off, reader stopped, bulk ring torn down, the pipe reset (libairspy
    // clears the halt itself at airspy.c:1147 before every SET_SAMPLERATE),
    // the new index programmed, then the ring, RX and the reader again.
    // running() reads true throughout on the success path. That is the shape
    // 0.89.0 had to give the Soapy path after a live rate change killed the
    // process on the driver's own reader thread; there is no reason to learn
    // it twice.
    bool setSampleRateHz(double hz) override;

    // AS ABOVE, but the caller is asking for THIS rate deliberately - a
    // plugin preset (the ADS-B decoder's 2.4 MS/s floor) or a rate the user
    // picked by hand (the Rate combo, a browser/API request) - so it is
    // allowed to search every (native rate, decimation) pair this radio can
    // produce (decimationChoicesLocked), not just the current one. A beta
    // report found ADS-B decoding nothing on an R2/Mini once decimation had
    // been raised for something else: at decimation 8 an R2's own ceiling is
    // 1.25 MS/s, a long way under the plugin's 2 MS/s floor, and 2.5 MS/s
    // (only reachable at decimation 1) was never a candidate under the plain
    // method above. See the .cpp for the full at-or-above / tie-break rule.
    bool setSampleRateHzExplicit(double hz) override;

    double centerFrequencyHz() const override {
        return centerFrequencyHz_.load(std::memory_order_relaxed);
    }

    // Live: one control transfer, no stream interruption. Refused (with a
    // reason) outside 24 MHz - 1.75 GHz rather than clamped, because a tune
    // that silently lands somewhere else is worse than one that does not
    // happen.
    bool setCenterFrequencyHz(double hz) override;

    // Drains the reader's ring. Blocks at most kReadWait when it is empty and
    // then returns 0 - the self-paced contract's "nothing yet, retry", which
    // the pipeline's source loop already handles with its own backoff.
    std::size_t read(std::complex<float>* dst, std::size_t n) override;

    // True once a transfer has failed or the device has gone. The pipeline's
    // source loop polls it and stops with lastError(), which is what turns an
    // unplugged radio into "Device stopped: ..." instead of a frozen display.
    bool faulted() const override;

    const char* name() const override;
    const char* lastError() const override;

    // --- the bias tee ----------------------------------------------------
    //
    // Puts about 4.5 V on the antenna port for a powered LNA at the mast.
    // Deliberately NOT in antennas(): it is not a choice of where to listen,
    // it is power on a connector, and a control that can damage a receiver
    // connected to the wrong thing should never be reachable by something
    // iterating a list of port names.
    //
    // It is a GPIO write, not the request whose name says bias - see
    // airspy_protocol.hpp's kBiasTPortPin for the reference lines.
    bool setBiasT(bool on);
    bool biasT() const { return biasT_.load(std::memory_order_relaxed); }

    // --- what open() read off the device ---------------------------------
    // Empty / zero before a successful open. Kept because "which board is this
    // and what firmware is on it" is the first question any Airspy problem
    // report needs answered, and asking the radio later means a control
    // transfer in the middle of a stream.
    std::uint8_t boardId() const;
    std::string firmwareVersion() const;
    std::string partIdSerialNo() const;
    // "Airspy R2", "Airspy Mini" or plain "Airspy" - see airspyModelFrom.
    std::string model() const;
    // True once open() has turned 12-bit packing on.
    bool packingEnabled() const { return packing_.load(std::memory_order_relaxed); }

    // --- stream health ---------------------------------------------------
    //
    // Same tally and the same one-line format SoapySource writes (see its
    // header for the field crash that produced it): a line always for the
    // first window after a start, so a healthy radio leaves one proving it,
    // and after that only for a window with something to report.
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

    // The line for the window so far, and the window starts again. Empty when
    // nothing has been read since the last line.
    std::string streamHealthLine();

    // Tests only: shorten the window so the reader's own reporting can be seen
    // without waiting a minute for it.
    void setStreamHealthWindowForTest(std::chrono::milliseconds w);

    // Transfers the reader has had to drop because the ring was full - the
    // host fell behind, not the radio. Counted rather than merely logged
    // because a timing assertion cannot tell a drop from a slow run.
    std::uint64_t droppedTransfers() const;

    // Reader threads this PROCESS has abandoned because they did not come back
    // within kReaderJoinWait. 0 on every healthy path; the delta is what a
    // test asserts, because elapsed time alone still passes when the bound is
    // deleted.
    static unsigned long long readersAbandoned();

    // Tests only: does the reader's link still point at a device? The same
    // accessor, for the same reason, as HackRfSource::linkHoldsDeviceForTest:
    // after an abandonment the stranded reader dereferences link_->dev, so
    // closeDevice() must leave it alone, and the zombie never calls back into
    // the fake once `run` is false - only the driver can be asked. Read-only,
    // taken under the device mutex, and called from nowhere in the product.
    bool linkHoldsDeviceForTest() const;

protected:
    // For a radio that speaks this protocol and is not an Airspy: the subclass
    // hands in its profile (a static object, see DeviceProfile). Public use is
    // AirspySource() with the Airspy's.
    explicit AirspySource(const DeviceProfile& profile);

    const DeviceProfile& profile() const { return profile_; }

private:
    // Everything the reader thread touches, in one object behind a shared_ptr
    // it captures BY VALUE - see the file header. An abandoned reader outlives
    // the AirspySource that started it, and a thread reading freed members
    // would be a worse defect than the hang the bound exists to prevent.
    struct ReaderLink {
        const void* owner = nullptr;   // the source object, for the radio reports (core/radio_events.hpp)
        ReaderLink(std::size_t ringCapacity, const char* driverTag)
            : ring(ringCapacity), tag(driverTag) {}

        // The profile's driver key: the reader's own log lines are written in
        // its words, and it must not reach back into the (possibly gone)
        // source for them. A static string, so it outlives the link.
        const char* const tag;

        std::atomic<bool> run{false};

        // Held by stopStreamingLocked while it lowers `run`, and by the
        // reader across the "is run still up? then RECEIVER_MODE RX and queue
        // the ring" step of a re-arm. Without it a re-arm racing a stop could
        // put the receiver back into RX just after stop() had switched it
        // off, and leave a radio streaming into a host that has gone.
        std::mutex rearmMutex;

        // NOT owned here. The AirspySource owns the handle, except on the
        // abandoning path, which deliberately leaks it so a stranded reader
        // still has a live object to be inside.
        cascade::usb::UsbDevice* dev = nullptr;

        cascade::dsp::SpscRing<std::complex<float>> ring;

        // The decimation the reader applies after the converter; read when
        // the reader starts, and only changed while it is stopped.
        std::atomic<unsigned> decimation{1};

        // read() parks here when the ring is empty; the reader signals after
        // every transfer it writes. `exited` is the reader's LAST act and the
        // thing the bounded join waits for: a thread that has not set it has
        // not left, and "the flag is still clear" is evidence a timing
        // measurement on its own cannot produce.
        std::mutex waitMutex;
        std::condition_variable waitCv;
        bool exited = false;

        // The error slot: written by the reader, read by the GUI and by the
        // pipeline's source loop. A std::string written on one thread and read
        // on another is UB, not a stale value.
        mutable std::mutex errorMutex;
        std::string lastError;
        bool faulted = false;
        bool deviceDead = false;
        std::string deadWhat;

        mutable std::mutex healthMutex;
        StreamHealth health;
        bool healthEverWritten = false;
        std::chrono::milliseconds healthWindow = kStreamHealthWindow;
        std::atomic<std::uint64_t> dropped{0};
    };

    // WHICH RADIO THIS IS, fixed at construction and never changed.
    const DeviceProfile& profile_;

    // NEVER REASSIGNED, hence const: an abandoned reader holds its own copy of
    // this pointer, so a source that swapped in a fresh link could have a new
    // device behind a thread still pumping the old one.
    const std::shared_ptr<ReaderLink> link_;

    // The ring holds several whole transfers plus headroom, rounded to the
    // power of two SpscRing requires. One packed transfer is 49152 complex
    // samples, so this is ten of them - 52 ms at 10 MS/s, against a pipeline
    // that asks for 10 ms chunks.
    static constexpr std::size_t kRingCapacitySamples() { return 1u << 19; }

    // The *Locked helpers assume devMutex_ is held. Public entry points take
    // it; privates never do, so open() can run a whole opening sequence under
    // one lock without recursing into it.
    bool controlOutLocked(airspy::VendorRequest r, std::uint16_t value, std::uint16_t index,
                          const std::uint8_t* data, std::size_t len, const char* what);
    // `moved`, when given, receives the byte count the device actually
    // answered with. VERSION_STRING_READ is as long as the firmware's string
    // and no longer, so a caller that turns the answer into text needs the
    // count rather than trusting a terminator the device never wrote.
    bool controlInLocked(airspy::VendorRequest r, std::uint16_t value, std::uint16_t index,
                         std::uint8_t* data, std::size_t len, const char* what,
                         std::size_t* moved = nullptr);

    bool setReceiverModeLocked(airspy::ReceiverMode mode, const char* what);
    bool readSampleRatesLocked();
    bool programRateIndexLocked(std::size_t index, const char* what);
    bool programFrequencyLocked(double hz, const char* what);
    bool programPackingLocked(bool on);
    bool programLnaLocked(int index);
    bool programMixerLocked(int index);
    bool programVgaLocked(int index);
    bool programLnaAgcLocked(bool on);
    bool programMixerAgcLocked(bool on);
    bool programCombinedLocked(int index, bool linearity);
    // Free mode on the radio: both AGCs as stored, then VGA, then MIXER and
    // LNA - each of those two only while its AGC is off.
    bool programFreeLocked();
    // Program `mode` with its stored values and make it the current mode.
    bool applyGainModeLocked(GainMode mode);
    // The decimation factors every listed rate divides into whole hertz.
    std::vector<unsigned> decimationChoicesLocked() const;
    // Shared by setSampleRateHz and setSampleRateHzExplicit - assumes
    // devMutex_ held. `crossDecimation` false restricts the search to the
    // CURRENT decimation (the plain method's contract); true searches every
    // (native rate, decimation) pair (the explicit method's).
    bool setSampleRateHzLocked(double hz, bool crossDecimation);
    bool programBiasTLocked(bool on);
    // SET_RF_PORT (profiles with several ports only): an IN, the port in the
    // index word, one byte answered - 1 for success.
    bool programRfPortLocked(std::size_t index, const char* what);
    // "setFoo() called with no <product> open" - the one sentence every setter
    // gives when nothing is open, in the profile's own word for the radio.
    std::string noDeviceSentence(const char* function) const;

    // Receiver off, clear the halt, RX, queue the bulk ring, spawn the reader
    // - libairspy's order (see start()). Assumes devMutex_ held and the
    // device open and not already running.
    bool startStreamingLocked();
    // Lower the reader's run flag, RX off, join the reader (bounded), tear the
    // bulk ring down. Idempotent; assumes devMutex_ held.
    void stopStreamingLocked();

    // The reader's recovery from a failed bulk read: the start sequence again,
    // on the reader thread and WITHOUT devMutex_ (the GUI thread may hold it
    // while it waits for this very thread to stop). Done - the ring is queued
    // again; Stopped - stop() got there first and nothing was restarted;
    // Failed - a step failed and `why` says which.
    enum class Rearm { Done, Stopped, Failed };
    static Rearm rearmStreamOn(ReaderLink& link, std::string& why);

    // THE READER'S OWN HELPERS ARE STATIC AND TAKE THE LINK, not `this`. An
    // abandoned reader outlives the AirspySource; a member function reaching
    // for a member of a destroyed object is precisely the defect the link was
    // introduced to prevent, and making these static is what stops the
    // compiler from letting one be written by accident.
    static void readerThreadBody(std::shared_ptr<ReaderLink> link);
    static void noteRead(ReaderLink& link, int ret, std::size_t samples, bool dropped);
    static std::string healthLineLocked(ReaderLink& link);  // link.healthMutex held

    // The only writers of the error slot, so no failure path can forget the
    // lock. noteTransportFault also raises faulted() and deviceDead(): a
    // transfer that FAILED on a device that was open is a device that has
    // gone, which is what an unplugged radio looks like from here.
    static void setErrorOn(ReaderLink& link, std::string msg);
    static void noteTransportFaultOn(ReaderLink& link, const char* what,
                                     const std::string& detail);
    void setError(std::string msg);
    void clearError();
    void noteTransportFault(const char* what, const std::string& detail);

    void setName(std::string n);

    // Resolves an args string against the transport's device list.
    bool resolveDevice(const std::string& args, cascade::usb::UsbDeviceInfo& out,
                       std::string& error);

    // Serialises control transfers against each other and against
    // start/stop/open/close. The reader thread does not take it (file header).
    mutable std::mutex devMutex_;

    // Owned, except after an abandonment - see the file header.
    std::unique_ptr<cascade::usb::UsbDevice> dev_;
    std::thread reader_;

    // Lock-free mirrors, so per-frame GUI readouts never wait behind a control
    // transfer in flight.
    std::atomic<bool> openMirror_{false};
    std::atomic<bool> running_{false};
    std::atomic<double> sampleRateHz_{0.0};
    std::atomic<double> centerFrequencyHz_{0.0};
    // Each mode's OWN values, kept while another mode is in use. LNA / MIXER
    // / VGA are Free mode's manual settings; the table modes program the
    // registers from their tables without touching these. The two table
    // indices start at the middle of their 0..21 range - libairspy has no
    // default for either, so one had to be chosen, and it only applies to a
    // radio the user has never set a table gain on.
    static constexpr int kDefaultTableIndex = 10;
    std::atomic<int> gainMode_{static_cast<int>(GainMode::Free)};
    std::atomic<int> lnaIndex_{0};
    std::atomic<int> mixerIndex_{0};
    std::atomic<int> vgaIndex_{0};
    std::atomic<int> linearityIndex_{kDefaultTableIndex};
    std::atomic<int> sensitivityIndex_{kDefaultTableIndex};
    std::atomic<bool> lnaAgc_{false};
    std::atomic<bool> mixerAgc_{false};
    // Decimation, and the rate the radio itself runs at (sampleRateHz_ is
    // that divided by the decimation).
    std::atomic<unsigned> decimation_{1};
    std::atomic<double> hardwareRateHz_{0.0};
    std::atomic<bool> biasT_{false};
    std::atomic<bool> packing_{false};
    // The index into the profile's ports of the one the radio last
    // acknowledged; 0 for a radio with one.
    std::atomic<std::size_t> portIndex_{0};

    mutable std::mutex nameMutex_;
    std::string name_;

    // Identity and the rate list, read once at open under devMutex_.
    std::uint8_t boardId_ = 0;
    std::string firmwareVersion_;
    std::string partIdSerialNo_;
    std::string model_;
    std::vector<double> rates_;      // ascending, as the panel wants them
    std::vector<std::size_t> rateIndex_;  // rates_[i] is the firmware's rateIndex_[i]
    // decimationChoices()'s answer, kept so that asking it takes no lock a transfer holds. choicesMutex_ is held only to copy it. With no rate read yet it is
    // what decimationChoicesLocked() says of an empty list: no decimation.
    void keepDecimationChoicesLocked();
    mutable std::mutex choicesMutex_;
    std::vector<unsigned> choices_{1u};

    // The test seam (see setTransportForTest). Empty opener means the real
    // WinUSB transport.
    std::vector<cascade::usb::UsbDeviceInfo> fakeDevices_;
    UsbOpenFn fakeOpener_;
    bool useFakeTransport_ = false;
};

}  // namespace cascade::source
