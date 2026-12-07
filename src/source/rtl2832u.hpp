// The RTL2832U demodulator, over our own USB transport.
//
// WHAT THIS CHIP IS, because the register map only makes sense once you know.
// The RTL2832U is a DVB-T demodulator, not an SDR front end. Everything this
// class does is the sequence that persuades it to stop demodulating and hand
// the raw ADC stream to the host instead: power the demodulator, put its
// resampler in a mode where the decimation ratio is ours to choose, point its
// digital down-converter at the tuner's intermediate frequency, and read the
// result off a bulk endpoint as 8-bit unsigned interleaved I/Q.
//
// THE PROTOCOL, which is three addressing schemes wearing one control
// transfer. Request 0 on a vendor transfer reaches every block on the chip;
// which block, and whether it is a read or a write, lives in wIndex:
//
//   read  a block register : bmRequestType 0xC0, wValue = address,
//                            wIndex = block << 8
//   write a block register : bmRequestType 0x40, wValue = address,
//                            wIndex = (block << 8) | 0x10
//   read  a demod register : wValue = (address << 8) | 0x20, wIndex = page
//   write a demod register : wValue = (address << 8) | 0x20,
//                            wIndex = 0x10 | page
//
// and the I2C block (6) is a block whose "address" is the I2C slave address,
// so a tuner write is a block write whose payload is {register, value}. The
// tuner is only reachable while the demodulator's I2C REPEATER is switched on
// (demod page 1, register 0x01: 0x18 on, 0x10 off), which is why every tuner
// operation in this driver is bracketed.
//
// TWO ASYMMETRIES THAT LOOK LIKE BUGS AND ARE NOT, both taken from the
// behaviour of the chip rather than from taste:
//   - a two-byte WRITE is big-endian (high byte first) and a two-byte READ is
//     little-endian. Getting this backwards programmes a plausible-looking
//     wrong sample rate.
//   - every demod write is followed by a dummy demod READ of page 0x0a
//     register 0x01. The chip needs the extra bus cycle; without it writes
//     are intermittently dropped.
//
// A DEMOD WRITE THE CHIP REFUSES AT ONCE is followed by that same read and
// sent once more (demodWriteReg). On some AMD computers a streaming dongle
// answers STALL to demodulator and tuner writes until it is unplugged; the same
// is reported for librtlsdr on a Linux AMD board, where the read between the
// two tries was what let the second through (steve-m/librtlsdr pull request
// 58). NOT proved on a machine of ours: the cause is unknown.
//
// INDEPENDENT IMPLEMENTATION. The register addresses, initialisation values
// and PLL/resampler arithmetic here are facts about the RTL2832U silicon.
// librtlsdr (GPL-2.0) was consulted as documentation for what those facts
// are; no code, comment, structure or name was taken from it, and none of it
// is linked into this product. See THIRD-PARTY-LICENSES.txt.
//
// THREADING. This class is not internally locked. Its owner (RtlSdrSource)
// serialises every entry with its own device mutex, exactly as SoapySource
// serialises entry into a vendor module, so only one thread is ever inside a
// transfer.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "usb/usb_device.hpp"

