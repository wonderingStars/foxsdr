// The source abstraction every IQ producer implements: the signal generator,
// IQ file playback, and real hardware through SoapySDR.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <complex>
#include <cstddef>

namespace cascade::source {

// WHAT A SHORTFALL AGAINST sampleRateHz() MEANS (0.99.122, lane SF2). The engine divides the samples read() delivered in a minute by
// sampleRateHz() x the minute; this says what that share may be used for.
//   NotARadio  the source is slow by design, or paced by this program: the signal generator, a replayed file (paused, slowed or stepped), a
//              stream another program sends at whatever pace it likes. The share is never judged: it is never called short.
//   Radio      a radio, the default. Called short only under sink::kSourceShareShortBelow (a large shortfall): either the announced rate and
//              the counted samples are not SHOWN to be one unit (a vendor's library, a driver module), or the samples cross a network.
//   UsbRadio   a radio on this computer's own USB whose converter turns a fixed number of bytes into one counted sample at the rate the
//              hardware was programmed to: called short under sink::kSourceShareShortBelowUsb, and a shortfall raises the on-screen
//              "samples are not all arriving" warning (core/drop_warning.hpp).
enum class RateSupply { NotARadio, Radio, UsbRadio };

// Pull-based IQ sample source, consumed by the Pipeline's source thread.
//
// Pacing contract: selfPaced() distinguishes the two producer families.
//  - Self-paced sources (hardware) deliver samples at the rate the device
//    produces them: read() blocks (bounded, <= ~100 ms) until samples arrive,
//    so the calling loop needs no clock of its own.
//  - Free-running sources (signal generator, file playback) synthesize any
//    amount on demand: read() always fills n immediately and the caller must
//    pace consumption with a real-time clock, exactly as Pipeline already
//    paces SigGen.
//
// Threading: start/stop/setters are called from the GUI or control thread;
// read() only ever from the pipeline's source thread. Implementations
// document any further constraints.
class IqSource {
public:
    virtual ~IqSource() = default;

    // Begin producing (open the device / file). False on failure, with the
    // reason retrievable via lastError(). Idempotent when already running.
    virtual bool start() = 0;
    virtual void stop() = 0;  // idempotent
    virtual bool running() const = 0;

    virtual bool selfPaced() const = 0;

    virtual double sampleRateHz() const = 0;
    // See RateSupply. A cached answer: safe from any thread that may ask sampleRateHz().
    virtual RateSupply rateSupply() const { return RateSupply::Radio; }
    // False if the rate is fixed (file) or the device refused it.
    virtual bool setSampleRateHz(double hz) = 0;

    // AS setSampleRateHz, but for a caller asking for THIS rate deliberately -
    // a plugin preset, or a rate the user (or a browser/API request) picked by
    // hand - rather than a generic default an open asks for or a remembered
    // setting being restored (0.99.44 repair). Every source but AirspySource
    // has only one way to reach a given rate, so the default just forwards;
    // AirspySource overrides it because a raised decimation gives it several,
    // and only a deliberate request should be allowed to search across them
    // (see its own header for why).
    virtual bool setSampleRateHzExplicit(double hz) { return setSampleRateHz(hz); }

    // Center frequency is nominal for sources with no physical tuner (the
    // generator, files): they store and report it so the display stays
    // coherent, and return true.
    virtual double centerFrequencyHz() const = 0;
    virtual bool setCenterFrequencyHz(double hz) = 0;

    // THE RADIO'S OWN CRYSTAL CORRECTION (0.99.56, core/ppm_correction.hpp),
    // for a driver that can trim its own reference. hasFrequencyCorrection()
    // is a cached answer - safe from a per-frame draw, never a driver call.
    // setFrequencyCorrectionPpm() takes the correction in ppm (positive = the
    // crystal runs fast) and must leave the radio ON the frequency it reports
    // (the driver retunes as needed); false with lastError() when refused.
    // Default: no correction of its own - the application then corrects the
    // centre frequency by retuning (core::PpmMethod::Retune).
    virtual bool hasFrequencyCorrection() const { return false; }
    virtual bool setFrequencyCorrectionPpm(double ppm) {
        (void)ppm;
        return false;
    }

    // Pull up to n samples into dst; returns the count delivered. 0 means
    // "nothing available yet" for self-paced sources (caller retries) and is
    // never returned by free-running sources.
    virtual std::size_t read(std::complex<float>* dst, std::size_t n) = 0;

    // True once the producer has hit a failure it cannot recover from by
    // being read again — a device pulled mid-stream is the case this exists
    // for. read() still returns 0 in that state, which is indistinguishable
    // from "nothing available yet" on its own: without this flag a dead radio
    // and an idle one look identical to the caller, and the pipeline's source
    // loop retried a dead device forever (frozen spectrum, one pegged core).
    //
    // The pipeline's source thread polls it after every read and routes a
    // true into its thread-fault path, so an implementation that sets it MUST
    // also make lastError() safe to call from that thread — it is the fault
    // message. Latching is the implementation's choice; SoapySource clears on
    // open()/start().
    //
    // Default false: sources that cannot lose a device (the generator, file
    // playback) report their per-call failures through read()/lastError() and
    // need no override.
    virtual bool faulted() const { return false; }

    // True when the LAST read() returned no samples because the driver answered a transient OVERFLOW:
    // the device is alive and its data is waiting (a timeout, a dead handle, a corruption answer and a
    // hard error are NOT this). The pipeline's source thread asks right after read(), on the thread
    // that called it, and reads again at once instead of backing off (Pipeline::kMaxOverflowRetries).
    // Default false: every source that has no such answer keeps the back-off after an empty read.
    virtual bool lastReadWasOverflow() const { return false; }

    // Short human-readable identity for the Source menu ("Signal generator",
    // "IQ file: capture.wav", "SoapySDR: B200").
    virtual const char* name() const = 0;

    // Last failure description, empty string when none. Never nullptr.
    virtual const char* lastError() const = 0;
};

}  // namespace cascade::source