namespace cascade::source {

// The blocks request 0 can address. Named for what they are on the die.
enum class RtlBlock : std::uint8_t {
    Demod = 0,
    Usb = 1,
    Sys = 2,
    Tuner = 3,
    Rom = 4,
    Ir = 5,
    I2c = 6,
};

// The USB and system block registers this driver touches.
constexpr std::uint16_t kRegUsbSysCtl = 0x2000;
constexpr std::uint16_t kRegUsbEpaCtl = 0x2148;
constexpr std::uint16_t kRegUsbEpaMaxPkt = 0x2158;
constexpr std::uint16_t kRegSysDemodCtl = 0x3000;
constexpr std::uint16_t kRegSysGpo = 0x3001;
constexpr std::uint16_t kRegSysGpoe = 0x3003;
constexpr std::uint16_t kRegSysGpd = 0x3004;
constexpr std::uint16_t kRegSysDemodCtl1 = 0x300b;

// The crystal every RTL2832U dongle in the field runs from. Everything
// derived from it - the resampler ratio, the DDC frequency, the tuner's PLL
// reference - is wrong by the same proportion if this is wrong, which is
// exactly what the ppm correction exists to trim.
constexpr std::uint32_t kDefaultXtalHz = 28800000;

// The bulk endpoint the raw ADC stream arrives on, and the I/Q sample format
// it arrives in: one unsigned byte per component, I first.
constexpr std::uint8_t kBulkEndpoint = 0x81;

class Rtl2832u {
public:
    // `dev` must outlive this object. `controlTimeoutMs` bounds every control
    // transfer made through it (the caller owns the number so the whole
    // driver's waits live in one place - see rtlsdr_source.cpp).
    Rtl2832u(usb::UsbDevice& dev, unsigned controlTimeoutMs)
        : dev_(dev), controlTimeoutMs_(controlTimeoutMs) {}

    // --- raw register access ------------------------------------------------
    // All return false on a transfer failure, with lastError() set. The read
    // forms return a negative value on failure so a caller can tell 0x00 from
    // "the device did not answer".

    bool writeArray(RtlBlock block, std::uint16_t addr, const std::uint8_t* data,
                    std::uint8_t len);
    bool readArray(RtlBlock block, std::uint16_t addr, std::uint8_t* data, std::uint8_t len);
    bool writeReg(RtlBlock block, std::uint16_t addr, std::uint16_t value, std::uint8_t len);
    int readReg(RtlBlock block, std::uint16_t addr, std::uint8_t len);
    bool demodWriteReg(std::uint8_t page, std::uint16_t addr, std::uint16_t value,
                       std::uint8_t len);
    int demodReadReg(std::uint8_t page, std::uint16_t addr, std::uint8_t len);

    // --- the I2C repeater and the tuner bus ---------------------------------
    //
    // A TUNER TRANSFER THE CHIP REFUSES IS RETRIED. Measured on the bench
    // R820T with every CPU on the machine busy (2026-09-30): single-byte tuner
    // writes were refused with Windows error 31 (ERROR_GEN_FAILURE) while
    // demodulator writes on the same pipe never failed, and the same write
    // sent again, after the I2C repeater was switched back on, was accepted.
    // A refusal is retried a bounded number of times inside a window shorter
    // than one control timeout, so a transfer that timed out (a radio that has
    // stopped answering) is never retried.
    bool setI2cRepeater(bool on);
    bool i2cWrite(std::uint8_t slave, const std::uint8_t* data, std::uint8_t len);
    bool i2cRead(std::uint8_t slave, std::uint8_t* data, std::uint8_t len);
    // Tuner transfers that were refused and then recovered by a retry, since
    // this object was made.
    int i2cRecovered() const { return i2cRecovered_; }
    // One register, the shape a tuner probe wants. Negative when the slave
    // did not answer.
    int i2cReadReg(std::uint8_t slave, std::uint8_t reg);

    // --- refused writes -----------------------------------------------------

    // Demodulator writes refused at once and then accepted on the second try, after a read, since this object was made.
    int demodRecovered() const { return demodRecovered_; }

    // THE FIRST CONTROL WRITE THE CHIP REFUSED (or that timed out), for the log. Numbers and closed-list words only: it goes out with reports.
    struct RefusedWrite {
        RtlBlock block = RtlBlock::Demod;
        std::uint8_t page = 0;            // demodulator writes only
        std::uint16_t addr = 0;           // the register; for the I2C block the slave address
        long long tookMs = 0;             // how long the refused transfer took
        long long sincePreviousMs = -1;   // from the end of the transfer before it; -1 when there was none
        int readAfter = -1;               // the dummy read after it: -1 not sent, 0 not answered, 1 answered
        int secondTry = -1;               // -1 not made, 0 refused, 1 accepted
        std::string said;                 // the transport's own words, Windows error included
    };
    // Called ONCE, from inside the write that was refused, after its second try. Set it after the bring-up, whose tuner probes are refused on purpose;
    // an empty function (the default) records nothing.
    void setRefusalReport(std::function<void(const RefusedWrite&)> report) { refusalReport_ = std::move(report); }

    // --- bring-up -----------------------------------------------------------

    // Powers the demodulator, configures the USB endpoint, loads the FIR
    // coefficients and puts the chip in SDR mode. This is the sequence that
    // turns a DVB-T receiver into an ADC with a USB port.
    bool initBaseband();

    // Powers the demodulator and ADCs back down. Called on close; safe to
    // call on a device that never came up.
    bool deinitBaseband();

    // The digital down-converter's frequency, in Hz. Positive `hz` shifts the
    // spectrum DOWN by that much, which is how the R82xx's 3.57 MHz IF is
    // brought to baseband without a second mixer.
    bool setIfFreqHz(std::uint32_t hz);

    // Trims the resampler's idea of the crystal, in parts per million.
    bool setFreqCorrectionPpm(int ppm);
    int freqCorrectionPpm() const { return ppm_; }

    // The rates the resampler can actually produce. Anything outside these
    // two windows is refused rather than silently coerced to something the
    // chip will not deliver.
    static bool rateSupported(std::uint32_t hz);
    static std::vector<double> supportedRatesHz();

    // Programmes the resampler. `actualHz` receives the rate the chip will
    // really run at, which differs from the request whenever the ratio does
    // not divide evenly - the same number librtlsdr prints as "Exact sample
    // rate is". False (and actualHz untouched) for an unsupported rate.
    bool setSampleRate(std::uint32_t requestedHz, double& actualHz);
    double sampleRateHz() const { return sampleRateHz_; }

    // The crystal as the resampler sees it: the nominal 28.8 MHz with the ppm
    // correction applied. The tuner's PLL reference is derived from the same
    // number, which is why a ppm change retunes as well as re-rates.
    std::uint32_t correctedXtalHz() const;
    std::uint32_t nominalXtalHz() const { return xtalHz_; }

    // --- modes --------------------------------------------------------------

    // The demodulator's own digital AGC. Distinct from the tuner's AGC: this
    // one scales the samples after the ADC.
    bool setDemodAgc(bool on);

    // Direct sampling taps the ADC input straight off a pin, bypassing the
    // tuner entirely - the only way a dongle whose tuner starts at 24 MHz
    // hears HF at all. 0 off, 1 the I branch, 2 the Q branch (which is what
    // the direct-sampling modification on most dongles wires).
    bool setDirectSampling(int mode);
    int directSampling() const { return directSampling_; }

    // One GPIO pin as an output, and its level. GPIO 0 is the bias tee on
    // every dongle that has one; GPIO 5 is the upconverter switch on an
    // RTL-SDR Blog V4.
    bool setGpioOutput(std::uint8_t gpio);
    bool setGpioBit(std::uint8_t gpio, bool high);
    bool setBiasTeeGpio(std::uint8_t gpio, bool on);
    bool setBiasTee(bool on) { return setBiasTeeGpio(0, on); }

    // --- streaming ----------------------------------------------------------

    // Empties the endpoint FIFO so the first buffer after a start is aligned
    // on an I sample rather than half way through one. Toggling EPA_CTL is
    // the documented way; skipping it is why a freshly started stream can
    // come up with I and Q swapped.
    bool resetBuffer();

    // --- identity -----------------------------------------------------------

    // A USB string descriptor by index. Empty when the device has no such
    // string. Used only to recognise an RTL-SDR Blog V4, whose manufacturer
    // and product strings are the only thing that distinguishes it from any
    // other R828D dongle - which is why "empty" must mean "the device says
    // it has none", never "the request was one no device answers". See the
    // 255-byte ceiling in rtl2832u.cpp.
    std::string stringDescriptor(std::uint8_t index);
    // The manufacturer and product strings AT THE INDICES THE DEVICE
    // DESCRIPTOR NAMES, not at a guessed 1 and 2: iManufacturer and iProduct
    // are fields, and a device is free to put them anywhere. Empty when the
    // device descriptor cannot be read AND the conventional index answers
    // nothing.
    std::string manufacturer();
    std::string product();

    // The first `len` bytes of the configuration EEPROM. Byte 7 bit 1 clear
    // means "this dongle's bias tee is wired to be always on".
    bool readEeprom(std::uint8_t* data, std::uint8_t offset, std::uint8_t len);

    const std::string& lastError() const { return lastError_; }
    void clearError() { lastError_.clear(); }

    // True once a transfer has failed. The owner turns this into faulted().
    bool failed() const { return failed_; }

    // THE KEEP-GOING TOKEN (the re-open, rtlsdr_source.cpp). When set and it reads false, every transfer this object would make returns failure at
    // once without calling the transport, so a bring-up in progress when stop() is called ends within the one transfer already in flight. Null
    // (the default) means no token: nothing changes for any other user of this class.
    void setKeepGoing(const std::atomic<bool>* token) { keepGoing_ = token; }
    // AN OVERALL BOUND for the same bring-up: from this moment every transfer returns failure at once once `until` has passed, and deadlineExpired() says
    // it was the clock and not a stop() that ended it. A default (zero) time point means no bound, which is what every user of this class but the re-open has.
    void setDeadline(std::chrono::steady_clock::time_point until) { deadline_ = until; }
    bool deadlineExpired() const { return deadlineHit_.load(std::memory_order_relaxed); }
    // A LIVENESS BEAT: the steady-clock nanoseconds are stored here before every transfer, so a watchdog that reads the beat does not take a long bring-up for a
    // wedged thread. Null (the default) stores nothing.
    void setBeat(std::atomic<std::int64_t>* beat) { beat_ = beat; }
    // A CONTROL-TRANSFER TRACE (diagnostic only, 2026-11-25): when the last transfer through this object ENDED (steady-clock nanoseconds, 0 = none yet) and how many are
    // inside the transport right now. Two relaxed atomics around each transfer; the reader's "stream stopped" line reads them. Null (the default) records nothing.
    struct ControlTrace {
        std::atomic<std::int64_t> lastEndNs{0};
        std::atomic<int> inFlight{0};
    };
    void setTrace(ControlTrace* trace) { trace_ = trace; }

    // ONE OPERATION COSTS AT MOST ONE TIMEOUT (lane E43). Every transfer is bounded by the control timeout, but one operation is many transfers (a gain
    // change is about twenty register writes inside two repeater brackets): on a bus that has stopped answering, each of them waited out its own timeout and a
    // single gain change held the caller for ten seconds. Once a transfer has TIMED OUT (it ran for the whole bound and failed), the rest of that operation's
    // transfers fail at once without calling the transport. The caller marks where an operation begins with beginOperation(): the next operation tries the
    // bus afresh, so a dongle that answers again is usable again, at the cost of one timeout per operation while it does not. Callers hold the device lock.
    void beginOperation() {
        // lastError() NAMES THIS OPERATION'S FAILING TRANSFER, not the first one since the open: an RTL-SDR Blog V4's refusals all read as its own tuner probe.
        lastError_.clear();
        // WRITES REFUSED AT ONCE, IN A ROW (lane C, 0.99.118): an operation whose last transfer was refused straight away (not a timeout) and that no later transfer
        // of its own made good counts one; an operation that did transfer and ended well starts the count again; an operation that moved nothing leaves it alone.
        if (opRefusedAtOnce_) {
            ++refusedOpsInARow_;
        } else if (opMovedData_) {
            refusedOpsInARow_ = 0;
        }
        opRefusedAtOnce_ = false;
        opMovedData_ = false;
        opTimedOut_ = false;
    }
    // HOW MANY OPERATIONS IN A ROW, THE CURRENT ONE INCLUDED, ENDED IN A TRANSFER THE BUS REFUSED AT ONCE (Windows error 31 comes back in tens of milliseconds, a timeout
    // takes the whole bound). Zero for a bus that answers. Callers hold the device lock.
    int refusedOperationsInARow() const { return refusedOpsInARow_ + (opRefusedAtOnce_ ? 1 : 0); }
    // True from a transfer that timed out until the next beginOperation().
    bool operationTimedOut() const { return opTimedOut_; }

private:
    bool stopped() const {
        if (keepGoing_ != nullptr && !keepGoing_->load(std::memory_order_relaxed)) { return true; }
        if (deadline_ != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= deadline_) {
            deadlineHit_.store(true, std::memory_order_relaxed);
            return true;
        }
        return false;
    }
    std::chrono::steady_clock::time_point deadline_{};
    mutable std::atomic<bool> deadlineHit_{false};
    std::atomic<std::int64_t>* beat_ = nullptr;
    ControlTrace* trace_ = nullptr;
    int ctlOut(std::uint8_t requestType, std::uint8_t request, std::uint16_t value, std::uint16_t index, const std::uint8_t* data, std::size_t len);
    int ctlIn(std::uint8_t requestType, std::uint8_t request, std::uint16_t value, std::uint16_t index, std::uint8_t* data, std::size_t len);
    const std::atomic<bool>* keepGoing_ = nullptr;
    void note(const char* what);
    // After a transfer that failed: did it run the whole bound (a timeout, not a refusal)? Then the rest of the operation is not tried.
    void noteIfTimedOut(std::chrono::steady_clock::time_point began);
    void noteResult(int r, std::chrono::steady_clock::time_point began);   // after every transfer: the timeout and the refused-at-once accounts
    void noteTiming(std::chrono::steady_clock::time_point began);   // after every transfer that reached the transport: what RefusedWrite reports
    // True when the write that just failed is the first to be reported: its facts are then in refusal_, and the caller adds the second try and sends it.
    bool claimRefusal(RtlBlock block, std::uint8_t page, std::uint16_t addr);
    // A refused request that a second try got through, either kind: counted once per open and per kind, and logged.
    void noteRetryRecovered(bool demodulator, bool i2cOut, int number);
    // One tuner transfer with the bounded retry described above.
    bool i2cTransfer(bool out, std::uint8_t slave, std::uint8_t* data, std::uint8_t len);
    // The string index the device descriptor names at `offset` (14
    // iManufacturer, 15 iProduct), or `fallback` when the device descriptor
    // cannot be read.
    std::uint8_t stringIndex(int offset, std::uint8_t fallback);

    usb::UsbDevice& dev_;
    unsigned controlTimeoutMs_;
    std::uint32_t xtalHz_ = kDefaultXtalHz;
    int ppm_ = 0;
    double sampleRateHz_ = 0.0;
    int directSampling_ = 0;
    std::string lastError_;
    bool failed_ = false;
    int i2cRecovered_ = 0;
    int demodRecovered_ = 0;
    std::function<void(const RefusedWrite&)> refusalReport_;
    RefusedWrite refusal_;
    bool refusalClaimed_ = false;
    bool lastSent_ = false;   // the last ctlOut/ctlIn reached the transport (the token or an earlier timeout did not stop it)
    long long lastTookMs_ = 0;
    long long lastSincePreviousMs_ = -1;
    std::chrono::steady_clock::time_point previousEnd_{};
    bool opTimedOut_ = false;
    bool opRefusedAtOnce_ = false;
    bool opMovedData_ = false;
    int refusedOpsInARow_ = 0;
};

}  // namespace cascade::source
