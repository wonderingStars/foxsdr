// Pipeline implementation. Pacing approach (documented per task):
//
// For FREE-RUNNING sources (selfPaced() == false: the generator, files) the
// source thread reads ~10 ms chunks and sleeps to ABSOLUTE deadlines
// (steady_clock, sleep_until, next += period) rather than sleeping a fixed
// duration per chunk. Windows' default timer granularity (~15.6 ms) makes any
// single sleep overshoot badly, but with absolute deadlines an overshoot is
// followed by zero-sleep catch-up chunks until the schedule is level again, so
// the *average* sample rate self-corrects to well within the ~20% tolerance.
// 10 ms chunks keep stop() latency low without busy-spinning. If the thread
// falls more than 250 ms behind (suspend, debugger, load spike) the schedule
// resyncs to "now" instead of bursting an unbounded backlog.
//
// For SELF-PACED sources (hardware) the DEVICE is the clock: read() blocks
// (bounded) until samples exist, so the loop just reads and writes the ring
// with no pacing sleep at all — any sleep of our own would let a real-time
// device's samples pile up and be lost. Zero returns (a bounded block that
// timed out empty) are retried immediately; the bound on read() is also what
// lets stop()/setSource() quiesce the thread promptly (see setSource).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/pipeline.hpp"
#include "core/stall_context.hpp"

#include "core/diag_log.hpp"
#include "core/leak_on_purpose.hpp"
#include "core/plugin_runner.hpp"
#include "core/thread_beats.hpp"
#include "core/thread_priority.hpp"
#include "dsp/limiter.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
#include <xmmintrin.h>   // _mm_setcsr: the flush-to-zero test seam
#endif

#include "core/recorder.hpp"
#include "core/replay_ring.hpp"   // screen lane S3
#include "core/session_player.hpp"   // sessions (RB1)
#include "core/session_writer.hpp"

namespace cascade::core {

namespace {

constexpr double kTwoPi = 6.283185307179586476925286766559;

// See Pipeline::setDspFlushDenormalsForTest: ON by default (the measurement in tests/test_dsp_denormal_cost.cpp: a block whose samples are
// denormal floats takes 5.7 times as long without it).
std::atomic<bool> g_dspFlushDenormals{true};

// See Pipeline::setDspStartDelayForTest and setDspBlockDelayForTest.
std::atomic<int> g_dspStartDelayMs{0};
std::atomic<int> g_dspBlockDelayMs{0};
// See Pipeline::setDspBlockLoadForTest and probeDspMxcsrForTest. g_dspBlockSeam is non-zero while ANY per-block seam is armed, so the DSP
// loop's cost when none is (always, in the application) is that one relaxed load per block.
std::atomic<int> g_dspBurnMs{0};
std::atomic<int> g_dspSleepInSpanMs{0};
std::atomic<int> g_dspHostAudioDelayMs{0};
std::atomic<bool> g_dspProbeMxcsr{false};
std::atomic<std::uint32_t> g_dspMxcsrSeen{0};
std::atomic<int> g_dspBlockSeam{0};
void refreshBlockSeam() {
    const bool on = g_dspBlockDelayMs.load(std::memory_order_relaxed) > 0 || g_dspBurnMs.load(std::memory_order_relaxed) > 0 ||
                    g_dspSleepInSpanMs.load(std::memory_order_relaxed) > 0 || g_dspProbeMxcsr.load(std::memory_order_relaxed) ||
                    g_dspHostAudioDelayMs.load(std::memory_order_relaxed) > 0;
    g_dspBlockSeam.store(on ? 1 : 0, std::memory_order_relaxed);
}

// The program's age, from this translation unit's static initialisation (see Pipeline::processMsAtFirstDrain).
const std::chrono::steady_clock::time_point g_processStart = std::chrono::steady_clock::now();

// THE DSP THREAD'S HEARTBEAT (core/thread_beats.hpp, docs/engine-stage4.md 6.27). dspThreadMain registers the thread and points
// this at its registration for as long as the loop runs; processAudioBlock - which only ever runs on that thread - says where in
// the block it is, so a report names the step ("plugin-iq", "audio-lock", "plugin-audio") and not just "the DSP thread". A
// thread_local rather than a member: no other thread reads it, and a Pipeline that is torn down and rebuilt starts clean.
// Two relaxed stores and a clock read per call; six calls a block, a block every 10-20 ms.
thread_local cascade::core::beats::Registration* t_dspBeat = nullptr;

// THE BEAT WORDS, as an index (2026-11-23): the same words the heartbeat has always carried, now also the phases the minute's gap accounting
// attributes time to. A phase is the span from one dspBeat call to the next.
enum DspPhase : unsigned {
    kPhRing, kPhIqCorr, kPhSpectrum, kPhAudioLock, kPhTaps, kPhPluginIq, kPhPatch, kPhDemod, kPhPluginAudio, kPhHostAudio, kPhPluginChain, kPhSink, kPhCount
};
// "plugin-audio" is ONLY the call into the plugins' audio taps; "host-audio" is the host's own audio chain after it (AGC, squelch, resampler,
// notch, noise reduction, equaliser): the review of 70d16f00 found the one word covering both.
constexpr const char* kDspPhaseNames[kPhCount] = {"ring",      "iq-corr",      "spectrum",     "audio-lock",   "taps",         "plugin-iq",
                                                  "patch",     "demod",        "plugin-audio", "host-audio",   "plugin-chain", "sink"};
static_assert(kPhCount <= 16, "the gap mark packs the phase index in four bits");

// THE LONGEST GAP BETWEEN TWO RING READS, and the phase the thread spent most of it in. DSP thread only (thread_local), written to the
// pipeline's atomic through t_gapMark; ONE clock read per beat, shared with the thread's heartbeat (Registration::beat(phase, now)).
struct DspGapTrack {
    std::chrono::steady_clock::time_point lastRead{};     // the previous "ring" beat
    std::chrono::steady_clock::time_point phaseSince{};
    std::uint64_t ns[kPhCount] = {};                      // time per phase since lastRead
    DspPhase phase = kPhRing;
    bool have = false;
};
thread_local DspGapTrack t_gap;
thread_local std::atomic<std::uint64_t>* t_gapMark = nullptr;   // Pipeline::dspGapLongestPacked_, set by dspThreadMain
// THE TIME EACH PHASE TOOK, SUMMED OVER THE SESSION (2026-11-23, "where the time goes"): the same spans the gap accounting above measures, added to
// the pipeline's per-phase totals (Pipeline::dspPhaseNs), so the minute can say "demod 31000 ms, spectrum 9000 ms" and not only the phase of its
// longest gap. No extra clock read: the span is the difference of the two timestamps dspBeat already holds. Single writer (this thread), so a
// relaxed load and store - no locked instruction.
thread_local std::atomic<std::uint64_t>* t_phaseTotals = nullptr;   // Pipeline::dspPhaseNs_[kPhCount], set by dspThreadMain

// TEST SEAM (never set by the application): extra processor time, in microseconds, burned inside one phase of every block; see
// Pipeline::setDspPhaseLoadForTest. g_dspBlockSeam (below, refreshBlockSeam) is non-zero while this or any other per-block seam is armed.
std::atomic<int> g_dspPhaseBurnUs[kPhCount] = {};
std::atomic<int> g_dspPhaseBurnAny{0};
void burnMicroseconds(int us) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    volatile double sink = 1.0;
    while (std::chrono::steady_clock::now() < until) { sink = sink * 1.0000001 + 1e-9; }
}

inline void dspBeat(DspPhase p) {
    if (t_dspBeat == nullptr) { return; }
    const auto now = std::chrono::steady_clock::now();
    t_dspBeat->beat(kDspPhaseNames[p], now);   // (the same timestamp: the heartbeat used to read the clock again)
    DspGapTrack& g = t_gap;
    if (g.have) {
        const std::uint64_t spanNs = static_cast<std::uint64_t>(std::max<long long>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(now - g.phaseSince).count()));
        g.ns[g.phase] += spanNs;
        if (t_phaseTotals != nullptr) {
            std::atomic<std::uint64_t>& total = t_phaseTotals[g.phase];
            total.store(total.load(std::memory_order_relaxed) + spanNs, std::memory_order_relaxed);
        }
        if (p == kPhRing) {
            // A GAP CLOSES: from the previous ring read to this one.
            const std::uint64_t total = static_cast<std::uint64_t>(std::max<long long>(0, std::chrono::duration_cast<std::chrono::nanoseconds>(now - g.lastRead).count()));
            if (t_gapMark != nullptr) {
                const std::uint64_t capped = std::min<std::uint64_t>(total, (std::uint64_t{1} << 59));
                std::uint64_t seen = t_gapMark->load(std::memory_order_relaxed);
                if ((capped << 4) > seen) {
                    unsigned best = 0;
                    for (unsigned i = 1; i < kPhCount; ++i) { if (g.ns[i] > g.ns[best]) { best = i; } }
                    const std::uint64_t packed = (capped << 4) | best;
                    while (packed > seen && !t_gapMark->compare_exchange_weak(seen, packed, std::memory_order_relaxed)) {
                    }
                }
            }
            for (std::uint64_t& v : g.ns) { v = 0; }
            g.lastRead = now;
        }
    } else if (p == kPhRing) {
        g.have = true;
        g.lastRead = now;
    }
    g.phase = p;
    g.phaseSince = now;
    // (test seam: the load is burned AFTER the phase began, so the span above - and the minute's accounting - charges it to this phase.)
    if (g_dspPhaseBurnAny.load(std::memory_order_relaxed) != 0) {
        if (const int us = g_dspPhaseBurnUs[p].load(std::memory_order_relaxed); us > 0) { burnMicroseconds(us); }
    }
}

// THE RING'S DEPTH, IN TIME: at least kRingSeconds of the SOURCE's rate, at
// least 4 source chunks (a chunk is 10 ms of that rate, sourceThreadBody), at
// least 8 FFT blocks so accumulation never starves at low sample rates, rounded
// up to a power of two because SpscRing requires it, and never more than
// kRingMaxSamples (64 MB of complex float).
//
// WHY A QUARTER OF A SECOND (GitHub issue 6, the 0.99.90 report). The ring used
// to be 4 chunks: 40 ms rounded up, so 65 ms at 2 and 4 MS/s and 44 ms at
// 3 MS/s. A tester's RSPduo at 4 MS/s crackled constantly while the SDRplay
// service streamed cleanly: his health line counted 825 reads a minute that
// waited their whole 20 ms bound for nothing, and a longest callback gap of
// 43 ms. The service hands its samples over in runs, 13 to 14 times a second,
// with 20 to 43 ms of silence between them - and when a silence ended, the
// run reached this ring late. The source thread had backed off for "1 ms"
// after its timed-out read, which on a Windows machine that has not asked for
// a finer timer is 15.6 ms (measured, tests/test_pipeline_throughput.cpp);
// the DSP thread sleeps the same "1 ms" when the ring runs dry. 43 ms of
// silence plus two such sleeps is more than 65 ms of ring, and the overflow
// was 0.66 to 0.88 % of every minute - the share that test measures against
// a source behaving as his service did. A quarter of a second rides out every
// silence that log shows several times over. Depth here is headroom, not
// latency: the DSP thread drains whatever is there as soon as it is there.
//
// `rateHz` is the SOURCE's rate. The ring used to be sized once, in the
// constructor, from the rate the pipeline was BUILT at - 2 MS/s in the app -
// so a 20 MS/s source handed the ring 200000 samples per read and a third of
// every chunk was dropped with the DSP thread idle. It is re-sized for the
// incoming source at each source-thread spawn (start(), setSource()), never
// below the construction size; see ringCapacityForActiveSourceLocked() and
// resizeRingLocked().
constexpr double kRingSeconds = 0.25;
constexpr std::size_t kRingMaxSamples = std::size_t{1} << 23;  // 8388608 samples, 64 MB

std::size_t ringCapacityFor(double rateHz, std::size_t fftSize) {
    double want = kRingSeconds * rateHz;
    const double chunks = 4.0 * rateHz * 0.010;
    if (want < chunks) { want = chunks; }
    const double blocks = 8.0 * static_cast<double>(fftSize);
    if (want < blocks) { want = blocks; }
    std::size_t cap = 1;
    while (static_cast<double>(cap) < want && cap < kRingMaxSamples) { cap <<= 1; }
    return cap;
}

// --- Audio chain constants ---------------------------------------------------

// Target channel rate: the VFO decimation is chosen as round(rate / 200 kHz)
// (clamped >= 1) so the channel lands as close to 200 kHz as an integer
// decimation allows — wide enough for WFM (+/-75 kHz deviation plus guard)
// while cutting the demod/AGC/squelch work to a small fraction of the input
// rate. For any input rate >= 300 kHz this puts the channel in
// [150 kHz, 250 kHz]; below 300 kHz the decimation is 1 and the channel IS
// the input.
constexpr double kTargetChannelRateHz = 200000.0;

// WHEN round(rate / 200 kHz) DOES NOT DIVIDE THE RATE EXACTLY. The channel
// rate has to be an exact integer (acceptedInputRate below), and the nominal
// decimation often does not give one for rates radios really offer: 2.56 MS/s
// on an RTL-SDR is 13 x 196923.08, 2.88 MS/s is 14 x 205714.29, 2.5 MS/s on
// an Airspy R2 is 13 x 192307.69. Through 0.99.28 those rates were simply
// REFUSED, and a refusal is worse than it sounds: the radio streams at the new
// rate while the chain, the spectrum span and every decoder stay on the old
// one (a beta tester's RTL-SDR at 2.56 MS/s).
//
// So when the nominal decimation fails, every OTHER decimation whose channel
// lands in [kMinChannelRateHz, kMaxChannelRateHz) is tried, and one that
// divides the rate exactly is used:
//  - the range is the one the rest of the chain already runs in: at least
//    150 kHz, the narrowest channel the nominal rule has always produced (a
//    300 kHz input), and under 300 kHz, which the resampler construction in
//    setInputRateHz states it relies on and which is the widest channel a
//    decimation-1 input below 300 kHz has always had;
//  - a channel that passes the default 150 kHz WFM filter unclipped (the Vfo
//    clamps a bandwidth to 0.9 x the channel rate, so at least 150 k / 0.9 =
//    166.7 kHz) is preferred over one that does not: 2.56 MS/s could be
//    16 x 160 kHz, nearer 200 kHz, but that clips broadcast FM to 144 kHz,
//    and 10 x 256 kHz does not;
//  - among those, the channel nearest 200 kHz, and on a tie the wider one.
// A rate whose nominal decimation already divides it exactly is untouched,
// so every rate accepted before keeps exactly the channel it had.
constexpr double kMinChannelRateHz = 150000.0;
constexpr double kMaxChannelRateHz = 300000.0;  // exclusive
constexpr double kWfmUnclippedChannelHz = 150000.0 / 0.9;

// The input rates setInputRateHz accepts at all (see acceptedInputRate).
constexpr double kMinInputRateHz = 8000.0;
constexpr double kMaxInputRateHz = 61.44e6;

unsigned decimationForInputRate(double rateHz) {
    double d = std::round(rateHz / kTargetChannelRateHz);
    if (d < 1.0) { d = 1.0; }
    const unsigned nominal = static_cast<unsigned>(d);
    const double nominalChan = rateHz / d;
    if (nominalChan == std::floor(nominalChan)) { return nominal; }
    // A non-integer rate has no exact integer channel at any decimation, and
    // one outside the accepted range is refused anyway (the bound also keeps
    // the search short for whatever a constructor is handed); both keep the
    // nominal decimation, and acceptedInputRate refuses them.
    if (!(rateHz >= kMinChannelRateHz && rateHz <= kMaxInputRateHz) ||
        rateHz != std::floor(rateHz)) {
        return nominal;
    }
    const unsigned lo = static_cast<unsigned>(std::floor(rateHz / kMaxChannelRateHz)) + 1u;
    const unsigned hi = static_cast<unsigned>(std::floor(rateHz / kMinChannelRateHz));
    unsigned best = 0;
    bool bestUnclipped = false;
    double bestDist = 0.0;
    for (unsigned k = lo; k <= hi; ++k) {  // ascending: a tie keeps the wider channel
        if (std::fmod(rateHz, static_cast<double>(k)) != 0.0) { continue; }
        const double chan = rateHz / static_cast<double>(k);
        if (!(chan >= kMinChannelRateHz && chan < kMaxChannelRateHz)) { continue; }
        const bool unclipped = chan >= kWfmUnclippedChannelHz;
        const double dist = std::fabs(chan - kTargetChannelRateHz);
        if (best == 0 || (unclipped && !bestUnclipped) ||
            (unclipped == bestUnclipped && dist < bestDist)) {
            best = k;
            bestUnclipped = unclipped;
            bestDist = dist;
        }
    }
    return best != 0 ? best : nominal;
}

// Input-rate acceptance for setInputRateHz (documented in the header):
// [8 kHz, 61.44 MHz] AND an integer channel rate, because RationalResampler
// needs an exact integer L/M ratio for channelRate -> 48 kHz — a fractional
// channel rate could only be approximated, silently detuning all audio.
// A NaN rate fails the range test (every comparison with NaN is false).
// (kMinInputRateHz / kMaxInputRateHz are defined above, beside the
// decimation search that is bounded by them too.)

// A hardware rate readback is a double the device COMPUTED from a master
// clock and an integer divider, so it is very often not the round number that
// was requested: a B200 asked for 2.4 MS/s reports 2399999.992520 Hz.
//
// The exact-integer channel-rate test below then refuses it, because
// 2399999.99252 / 12 is 199999.99937... - and the refusal message, printed to
// zero decimals, reads "refused 2400000 S/s", which looks like nonsense. The
// real consequence is worse than cosmetic: the chain keeps its previous rate
// while the device streams at the new one, so every decoder is handed samples
// on a time base that is wrong by whatever the two rates differ by.
//
// So a readback within a hair of an integer is treated as that integer. The
// tolerance is relative, and deliberately tiny - 0.24 Hz at 2.4 MS/s, a tenth
// of a part per million, orders of magnitude below any crystal's own error and
// below what any decoder in this project can notice. A device genuinely
// running at a non-integer rate is still refused, because that is a rate the
// resampler truly cannot handle exactly.
double snapToIntegerRate(double rateHz) {
    const double nearest = std::round(rateHz);
    const double tolerance = std::max(1e-3, rateHz * 1e-7);
    return std::fabs(rateHz - nearest) <= tolerance ? nearest : rateHz;
}

// `snappedOut` is the rate the CHAIN should actually run at, and the caller
// must use it in place of the requested one: storing the raw readback while
// building the resampler from the snapped value would leave the pipeline
// reporting a rate it is not running.
bool acceptedInputRate(double rateHz, unsigned* decimOut, double* chanRateOut,
                       double* snappedOut) {
    if (!(rateHz >= kMinInputRateHz && rateHz <= kMaxInputRateHz)) {
        return false;
    }
    const double snapped = snapToIntegerRate(rateHz);
    const unsigned decim = decimationForInputRate(snapped);
    const double chanRate = snapped / static_cast<double>(decim);
    if (chanRate != std::floor(chanRate)) { return false; }
    *decimOut = decim;
    *chanRateOut = chanRate;
    *snappedOut = snapped;
    return true;
}

// Default channel bandwidth: 150 kHz, the standard WFM channel width (Carson
// bandwidth of +/-75 kHz deviation with 15 kHz audio is ~180 kHz; 150 kHz is
// the conventional receiver setting and fits the 200 kHz channel's 0.9x clamp).
constexpr double kDefaultVfoBandwidthHz = 150000.0;
// The channel filter in USB, LSB and CW, as a multiple of the sideband width B
// the demodulator is given (see applyChannelBandwidthLocked). The filter is
// symmetric about the carrier and its -6 dB edge is half of this, so 4 puts
// that edge at 2 B: the sideband (flat to B, -6 dB at 1.2 B in the demodulator)
// passes with under 1 dB of extra droop, and anything beyond ~4 B is gone before
// it reaches the demodulator.
constexpr double kSidebandChannelFactor = 4.0;
// The decimation search above prefers channels this filter fits unclipped;
// it is declared there, before this constant, so the two are tied here.
static_assert(kWfmUnclippedChannelHz * 0.9 - kDefaultVfoBandwidthHz < 1e-6 &&
                  kDefaultVfoBandwidthHz - kWfmUnclippedChannelHz * 0.9 < 1e-6,
              "kWfmUnclippedChannelHz must be the default WFM bandwidth / 0.9");

// FM discriminator scaling. QuadDemod emits instantaneous frequency in
// rad/sample, so a full +/-75 kHz broadcast-WFM deviation peaks at
// 2*pi*75000/channelRate rad/sample (2.36 at 200 kHz). The chain wants that
// signal near 0.5 full scale BEFORE the AGC, so the AGC trims rather than
// rescues:  fmScale = 0.5 * channelRate / (2*pi*75000).
constexpr double kFmDeviationHz = 75000.0;

// AGC: target 0.5 full scale (6 dB of headroom above the nominal level before
// the sink's clip). Rates are per-sample at the channel rate (200 kHz here):
// attack 0.005 pulls an over-target onset down within ~1 ms; decay 0.0005
// raises a quiet signal to target over ~100-300 ms, slow enough not to pump
// the noise floor audibly in speech pauses. Max gain 100 (40 dB) bounds the
// wind-up on silence.
//
// The AGC now sees the INTERLEAVED two-channel stream (see the header), i.e.
// two samples per channel-rate instant, so the rates are halved to keep those
// same real-time constants. For mono content — every non-WFM mode, where the
// two channels are identical — the halved rate applied twice per sample
// reproduces the original single update to first order, so the audio level
// behaviour is unchanged from the mono-only build.
constexpr float kAgcTarget = 0.5f;
constexpr float kAgcAttack = 0.005f / 2.0f;
constexpr float kAgcDecay = 0.0005f / 2.0f;
constexpr float kAgcMaxGain = 100.0f;

// Audio post-processing defaults (all OFF, so a fresh install and every
// existing config sound exactly as they did before P7 added them).
constexpr float kDefaultNrStrength = 0.5f;
constexpr double kDefaultNotchHz = 1000.0;
constexpr double kDefaultNotchQ = 30.0;
// 512 bins at 48 kHz: 93.75 Hz resolution, 10.7 ms of noise-reduction
// latency, and the frame size both modules' constants were tuned against.
constexpr std::size_t kAudioFftSize = 512;

// S-meter ballistics: EMA alpha 0.0005 is a ~10 ms time constant at 200 kHz,
// steady under a 60 fps GUI poll without hiding real level changes.
constexpr float kMeterAlpha = 0.0005f;

// Rolling audio tap depth (test support): 4096 samples = 85 ms at 48 kHz,
// exactly the DFT window --selftest analyzes.
constexpr std::size_t kAudioTapSize = 4096;

// How long Pipeline::stop() waits for the source thread to actually exit
// after asking it to, before giving up and abandoning it (see stop()'s own
// comment and field report 4214EAE4). Generous relative to every legitimate
// exit path — SoapySource::stop() bounds its own driver-lock wait to 1.5 s
// (kControlLockWait in soapy_source.cpp) before this wait even starts, and a
// free-running source notices the cleared flags within one 10 ms chunk — so
// hitting this bound at all means the driver's read() genuinely never
// returned, not that the thread was merely slow.
constexpr std::chrono::seconds kSourceJoinWait{3};

// The spectrum choice (setSpectrum): the largest FFT it takes, the frame rate "automatic" means on the block path, and the figure the block's compensated tone level is lowered by to match the legacy
// estimator's uncompensated Blackman-Harris reading (20 log10 of that window's coherent gain, its first coefficient 0.35875).
constexpr std::size_t kSpectrumMaxFft = 131072;
constexpr double kAutoSpectrumFps = 30.0;
const float kLegacyToneOffsetDb = static_cast<float>(20.0 * std::log10(0.35875));

}  // namespace

Pipeline::Pipeline(Config cfg)
    : cfg_(cfg),
      builtin_(cfg.sampleRateHz),
      ringFloor_(ringCapacityFor(cfg.sampleRateHz, cfg.fftSize)),
      ring_(std::make_unique<cascade::dsp::SpscRing<std::complex<float>>>(ringFloor_)),
      estimator_(cfg.fftSize, cascade::dsp::WindowType::BlackmanHarris),
      vfoDecim_(decimationForInputRate(cfg.sampleRateHz)),
      vfoBandwidthHz_(kDefaultVfoBandwidthHz),
      vfo_(cfg.sampleRateHz, vfoDecim_, kDefaultVfoBandwidthHz),
      demod_(cfg.sampleRateHz / static_cast<double>(vfoDecim_)),
      agc_(kAgcTarget, kAgcAttack, kAgcDecay, kAgcMaxGain),
      // 2x the channel rate: the squelch gates the INTERLEAVED stream, so its
      // 5 ms ramp and 100 ms hold are only real-time if it is told the rate
      // it will actually be clocked at.
      squelch_(2.0 * cfg.sampleRateHz / static_cast<double>(vfoDecim_)),
      meter_(kMeterAlpha),
      resampler_(static_cast<unsigned>(kAudioRateHz + 0.5),
                 static_cast<unsigned>(cfg.sampleRateHz /
                                           static_cast<double>(vfoDecim_) +
                                       0.5)),
      resamplerR_(static_cast<unsigned>(kAudioRateHz + 0.5),
                  static_cast<unsigned>(cfg.sampleRateHz /
                                            static_cast<double>(vfoDecim_) +
                                        0.5)),
      resamplerD_(static_cast<unsigned>(kAudioRateHz + 0.5),
                  static_cast<unsigned>(cfg.sampleRateHz /
                                            static_cast<double>(vfoDecim_) +
                                        0.5)),
      audio_(std::make_shared<cascade::sink::AudioOut>()),
      tapBuf_(2 * kAudioTapSize, 0.0f) {
    active_ = &builtin_;  // the generator feeds the ring until setSource says otherwise
    airView_.bind(active_);  // no converter until the caller sets one
    estimator_.setAlpha(cfg.averagingAlpha);
    iqCorr_ = std::make_unique<cascade::dsp::IqCorrector>(cfg.sampleRateHz);
    mpxResampler_ = cascade::dsp::RationalResampler(static_cast<unsigned>(kMpxRateHz), static_cast<unsigned>(cfg.sampleRateHz / static_cast<double>(vfoDecim_) + 0.5));   // D4
    demod_.setMode(cascade::dsp::DemodMode::WFM);  // default mode per spec
    // WFM de-emphasis belongs to StereoFm, never to the discriminator (see the
    // ownership note in the header), so for the default mode this leaves the
    // demodulator flat — and for any other it hands over the user's constant.
    // Through the helper rather than a bare "off", because the same decision
    // is made at four points in this file and stating it four times is how
    // NFM came to have no de-emphasis at all. It runs before stereo_ exists,
    // which is why the helper touches demod_ only.
    applyDemodDeemphasisLocked();
    fmScale_ = static_cast<float>(
        0.5 * (cfg.sampleRateHz / static_cast<double>(vfoDecim_)) /
        (kTwoPi * kFmDeviationHz));
    rebuildChannelBlocks(cfg.sampleRateHz / static_cast<double>(vfoDecim_));
    // The AGC gates the interleaved stream: two samples per channel instant.
    agc_.setSampleRateHz(2.0 * cfg.sampleRateHz / static_cast<double>(vfoDecim_));
    // Post-resampler chain, fixed at the sink rate so no rate-follow touches
    // it. Everything starts disabled/bypassing: NoiseReduction at strength 0
    // is a bit-exact delay line and a disabled Notch does not even touch the
    // samples, so an untouched install is byte-for-byte the pre-P7 audio.
    notchL_ = std::make_unique<cascade::dsp::Notch>(kAudioRateHz, kDefaultNotchHz,
                                                    kDefaultNotchQ);
    notchR_ = std::make_unique<cascade::dsp::Notch>(kAudioRateHz, kDefaultNotchHz,
                                                    kDefaultNotchQ);
    notchL_->setEnabled(false);
    notchR_->setEnabled(false);
    autoNotchL_ = std::make_unique<cascade::dsp::AutoNotch>(
        kAudioRateHz, kAudioFftSize, kDefaultNotchQ);
    autoNotchR_ = std::make_unique<cascade::dsp::AutoNotch>(
        kAudioRateHz, kAudioFftSize, kDefaultNotchQ);
    autoNotchL_->setEnabled(false);
    autoNotchR_->setEnabled(false);
    nrL_ = std::make_unique<cascade::dsp::NoiseReduction>(kAudioRateHz, kAudioFftSize);
    nrR_ = std::make_unique<cascade::dsp::NoiseReduction>(kAudioRateHz, kAudioFftSize);
    nrL_->setEnabled(false);
    nrR_->setEnabled(false);
    nrL_->setStrength(kDefaultNrStrength);
    nrR_->setStrength(kDefaultNrStrength);
    // Open the default output device up front (not in start()) so a device
    // chosen through audio() before/between runs is never stomped by a later
    // start(); stop() leaves the stream open, playing silence once the ring
    // drains. A failed open (headless box) degrades to a deviceless sink:
    // write() still accepts samples, nothing ever blocks.
    if (cfg_.audioEnabled) { openAudioDevice(-1); }
    // The mirrors the per-frame getters read, seeded from the chain that has
    // just been built. No thread exists yet, so no lock is needed or taken -
    // and the input rate's mirror, which lives under the OTHER mutex, is
    // published here for the same reason.
    publishParamMirrorsLocked();
    mirrorInputRateHz_.store(cfg_.sampleRateHz, std::memory_order_relaxed);
}

void Pipeline::publishParamMirrorsLocked() {
    // Read from the LIVE objects, not from the arguments the setters were
    // given: notchFrequencyHz() and the channel rate are clamped/derived, and
    // mirroring an un-clamped request would have changed a readout while fixing
    // a stall. See the header for why these mirrors exist at all.
    mirrorVfoOffsetHz_.store(ritHz_ != 0.0 ? vfo_.offsetHz() - ritHz_ : vfo_.offsetHz(), std::memory_order_relaxed);   // wire-a: the dial's offset is the user's, without the receive clarifier
    mirrorChannelRateHz_.store(vfo_.channelRateHz(), std::memory_order_relaxed);
    mirrorDemodMode_.store(static_cast<int>(demod_.mode()), std::memory_order_relaxed);
    mirrorDeemphasisUs_.store(deemphasisUs_, std::memory_order_relaxed);
    mirrorStereoEnabled_.store(stereoEnabled_, std::memory_order_relaxed);
    mirrorAgcMode_.store(static_cast<int>(agc_.mode()), std::memory_order_relaxed);
    mirrorAgcFixedDb_.store(agc_.fixedGainDb(), std::memory_order_relaxed);
    mirrorNbEnabled_.store(vfo_.noiseBlankerEnabled(), std::memory_order_relaxed);
    mirrorNbThresholdDb_.store(vfo_.noiseBlankerThresholdDb(), std::memory_order_relaxed);
    // The post-resampler blocks do not exist yet on the constructor's first
    // pass (rebuildChannelBlocks runs before they are made), so each is guarded
    // rather than assumed - the alternative is a null dereference on every
    // construction, which is a worse bug than the one being fixed.
    if (nrL_) {
        mirrorNrEnabled_.store(nrL_->isEnabled(), std::memory_order_relaxed);
        mirrorNrStrength_.store(nrL_->strength(), std::memory_order_relaxed);
    }
    if (notchL_) {
        mirrorNotchEnabled_.store(notchL_->isEnabled(), std::memory_order_relaxed);
        mirrorNotchHz_.store(notchL_->frequencyHz(), std::memory_order_relaxed);
        mirrorNotchQ_.store(notchL_->q(), std::memory_order_relaxed);
    }
    if (autoNotchL_) {
        mirrorAutoNotchEnabled_.store(autoNotchL_->isEnabled(), std::memory_order_relaxed);
    }
}

void Pipeline::post(Command apply, Command mirrorNow) {
    {
        std::lock_guard<std::mutex> ql(cmdMutex_);
        // Under cmdMutex_, so the order of two posts' mirrors is the order of their
        // commands, and drainCommandsLocked() cannot publish between this store and
        // the push below.
        if (mirrorNow) { mirrorNow(); }
        cmdQueue_.push_back(std::move(apply));
        cmdPending_.store(true, std::memory_order_release);
    }
    // TRY, never wait: this is the whole point (see the header comment). Failing
    // means a DSP block - or another control thread - is inside the lock, and the
    // block that follows it applies the queue. A command can be left behind only
    // when the lock holder was past its last look at the queue, which is another
    // thread's setter finishing; it is applied by the next block, the next setter
    // or start(), whichever comes first.
    std::unique_lock<std::mutex> al(audioMutex_, std::try_to_lock);
    if (al.owns_lock()) { drainCommandsLocked(); }
}

void Pipeline::drainCommandsLocked() {
    for (;;) {
        {
            std::lock_guard<std::mutex> ql(cmdMutex_);
            if (cmdQueue_.empty()) {
                cmdPending_.store(false, std::memory_order_relaxed);
                // Every posted change has run, so the live objects ARE the latest
                // value of everything: the one moment their clamped/derived figures
                // are the right ones to publish.
                publishParamMirrorsLocked();
                return;
            }
            cmdScratch_.swap(cmdQueue_);
        }
        for (Command& c : cmdScratch_) { c(); }
        cmdScratch_.clear();  // keeps the capacity for the next swap
    }
}

void Pipeline::holdLockForTest(LockForTest which, int holdMs, std::atomic<bool>* acquired) {
    // THE ONE PLACE THIS FILE DELIBERATELY BLOCKS. See the declaration: it
    // exists so a test can hold the mutex the DSP thread holds across a block
    // and prove the GUI's getters no longer queue behind it.
    std::unique_lock<std::mutex> lk(which == LockForTest::Audio ? audioMutex_ : controlMutex_);
    if (acquired != nullptr) { acquired->store(true, std::memory_order_release); }
    std::this_thread::sleep_for(std::chrono::milliseconds(holdMs > 0 ? holdMs : 0));
}

void Pipeline::rebuildChannelBlocks(double chanRate) {
    // Both decoders bake the composite rate into their filter designs, so a
    // rate change replaces them outright. Settings that are user choices
    // (de-emphasis, force-mono) are re-applied; decoded CONTENT is not
    // carried over — a rate change is a stream discontinuity, and a PS name
    // that survived one would be exactly the stale readout resetRds() exists
    // to prevent.
    // The tone squelch's detectors listen at the channel rate too: rebuilt for it (a rate change is a discontinuity: the lock is forgotten).
    toneChanRateHz_ = chanRate;
    configureToneLocked();
    noiseSq_ = std::make_unique<cascade::dsp::NoiseSquelch>(chanRate);   // (the FM noise squelch listens at the channel rate: rebuilt with it, its settings put back)
    noiseSq_->setThresholdDb(noiseSqThresholdDb_);
    noiseSq_->setTailMs(noiseSqTailMs_);
    noiseSq_->setEnabled(noiseSqOn_);
    rebuildZoom(chanRate);   // S12: the zoom listens at the channel rate too
    afc_ = std::make_unique<cascade::dsp::AfcTracker>(chanRate);   // (the AFC measures at the channel rate: rebuilt with it, its settings put back)
    afc_->setPullInHz(afcPullHz_);
    afc_->setHoldHz(2.0 * afcPullHz_);
    afc_->setEnabled(afcOn_);
    afcAppliedHz_ = 0.0;
    passbandFilter_ = std::make_unique<cascade::dsp::IfFilter>(chanRate);   // (the passband's band-pass runs at the channel rate: rebuilt with it; the next block sets its edges again)
    sam_ = std::make_unique<cascade::dsp::SyncAm>(chanRate);   // (the synchronous AM detector runs at the channel rate: rebuilt with it, its sideband put back)
    sam_->setSideband(samKind_ == 2 ? cascade::dsp::SyncAm::Sideband::Upper : (samKind_ == 3 ? cascade::dsp::SyncAm::Sideband::Lower : cascade::dsp::SyncAm::Sideband::Both));
    pbRateHz_ = chanRate;
    pbApplied_[0] = -1.0;
    pbActive_ = false;
    mirrorPbActive_.store(false, std::memory_order_relaxed);
    toneHpL_.configure(kAudioRateHz);
    toneHpR_.configure(kAudioRateHz);
    stereo_ = std::make_unique<cascade::dsp::StereoFm>(chanRate);
    stereo_->setDeemphasisUs(deemphasisUs_);
    stereo_->setForceMono(!stereoEnabled_);
    oirt_ = std::make_unique<cascade::dsp::OirtStereo>(chanRate, 1);   // (decimation 1: the audio leaves at the channel rate, as StereoFm's does)
    oirt_->setDeemphasisUs(deemphasisUs_);
    oirt_->setForceMono(!stereoEnabled_);
    rds_ = std::make_unique<cascade::dsp::RdsDecoder>(chanRate);
    resetDecodersLocked();
}

void Pipeline::applyDemodDeemphasisLocked() {
    // The rule, in the one place: the DEMODULATOR de-emphasises, except in WFM
    // where StereoFm does it after the stereo matrix and the composite feeding
    // RDS must keep its 57 kHz subcarrier (header: "WFM DE-EMPHASIS
    // OWNERSHIP"). Written out as a bare "off" at each call site, that rule
    // silently became "nothing ever de-emphasises outside WFM" — the De-emph
    // combo is enabled for NFM too, and setDeemphasisUs reached StereoFm
    // alone, so a listener on NFM could change the setting, watch it persist
    // to their config, and hear no difference at all.
    //
    // Modes with no FM discriminator ignore the constant inside the
    // Demodulator's switch, so there is nothing to special-case for AM or SSB:
    // the only mode that must NOT carry it is the one with a second network
    // downstream.
    const bool wfm = (demod_.mode() == cascade::dsp::DemodMode::WFM);
    demod_.setDeemphasisUs(wfm ? 0.0 : deemphasisUs_);
}

void Pipeline::applyChannelBandwidthLocked() {
    const cascade::dsp::DemodMode m = demod_.mode();
    const bool sideband = (m == cascade::dsp::DemodMode::USB ||
                           m == cascade::dsp::DemodMode::LSB ||
                           m == cascade::dsp::DemodMode::CW);
    if (!sideband) {
        vfo_.setBandwidthHz(vfoBandwidthHz_);
        mirrorChanShapeActive_.store(vfo_.channelShapeActive(), std::memory_order_relaxed);
        return;
    }
    // The demodulator clamps B for its channel rate; the channel filter is
    // sized from what B really became, not from the raw request. (The Vfo then
    // clamps its own width, so a very wide request stays inside the channel.)
    demod_.setSsbBandwidthHz(vfoBandwidthHz_);
    vfo_.setBandwidthHz(kSidebandChannelFactor * demod_.ssbBandwidthHz());
    mirrorChanShapeActive_.store(vfo_.channelShapeActive(), std::memory_order_relaxed);
}

void Pipeline::resetDecodersLocked() {
    // (AFC: a retune is a different station - the nudge that followed the old carrier is taken off and the tracker starts again)
    if (afc_) {
        afc_->reset();
        if (afcAppliedHz_ != 0.0) {
            afcAppliedHz_ = 0.0;
            vfo_.setOffsetHz(userOffsetHz_ + ritHz_);   // wire-a: the receive clarifier rides on the user's offset
        }
    }
    rds_->reset();
    stereo_->reset();  // stream state only; force-mono and tau are settings
    oirt_->reset();
    rdsPubGroups_ = 0;
    rdsPubErrors_ = 0;
    {
        std::lock_guard<std::mutex> lk(rdsMutex_);
        rdsPublished_ = RdsSnapshot{};
    }
    pilotLocked_.store(false, std::memory_order_relaxed);
    pilotLevel_.store(0.0f, std::memory_order_relaxed);
    stereoActive_.store(false, std::memory_order_relaxed);
}

void Pipeline::publishRds() {
    const cascade::dsp::RdsState st = rds_->state();
    // Nothing moved: skip the copy. Two integer compares per block instead of
    // two string assignments keeps this off the DSP thread's hot path.
    if (st.groupsDecoded == rdsPubGroups_ && st.blockErrors == rdsPubErrors_) {
        return;
    }
    rdsPubGroups_ = st.groupsDecoded;
    rdsPubErrors_ = st.blockErrors;
    std::lock_guard<std::mutex> lk(rdsMutex_);
    rdsPublished_.synced = rds_->synced();
    rdsPublished_.state = st;
}

bool Pipeline::openAudioDevice(int deviceIndex) {
    const bool ok = audioOpener()(deviceIndex);
    publishAudioChannels(ok);
    return ok;
}

std::function<bool(int)> Pipeline::audioOpener() {
    // BY VALUE, and that is the whole point: the worker this is handed to may
    // still be inside the driver when the Pipeline is destroyed, so it holds
    // the sink alive rather than a pointer back into an object that is gone.
    return [audio = audio_](int deviceIndex) {
        // Stereo first, mono as the fallback: a two-channel open is what the
        // WFM stereo path needs, but a mono-only device (or a host API that
        // refuses the layout) must still produce sound rather than nothing.
        if (audio->open(deviceIndex, kAudioRateHz, 2)) { return true; }
        return audio->open(deviceIndex, kAudioRateHz, 1);
    };
}

std::function<void()> Pipeline::audioCloser() {
    return [audio = audio_] { audio->close(); };
}

void Pipeline::publishAudioChannels(bool ok) {
    // A refused open can leave the previous stream playing (AudioOut::open): its layout is the one to keep feeding, or a stereo stream would be handed mono.
    audioChannels_.store((ok || audio_->running()) ? audio_->channels() : 1, std::memory_order_relaxed);
}

Pipeline::~Pipeline() {
    stop();
    // Defense in depth for the same zombie-safety policy setSource() enforces
    // (see there and stop()): if stop() just abandoned the source thread and
    // no setSource() has run since to release it, external_ still nominally
    // owns the object that thread may be parked inside, and the member
    // destructors that run right after this constructor body would free it
    // out from under a thread this process no longer controls. release()
    // leaks it instead, for the identical reason setSource() does.
    //
    // Pipeline's one caller (AppWindow) holds it for the entire process
    // lifetime, so this path is not reachable today — a detached thread that
    // outlives process teardown never gets to run further instructions on
    // either platform this ships for. The fix costs nothing, and a future
    // caller with a shorter-lived Pipeline must not have to rediscover this
    // the hard way.
    if (zombieSource_) {
        // Marked for LeakSanitizer (core/leak_on_purpose.hpp).
        leakOnPurpose(external_.release());
        zombieSource_ = false;
    }
}

cascade::source::SigGen& Pipeline::sigGen() {
    // Always the BUILT-IN generator, even while an external source is active:
    // callers configure tones on it and those settings take effect whenever
    // the generator is (re)selected. This keeps the pre-refactor surface
    // byte-compatible.
    return builtin_.sigGen();
}

void Pipeline::setSource(std::unique_ptr<cascade::source::IqSource> s,
                         std::unique_ptr<cascade::source::IqSource>* outgoing) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    sourceSwitches_.fetch_add(1, std::memory_order_relaxed);   // (a deliberate quiesce: the digests' event mask, core/minute_events.hpp)
    const bool live = run_.load(std::memory_order_relaxed);
    // WHETHER TO QUIESCE IS A QUESTION ABOUT THE THREAD, NOT ABOUT run_.
    //
    // This used to be gated on `live`, which is right only while run_ and the
    // source thread agree about existing. A thread fault breaks that
    // agreement: noteThreadFault clears run_ from whichever worker died and
    // cannot join anything, so after a DSP-thread fault run_ is false while
    // the source thread is still alive and, for a self-paced source, still
    // parked inside read() waiting on the device. Skipping the handshake then
    // destroyed the outgoing source underneath that read — a use-after-free
    // reached by nothing more exotic than "the radio stopped, pick another
    // one". joinable() answers the question that actually matters, and is
    // false exactly when a previous stop()/setSource already joined, so the
    // ordinary paths are unchanged.
    //
    // The handshake itself is unchanged and its order still matters: flag the
    // source loop down, abort any in-flight bounded read via the source's own
    // stop() — a read that returns after the flag flips must see srcRun_
    // false — then join. After the join no thread can touch the outgoing
    // source. active_->stop() is idempotent per the IqSource contract, so
    // running it for an already-exited thread costs nothing.
    // The SAME bounded quiesce as stop() - this is the very path the field
    // hang took ("the user switched sources twice"), and it carried a plain
    // unbounded join long after stop() was bounded. See
    // quiesceSourceThreadLocked() for the policy; if it had to abandon the
    // thread, zombieSource_ is now set and the release below handles the
    // outgoing object.
    quiesceSourceThreadLocked();
    // ZOMBIE-SAFETY: a PRIOR stop() may have already given up on this exact
    // thread and detached it instead of joining (see stop()'s abandonment
    // policy) — in which case the block above found nothing joinable and did
    // nothing, but the detached thread can still be parked inside the
    // OUTGOING source's read(), or about to write one more block through it
    // before it next tests its own generation's stop token (sourceThreadBody
    // below). Destroying that object here would be a use-after-free reached
    // by nothing more exotic than "the radio hung, pick another one" — so it
    // is released (deliberately leaked) instead, the same trade
    // soapy_source.cpp's dead-device policy makes for the identical reason.
    // Once released it is no longer this swap's problem: clear the flag so a
    // later stop()/setSource() does not leak a second, perfectly healthy
    // source it never needed to.
    if (zombieSource_) {
        // Marked for LeakSanitizer (core/leak_on_purpose.hpp).
        leakOnPurpose(external_.release());
        zombieSource_ = false;
    }
    // Swap. Destroying the outgoing external source here is race-free on
    // every path but the one just handled above: the source thread is
    // joined, never existed, or (zombieSource_) was already released, so
    // there is nothing left for external_ to own.
    if (outgoing != nullptr) { *outgoing = std::move(external_); }
    if (s) {
        external_ = std::move(s);
        active_ = external_.get();
    } else {
        external_.reset();
        active_ = &builtin_;  // null restores the built-in generator
    }
    // THE CONVERTER DOES NOT FOLLOW ONE RADIO ONTO THE NEXT. The view is
    // re-pointed at the incoming source and put back to OFF before that
    // source's thread exists; the caller applies the new radio's own setting
    // (AppWindow::applyConverterForSource). A 125 MHz up-converter's offset
    // carried onto a radio with no converter in front of it would tune every
    // frequency 125 MHz away from where the counter says it is.
    airView_.bind(active_);
    airView_.setConverter(ConverterSetting{});
    // Nor does one radio's crystal correction (AppWindow::applyPpmForSource).
    airView_.setPpm(0.0);
    {
        // A new antenna is a new station: drop the decoded RDS content and
        // the pilot lock with the old source. controlMutex_ -> audioMutex_ is
        // the same order start() and setInputRateHz use.
        std::lock_guard<std::mutex> alk(audioMutex_);
        resetDecodersLocked();
        // And a new crystal: what the drift matcher learned about the old
        // radio's clock against the sound card's is not true of this one.
        driftMatcher_.reset();
    }
    if (live) {
        // Resume: start the incoming source BEFORE its thread exists so the
        // first read() never races the device open, then respawn.
        active_->start();
        // A source at a different rate needs a different ring: one read is
        // 10 ms of ITS rate, and a ring sized for the outgoing source can be
        // smaller than a single read of the incoming one. The DSP thread
        // (the ring's consumer) keeps running across an ordinary swap, so it
        // is taken out of the way only when the ring really has to change,
        // and brought back after the source thread exists. The partial FFT
        // block it was accumulating is dropped with it - a source swap is a
        // stream discontinuity anyway.
        const std::size_t ringWant = ringCapacityForActiveSourceLocked();
        const bool newRing = ring_->capacity() != ringWant;
        if (newRing && dspThread_.joinable()) {
            markDspAbsent(kAbsentSwitch);   // (cleared by the respawned DSP thread, or bounded by kDspAbsentMaxMs: see ringDroppedAbsent)
            dspRun_.store(false, std::memory_order_relaxed);
            dspThread_.join();
        }
        resizeRingLocked(ringWant);
        srcRun_.store(true, std::memory_order_relaxed);
        // cfg_.sampleRateHz is read HERE, under controlMutex_, and handed to
        // the thread; see sourceThreadMain's declaration. spawnSourceThread
        // also mints this generation's stop token/exit latch — zombie-safety
        // for whatever stop() eventually ends this session (see stop()).
        spawnSourceThread(cfg_.sampleRateHz);
        if (newRing) {
            dspRun_.store(true, std::memory_order_relaxed);
            dspThread_ = std::thread(&Pipeline::dspThreadMain, this);
        }
    }
}

std::size_t Pipeline::ringCapacity() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return ring_->capacity();
}

void Pipeline::setDspStartDelayForTest(int ms) { g_dspStartDelayMs.store(ms, std::memory_order_relaxed); }
void Pipeline::setDspBlockDelayForTest(int ms) {
    g_dspBlockDelayMs.store(ms, std::memory_order_relaxed);
    refreshBlockSeam();
}
void Pipeline::setDspFlushDenormalsForTest(bool on) { g_dspFlushDenormals.store(on, std::memory_order_relaxed); }
void Pipeline::setDspBlockLoadForTest(int burnMs, int sleepMs) {
    g_dspBurnMs.store(burnMs, std::memory_order_relaxed);
    g_dspSleepInSpanMs.store(sleepMs, std::memory_order_relaxed);
    refreshBlockSeam();
}
static_assert(Pipeline::kDspPhases == kPhCount, "the public phase count is the phase enum's");
const char* Pipeline::dspPhaseName(unsigned index) { return index < kPhCount ? kDspPhaseNames[index] : ""; }
void Pipeline::dspPhaseTotalsNs(std::uint64_t* out) const {
    for (unsigned i = 0; i < kPhCount; ++i) { out[i] = dspPhaseNs_[i].load(std::memory_order_relaxed); }
}
void Pipeline::setDspPhaseLoadForTest(const char* phase, int microseconds) {
    if (phase == nullptr) { return; }
    for (unsigned i = 0; i < kPhCount; ++i) {
        if (std::strcmp(phase, kDspPhaseNames[i]) != 0) { continue; }
        g_dspPhaseBurnUs[i].store(microseconds > 0 ? microseconds : 0, std::memory_order_relaxed);
        int any = 0;
        for (unsigned k = 0; k < kPhCount; ++k) { any |= g_dspPhaseBurnUs[k].load(std::memory_order_relaxed) > 0 ? 1 : 0; }
        g_dspPhaseBurnAny.store(any, std::memory_order_relaxed);
        return;
    }
}
void Pipeline::setDspHostAudioDelayForTest(int ms) {
    g_dspHostAudioDelayMs.store(ms, std::memory_order_relaxed);
    refreshBlockSeam();
}
void Pipeline::probeDspMxcsrForTest(bool on) {
    g_dspProbeMxcsr.store(on, std::memory_order_relaxed);
    g_dspMxcsrSeen.store(0, std::memory_order_relaxed);
    refreshBlockSeam();
}
std::uint32_t Pipeline::dspMxcsrSeenForTest() { return g_dspMxcsrSeen.load(std::memory_order_relaxed); }
std::uint32_t Pipeline::currentMxcsrForTest() {
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
    return _mm_getcsr();
#else
    return 0;
#endif
}

namespace {
std::int64_t steadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}  // namespace

// THE ABSENCE BEGINS NOW (the controlling thread, BEFORE the deliberate join or spawn): the clock and the cause are stored first, then the
// time that opens the window - the source thread reads the time first and the cause only for a line, so a cause is never behind its window.
void Pipeline::markDspAbsent(AbsentCause why) {
    dspAbsentCause_.store(static_cast<int>(why), std::memory_order_relaxed);
    const std::int64_t now = steadyNowNs();
    dspAbsentSinceNs_.store(now > 0 ? now : 1, std::memory_order_relaxed);
}

bool Pipeline::dspAbsentActive() const {
    const std::int64_t since = dspAbsentSinceNs_.load(std::memory_order_relaxed);
    return since != 0 && steadyNowNs() - since <= static_cast<std::int64_t>(kDspAbsentMaxMs) * 1000000;
}

const char* Pipeline::dspAbsentCauseWord() const {
    switch (dspAbsentCause_.load(std::memory_order_relaxed)) {
        case kAbsentStart: return "start";
        case kAbsentRate: return "rate-change";
        case kAbsentSwitch: return "source-switch";
        default: return "none";
    }
}

std::uint64_t Pipeline::msSinceStart() const {
    const std::int64_t at = startedAtNs_.load(std::memory_order_relaxed);
    if (at == 0) { return 0; }
    const std::int64_t d = steadyNowNs() - at;
    return d > 0 ? static_cast<std::uint64_t>(d / 1000000) : 1u;
}

void Pipeline::setStartedAgoForTest(int ms) {
    startedAtNs_.store(steadyNowNs() - static_cast<std::int64_t>(ms) * 1000000, std::memory_order_relaxed);
}

std::uint64_t Pipeline::takeDspGapLongest(const char** phase) {
    const std::uint64_t packed = dspGapLongestPacked_.exchange(0, std::memory_order_relaxed);
    if (phase != nullptr) { *phase = kDspPhaseNames[std::min<std::uint64_t>(packed & 15u, kPhCount - 1u)]; }
    return packed >> 4;
}

// DSP THREAD ONLY: the thread's own processor time since the last call, added to the pipeline's total (the thread's clock is its own
// total since it began, so the difference is kept in a thread_local).
void Pipeline::publishDspCpu() {
    thread_local std::uint64_t last = 0;
    bool ok = false;
    const std::uint64_t now = cascade::core::currentThreadCpuNs(&ok);
    if (!ok) { return; }
    dspCpuKnown_.store(true, std::memory_order_relaxed);
    if (now > last) { dspCpuNs_.fetch_add(now - last, std::memory_order_relaxed); }
    last = now;
}

std::uint64_t Pipeline::ringCutWrites() const {
    return ringCutWrites_.load(std::memory_order_relaxed);
}
std::size_t Pipeline::ringHighWaterSamples() const {
    return ringHighWater_.load(std::memory_order_relaxed);
}
std::size_t Pipeline::takeRingHighWaterSamples() {
    return ringHighWater_.exchange(0, std::memory_order_relaxed);
}
std::uint64_t Pipeline::dspBlockLongestNs() const {
    return dspBlockLongestNs_.load(std::memory_order_relaxed);
}
std::uint64_t Pipeline::takeDspBlockLongestNs() {
    return dspBlockLongestNs_.exchange(0, std::memory_order_relaxed);
}

// SOURCE THREAD ONLY, straight after every ring write: the three counters a
// write can move. The drop count and the cut-write count move together; the
// high-water mark is this write's occupancy against the mark, a compare-exchange
// loop because the window's reader resets the mark to zero from another thread
// (a plain load-then-store could put a stale mark back over its reset).
void Pipeline::noteRingWrite(std::size_t got, std::size_t put) {
    // THE LONGEST GAP BETWEEN TWO WRITES (2026-11-23): the source side of "who was late". Two relaxed atomics and a clock read per write
    // (one write per 10 ms chunk).
    const std::int64_t nowNs = steadyNowNs();
    {
        const std::int64_t prev = srcLastWriteNs_.exchange(nowNs, std::memory_order_relaxed);
        if (prev > 0 && nowNs > prev) {
            const std::uint64_t gap = static_cast<std::uint64_t>(nowNs - prev);
            std::uint64_t seen = srcGapLongestNs_.load(std::memory_order_relaxed);
            while (gap > seen && !srcGapLongestNs_.compare_exchange_weak(seen, gap, std::memory_order_relaxed)) {
            }
        }
    }
    if (put < got) {
        // THE ABSENT WINDOW IS BOUNDED (review of 70d16f00, finding 1): the DSP thread is excused for kDspAbsentMaxMs after the absence began
        // (a respawn, a rate change's chain rebuild, a thread start) and not a millisecond longer - a thread that has still not read the
        // ring after that is a consumer that is not keeping up, and what is cut from then on is an ordinary drop.
        const std::int64_t since = dspAbsentSinceNs_.load(std::memory_order_relaxed);
        if (since != 0 && nowNs - since <= static_cast<std::int64_t>(kDspAbsentMaxMs) * 1000000) {
            ringDroppedAbsent_.fetch_add(got - put, std::memory_order_relaxed);
        } else {
            ringDropped_.fetch_add(got - put, std::memory_order_relaxed);
            ringCutWrites_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const std::size_t occupancy = ring_->size();
    std::size_t seen = ringHighWater_.load(std::memory_order_relaxed);
    while (occupancy > seen &&
           !ringHighWater_.compare_exchange_weak(seen, occupancy, std::memory_order_relaxed)) {
    }
}

// DSP THREAD ONLY, once per block: the longest one block has taken, from the
// spectrum estimate to the end of the audio chain. A block that waited on
// audioMutex_ counts its wait - that is the stall this figure exists to show.
void Pipeline::noteDspBlock(std::chrono::steady_clock::duration took) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(took).count();
    const std::uint64_t taken = ns > 0 ? static_cast<std::uint64_t>(ns) : 0u;
    // THE MINUTE'S ACCOUNTING (2026-11-23): the sum of the blocks' wall time and their count, and every 256 blocks the thread's own CPU time.
    // Single writer, so a relaxed load and store would do; fetch_add is the same one instruction here and stays right across a respawn.
    dspBusyNs_.fetch_add(taken, std::memory_order_relaxed);
    if ((dspBlocks_.fetch_add(1, std::memory_order_relaxed) & 255u) == 255u) { publishDspCpu(); }
    std::uint64_t seen = dspBlockLongestNs_.load(std::memory_order_relaxed);
    while (taken > seen &&
           !dspBlockLongestNs_.compare_exchange_weak(seen, taken, std::memory_order_relaxed)) {
    }
}

// Caller holds controlMutex_. The ring capacity the ACTIVE source needs: the
// rate the source thread will size its chunks from, with the same fallback
// sourceThreadBody uses for a source that reports a nonsense rate.
//
// NEVER BELOW THE CONSTRUCTION-TIME SIZE (ringFloor_). Sized purely from the
// source, a source slower than the construction rate would get a SMALLER ring
// than it has always had - a 400 kHz source 16384 samples instead of 65536 -
// and on a loaded machine a DSP stall that the old ring rode out drops
// samples (test_source_swap's conservation check did exactly that). The fix
// this sizing exists for is only ever about a source whose one read does not
// fit, so only such a source gets more.
std::size_t Pipeline::ringCapacityForActiveSourceLocked() const {
    double rate = active_->sampleRateHz();
    if (!(rate > 0.0)) { rate = cfg_.sampleRateHz; }
    const std::size_t want = ringCapacityFor(rate, cfg_.fftSize);
    return want > ringFloor_ ? want : ringFloor_;
}

// Caller holds controlMutex_, and NEITHER worker thread may be running: the
// source thread (the ring's producer) is joined, never spawned, or abandoned
// inside a driver read, and the DSP thread (its consumer) is joined. An
// abandoned source thread cannot write into the ring being replaced: it
// re-tests its own generation's stop token the moment its read returns and
// before it touches the ring, and that token was cleared before the thread
// was given up on. The ring is only replaced when its size must change, so a
// source swap at an unchanged rate keeps the ring (and, in setSource(), the
// running DSP thread) exactly as they were.
void Pipeline::resizeRingLocked(std::size_t capacity) {
    if (ring_->capacity() == capacity) { return; }
    ring_ = std::make_unique<cascade::dsp::SpscRing<std::complex<float>>>(capacity);
}

cascade::source::IqSource& Pipeline::activeSource() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return airView_;
}

cascade::source::IqSource& Pipeline::rawSource() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return *active_;
}

void Pipeline::setConverter(const ConverterSetting& s) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    airView_.setConverter(s);
}

ConverterSetting Pipeline::converter() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return airView_.converter();
}

void Pipeline::setSoftwarePpm(double ppm, const PpmMemo& memo) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    airView_.setPpm(ppm, memo);
}

double Pipeline::softwarePpm() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return airView_.ppm();
}

cascade::source::ConverterView::TunePlan Pipeline::planTune(double airHz) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return airView_.planTune(airHz);
}

void Pipeline::noteTuneAsking(const cascade::source::ConverterView::TunePlan& plan) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    airView_.noteAsking(plan);
}

void Pipeline::finishTune(const cascade::source::ConverterView::TunePlan& plan, bool ok) {
    std::lock_guard<std::mutex> lk(controlMutex_);
    airView_.finishTune(plan, ok);
}

const char* Pipeline::activeSourceName() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    return active_->name();
}

void Pipeline::start() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    if (run_.load(std::memory_order_relaxed)) { return; }  // idempotent

    // A fresh run clears any previous fault, and joins the threads a fault
    // left behind: noteThreadFault only flips the flags, it cannot join
    // itself, so the std::thread objects are still joinable here.
    faulted_.store(false, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> flk(faultMutex_);
        faultMsg_.clear();
    }
    // Abort an in-flight bounded read BEFORE joining, the same order stop()
    // and setSource use. This join is reached only after a fault (a stopped
    // pipeline has already joined both threads), and a DSP-thread fault leaves
    // the SOURCE thread alive and, for a self-paced source, parked inside
    // read() waiting on the device. Joining it without the abort meant Start
    // could not return until that read timed out on its own — a device timeout
    // is commonly a second or more, and controlMutex_ is held throughout, so
    // pressing Start after the radio dropped froze the application for the
    // whole of it. active_->stop() is idempotent per the IqSource contract,
    // and srcRun_ is already false on the fault path; both are set here anyway
    // so the handshake reads the same as the other two call sites.
    // Bounded like the other two call sites (see quiesceSourceThreadLocked):
    // this join is reached after a fault, and a DSP fault leaves the source
    // thread alive - possibly parked in the very driver read that caused it.
    // Play must not become the freeze Stop was cured of.
    quiesceSourceThreadLocked();
    if (dspThread_.joinable()) { dspThread_.join(); }

    // A quiesce that had to ABANDON the thread leaves the current source with
    // a parked driver thread still inside it. Restarting that same source
    // would put a second thread into a driver that has not returned from the
    // first - the exact two-threads-in-one-driver corruption 0.63.0 ended.
    // Refuse, in words the toolbar shows; the user's way forward is picking
    // another source (setSource leaks the zombie safely) or restarting.
    if (zombieSource_) {
        noteThreadFault("source thread",
                        "the radio's driver is holding an abandoned thread and "
                        "this source cannot restart; pick another source or "
                        "restart FoxSDR");
        return;
    }

    // A restart is a fresh acquisition: re-prime the average and discard
    // samples left in the ring from the previous run, so the first frames
    // reflect the current generator settings rather than stale history.
    // Draining here is safe — both threads are joined at this point.
    estimator_.reset();
    std::complex<float> scratch[256];
    while (ring_->read(scratch, 256) != 0) {}

    // Same fresh-acquisition treatment for the audio chain: clear filter
    // histories, oscillator phases, AGC gain, resampler state, and the meter.
    // Squelch has no reset by design — its gate/hysteresis state re-converges
    // within milliseconds and carrying it over cannot corrupt audio. Tuning
    // (mode, offset, bandwidth, threshold) survives the restart.
    {
        std::lock_guard<std::mutex> alk(audioMutex_);
        // Changes posted while a block (or another control call) held the lock and
        // no DSP thread has run since: apply them before the fresh-acquisition
        // reset below so the stream starts on the settings the user last chose.
        drainCommandsLocked();
        vfo_.reset();
        demod_.reset();
        agc_.reset();
        resampler_.reset();
        resamplerR_.reset();
        resamplerD_.reset();
        meter_.reset();
        // The stereo/RDS decoders and the audio post-chain are stream state
        // too: a restart is a fresh acquisition, and a PS name recovered
        // before the previous Stop is exactly as stale as one from another
        // station.
        resetDecodersLocked();
        notchL_->reset();
        notchR_->reset();
        autoNotchL_->reset();
        autoNotchR_->reset();
        nrL_->reset();
        nrR_->reset();
    }
    signalDb_.store(-200.0f, std::memory_order_relaxed);

    // Start the source before its thread exists so the first read() never
    // races the device open. A failed start is not fatal to the pipeline:
    // the thread runs, read() yields nothing, no frames appear, and the
    // reason stays readable through activeSource().lastError().
    active_->start();

    // Both threads are joined here, so the ring can be re-sized for the rate
    // this source will actually deliver at - read after start(), as the
    // source thread itself reads it.
    resizeRingLocked(ringCapacityForActiveSourceLocked());

    // The source thread below writes before the DSP thread can have started: that window is the application's own start, not a
    // consumer falling behind (cleared by the DSP thread at its first ring read).
    markDspAbsent(kAbsentStart);
    startedAtNs_.store(steadyNowNs(), std::memory_order_relaxed);
    run_.store(true, std::memory_order_relaxed);
    srcRun_.store(true, std::memory_order_relaxed);
    dspRun_.store(true, std::memory_order_relaxed);
    // Same snapshot-under-controlMutex_ as the setSource respawn above.
    // spawnSourceThread also mints this generation's stop token/exit latch
    // (zombie-safety for stop(); see there).
    spawnSourceThread(cfg_.sampleRateHz);
    dspThread_ = std::thread(&Pipeline::dspThreadMain, this);
}

// THE ONE QUIESCE POLICY, shared by every caller that must get the source
// thread out of the way: stop(), setSource() and start(). It exists as a
// single function because the first version of this policy was applied to
// stop() alone - and the field hang it was written for (4214EAE4) arrives
// through setSource() at least as often: the user does not press Stop when a
// radio wedges, they pick another source, and that path still carried the
// old unbounded join. One helper is what makes "which call sites are safe"
// a non-question.
//
// Caller holds controlMutex_. On return the source thread is either joined
// or abandoned (detached, zombieSource_ set, counted); either way no join on
// srcThread_ can block after this returns.
void Pipeline::quiesceSourceThreadLocked() {
    // NOTHING TO QUIESCE, NOTHING TOUCHED - and the guard is load-bearing,
    // not an optimisation. The first draft of this helper ran its abort
    // unconditionally, which changed start()'s first-ever call from "spawn
    // the thread" to "call active_->stop() on a source that has never read":
    // for a stateful test double (and for any real source whose stop() latches
    // a release), that pre-emptively opened its abort gate, and the FIRST
    // genuine read then fell straight through it. Two long-standing suites
    // caught it within minutes. joinable() is false exactly when there is no
    // thread - never spawned, already joined, or already abandoned - and in
    // every one of those states the source must not be told to abort.
    if (!srcThread_.joinable()) { return; }
    // This generation's dead-man switch first, so even a thread that never
    // sees the flags below (parked in a driver) is condemned before anything
    // waits on it. An abandoned earlier generation holds its OWN token copy;
    // this store cannot reach it.
    if (srcStopToken_) { srcStopToken_->store(false, std::memory_order_relaxed); }
    srcRun_.store(false, std::memory_order_relaxed);
    // Abort an in-flight bounded read BEFORE joining: a self-paced source
    // may be parked inside read() waiting for samples, and its stop() is the
    // contract's abort path (IqSource requires bounded/abortable reads for
    // exactly this shutdown). Idempotent per contract, so calling it on a
    // never-started or already-stopped source is harmless.
    active_->stop();
    if (srcThread_.joinable()) {
        // BOUNDED — "joinable" only promises the thread has not yet been
        // joined or detached, never that it will ever finish. A vendor
        // driver's read() can ignore active_->stop() entirely and simply
        // never return from readStream (field report 4214EAE4: a Mirics
        // device that outlived its own 20 ms timeout parameter).
        // SoapySource::stop() bounds ITS OWN wait for the driver lock
        // (kControlLockWait in soapy_source.cpp), but that lock is exactly
        // what the parked read already holds, so bounding it there cannot
        // make the read itself return. Before this fix the unconditional
        // srcThread_.join() that used to sit here waited for that read
        // forever, on whatever thread called Pipeline::stop() — the GUI
        // thread, straight out of the toolbar's Stop button.
        //
        // srcExitFuture_ is fulfilled with set_value_at_thread_exit from
        // inside the thread's own lambda (spawnSourceThread), which is what
        // makes "the future is ready" mean "the OS thread is genuinely
        // finished, join() below will return immediately" rather than merely
        // "sourceThreadMain returned" (the two can differ by thread-local
        // teardown time). The wait exists so the join that follows it is
        // provably fast, never so the wait replaces the join.
        const bool exited =
            srcExitFuture_.valid() &&
            srcExitFuture_.wait_for(kSourceJoinWait) == std::future_status::ready;
        if (exited) {
            srcThread_.join();
        } else {
            // ABANDONMENT — the same policy soapy_source.cpp's dead-device
            // latch already established one level down, extended here to
            // the thread itself: the interface must survive a driver that
            // will not answer, even at the cost of a leaked thread and
            // (until the next setSource()/~Pipeline() lets it go — see
            // there) the source object it may still be parked inside.
            // zombieSource_ is what turns that leak into a documented,
            // DELIBERATE one instead of a later use-after-free.
            srcThread_.detach();
            zombieSource_ = true;
            // Counted for tests and diagnostics: "how many driver
            // threads has this process abandoned" is the number that
            // proves a healthy stop() took the join path - a timing
            // assertion alone cannot tell a fast join from an instant
            // abandonment (found by mutating kSourceJoinWait to 0:
            // every test still passed).
            srcThreadsAbandoned_.fetch_add(1, std::memory_order_relaxed);
            core::diagWarnf(
                "pipeline: source thread did not exit within %lld s of "
                "stop() - the driver's read() never returned; abandoning "
                "the thread rather than freezing the interface (field-hang "
                "class 4214EAE4)",
                static_cast<long long>(kSourceJoinWait.count()));
        }
    }
}

void Pipeline::stop() {
    std::lock_guard<std::mutex> lk(controlMutex_);
    run_.store(false, std::memory_order_relaxed);
    srcRun_.store(false, std::memory_order_relaxed);
    dspRun_.store(false, std::memory_order_relaxed);
    // This generation's dead-man switch, cleared alongside the flags above —
    // see spawnSourceThread and the header's zombie-safety addendum on
    // setSource(). A thread that ends up abandoned a few lines down keeps
    // its OWN copy of the shared_ptr (captured by value at spawn), so this
    // store can only ever reach the CURRENT generation; an already-abandoned
    // earlier one holds a token this line never touches.
    quiesceSourceThreadLocked();
    if (dspThread_.joinable()) { dspThread_.join(); }
    programmeAudio_.store(false, std::memory_order_relaxed);
}

bool Pipeline::running() const {
    return run_.load(std::memory_order_relaxed);
}

bool Pipeline::getLatestFrame(SpectrumFrame& out) {
    std::unique_lock<std::mutex> lk(frameMutex_);
    const std::chrono::steady_clock::time_point lockedAt = std::chrono::steady_clock::now();
    if (specOn_.load(std::memory_order_acquire)) {
        // THE SPECTRUM BLOCK PATH (setSpectrum): the newest block frame, if one is newer than the last pulled, becomes the latest frame. The legacy estimator's tone level is
        // uncompensated for the window (a full-scale tone under Blackman-Harris reads 20 log10(0.35875) = -8.9 dB), and the block's is compensated: lowering by the same figure keeps every
        // level the application shows (the S-meter calibration, the noise floor, the thresholds) where it was whatever size and window are chosen.
        cascade::dsp::SpectrumBlock& blk = *specBlock_;   // (a reference: the containment scan reads "->columns(" as a plugin call)
        const std::size_t cols = blk.columns();
        if (specScratch_.size() < cols) { specScratch_.resize(cols); }
        std::uint64_t blockSeq = 0;
        const std::size_t got = blk.latestPower(specScratch_.data(), specScratch_.size(), &blockSeq);
        if (got > 0) {
            // the block's frames are handed over as LINEAR POWER (SpectrumBlock::latestPower, a memcpy) and converted below, after the frame lock is released,
            // exactly like the legacy estimator's: the logarithms of a 131,072-bin frame must not be taken while the DSP thread could be waiting for this lock.
            latest_.dbBins.assign(specScratch_.begin(), specScratch_.begin() + static_cast<std::ptrdiff_t>(got));
            latestIsPower_ = true;
            latestIsBlockPower_ = true;
            latest_.seq += 1;
        }
    }
    if (latest_.seq <= out.seq) {
        noteFrameLockHold(lockedAt, false);
        return false;
    }
    out = latest_;
    const bool power = latestIsPower_;
    const bool blockPower = latestIsBlockPower_;
    noteFrameLockHold(lockedAt, true);
    lk.unlock();   // (the logarithms below are taken without the frame lock: the DSP thread publishes under it)
    if (power) { convertPowerFrameToDb(out, blockPower); }
    return true;
}

void Pipeline::noteFrameLockHold(std::chrono::steady_clock::time_point lockedAt, bool tookFrame) {
    const std::uint64_t ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - lockedAt).count());
    if (tookFrame) {   // (the mean is over the pulls that took a frame: the others hold the lock for a few instructions)
        frameLockHoldSumNs_.fetch_add(ns, std::memory_order_relaxed);
        frameLockHoldCount_.fetch_add(1, std::memory_order_relaxed);
    }
    std::uint64_t seen = frameLockHoldMaxNs_.load(std::memory_order_relaxed);
    while (ns > seen && !frameLockHoldMaxNs_.compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {}
}

// THE LEGACY ESTIMATOR'S FRAME, POWER -> dB, ONCE PER FRAME. out.dbBins holds the averaged linear power of frame out.seq; this replaces it with exactly what
// SpectrumEstimator::process would have written (the same logarithm with the same floor on the same floats). Every consumer of the frame pulls it
// through getLatestFrame, so every consumer gets dB; the first one to pull a given frame converts it and the others copy that (a one-entry cache under
// its own mutex, never held with the frame lock), so a frame is converted once however many windows, scanners and plugins read it.
void Pipeline::convertPowerFrameToDb(SpectrumFrame& out, bool blockPower) {
    std::lock_guard<std::mutex> lk(dbCacheMutex_);
    if (dbCacheSeq_ != out.seq || dbCache_.size() != out.dbBins.size()) {
        dbCache_.resize(out.dbBins.size());
        if (blockPower) {
            // the block's conversion (its own floor) and then the level the application shows (see getLatestFrame): the two steps the lock-held code took
            cascade::dsp::SpectrumBlock::powerToDb(out.dbBins.data(), dbCache_.data(), out.dbBins.size());
            for (float& v : dbCache_) { v += kLegacyToneOffsetDb; }
        } else {
            cascade::dsp::SpectrumEstimator::powerToDb(out.dbBins.data(), dbCache_.data(), out.dbBins.size());
        }
        dbCacheSeq_ = out.seq;
    }
    out.dbBins = dbCache_;
}

void Pipeline::setDeemphasisUs(double us) {
    post(
        [this, us] {
            deemphasisUs_ = us;
            // BOTH owners, every time. The STEREO decoder owns WFM de-emphasis,
            // for both stereo and mono output (header: "WFM DE-EMPHASIS
            // OWNERSHIP"), and in WFM the helper below keeps demod_ flat so the
            // composite reaching RDS keeps its 57 kHz subcarrier. In every other
            // mode StereoFm is not in the audio path at all, so this line alone
            // was the whole of the setter and NFM never de-emphasised: the
            // missing half is the helper.
            stereo_->setDeemphasisUs(us);
            oirt_->setDeemphasisUs(us);
            applyDemodDeemphasisLocked();
        },
        [this, us] { mirrorDeemphasisUs_.store(us, std::memory_order_relaxed); });
}

double Pipeline::deemphasisUs() const {
    return mirrorDeemphasisUs_.load(std::memory_order_relaxed);
}

void Pipeline::setDemodMode(cascade::dsp::DemodMode m) {
    post(
        [this, m] {
            if (demod_.mode() == m) { return; }  // idempotent: no gratuitous reset
            demod_.setMode(m);  // resets the demod's internal state (its contract)
            // The new mode decides who de-emphasises: off in WFM (StereoFm's job,
            // see the header), the user's constant everywhere else. Re-applied
            // here rather than assumed, because setMode does not preserve the
            // setting — and because leaving it at the bare "off" this line used
            // to be is exactly what made the De-emph control inert on every mode
            // but WFM.
            applyDemodDeemphasisLocked();
            // ...and it decides what the bandwidth MEANS: the whole symmetric
            // channel in AM, the width of one sideband in USB/LSB/CW. A caller
            // that sets the mode and never the bandwidth (a browser, a plugin)
            // must not be left with the previous mode's channel filter.
            applyChannelBandwidthLocked();
            agc_.reset();  // new level regime: relearn the gain from neutral
            // Leaving WFM abandons the composite the decoders were tracking, and
            // coming back to it is a fresh acquisition either way.
            resetDecodersLocked();
        },
        [this, m] { mirrorDemodMode_.store(static_cast<int>(m), std::memory_order_relaxed); });
}

void Pipeline::setStereoEnabled(bool on) {
    post(
        [this, on] {
            stereoEnabled_ = on;
            // Through StereoFm's own ramped gate, so the toggle fades between mono
            // and stereo instead of stepping — a step in the difference channel is
            // an audible click in both speakers.
            stereo_->setForceMono(!on);
            oirt_->setForceMono(!on);
        },
        [this, on] { mirrorStereoEnabled_.store(on, std::memory_order_relaxed); });
}

void Pipeline::setStereoSystem(int system) {
    if (system != 1 && system != 2) { return; }
    post([this, system] { stereoSystem_ = system; },
         [this, system] { mirrorStereoSystem_.store(system, std::memory_order_relaxed); });
}

int Pipeline::stereoSystem() const {
    return mirrorStereoSystem_.load(std::memory_order_relaxed);
}

bool Pipeline::oirtActive() const {
    return oirtActive_.load(std::memory_order_relaxed);
}

bool Pipeline::stereoEnabled() const {
    return mirrorStereoEnabled_.load(std::memory_order_relaxed);
}

double Pipeline::pilotOffsetHz() const { return pilotOffsetHz_.load(std::memory_order_relaxed); }

bool Pipeline::pilotLocked() const {
    return pilotLocked_.load(std::memory_order_relaxed);
}

float Pipeline::pilotLevel() const {
    return pilotLevel_.load(std::memory_order_relaxed);
}

bool Pipeline::stereoActive() const {
    return stereoActive_.load(std::memory_order_relaxed);
}

RdsSnapshot Pipeline::rdsSnapshot() const {
    std::lock_guard<std::mutex> lk(rdsMutex_);
    return rdsPublished_;
}

void Pipeline::resetRds() {
    // Posted like every other setter: this one is called on every hardware retune
    // (AppWindow::applyRetuneNow), so it is the call a user's hand on the
    // frequency readout reaches most. The decoded content it clears is the
    // previous station's; it goes between two blocks instead of mid-block, and
    // rdsSnapshot() shows the old name for at most one block longer.
    post([this] { resetDecodersLocked(); });
}

void Pipeline::setNoiseReductionEnabled(bool on) {
    post(
        [this, on] {
            nrOn_ = on;
            nrL_->setEnabled(on);
            nrR_->setEnabled(on);
        },
        [this, on] { mirrorNrEnabled_.store(on, std::memory_order_relaxed); });
}

bool Pipeline::noiseReductionEnabled() const {
    return mirrorNrEnabled_.load(std::memory_order_relaxed);
}

void Pipeline::setNoiseReductionStrength(float s01) {
    // No verbatim mirror: the block clamps the request, and the getter reports
    // what is in use (published when the command has run).
    post([this, s01] {
        nrL_->setStrength(s01);
        nrR_->setStrength(s01);
        nrStrengthNow_ = nrL_->strength();
        if (nrAltL_) {
            nrAltL_->setStrength(nrStrengthNow_);
            nrAltR_->setStrength(nrStrengthNow_);
        }
    });
}

float Pipeline::noiseReductionStrength() const {
    return mirrorNrStrength_.load(std::memory_order_relaxed);
}

void Pipeline::setAgcMode(cascade::dsp::Agc::Mode mode) {
    post([this, mode] { agc_.setMode(mode); },
         [this, mode] { mirrorAgcMode_.store(static_cast<int>(mode), std::memory_order_relaxed); });
}

cascade::dsp::Agc::Mode Pipeline::agcMode() const {
    return static_cast<cascade::dsp::Agc::Mode>(mirrorAgcMode_.load(std::memory_order_relaxed));
}

void Pipeline::setAgcFixedGain(float db) {
    // No verbatim mirror: the block clamps the request, and the getter reports
    // what is in use (published when the command has run).
    post([this, db] { agc_.setFixedGainDb(db); });
}

float Pipeline::agcFixedGainDb() const {
    return mirrorAgcFixedDb_.load(std::memory_order_relaxed);
}

float Pipeline::agcGainDb() const {
    return agcGainDb_.load(std::memory_order_relaxed);
}

void Pipeline::setNoiseBlankerEnabled(bool on) {
    post([this, on] { vfo_.setNoiseBlankerEnabled(on); },
         [this, on] { mirrorNbEnabled_.store(on, std::memory_order_relaxed); });
}

bool Pipeline::noiseBlankerEnabled() const {
    return mirrorNbEnabled_.load(std::memory_order_relaxed);
}

void Pipeline::setNoiseBlankerThresholdDb(float db) {
    // No verbatim mirror: the block clamps the request, and the getter reports
    // what is in use (published when the command has run).
    post([this, db] { vfo_.setNoiseBlankerThresholdDb(db); });
}

float Pipeline::noiseBlankerThresholdDb() const {
    return mirrorNbThresholdDb_.load(std::memory_order_relaxed);
}

float Pipeline::noiseBlankerBlankedPercent() const {
    return nbBlankedPct_.load(std::memory_order_relaxed);
}

bool Pipeline::noiseBlankerStandingDown() const {
    return nbStandingDown_.load(std::memory_order_relaxed);
}

// --- FM noise squelch -------------------------------------------------------------------------------------------------------------------------------
bool Pipeline::setNoiseSquelch(bool on, double thresholdDb, double tailMs) {
    if (!std::isfinite(thresholdDb) || thresholdDb < -90.0 || thresholdDb > 0.0 || !std::isfinite(tailMs) || tailMs < 0.0 || tailMs > 2000.0) { return false; }
    post([this, on, thresholdDb, tailMs] {
             noiseSqOn_ = on;
             noiseSqThresholdDb_ = thresholdDb;
             noiseSqTailMs_ = tailMs;
             if (noiseSq_) {
                 noiseSq_->setThresholdDb(thresholdDb);
                 noiseSq_->setTailMs(tailMs);
                 noiseSq_->setEnabled(on);
             }
         },
         [this, on] { mirrorNoiseSqOn_.store(on, std::memory_order_relaxed); });
    return true;
}
bool Pipeline::noiseSquelchOn() const { return mirrorNoiseSqOn_.load(std::memory_order_relaxed); }
double Pipeline::noiseSquelchLevelDb() const { return noiseSqLevelDb_.load(std::memory_order_relaxed); }
bool Pipeline::noiseSquelchOpen() const { return noiseSqOpen_.load(std::memory_order_relaxed); }

// --- audio equaliser and filters ---------------------------------------------------------------------------------------------------------------------
bool Pipeline::setEqBand(int band, double db) {
    if (band < 0 || band > 7 || !std::isfinite(db) || db < -12.0 || db > 12.0) { return false; }
    if (band < 3) {
        for (cascade::dsp::AudioEq* e : {&eqL_, &eqR_}) {
            if (band == 0) { e->setBassDb(db); } else if (band == 1) { e->setMidDb(db); } else { e->setTrebleDb(db); }
        }
    } else {
        eqL_.setGraphicDb(band - 3, db);
        eqR_.setGraphicDb(band - 3, db);
    }
    return true;
}
bool Pipeline::setAudioFilters(int hp, int lp) {
    if (!(hp == 0 || hp == 100 || hp == 300) || !(lp == 0 || lp == 2400 || lp == 3000 || lp == 6000)) { return false; }
    for (cascade::dsp::AudioEq* e : {&eqL_, &eqR_}) {
        e->setHighPass(static_cast<cascade::dsp::AudioHighPass>(hp));
        e->setLowPass(static_cast<cascade::dsp::AudioLowPass>(lp));
    }
    return true;
}
bool Pipeline::eqBypassed() const { return eqL_.isBypassed(); }

// --- the spectrum's size, window and frame rate (engine serial lane A, S1 S2 S3) ------------------------------------------------------------------
bool Pipeline::setSpectrum(std::size_t fftSize, int window, double frameRateHz) {
    if (!cascade::dsp::specSizeValid(fftSize) || fftSize > kSpectrumMaxFft || window < 0 || window > 4) { return false; }
    if (!std::isfinite(frameRateHz) || frameRateHz < 0.0 || frameRateHz > 120.0 || (frameRateHz > 0.0 && frameRateHz < 1.0)) { return false; }
    {
        std::lock_guard<std::mutex> lk(frameMutex_);
        specFft_ = fftSize;
        specWindow_ = window;
        specFps_ = frameRateHz;
    }
    rebuildSpectrumBlock();
    return true;
}

void Pipeline::rebuildSpectrumBlock() {
    std::size_t fft = 0;
    int win = 3;
    double fps = 0.0;
    {
        std::lock_guard<std::mutex> lk(frameMutex_);
        fft = specFft_ == 0 ? cfg_.fftSize : specFft_;
        win = specWindow_;
        fps = specFps_;
    }
    if (fft == cfg_.fftSize && win == 3 && fps == 0.0) {
        specOn_.store(false, std::memory_order_release);   // the legacy estimator again (the block stays allocated, idle)
        return;
    }
    cascade::dsp::SpecConfig c;
    c.fftSize = fft;
    c.window = static_cast<cascade::dsp::SpecWindow>(win);
    c.sampleRateHz = mirrorInputRateHz_.load(std::memory_order_relaxed);
    c.frameRateHz = fps > 0.0 ? fps : kAutoSpectrumFps;
    c.hop = 0;
    c.columns = 0;
    c.mode = cascade::dsp::SpecMode::Average;
    c.scale = cascade::dsp::SpecScale::Tone;
    c.alpha = cfg_.averagingAlpha;
    std::unique_ptr<cascade::dsp::SpectrumBlock::Engine> e = cascade::dsp::SpectrumBlock::prepare(c);   // allocates and plans: outside the lock
    if (!e) { return; }
    std::lock_guard<std::mutex> lk(frameMutex_);
    if (!specBlock_) {
        specBlock_ = std::make_unique<cascade::dsp::SpectrumBlock>(c);
    } else {
        specBlock_->swapIn(std::move(e));
    }
    specOn_.store(true, std::memory_order_release);
}

std::size_t Pipeline::spectrumFftSize() const { return specFft_ == 0 ? cfg_.fftSize : specFft_; }
int Pipeline::spectrumWindow() const { return specWindow_; }
double Pipeline::spectrumFrameRateHz() const { return specFps_; }
std::size_t Pipeline::spectrumBinCount() const { return specFft_ == 0 ? cfg_.fftSize : specFft_; }

// --- I/Q correction (engine serial lane A, F16) ----------------------------------------------------------------------------------------------------------
bool Pipeline::setIqCorrection(int mask) {
    if (mask < 0 || mask > 7) { return false; }
    iqMask_.store(mask, std::memory_order_relaxed);
    iqCorr_->setDcRemoval((mask & 1) != 0);
    iqCorr_->setBalance((mask & 2) != 0);
    iqCorr_->setSwap((mask & 4) != 0);
    return true;
}
int Pipeline::iqCorrection() const { return iqMask_.load(std::memory_order_relaxed); }
double Pipeline::iqImageRejectionDb() const { return iqCorr_->imageRejectionDb(); }

// --- IF zoom (engine serial lane A, S12) ---------------------------------------------------------------------------------------------------------------
void Pipeline::rebuildZoom(double chanRate) {
    if (zoomFft_ == 0 || !(chanRate > 0.0)) {
        zoom_.store(nullptr);
        return;
    }
    const std::size_t m = static_cast<std::size_t>(std::max(1.0, std::floor(chanRate / zoomSpanHz_ + 0.5)));
    zoom_.store(std::make_shared<cascade::dsp::ZoomFft>(chanRate, m, zoomFft_));
}
bool Pipeline::setIfZoom(std::size_t fftSize, double spanHz) {
    if (fftSize != 0) {
        if (fftSize < 256 || fftSize > 16384 || (fftSize & (fftSize - 1)) != 0) { return false; }
        if (!std::isfinite(spanHz) || spanHz < 100.0 || spanHz > channelRateHz()) { return false; }
    }
    post([this, fftSize, spanHz] {
             zoomFft_ = fftSize;
             zoomSpanHz_ = fftSize == 0 ? 0.0 : spanHz;
             rebuildZoom(vfo_.channelRateHz());
         },
         [this, fftSize] { mirrorZoomFft_.store(fftSize, std::memory_order_relaxed); });
    return true;
}
std::size_t Pipeline::ifZoomFftSize() const { return mirrorZoomFft_.load(std::memory_order_relaxed); }
Pipeline::ZoomFrameInfo Pipeline::zoomFrame(float* out, std::size_t cap) const {
    ZoomFrameInfo info;
    const std::shared_ptr<cascade::dsp::ZoomFft> z = zoom_.load();
    if (!z || cap < z->fftSize() || out == nullptr) { return info; }
    info.frame = z->latest(out);
    info.bins = z->fftSize();
    info.binHz = z->binHz();
    info.spanHz = z->outputRateHz();
    info.usableSpanHz = z->usableSpanHz();
    return info;
}

// --- AFC (engine serial lane A, F13) -------------------------------------------------------------------------------------------------------------------
bool Pipeline::setAfc(bool on, double pullInHz) {
    if (!std::isfinite(pullInHz) || pullInHz < 50.0 || pullInHz > 20000.0) { return false; }
    post([this, on, pullInHz] {
             afcOn_ = on;
             afcPullHz_ = pullInHz;
             if (afc_) {
                 afc_->setPullInHz(pullInHz);
                 afc_->setHoldHz(2.0 * pullInHz);
                 if (!on) { afc_->setEnabled(false); }
             }
             if (!on && afcAppliedHz_ != 0.0) {
                 afcAppliedHz_ = 0.0;
                 vfo_.setOffsetHz(userOffsetHz_ + ritHz_);   // wire-a: the receive clarifier rides on the user's offset
             }
             if (!on) {
                 mirrorAfcCorrHz_.store(0.0, std::memory_order_relaxed);
                 mirrorAfcLocked_.store(false, std::memory_order_relaxed);
             }
         },
         [this, on, pullInHz] {
             mirrorAfcOn_.store(on, std::memory_order_relaxed);
             mirrorAfcPullHz_.store(pullInHz, std::memory_order_relaxed);
         });
    return true;
}
bool Pipeline::afcOn() const { return mirrorAfcOn_.load(std::memory_order_relaxed); }

// --- THE PASSBAND (screen lane S1, G1-35 and G1-34) -----------------------------------------------------------------------------------------------------
bool Pipeline::setPassband(bool on, double lowCutHz, double highCutHz, double shiftHz) {
    if (!std::isfinite(lowCutHz) || !std::isfinite(highCutHz) || !std::isfinite(shiftHz)) { return false; }
    if (lowCutHz < 0.0 || lowCutHz > 24000.0 || highCutHz < 0.0 || highCutHz > 24000.0 || shiftHz < -6000.0 || shiftHz > 6000.0) { return false; }
    post([this, on, lowCutHz, highCutHz, shiftHz] {
             pbOn_ = on;
             pbLowHz_ = lowCutHz;
             pbHighHz_ = highCutHz;
             pbShiftHz_ = shiftHz;
         },
         [this, on, lowCutHz, highCutHz, shiftHz] {
             mirrorPbOn_.store(on, std::memory_order_relaxed);
             mirrorPbLow_.store(lowCutHz, std::memory_order_relaxed);
             mirrorPbHigh_.store(highCutHz, std::memory_order_relaxed);
             mirrorPbShift_.store(shiftHz, std::memory_order_relaxed);
         });
    return true;
}
// --- THE AM DETECTOR (screen lane S1, G1-19) ------------------------------------------------------------------------------------------------------------
bool Pipeline::setAmDetector(int kind) {
    if (kind < 0 || kind > 3) { return false; }
    post([this, kind] {
             if (kind == samKind_) { return; }
             samKind_ = kind;
             if (sam_) {
                 sam_->setSideband(kind == 2 ? cascade::dsp::SyncAm::Sideband::Upper : (kind == 3 ? cascade::dsp::SyncAm::Sideband::Lower : cascade::dsp::SyncAm::Sideband::Both));
                 sam_->reset();   // a detector chosen now starts from nothing: no stale loop from the last time it ran
             }
             mirrorSamLocked_.store(false, std::memory_order_relaxed);
         },
         [this, kind] { mirrorSamKind_.store(kind, std::memory_order_relaxed); });
    return true;
}
int Pipeline::amDetector() const { return mirrorSamKind_.load(std::memory_order_relaxed); }
bool Pipeline::amDetectorLocked() const { return mirrorSamLocked_.load(std::memory_order_relaxed); }
double Pipeline::amDetectorOffsetHz() const { return mirrorSamOffsetHz_.load(std::memory_order_relaxed); }
double Pipeline::amDetectorPresence() const { return mirrorSamPresence_.load(std::memory_order_relaxed); }

bool Pipeline::passbandOn() const { return mirrorPbOn_.load(std::memory_order_relaxed); }
double Pipeline::passbandLowCutHz() const { return mirrorPbLow_.load(std::memory_order_relaxed); }
double Pipeline::passbandHighCutHz() const { return mirrorPbHigh_.load(std::memory_order_relaxed); }
double Pipeline::passbandShiftHz() const { return mirrorPbShift_.load(std::memory_order_relaxed); }
bool Pipeline::passbandActive() const { return mirrorPbActive_.load(std::memory_order_relaxed); }

// The band-pass follows the settings, the mode, the CW pitch and the channel rate: looked at once a block, applied only when something moved.
void Pipeline::updatePassbandLocked() {
    const cascade::dsp::DemodMode md = demod_.mode();
    cascade::dsp::PassbandSpec spec;
    bool hasPassband = true;
    switch (md) {
        case cascade::dsp::DemodMode::USB: spec.mode = cascade::dsp::PassbandMode::Usb; break;
        case cascade::dsp::DemodMode::LSB: spec.mode = cascade::dsp::PassbandMode::Lsb; break;
        case cascade::dsp::DemodMode::CW: spec.mode = cascade::dsp::PassbandMode::Cw; break;
        case cascade::dsp::DemodMode::AM: spec.mode = cascade::dsp::PassbandMode::Am; break;
        default: hasPassband = false; break;
    }
    const bool want = pbOn_ && hasPassband;
    const double pitch = demod_.cwPitchHz();
    const std::array<double, 7> now{{static_cast<double>(static_cast<int>(md)), want ? 1.0 : 0.0, pbLowHz_, pbHighHz_, pbShiftHz_, pitch, pbRateHz_}};
    if (now == pbApplied_) { return; }
    pbApplied_ = now;
    if (!want) {
        passbandFilter_->setBandEnabled(false);
        pbActive_ = false;
    } else {
        spec.lowCutHz = pbLowHz_;
        spec.highCutHz = pbHighHz_;
        spec.shiftHz = pbShiftHz_;
        spec.cwPitchHz = pitch;
        const cascade::dsp::PassbandEdges e = cascade::dsp::passbandEdges(spec, pbRateHz_);
        passbandFilter_->setBand(e.loHz, e.hiHz, true);
        pbActive_ = true;
    }
    mirrorPbActive_.store(pbActive_, std::memory_order_relaxed);
}
double Pipeline::afcPullInHz() const { return mirrorAfcPullHz_.load(std::memory_order_relaxed); }
double Pipeline::afcCorrectionHz() const { return mirrorAfcCorrHz_.load(std::memory_order_relaxed); }
bool Pipeline::afcLocked() const { return mirrorAfcLocked_.load(std::memory_order_relaxed); }

// --- the CW peak filter (engine serial lane A, F8) -----------------------------------------------------------------------------------------------------
bool Pipeline::setCwPeak(bool on, double widthHz, double boostDb) {
    if (!std::isfinite(widthHz) || widthHz < cascade::dsp::CwPeakFilter::kMinWidthHz || widthHz > cascade::dsp::CwPeakFilter::kMaxWidthHz) { return false; }
    if (!std::isfinite(boostDb) || boostDb < 0.0 || boostDb > cascade::dsp::CwPeakFilter::kMaxGainDb) { return false; }
    for (cascade::dsp::CwPeakFilter* f : {&cwPeakL_, &cwPeakR_}) {
        f->setWidthHz(widthHz);
        f->setGainDb(boostDb);
        f->setEnabled(on);
    }
    mirrorCwPeakWidth_.store(widthHz, std::memory_order_relaxed);
    mirrorCwPeakBoost_.store(boostDb, std::memory_order_relaxed);
    mirrorCwPeakOn_.store(on, std::memory_order_relaxed);
    return true;
}
bool Pipeline::cwPeakOn() const { return mirrorCwPeakOn_.load(std::memory_order_relaxed); }
double Pipeline::cwPeakWidthHz() const { return mirrorCwPeakWidth_.load(std::memory_order_relaxed); }
double Pipeline::cwPeakBoostDb() const { return mirrorCwPeakBoost_.load(std::memory_order_relaxed); }

// --- stereo placement (engine serial lane A, F20 and D5) -------------------------------------------------------------------------------------------------
bool Pipeline::setStereoPlace(int mode, double value) {
    if (mode < 0 || mode > 3 || !std::isfinite(value)) { return false; }
    if (mode == 1 && (value < -1.0 || value > 1.0)) { return false; }
    if (mode == 2 && (value < 0.0 || value > 1.0)) { return false; }
    if (mode == 3 && (value < -90.0 || value > 90.0)) { return false; }
    placer_.setEnabled(mode != 0);
    if (mode == 1) {
        placer_.setMode(cascade::dsp::StereoMode::Pan);
        placer_.setPan(value);
    } else if (mode == 2) {
        placer_.setMode(cascade::dsp::StereoMode::Pseudo);
        placer_.setPseudoAmount(value);
    } else if (mode == 3) {
        placer_.setMode(cascade::dsp::StereoMode::Binaural);
        placer_.setAzimuthDeg(value);
    }
    mirrorPlaceValue_.store(value, std::memory_order_relaxed);
    mirrorPlaceMode_.store(mode, std::memory_order_relaxed);
    return true;
}
// wire-a second pass begin: CW surround
bool Pipeline::setCwSurround(bool on, const cascade::dsp::CwSurroundConfig& cfg) {
    cascade::dsp::CwSurround probe(48000.0);
    if (!probe.setConfig(cfg)) { return false; }
    post(
        [this, on, cfg] {
            cwSurround_.setConfig(cfg);
            cwSurround_.setEnabled(on);
        },
        [this, on, cfg] {
            mirrorSurroundOn_.store(on, std::memory_order_relaxed);
            mirrorSurroundCentre_.store(cfg.centrePitchHz, std::memory_order_relaxed);
            mirrorSurroundSpread_.store(cfg.spreadHz, std::memory_order_relaxed);
            mirrorSurroundInvert_.store(cfg.invert, std::memory_order_relaxed);
            mirrorSurroundRatio_.store(cfg.toneRatio, std::memory_order_relaxed);
            mirrorSurroundHold_.store(cfg.holdMs, std::memory_order_relaxed);
        });
    return true;
}
cascade::dsp::CwSurroundConfig Pipeline::cwSurroundConfig() const {
    cascade::dsp::CwSurroundConfig c;
    c.centrePitchHz = mirrorSurroundCentre_.load(std::memory_order_relaxed);
    c.spreadHz = mirrorSurroundSpread_.load(std::memory_order_relaxed);
    c.invert = mirrorSurroundInvert_.load(std::memory_order_relaxed);
    c.toneRatio = mirrorSurroundRatio_.load(std::memory_order_relaxed);
    c.holdMs = mirrorSurroundHold_.load(std::memory_order_relaxed);
    return c;
}
// wire-a second pass end
int Pipeline::stereoPlaceMode() const { return mirrorPlaceMode_.load(std::memory_order_relaxed); }
double Pipeline::stereoPlaceValue() const { return mirrorPlaceValue_.load(std::memory_order_relaxed); }

// --- the channel filter's shape (engine serial lane A, F6) ---------------------------------------------------------------------------------------------------
bool Pipeline::setChannelShape(int shape) {
    if (shape < 0 || shape > 3) { return false; }
    post([this, shape] {
             chanShapeNow_ = shape;
             vfo_.setChannelShape(shape);
             mirrorChanShapeActive_.store(vfo_.channelShapeActive(), std::memory_order_relaxed);
         },
         [this, shape] { mirrorChanShape_.store(shape, std::memory_order_relaxed); });
    return true;
}
int Pipeline::channelShape() const { return mirrorChanShape_.load(std::memory_order_relaxed); }
bool Pipeline::channelShapeActive() const { return mirrorChanShapeActive_.load(std::memory_order_relaxed); }

// --- CW pitch -------------------------------------------------------------------------------------------------------------------------------------
bool Pipeline::setCwPitchHz(double hz) {
    if (!std::isfinite(hz) || hz < 300.0 || hz > 1200.0) { return false; }
    post([this, hz] {
             cwPitchNow_ = hz;
             demod_.setCwPitchHz(hz);
             cwPeakL_.setPitchHz(hz);   // (F8: the peak filter sits on the pitch)
             cwPeakR_.setPitchHz(hz);
         },
         [this, hz] { mirrorCwPitchHz_.store(hz, std::memory_order_relaxed); });
    return true;
}
double Pipeline::cwPitchHz() const { return mirrorCwPitchHz_.load(std::memory_order_relaxed); }

// --- manual notch bank ---------------------------------------------------------------------------------------------------------------------------
bool Pipeline::setManualNotch(int slot, double hz, double widthHz, bool on) {
    if (!notchBankL_.setNotch(slot, hz, widthHz, on)) { return false; }
    return notchBankR_.setNotch(slot, hz, widthHz, on);
}
int Pipeline::manualNotchCount() const { return notchBankL_.activeCount(); }

// --- noise-reduction method ---------------------------------------------------------------------------------------------------------------------
bool Pipeline::setNoiseReductionMethod(int method) {
    if (method < 0 || method > 2) { return false; }
    post([this, method] {
             nrMethod_ = method;
             nrAltL_.reset();
             nrAltR_.reset();
             if (method == 1) {
                 nrAltL_ = std::make_unique<cascade::dsp::MinStatSubtractor>();
                 nrAltR_ = std::make_unique<cascade::dsp::MinStatSubtractor>();
             } else if (method == 2) {
                 nrAltL_ = std::make_unique<cascade::dsp::LineEnhancer>();
                 nrAltR_ = std::make_unique<cascade::dsp::LineEnhancer>();
             }
             if (nrAltL_) {
                 nrAltL_->setStrength(nrL_->strength());
                 nrAltR_->setStrength(nrL_->strength());
                 nrStrengthNow_ = nrL_->strength();
             }
         },
         [this, method] { mirrorNrMethod_.store(method, std::memory_order_relaxed); });
    return true;
}
int Pipeline::noiseReductionMethod() const { return mirrorNrMethod_.load(std::memory_order_relaxed); }
int Pipeline::noiseReductionMethodActive() const { return nrMethodActive_.load(std::memory_order_relaxed); }

// --- tone squelch (CTCSS / DCS) -------------------------------------------------------------------------------------------------------------------
void Pipeline::configureToneLocked() {
    // The idle detector is reset so that a lock it held when it was last used cannot be the first thing it says; the chosen one is configured for the
    // channel rate (the set-up allocates: it runs here, under audioMutex_, when the setting or the rate changes, never per block).
    ctcss_.reset();
    dcs_.reset();
    if (toneChanRateHz_ <= 0.0) { return; }
    if (toneKind_ == cascade::dsp::tone::kCtcss) {
        ctcss_.configure(toneChanRateHz_, /*includeExtraTones=*/true);
        ctcss_.setSelectedToneHz(toneHz_);
    } else if (toneKind_ == cascade::dsp::tone::kDcs) {
        dcs_.configure(toneChanRateHz_);
        dcs_.setSelected(toneDcsOctal_, static_cast<cascade::dsp::DcsDecoder::Polarity>(toneDcsPol_));
    }
}

bool Pipeline::setToneSquelch(int kind, double hz, int dcsDigits, int polarity) {
    namespace tone = cascade::dsp::tone;
    if (kind < tone::kOff || kind > tone::kDcs) { return false; }
    if (kind == tone::kCtcss && !tone::validCtcssHz(hz)) { return false; }
    unsigned octal = 0;
    if (kind == tone::kDcs) {
        if (!tone::validDcsDigits(dcsDigits) || !tone::validPolarity(polarity)) { return false; }
        if (dcsDigits != 0) { (void)tone::digitsToOctal(dcsDigits, octal); }
    }
    // The values the other kind does not use are kept as given (the saved settings hold one choice of each), but only the chosen kind is run.
    post([this, kind, hz, octal, polarity] {
             toneKind_ = kind;
             toneHz_ = hz;
             toneDcsOctal_ = octal;
             toneDcsPol_ = polarity;
             configureToneLocked();
         },
         [this, kind, hz, dcsDigits, polarity] {
             mirrorToneKind_.store(kind, std::memory_order_relaxed);
             mirrorToneHz_.store(hz, std::memory_order_relaxed);
             mirrorToneDcsDigits_.store(dcsDigits, std::memory_order_relaxed);
             mirrorTonePol_.store(polarity, std::memory_order_relaxed);
         });
    return true;
}

void Pipeline::setToneRemove(bool on) {
    post([this, on] {
             if (on && !toneRemove_) {
                 toneHpL_.reset();
                 toneHpR_.reset();
             }
             toneRemove_ = on;
         },
         [this, on] { mirrorToneRemove_.store(on, std::memory_order_relaxed); });
}

int Pipeline::toneKind() const { return mirrorToneKind_.load(std::memory_order_relaxed); }
double Pipeline::toneHz() const { return mirrorToneHz_.load(std::memory_order_relaxed); }
int Pipeline::toneDcsDigits() const { return mirrorToneDcsDigits_.load(std::memory_order_relaxed); }
int Pipeline::tonePolarity() const { return mirrorTonePol_.load(std::memory_order_relaxed); }
bool Pipeline::toneRemove() const { return mirrorToneRemove_.load(std::memory_order_relaxed); }
double Pipeline::toneDetectedHz() const { return toneDetectedHz_.load(std::memory_order_relaxed); }
int Pipeline::toneDetectedCode() const { return toneDetectedCode_.load(std::memory_order_relaxed); }
int Pipeline::toneDetectedPolarity() const { return toneDetectedPol_.load(std::memory_order_relaxed); }
bool Pipeline::toneGateOpen() const { return toneGateOpen_.load(std::memory_order_relaxed); }
bool Pipeline::audioGateOpen() const { return audioGateOpen_.load(std::memory_order_relaxed); }

void Pipeline::setNotchEnabled(bool on) {
    post(
        [this, on] {
            // Clear the biquad memory on the way in: a notch re-enabled with the
            // charge it held when it was switched off thumps.
            if (on && !notchL_->isEnabled()) {
                notchL_->reset();
                notchR_->reset();
            }
            notchL_->setEnabled(on);
            notchR_->setEnabled(on);
        },
        [this, on] { mirrorNotchEnabled_.store(on, std::memory_order_relaxed); });
}

bool Pipeline::notchEnabled() const {
    return mirrorNotchEnabled_.load(std::memory_order_relaxed);
}

void Pipeline::setNotchFrequencyHz(double hz) {
    post([this, hz] {
        notchL_->setFrequencyHz(hz);
        notchR_->setFrequencyHz(hz);
    });
}

double Pipeline::notchFrequencyHz() const {
    return mirrorNotchHz_.load(std::memory_order_relaxed);
}

void Pipeline::setNotchQ(double q) {
    post([this, q] {
        notchL_->setQ(q);
        notchR_->setQ(q);
        autoNotchL_->setQ(q);
        autoNotchR_->setQ(q);
    });
}

double Pipeline::notchQ() const {
    return mirrorNotchQ_.load(std::memory_order_relaxed);
}

void Pipeline::setAutoNotchEnabled(bool on) {
    post(
        [this, on] {
            if (on && !autoNotchL_->isEnabled()) {
                autoNotchL_->reset();
                autoNotchR_->reset();
            }
            autoNotchL_->setEnabled(on);
            autoNotchR_->setEnabled(on);
            if (!on) {
                autoNotchEngaged_.store(false, std::memory_order_relaxed);
            }
        },
        [this, on] { mirrorAutoNotchEnabled_.store(on, std::memory_order_relaxed); });
}

bool Pipeline::autoNotchEnabled() const {
    return mirrorAutoNotchEnabled_.load(std::memory_order_relaxed);
}

bool Pipeline::autoNotchEngaged() const {
    return autoNotchEngaged_.load(std::memory_order_relaxed);
}

double Pipeline::autoNotchFrequencyHz() const {
    return autoNotchHz_.load(std::memory_order_relaxed);
}

cascade::dsp::DemodMode Pipeline::demodMode() const {
    return static_cast<cascade::dsp::DemodMode>(
        mirrorDemodMode_.load(std::memory_order_relaxed));
}

void Pipeline::setVfoOffsetHz(double offsetHz) {
    // The verbatim mirror matters most here: the tuned frequency the GUI shows and
    // tunes from is the source centre plus this offset, read straight after the
    // setter returns (AppWindow::tuneAbsoluteHz and the slider both do).
    post(
        [this, offsetHz] {
            if (afcAppliedHz_ == 0.0 && vfo_.offsetHz() == offsetHz + ritHz_) { return; }  // no move, nothing to forget   (wire-a: the clarifier is part of what the oscillator runs at)
            userOffsetHz_ = offsetHz;
            vfo_.setOffsetHz(offsetHz + ritHz_);
            // A retune is a different station: the RDS content and the pilot lock
            // that belonged to the old one must not survive it. (The SOURCE centre
            // moving is invisible from here — that caller has to call resetRds().)
            resetDecodersLocked();
        },
        [this, offsetHz] { mirrorVfoOffsetHz_.store(offsetHz, std::memory_order_relaxed); });
}

double Pipeline::vfoOffsetHz() const {
    return mirrorVfoOffsetHz_.load(std::memory_order_relaxed);
}

// wire-a second pass begin: RECEIVE CLARIFIER (RIT). The receive oscillator runs at the user's offset + the clarifier (+ the AFC's nudge); vfoOffsetHz(), the number the dial and the tuning arithmetic read, stays the user's:
// the clarifier moves what is HEARD and nothing else. 0 (the default) adds exactly 0.0 everywhere, so the signal path is bit-identical to before. No decoder is reset: it is the same station.
void Pipeline::setRitHz(double hz) {
    post(
        [this, hz] {
            if (ritHz_ == hz) { return; }
            ritHz_ = hz;
            vfo_.setOffsetHz(userOffsetHz_ + ritHz_ + afcAppliedHz_);
        },
        [this, hz] { mirrorRitHz_.store(hz, std::memory_order_relaxed); });
}

double Pipeline::ritHz() const {
    return mirrorRitHz_.load(std::memory_order_relaxed);
}
// wire-a second pass end

void Pipeline::setVfoBandwidthHz(double bandwidthHz) {
    // The filter redesign this runs is the heaviest thing any setter does; it now
    // happens on the DSP thread between two blocks instead of on the GUI thread
    // with the DSP thread parked behind it, which is the same stall moved off the
    // frame.
    post([this, bandwidthHz] {
        // The raw request is remembered separately from the Vfo's clamped value
        // so a later rate switch can re-apply the caller's intent, re-clamped for
        // the NEW channel rate (clamping a clamp would ratchet the bandwidth).
        vfoBandwidthHz_ = bandwidthHz;
        applyChannelBandwidthLocked();
    });
}

void Pipeline::setSquelchDb(float thresholdDb) {
    post([this, thresholdDb] {
        squelchDb_ = thresholdDb;  // remembered for rate-switch rebuilds
        squelch_.setThresholdDb(thresholdDb);
    });
}

float Pipeline::signalPowerDb() const {
    return signalDb_.load(std::memory_order_relaxed);
}

bool Pipeline::squelchOpen() const {
    return squelchOpen_.load(std::memory_order_relaxed);
}

void Pipeline::setAudioMuted(bool muted) {
    audioMuted_.store(muted, std::memory_order_relaxed);
}

bool Pipeline::audioMuted() const {
    return audioMuted_.load(std::memory_order_relaxed) || pluginAudioMuted();
}

void Pipeline::setDemodAudioMuted(bool muted) {
    demodAudioMuted_.store(muted, std::memory_order_relaxed);
}

bool Pipeline::programmeAudio() const {
    return programmeAudio_.load(std::memory_order_relaxed);
}

bool Pipeline::pluginAudioMuted() const {
    return demodAudioMuted_.load(std::memory_order_relaxed) &&
           (!run_.load(std::memory_order_relaxed) ||
            !programmeAudio_.load(std::memory_order_relaxed));
}

cascade::sink::AudioOut& Pipeline::audio() {
    return *audio_;
}

bool Pipeline::setInputRateHz(double rateHz) {
    // Holding controlMutex_ across the WHOLE switch is what makes a
    // stop()-during-switch impossible by construction (documented in the
    // header): stop/start/setSource/dtor all serialize on this mutex.
    std::lock_guard<std::mutex> lk(controlMutex_);

    // Cheap no-op: the chain already follows this exact rate. Checked before
    // validation on purpose — "keep doing what you are doing" can never fail.
    if (rateHz == cfg_.sampleRateHz) { return true; }

    unsigned decim = 1;
    double chanRate = 0.0;
    double snapped = 0.0;
    if (!acceptedInputRate(rateHz, &decim, &chanRate, &snapped)) { return false; }
    // From here on the SNAPPED rate is the rate: a device readback that was a
    // hair off an integer is treated as the integer it was aiming at, and
    // everything the chain builds - and everything it later reports - must
    // agree on that one value.
    rateHz = snapped;
    // Re-check the cheap no-op against the snapped value too, or a device
    // whose readback jitters in the last decimal place would tear the whole
    // DSP chain down and rebuild it on every source refresh.
    if (rateHz == cfg_.sampleRateHz) { return true; }
    const double rateBeforeHz = cfg_.sampleRateHz;  // for the log line at the commit

    const bool live = run_.load(std::memory_order_relaxed);
    // Same split setSource makes, and for the same reason: whether to QUIESCE
    // is a question about the thread, whether to RESUME is a question about
    // run_. A thread fault clears run_ from whichever worker died without
    // joining anything, so in that state `live` is false while dspThread_ is
    // still a joinable object.
    //
    // Unlike setSource, gating the quiesce on run_ here was never a
    // use-after-free: setInputRateHz rebuilds only DSP-side blocks, every one
    // of them under audioMutex_, which processAudioBlock holds for its entire
    // body — so the rebuild was already mutually excluded from a
    // dying-but-still-live DSP thread, and it never touches the source, which
    // is what setSource's bug destroyed underneath a parked read. That was
    // tested rather than assumed (14400 rate changes across 240 pipelines
    // faulted from both threads: no tear, no hang, no leak). This is a
    // consistency fix, not a bug fix, and joinable() is false exactly when a
    // previous stop()/setInputRateHz already joined and true exactly while a
    // spawned thread has not been — so on every healthy path (never started,
    // stopped, running) it agrees with `live` and nothing changes.
    //
    // It is still worth making on two counts: it reaps the corpse a fault
    // leaves behind instead of carrying it to the next start(), and it closes
    // the one route by which this function could have killed the process —
    // with the quiesce skipped, the respawn below is a single loosened gate
    // away from assigning a std::thread onto a joinable one, which is an
    // immediate std::terminate. The RESUME deliberately stays on `live`: a
    // rate change is not a restart, and a faulted pipeline must stay down
    // until start() says otherwise.
    //
    // Stated plainly so nobody mistakes the test coverage for more than it is:
    // NO public-API observation separates the two spellings of this gate. The
    // only state in which they differ is `run_ false with dspThread_
    // joinable`, i.e. after a fault, and there dspRun_ is already false and the
    // DSP loop has already left, so joining the corpse changes nothing a caller
    // can see (start() would otherwise join it, stop() and ~Pipeline too). The
    // post-fault rate change IS pinned by test_pipeline.cpp's last block, but
    // that block passes with either spelling by construction — this line is a
    // consistency and robustness choice, not a defect fix, and no regression
    // test can guard it without exposing thread identity the class does not
    // publish.
    //
    // The handshake itself is unchanged — clear the DSP loop's private gate,
    // then join. run_ stays set (on the live path) so the source thread keeps
    // feeding the ring throughout (a full ring drops overflow by design, never
    // blocks the source); the DSP loop's 1 ms idle sleep bounds the join
    // latency. After the join NO thread touches the estimator or the audio
    // chain, so the rebuild below is race-free by construction. The partial
    // FFT block the thread was accumulating is discarded — a rate switch is a
    // stream discontinuity anyway, so mixing old-rate and new-rate samples in
    // one FFT would be worse than dropping less than one frame.
    if (dspThread_.joinable()) {
        // The source keeps writing while the consumer is gone: what the ring cannot hold meanwhile is counted as ABSENT, not as a
        // ringdrop (ringDroppedAbsent). Only on the live path, where the respawn below clears it again.
        if (live) { markDspAbsent(kAbsentRate); }
        dspRun_.store(false, std::memory_order_relaxed);
        dspThread_.join();
    }

    {
        // audioMutex_ is still required even with the DSP thread down:
        // setDemodMode()/setVfo* may arrive concurrently from other
        // control-plane threads. controlMutex_ -> audioMutex_ is the
        // same acquisition order start() uses, and the DSP thread never takes
        // controlMutex_, so the ordering cannot deadlock.
        std::lock_guard<std::mutex> alk(audioMutex_);
        // The rebuild below preserves the tuning, mode and bandwidth it reads from
        // the live objects, so anything still queued is applied first.
        drainCommandsLocked();

        // Preserve caller-visible tuning across the rebuild.
        const double offset = vfo_.offsetHz();
        const cascade::dsp::DemodMode mode = demod_.mode();

        vfoDecim_ = decim;
        // The blanker's settings belong to the user, not to the filter that is
        // being rebuilt around the new rate; its signal state restarts.
        const bool nbOn = vfo_.noiseBlankerEnabled();
        const float nbThresholdDb = vfo_.noiseBlankerThresholdDb();
        vfo_ = cascade::dsp::Vfo(rateHz, decim, vfoBandwidthHz_);
        vfo_.setOffsetHz(offset);
        afcAppliedHz_ = 0.0;   // (the tracker is rebuilt below with the channel blocks; the nudge goes with it)
        vfo_.setOffsetHz(userOffsetHz_ + ritHz_);   // wire-a: the receive clarifier rides on the user's offset
        vfo_.setChannelShape(chanShapeNow_);   // (F6: the user's shape put back on the rebuilt filter)
        vfo_.setNoiseBlankerThresholdDb(nbThresholdDb);
        vfo_.setNoiseBlankerEnabled(nbOn);

        // The demodulator MUST be rebuilt at the new channel rate: every mode
        // bakes the rate into its coefficients (CW/SSB BFO frequencies, WFM
        // deemphasis pole, AM DC-blocker pole), so a stale demod would e.g.
        // scale the CW sidetone by oldChannel/newChannel.
        demod_ = cascade::dsp::Demodulator(chanRate);
        demod_.setCwPitchHz(cwPitchNow_);   // (a rebuilt demodulator starts at the default pitch: the user's is put back before the mode)
        demod_.setMode(mode);
        // A rebuilt demodulator starts at the library default de-emphasis,
        // which is nobody's choice: the helper replaces it with the user's,
        // or with 0 in WFM where StereoFm owns the network (see the header) —
        // leaving it on there would put a second 50 us pole in the audio and
        // gut the 57 kHz subcarrier RDS needs.
        applyDemodDeemphasisLocked();
        // Likewise a rebuilt demodulator starts at the default sideband width,
        // and the Vfo built above was given the raw request: both are put back
        // to what the user's bandwidth means in THIS mode at the NEW rate.
        applyChannelBandwidthLocked();

        // Stereo + RDS decoders, rebuilt for the new composite rate (this
        // re-applies the user's de-emphasis and force-mono settings and
        // clears the decoded content).
        rebuildChannelBlocks(chanRate);

        // Squelch: reconstructed so its ~5 ms ramp and hold time stay real
        // time at the new channel rate; the requested threshold survives.
        // Gate state restarts closed — a rate switch is a stream restart.
        // 2x, because it gates the interleaved two-channel stream.
        squelch_ = cascade::dsp::Squelch(2.0 * chanRate);
        squelch_.setThresholdDb(squelchDb_);

        // Resampler ratio arithmetic: chanRate is proven integral by
        // acceptedInputRate and is < 300 kHz for every accepted rate (the
        // decimation search never leaves [150 kHz, 300 kHz)), so the
        // unsigned casts are exact; RationalResampler reduces L/M by gcd
        // internally, making channelRate -> 48 kHz exact — e.g. 150000 ->
        // 8/25, 187500 -> 32/125, 200000 -> 6/25, 256000 -> 3/16.
        resampler_ = cascade::dsp::RationalResampler(
            static_cast<unsigned>(kAudioRateHz + 0.5),
            static_cast<unsigned>(chanRate + 0.5));
        // Identical construction, identical (fresh) state: the two channels
        // stay sample-aligned because they are the same state machine driven
        // by the same number of inputs, never because anything syncs them.
        resamplerR_ = cascade::dsp::RationalResampler(
            static_cast<unsigned>(kAudioRateHz + 0.5),
            static_cast<unsigned>(chanRate + 0.5));
        // A THIRD one, for the decoder feed. It has to be its own instance
        // rather than a shared one because it is driven from a different tap
        // point in the chain - before the AGC - and a resampler is a state
        // machine: interleaving two different signals through one would
        // corrupt both.
        resamplerD_ = cascade::dsp::RationalResampler(
            static_cast<unsigned>(kAudioRateHz + 0.5),
            static_cast<unsigned>(chanRate + 0.5));
        mpxResampler_ = cascade::dsp::RationalResampler(static_cast<unsigned>(kMpxRateHz), static_cast<unsigned>(chanRate + 0.5));   // (D4)

        // New rate regime: relearn the gain and the S-meter from neutral.
        // (Their per-sample time constants stay tuned for ~200 kHz channels,
        // which every accepted rate >= 300 kHz lands near - within 150 to
        // 300 kHz; below that the ballistics merely slow proportionally, and
        // near 300 kHz they run up to 1.5x faster — an accepted tradeoff.)
        agc_.setSampleRateHz(2.0 * chanRate);
        agc_.reset();
        meter_.reset();

        fmScale_ = static_cast<float>(0.5 * chanRate /
                                      (kTwoPi * kFmDeviationHz));

        // The whole chain has just been replaced, so every mirror the GUI
        // polls is stale by definition - the channel rate above all, which is
        // the value this call exists to change.
        publishParamMirrorsLocked();
    }
    signalDb_.store(-200.0f, std::memory_order_relaxed);

    // Commit the new rate only after the rebuild cannot fail anymore, so a
    // refused/aborted call really did change nothing. The spectrum estimator
    // and the ring are deliberately untouched (the estimator is
    // rate-agnostic; the ring follows the SOURCE's rate, resized at the end of
    // a live change below; see header).
    cfg_.sampleRateHz = rateHz;
    // ...and the lock-free mirror inputRateHz() reads, in the same breath as
    // the field it mirrors, so the two can never disagree.
    mirrorInputRateHz_.store(rateHz, std::memory_order_relaxed);
    rebuildSpectrumBlock();   // a frame rate asked for in hertz needs the new input rate (a no-op on the legacy path)
    {
        // The corrector's time constants are in samples: a new one for the new rate (the DSP thread is parked here), with the user's choice put back.
        iqCorr_ = std::make_unique<cascade::dsp::IqCorrector>(rateHz);
        const int m = iqMask_.load(std::memory_order_relaxed);
        iqCorr_->setDcRemoval((m & 1) != 0);
        iqCorr_->setBalance((m & 2) != 0);
        iqCorr_->setSwap((m & 4) != 0);
    }
    // ONE LINE PER ACCEPTED CHANGE (0.99.85), here at the commit rather than at
    // any caller, because every way the rate moves - the rail's Rate combo, a
    // plugin preset, the browser, a retune the driver answered with another
    // rate, a source change - ends in this function. Through 0.99.84 a change
    // left nothing in the log but the DSP thread's restart line, so a field
    // report with eight changes in it (GitHub issue 6) could not say which
    // rate any minute had run at, and its per-minute sample counts had to be
    // read backwards into rates. A no-op and a refusal returned above and
    // leave no line: nothing changed.
    cascade::core::diagLogf("dsp: input rate %.0f S/s -> %.0f S/s, channel %.0f S/s (decimate by %u)",
                            rateBeforeHz, rateHz, chanRate, decim);
    rateChanges_.fetch_add(1, std::memory_order_relaxed);   // (a deliberate quiesce: the digests' event mask, core/minute_events.hpp)

    if (live) {
        // THE RING FOLLOWS A LIVE RATE CHANGE (field report 5A76C1C8, 0.99.109:
        // an RSPduo opened at 2 MS/s and moved to 10 and then 6 MS/s kept its
        // 524288-sample ring - 87 ms at 6 MS/s, not the designed quarter of a
        // second - and dropped 189472 samples in the rebuild's minute). start()
        // and setSource() size the ring for the source they spawn a thread for;
        // this is the third place a source thread's chunk size changes, so it
        // gets the same depth a start at the new rate gets. The source's own
        // rate is what ringCapacityForActiveSourceLocked reads, and the
        // application moves it before it calls this. A ring that must change
        // needs BOTH workers stopped (resizeRingLocked): the DSP thread is
        // already joined above, and the source thread - the producer - goes
        // through the same bounded quiesce stop() and setSource() use, then is
        // started and respawned as setSource's swap does, so the new thread also
        // sizes its 10 ms chunk from the new rate. The old ring's contents are
        // dropped with it: the DSP chain was just rebuilt, a rate change is a
        // stream discontinuity. A rate whose depth is unchanged touches nothing.
        if (ring_->capacity() != ringCapacityForActiveSourceLocked()) {
            const int abandonedBefore = srcThreadsAbandoned_.load(std::memory_order_relaxed);
            quiesceSourceThreadLocked();
            if (srcThreadsAbandoned_.load(std::memory_order_relaxed) != abandonedBefore) {
                // The driver would not let go of its read, so the thread cannot be
                // respawned beside it: stop here as a fault, not a second thread
                // in a vendor stack (the setSource policy).
                noteThreadFault("source thread", "did not stop for the ring to follow the new sample rate");
                dspAbsentSinceNs_.store(0, std::memory_order_relaxed);   // (no respawn follows: a fault, not a pause)
                return true;
            }
            active_->start();
            resizeRingLocked(ringCapacityForActiveSourceLocked());
            srcRun_.store(true, std::memory_order_relaxed);
            spawnSourceThread(cfg_.sampleRateHz);
        }
        dspRun_.store(true, std::memory_order_relaxed);
        dspThread_ = std::thread(&Pipeline::dspThreadMain, this);
    }
    return true;
}

double Pipeline::inputRateHz() const {
    // controlMutex_ is held across the WHOLE of start(), stop(), setSource()
    // and setInputRateHz - seconds, when a vendor driver is slow to give a
    // source thread back - and the GUI reads this thirteen times a frame. The
    // mirror is published at the one line that commits a new rate.
    return mirrorInputRateHz_.load(std::memory_order_relaxed);
}

double Pipeline::rawBandRateHz() {
    const double chain = inputRateHz();
    const double src = activeSource().sampleRateHz();
    if (!(src > 0.0)) { return chain; }
    return std::fabs(src - chain) <= std::max(1.0, chain * 1e-6) ? chain : src;
}

double Pipeline::channelRateHz() const {
    return mirrorChannelRateHz_.load(std::memory_order_relaxed);
}

std::uint64_t Pipeline::audioSamplesProduced() const {
    return audioSamples_.load(std::memory_order_relaxed);
}

void Pipeline::setIqRecorder(Recorder* r) {
    // audioMutex_ (not a new lock): the DSP thread holds it across every
    // writeIq call, so this assignment cannot interleave with a write — the
    // serialization guarantee the header documents for record toggles.
    std::lock_guard<std::mutex> lk(audioMutex_);
    iqRecorder_ = r;
}

// wire-b begin: the raw-band tap (see pipeline.hpp)
void Pipeline::setIqSink(IqSink* s) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    iqSink_ = s;
}
// wire-b end

void Pipeline::setIfRecorder(Recorder* r) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    ifRecorder_ = r;
}

void Pipeline::setMpxRecorder(Recorder* r) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    mpxRecorder_ = r;
}

void Pipeline::setAudioRecorder(Recorder* r) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    audioRecorder_ = r;
}

void Pipeline::setReplayRing(ReplayRing* r) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    replayRing_ = r;
}

void Pipeline::setSessionTap(int slot, cascade::core::session::SoundTap* t) {
    std::lock_guard<std::mutex> lk(audioMutex_);   // the DSP thread holds this across a block: after this returns no block is inside the old tap
    sessionTap_[slot & 1].store(t, std::memory_order_release);
}

void Pipeline::setPlayback(cascade::core::session::SessionPlayer* p, bool carrier) {
    std::lock_guard<std::mutex> lk(audioMutex_);
    playbackCarrier_.store(carrier, std::memory_order_release);
    playback_.store(p, std::memory_order_release);
}

int Pipeline::soundLeadMs() const {
    if (!audio_) { return 0; }
    return static_cast<int>(audio_->ringFrames() * 1000u / 48000u);
}

std::size_t Pipeline::audioTap(float* dst, std::size_t n) const {
    // tapMutex_ alone, never audioMutex_: see the declaration for why and for
    // the lock order. The DSP thread holds this only while it writes a block's
    // frames into the window, so the GUI thread does not wait for a block.
    std::lock_guard<std::mutex> lk(tapMutex_);
    const std::size_t frames = tapBuf_.size() / 2;
    const std::size_t avail = std::min(n, tapFilled_);
    // The newest frame sits at tapWrite_ - 1; walk back `avail` frames and
    // copy forward so dst is in chronological order. Mono downmix: exact for
    // every mono path, where the two channels are bit-identical.
    const std::size_t start = (tapWrite_ + frames - avail) % frames;
    for (std::size_t i = 0; i < avail; ++i) {
        const std::size_t f = (start + i) % frames;
        dst[i] = 0.5f * (tapBuf_[2 * f] + tapBuf_[2 * f + 1]);
    }
    return avail;
}

std::size_t Pipeline::audioTapStereo(float* dstLeft, float* dstRight,
                                     std::size_t n) const {
    std::lock_guard<std::mutex> lk(tapMutex_);  // alone; see audioTap()
    const std::size_t frames = tapBuf_.size() / 2;
    const std::size_t avail = std::min(n, tapFilled_);
    const std::size_t start = (tapWrite_ + frames - avail) % frames;
    for (std::size_t i = 0; i < avail; ++i) {
        const std::size_t f = (start + i) % frames;
        if (dstLeft != nullptr) { dstLeft[i] = tapBuf_[2 * f]; }
        if (dstRight != nullptr) { dstRight[i] = tapBuf_[2 * f + 1]; }
    }
    return avail;
}

void Pipeline::noteThreadFault(const char* where, const char* what) {
    {
        std::lock_guard<std::mutex> lk(faultMutex_);
        faultMsg_ = std::string(where) + ": " + (what != nullptr ? what : "unknown");
    }
    faulted_.store(true, std::memory_order_relaxed);
    // Bring the rest of the pipeline down with it. A half-running pipeline —
    // source dead, DSP still spinning on an empty ring — presents as "running"
    // in the UI while producing nothing, which is worse than a clean stop.
    srcRun_.store(false, std::memory_order_relaxed);
    dspRun_.store(false, std::memory_order_relaxed);
    run_.store(false, std::memory_order_relaxed);
}

bool Pipeline::faulted() const { return faulted_.load(std::memory_order_relaxed); }

std::string Pipeline::dspThreadPriority() const { return dspPriority_->get(); }

std::string Pipeline::sourceThreadPriority() const { return srcPriority_->get(); }

double Pipeline::driftCorrectionPpm() {
    // The matcher belongs to the DSP thread and is guarded by audioMutex_, which
    // that thread holds for a block at a time.
    std::lock_guard<std::mutex> lk(audioMutex_);
    return driftMatcher_.correctionPpm();
}

std::string Pipeline::faultMessage() const {
    std::lock_guard<std::mutex> lk(faultMutex_);
    return faultMsg_;
}

// Mints a fresh stop token + exit latch for one generation of the source
// thread and spawns it against them. See the header (srcStopToken_ /
// srcExitFuture_) and stop() below for the full zombie-safety contract this
// exists to serve; start() and the setSource() resume path both call this
// rather than constructing std::thread directly, so the two spawn sites
// cannot drift apart on it.
void Pipeline::spawnSourceThread(double chainRateHz) {
    auto token = std::make_shared<std::atomic<bool>>(true);
    srcStopToken_ = token;
    srcLastWriteNs_.store(0, std::memory_order_relaxed);   // (a new generation's first write has no gap to its predecessor)
    auto exitPromise = std::make_shared<std::promise<void>>();
    srcExitFuture_ = exitPromise->get_future();
    // token and exitPromise are captured BY VALUE (shared_ptr copies), which
    // is what makes this generation's identity independent of whatever
    // srcStopToken_/srcExitFuture_ hold by the time this thread actually
    // runs — a later spawn overwrites both members with a DIFFERENT pair,
    // and this closure never sees that change.
    srcThread_ = std::thread([this, chainRateHz, token, exitPromise, priority = srcPriority_]() {
        sourceThreadMain(chainRateHz, token, priority);
        // Fulfilled from INSIDE the thread, after sourceThreadMain has fully
        // returned, so "the future is ready" means "this OS thread is done
        // and join() will return immediately" — see stop()'s use of it.
        exitPromise->set_value_at_thread_exit();
    });
}

// Both worker bodies run inside a catch-all. An exception that escapes a
// std::thread is an immediate std::terminate (Windows reports it as
// 0xC0000409 fail-fast in ucrtbase), and vendor drivers genuinely do throw
// from deep inside a stream read when the USB device is pulled mid-capture —
// that is precisely how unplugging the SDR used to kill the whole app.
void Pipeline::sourceThreadMain(double chainRateHz,
                                std::shared_ptr<std::atomic<bool>> stopToken,
                                std::shared_ptr<PriorityNote> priority) {
    // THE THREAD THAT FILLS THE I/Q RING asks for the same treatment as the DSP
    // thread that drains it (core/thread_priority.hpp, 0.99.73): a producer that
    // is scheduled late overflows the ring, and the DSP thread behind it starves
    // the sound card. Put back when this function returns. The outcome goes into
    // `priority`, a share this generation owns, and NOT into a Pipeline member:
    // a generation the session abandoned may wake after the Pipeline has gone.
    const cascade::core::ThreadPriorityScope raised;
    priority->set(raised.outcome());
    cascade::core::diagLogf("dsp: source thread priority %s", raised.outcome().c_str());
    if (!raised.mmcssFailure().empty()) {
        cascade::core::diagLogf("dsp: warning - source thread MMCSS registration failed: %s", raised.mmcssFailure().c_str());
    }
    // THE HEARTBEAT, tied to THIS generation's stop token: a thread stop() gives up on and abandons (and counts,
    // Recovered::SrcThread) reads as retired, and the monitor says nothing more about it.
    cascade::core::beats::Registration beat(cascade::core::beats::kThreadSource, stopToken);
    try {
        sourceThreadBody(chainRateHz, *stopToken, beat);
    } catch (const std::exception& e) {
        noteThreadFault("source thread", e.what());
    } catch (...) {
        noteThreadFault("source thread", "non-standard exception");
    }
}

void Pipeline::dspThreadMain() {
    cascade::core::stall::registerThreadRole(cascade::core::stall::Role::Dsp);   // (what a freeze report says this thread is: core/stall_context.hpp)
    // THE REAL-TIME THREAD, marked for the plugin API: every plugin process()
    // and pull() runs on this thread, and the host functions a plugin must not
    // call from here (the settings store, which allocates) refuse it by this
    // mark rather than by trusting the plugin to know where it is.
    const cascade::core::RealtimeThreadScope realtime;
    // AND ASKS THE OPERATING SYSTEM TO SCHEDULE IT AHEAD OF ORDINARY WORK
    // (core/thread_priority.hpp, 0.99.73; Windows: the Multimedia Class
    // Scheduler's "Pro Audio" class, else above-normal; Linux: SCHED_RR where it
    // is allowed). Every plugin's process() runs on this thread, and the sound
    // card's ring is drained by a callback thread PortAudio has already raised:
    // a producer that runs late is what starves it. Put back when this function
    // returns. One line in the log, once per thread start - it is the first thing
    // a "choppy audio" report needs and the only place it can be read from.
    const cascade::core::ThreadPriorityScope raised;
    dspPriority_->set(raised.outcome());
    cascade::core::diagLogf("dsp: thread priority %s", raised.outcome().c_str());
    // A FAILED MMCSS REGISTRATION IS NOT SILENT (2026-11-23): the outcome above says "above-normal" when the fallback worked and drops the
    // reason; a thread that is not in the "Pro Audio" class is the first thing a starved-thread report needs to know. Windows error number only.
    if (!raised.mmcssFailure().empty()) {
        cascade::core::diagLogf("dsp: warning - DSP thread MMCSS registration failed: %s", raised.mmcssFailure().c_str());
    }
    // THE HEARTBEAT (6.27): registered for the life of this function, and visible to processAudioBlock through t_dspBeat.
    cascade::core::beats::Registration beat(cascade::core::beats::kThreadDsp);
    t_dspBeat = &beat;
    t_gapMark = &dspGapLongestPacked_;
    t_phaseTotals = dspPhaseNs_;
    struct ClearBeat {
        ~ClearBeat() { t_dspBeat = nullptr; t_gapMark = nullptr; t_phaseTotals = nullptr; }
    } clearBeat;
    try {
        dspThreadBody();
    } catch (const std::exception& e) {
        dspExceptions_.fetch_add(1, std::memory_order_relaxed);
        noteThreadFault("DSP thread", e.what());
    } catch (...) {
        dspExceptions_.fetch_add(1, std::memory_order_relaxed);
        noteThreadFault("DSP thread", "non-standard exception");
    }
}

void Pipeline::sourceThreadBody(double chainRateHz,
                                const std::atomic<bool>& stopToken,
                                cascade::core::beats::Registration& beat) {
    using clock = std::chrono::steady_clock;

    // Stable for this thread's entire lifetime: setSource only changes
    // active_ after joining this thread (the quiesce handshake), and the
    // spawn/join edges give the necessary happens-before, so one plain read
    // here is race-free.
    cascade::source::IqSource& src = *active_;

    constexpr double kChunkSec = 0.010;
    // Chunk sizing (and, below, free-running pacing) follows the SOURCE's own
    // rate, not the DSP chain's: setInputRateHz deliberately never touches
    // the source side, and a caller-installed source may legitimately run at
    // a different rate than the pipeline was constructed with. Read once at
    // thread entry — sources that can change rate are re-read on the next
    // (re)spawn, and rate changes on a live free-running source are refused
    // by the sources themselves (SigGenSource/file are fixed-rate). Fall back
    // to the chain's rate if a source reports a nonsense rate — as a SNAPSHOT
    // handed over at spawn (see the header), never a read of cfg_ from here:
    // setInputRateHz writes that field under controlMutex_ without ever
    // joining this thread, so reading it here would be a data race on the one
    // path that actually uses the value.
    double srcRate = src.sampleRateHz();
    if (!(srcRate > 0.0)) { srcRate = chainRateHz; }
    std::size_t chunk = static_cast<std::size_t>(srcRate * kChunkSec + 0.5);
    if (chunk == 0) { chunk = 1; }
    std::vector<std::complex<float>> buf(chunk);

    if (src.selfPaced()) {
        // The device paces: read() blocks (bounded) until samples arrive, so
        // there is NO clock of our own — a pacing sleep on the DELIVERING
        // path would let a real-time device's samples back up and be lost. A
        // zero return (bounded block timed out with nothing available) is
        // retried, and the source's abortable stop() is what lets stop() and
        // setSource() get this thread out of read() promptly — WHEN the
        // driver honours that abort at all. stopToken is the fallback for
        // when it does not: it is THIS generation's own dead-man switch
        // (see the header and Pipeline::stop()), so a thread that stop()
        // eventually gives up on and abandons still wakes into a token that
        // reads false forever, even if a brand new session's run_/srcRun_
        // have since gone back to true — without it, an abandoned thread
        // that finally returns from a stuck read would resume looping and
        // start writing into ring_ beside whatever NEW source thread is now
        // running, which is exactly the two-threads-in-one-driver class of
        // corruption 0.63.0 existed to end, just one level up (the ring
        // instead of the vendor stack).
        // IMMEDIATE RETRIES AFTER A TRANSIENT OVERFLOW (see Pipeline::kMaxOverflowRetries and the empty-read branch below).
        unsigned overflowRetries = 0;
        // TOKEN FIRST in the condition, and re-tested IMMEDIATELY after the
        // read returns, before anything else. Both orderings are load-bearing
        // for the abandoned case: a zombie waking from a stuck read must not
        // touch ONE member of a Pipeline that has moved on - not the ring
        // (dual-producer corruption beside the new session's thread), not
        // noteThreadFault (it would kill the new session with the old
        // source's message), not even the run_ flags in the loop condition
        // (a shorter-lived Pipeline may be destroyed under it). The token and
        // the leaked source are the only memory an abandoned thread may still
        // read - the token because its shared_ptr is captured by value, the
        // source because setSource()/~Pipeline deliberately leak it.
        while (stopToken.load(std::memory_order_relaxed) &&
               run_.load(std::memory_order_relaxed) &&
               srcRun_.load(std::memory_order_relaxed)) {
            // CLAMPED TO WHAT WAS ASKED FOR. read() returns how many of the
            // `chunk` samples it wrote; a driver that returns more is wrong, and
            // believing it would copy past the end of `buf` (tests/
            // test_source_overreport.cpp).
            beat.beat("read");
            const auto readBegan = clock::now();
            const std::size_t got = std::min(src.read(buf.data(), chunk), chunk);
            if (!stopToken.load(std::memory_order_relaxed)) { return; }
            // Whether that read waited at all: a device read that blocked for
            // its own bound and came back with nothing needs no back-off from
            // this loop (the got == 0 branch below).
            const bool readWaited = clock::now() - readBegan >= std::chrono::milliseconds(1);
            // AN INVERTING CONVERTER MIRRORS THE BAND, and this is where it is
            // put back the right way round - after the token test above, so an
            // abandoned generation never reaches it (see airView_).
            if (got != 0 && airView_.mirrors()) {
                cascade::core::conjugateInPlace(buf.data(), got);
            }
            if (got != 0) {
                overflowRetries = 0;   // samples arrived: the run of immediate retries is over
                // Same overflow policy as the free-running path: if the DSP
                // side stalled and the ring is full, the excess is dropped
                // (write() accepts what fits) — never block a live device.
                // Counted, so the loss is never silent, and so is what was
                // read, so the loss has a denominator (sourceSamplesRead).
                srcSamplesRead_.fetch_add(got, std::memory_order_relaxed);
                noteRingWrite(got, ring_->write(buf.data(), got));
            }
            // Device loss does NOT arrive here as an exception: a source that
            // let the driver's throw escape would be torn down mid-fault, so
            // SoapySource catches it and reports through faulted() instead.
            // Which means the catch-all in sourceThreadMain never fires for
            // the commonest hardware failure there is, and without this poll
            // the loop simply kept reading a dead handle — the spectrum
            // froze, the app still called itself running, and the user saw a
            // silently dead radio. Route it into the same fault path.
            if (src.faulted()) {
                noteThreadFault("source thread", src.lastError());
                return;
            }
            if (got == 0 && !readWaited && overflowRetries < kMaxOverflowRetries && src.lastReadWasOverflow()) {
                // A TRANSIENT OVERFLOW IS NOT A HOT SPIN AND NOT AN IDLE DEVICE: the driver answered at once because it had
                // more data than we took, and it has already restarted its own stream. The 1 ms sleep below is one whole
                // 15.6 ms timer tick on a Windows process that has not asked for a finer timer, and a USB radio's driver
                // buffers only a few milliseconds (UHD's default for a B200 is 16 transfers of 8176 bytes, 5.45 ms at
                // 6 MS/s of 16-bit samples), so each such sleep made the NEXT read overflow too: a B200 on USB 2 that had
                // carried 6 MS/s for five minutes fell to a third of its samples, 32 overflows a second, and never
                // recovered (docs/engine-stage4.md 6.69). Read again at once, a bounded number of times in a row.
                ++overflowRetries;
                continue;
            }
            if (got == 0 && !readWaited) {
                overflowRetries = 0;   // the sleep below ends the run; the next one starts afresh
                srcBackoffSleeps_.fetch_add(1, std::memory_order_relaxed);
                // ONLY WHEN THE READ ITSELF DID NOT WAIT (GitHub issue 6, the
                // 0.99.90 report). A device read that blocked for its own bound
                // (SdrPlaySource::read waits 20 ms on an empty link ring) and
                // came back with nothing is not a hot spin, and this sleep on
                // top of it was 15.6 ms on a Windows machine that has not asked
                // for a finer timer - time in which the service's next run of
                // samples sat in the link ring and then reached this ring all
                // at once, stacked onto the service's own silence. See
                // ringCapacityFor for what that cost.
                //
                // Retry, but not instantly. The comment above used to claim
                // the source's own block bound paced this loop; that holds
                // only while the source still blocks. One that returns 0
                // without blocking — a closed or dead handle, a driver whose
                // readStream fails fast — turned the retry into a hot spin
                // measured at 44 million reads in 200 ms, i.e. a whole core
                // burned to produce nothing. The backoff runs ONLY when there
                // were no samples, so a healthy device never reaches it and
                // pays nothing; 1 ms is a tenth of the 10 ms chunk period, so
                // even a source that meters data out in small bursts cannot
                // be starved by it.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return;
    }

    // Free-running source: read() always fills the chunk immediately, so
    // this loop supplies the real-time pacing (absolute deadlines, catch-up
    // and stall-resync — see the file header comment).
    const auto period = std::chrono::duration_cast<clock::duration>(
        std::chrono::duration<double>(kChunkSec));
    auto next = clock::now() + period;

    // stopToken alongside the pre-existing flags for the same reason as the
    // self-paced branch above: it is what keeps an abandoned generation of
    // this thread from ever mistaking a later session's run_/srcRun_ for
    // permission to resume. Free-running sources cannot actually stall
    // read() (it always fills the chunk immediately by contract), so this
    // branch never triggers stop()'s abandonment path in practice — the
    // check costs one atomic load and keeps the two loops' shutdown
    // semantics identical rather than silently diverging.
    while (stopToken.load(std::memory_order_relaxed) &&
           run_.load(std::memory_order_relaxed) &&
           srcRun_.load(std::memory_order_relaxed)) {
        // Clamped to what was asked for, as in the self-paced loop above.
        beat.beat("read");
        const std::size_t got = std::min(src.read(buf.data(), chunk), chunk);
        // Same post-read token test as the self-paced loop, same reasons.
        if (!stopToken.load(std::memory_order_relaxed)) { return; }
        // The same mirror as the self-paced loop: a generator or a file the
        // user put an inverting converter on is read back to front too.
        if (airView_.mirrors()) { cascade::core::conjugateInPlace(buf.data(), got); }
        // A real-time source must not block: if the DSP side stalled and the
        // ring is full, the overflow is dropped (write() accepts what fits),
        // and counted - beside what was read, as in the self-paced loop.
        srcSamplesRead_.fetch_add(got, std::memory_order_relaxed);
        noteRingWrite(got, ring_->write(buf.data(), got));
        // The same fault poll as the self-paced branch, and it matters MORE
        // here: a free-running source cannot report failure through read() at
        // all (IqFileSource zero-fills and still returns n, because a 0 would
        // only mean "retry"), so faulted() is its one way out. Without this
        // poll a recording truncated or deleted mid-play latched its fault
        // and nobody read it - the spectrum scrolled on zeros, the FAIL lamp
        // stayed dark and an active recording captured silence.
        if (src.faulted()) {
            noteThreadFault("source thread", src.lastError());
            return;
        }

        beat.beat("pace");
        std::this_thread::sleep_until(next);
        next += period;
        const auto now = clock::now();
        if (now - next > std::chrono::milliseconds(250)) {
            // COUNTED (2026-11-23): how many times the generator fell this far behind its own pacing, and the time that skipped.
            genResyncs_.fetch_add(1, std::memory_order_relaxed);
            genSkippedNs_.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - next).count()),
                                    std::memory_order_relaxed);
            next = now;  // resync after a long stall instead of bursting
        }
    }
}

void Pipeline::dspThreadBody() {
    const std::size_t n = cfg_.fftSize;
    std::vector<std::complex<float>> acc(n);
    std::vector<float> db(n);
    std::size_t filled = 0;

    // THE TEST SEAM'S START DELAY (never set by the application), taken while the thread still counts as absent.
    if (const int delayMs = g_dspStartDelayMs.load(std::memory_order_relaxed); delayMs > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }
    // FLUSH-TO-ZERO AND DENORMALS-ARE-ZERO, ON THIS THREAD ONLY (2026-11-23, tests/test_dsp_denormal_cost.cpp: a denormal-heavy input makes a
    // block 5.7 times slower without it, 1.2 times for exact silence, none for ordinary signal). The control register is per thread, so
    // nothing else changes; it also covers every plugin's process(), which runs here. x86 only; see setDspFlushDenormalsForTest.
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
    if (g_dspFlushDenormals.load(std::memory_order_relaxed)) { _mm_setcsr(_mm_getcsr() | 0x8040u); }   // FTZ (bit 15) and DAZ (bit 6)
#endif
    dspBlockSamples_.store(n, std::memory_order_relaxed);
    // FROM HERE THE DSP THREAD READS THE RING: what the source cannot write from now on is a consumer that fell behind.
    dspAbsentSinceNs_.store(0, std::memory_order_relaxed);
    // THE FIRST DRAIN, once per pipeline: the engine's digest minutes start from here (never 0: 0 means "not yet").
    if (firstDrainProcessMs_.load(std::memory_order_relaxed) == 0) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_processStart).count();
        firstDrainProcessMs_.store(ms > 0 ? static_cast<std::uint64_t>(ms) : 1u, std::memory_order_release);
    }

    // dspRun_ additionally gates this loop so setInputRateHz can quiesce the
    // DSP thread alone (the source keeps feeding the ring), mirroring how
    // srcRun_ lets setSource quiesce the source thread alone.
    while (run_.load(std::memory_order_relaxed) &&
           dspRun_.load(std::memory_order_relaxed)) {
        // ALIVE AND POLLING: an empty ring is a source with nothing to say, not a wedged DSP thread - the 1 ms sleep below
        // is this loop's idle, and it beats through it.
        dspBeat(kPhRing);
        filled += ring_->read(acc.data() + filled, n - filled);
        if (filled < n) {
            // Ring drained mid-block: yield instead of spinning. 1 ms is far
            // below the 10 ms production cadence, so this never limits the
            // frame rate; it just caps idle CPU burn.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        filled = 0;
        // THE BUSY SPAN STARTS HERE, with the I/Q correction (F16; nothing at all while its mask is 0) in its own phase: it is a per-sample cost at the
        // INPUT rate, and charged to the ring read (as it was) it was invisible to the minute's accounting and to `cost_us` (review of the ringdrop branch).
        const auto blockBegan = std::chrono::steady_clock::now();
        dspBeat(kPhIqCorr);
        iqCorr_->process(acc.data(), n);
        dspBeat(kPhSpectrum);
        if (specOn_.load(std::memory_order_acquire)) {
            // The spectrum block (setSpectrum): frames come at its own rate from these same samples and are pulled by getLatestFrame.
            specBlock_->process(acc.data(), n);
        } else {
            // wire-b begin: the GPU spectrum (pipeline_gpufft.cpp), OFF by default: 0 = not engaged, the CPU estimator runs; 1 = a GPU frame is in db; 2 = none ready this block
            const int gpuState = gpuFrame(acc.data(), n, db.data());
            // The CPU estimator's output is the averaged POWER: the logarithm is taken where a frame is pulled (Pipeline::getLatestFrame), not here.
            if (gpuState == 0) { estimator_.processPower(acc.data(), db.data()); }
            // wire-b end

            if (gpuState != 2) {
                std::lock_guard<std::mutex> lk(frameMutex_);
                latest_.dbBins = db;  // vector assignment reuses capacity after the first frame
                latestIsPower_ = (gpuState == 0);   // (a GPU frame is dB already)
                latestIsBlockPower_ = false;
                latest_.seq += 1;     // strictly increasing; never reset (see header)
            }
        }

        // Duplicate the same drained block into the audio path (the spectrum
        // path above is untouched — both consume identical samples).
        processAudioBlock(acc.data(), n);
        // (test seams only, behind ONE relaxed load a block: a known load inside the block's own span, the control word the thread sees, and a
        // loss minute on demand after it.)
        const bool seamArmed = g_dspBlockSeam.load(std::memory_order_relaxed) != 0;
        if (seamArmed) {
            if (const int burnMs = g_dspBurnMs.load(std::memory_order_relaxed); burnMs > 0) {
                const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(burnMs);
                volatile double sink = 1.0;
                while (std::chrono::steady_clock::now() < until) { sink = sink * 1.0000001 + 1e-9; }
            }
            if (const int napMs = g_dspSleepInSpanMs.load(std::memory_order_relaxed); napMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(napMs));
            }
#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE__)
            if (g_dspProbeMxcsr.load(std::memory_order_relaxed)) { g_dspMxcsrSeen.store(_mm_getcsr(), std::memory_order_relaxed); }
#endif
        }
        noteDspBlock(std::chrono::steady_clock::now() - blockBegan);
        if (seamArmed) {
            if (const int blockDelayMs = g_dspBlockDelayMs.load(std::memory_order_relaxed); blockDelayMs > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(blockDelayMs));
            }
        }
    }
    publishDspCpu();   // the thread's last CPU time, so a short run is not under-counted
}

void Pipeline::processAudioBlock(const std::complex<float>* in, std::size_t n) {
    dspBeat(kPhAudioLock);
    std::lock_guard<std::mutex> lk(audioMutex_);
    dspBeat(kPhTaps);

    // THE SETTERS' QUEUE, between two blocks and nowhere else: a parameter set
    // never lands halfway through one. One atomic load when nothing was posted.
    if (cmdPending_.load(std::memory_order_acquire)) { drainCommandsLocked(); }

    // IQ recorder tap (P6): the drained block RAW, before any channel
    // processing — "record baseband at the input rate" is exactly the ring's
    // samples. Every sample the DSP thread consumes passes through here, so
    // the recording has no gaps while the pipeline runs. writeIq itself
    // ignores stopped/wrong-kind recorders (its contract), so the hot path
    // pays only this null check when idle.
    if (iqRecorder_ != nullptr) { iqRecorder_->writeIq(in, n); }
    // wire-b begin: network I/Q out, the same raw block (std::complex<float> is two floats laid out as an array of them)
    if (iqSink_ != nullptr) { iqSink_->submit(reinterpret_cast<const float*>(in), n); }
    // wire-b end

    // I/Q decoder plugins tap the RAW device band here, at the same point the
    // I/Q recorder does and for the same reason: this is the last place the
    // full band exists. Below this the VFO mixes, filters and decimates to one
    // narrow channel, which is exactly what an I/Q decoder must not be given -
    // ADS-B alone needs 2 MHz of spectrum, and AIS wants two channels 50 kHz
    // apart. They do their own tuning; the VFO is the user's, not theirs.
    //
    // std::complex<float> is layout-compatible with float[2] (guaranteed by
    // the standard), and the ABI's interleaved I,Q,I,Q rule is that same
    // layout, so this is a reinterpretation and not a copy.
    if (PluginRunner* runner = pluginRunner_.load(std::memory_order_acquire)) {
        dspBeat(kPhPluginIq);
        // The ring's backlog and size, so the runner can stop spending the block's time on decoders when this thread is behind (processIq).
        runner->processIq(reinterpret_cast<const float*>(in), n, ring_->size(), ring_->capacity());
        // A PLUGIN'S TRANSMIT AUDIO (CASCADE_CAP_TX_AUDIO), once per block and BEFORE any
        // of the early returns below: whether the plugin wants the transmitter, and - only
        // while the host has keyed it for that plugin - its next stretch of audio for the
        // transmit thread's ring. On this thread and under the runner's lock, so the ABI's
        // promise holds that pull() and active() are never concurrent with process() on
        // the same handle. A no-op when no plugin declares the capability.
        runner->pollTxAudio();
    }

    // THE PATCH TAPS THE SAME RAW BAND, at the same point and for exactly
    // the reason given above: a patch splits its own channels out of the
    // full capture, so handing it the VFO's one narrow channel would be
    // handing it the user's tuning instead of its own. This also adopts any
    // set the GUI thread has published, so a rewire takes effect on a block
    // boundary and never halfway through one.
    dspBeat(kPhPatch);
    patch_.process(in, n);

    // VFO: mix the tuned offset to DC, band-limit, decimate to channel rate.
    dspBeat(kPhDemod);
    chanBuf_.resize(n / vfoDecim_ + 1);
    const std::size_t m = vfo_.process(in, n, chanBuf_.data(), chanBuf_.size());
    nbBlankedPct_.store(vfo_.noiseBlankerBlankedPercent(), std::memory_order_relaxed);
    nbStandingDown_.store(vfo_.noiseBlankerStandingDown(), std::memory_order_relaxed);
    if (m == 0) { return; }

    // AFC (F13): measured on the channel baseband AFTER the correction in force, so each block sees the residual; the nudge goes onto the VFO for the next block.
    if (afc_ && afcOn_) {
        const cascade::dsp::DemodMode md = demod_.mode();
        if (md == cascade::dsp::DemodMode::NFM || md == cascade::dsp::DemodMode::WFM || md == cascade::dsp::DemodMode::AM || md == cascade::dsp::DemodMode::CW) {
            afc_->setEnabled(true);
            afc_->setMode(md == cascade::dsp::DemodMode::CW ? cascade::dsp::AfcMode::Peak : cascade::dsp::AfcMode::MeanFrequency);
            afc_->process(chanBuf_.data(), m);
            const double corr = afc_->correctionHz();
            if (std::fabs(corr - afcAppliedHz_) >= 0.5) {
                afcAppliedHz_ = corr;
                vfo_.setOffsetHz(userOffsetHz_ + ritHz_ + corr);   // wire-a
            }
        } else if (afcAppliedHz_ != 0.0) {
            afc_->reset();
            afcAppliedHz_ = 0.0;
            vfo_.setOffsetHz(userOffsetHz_ + ritHz_);   // wire-a: the receive clarifier rides on the user's offset
        }
        mirrorAfcCorrHz_.store(afcAppliedHz_, std::memory_order_relaxed);
        mirrorAfcLocked_.store(afcAppliedHz_ != 0.0 && afc_->locked(), std::memory_order_relaxed);
    }

    // THE PASSBAND (screen lane S1): the band-pass whose edges and shift the person set, after the AFC has put the carrier where it belongs and before the meter and the demodulator hear the channel. Off, the
    // filter is not touched (a settled filter with its band off returns at once, samples bit-exact).
    if (passbandFilter_) {
        updatePassbandLocked();
        passbandFilter_->process(chanBuf_.data(), m);
    }

    // S-meter: channel power (post-filter, pre-demod), snapshotted for the GUI.
    meter_.process(chanBuf_.data(), m);
    signalDb_.store(meter_.powerDb(), std::memory_order_relaxed);

    // THE DEMOD SCOPE'S BASEBAND TAP, at the one place the I/Q it wants
    // exists: the channel after the VFO has tuned and decimated it, and
    // before the demodulator has turned it into one real number. That is what
    // makes AM, FM and SSB LOOK different on the vector display - after the
    // demodulator they are all just audio.
    //
    // A LOCK-FREE ROLLING WINDOW, not a queue: see core/scope_tap.hpp. This
    // line can never block, never fail and never wait for the GUI, which is
    // the condition on anything added to this thread.
    scopeIq_.push(chanBuf_.data(), m);
    if (ifRecorder_ != nullptr) { ifRecorder_->writeIq(chanBuf_.data(), m); }   // P4: the IF, the passband only
    if (zoomFft_ != 0) {   // S12: the zoom FFT of the passband (the block is held while it runs)
        if (const std::shared_ptr<cascade::dsp::ZoomFft> z = zoom_.load()) { z->push(chanBuf_.data(), m); }
    }

    // Demodulate 1:1 at the channel rate. In WFM this is the COMPOSITE (MPX)
    // with no de-emphasis applied — see the ownership note in the header.
    //
    // In NFM the discriminator DOES carry the user's de-emphasis, because
    // nothing downstream of it would, so everything fed from audioBuf_ carries
    // it too — the audio decoder feed further down included. A decoder that
    // wants the flat discriminator is asking for the third entry of the
    // De-emph control, "Off", which is a setting that now reaches this far.
    audioBuf_.resize(m);
    // THE AM DETECTOR (screen lane S1, G1-19): in AM with a synchronous detector chosen (setAmDetector), the carrier-tracking product detector (dsp/sam.hpp) takes the place of the envelope detector. It keeps its
    // own fall-back to the envelope when the carrier fades; any other mode, and AM with the envelope chosen, are the demodulator as they always were.
    if (samKind_ != 0 && sam_ && demod_.mode() == cascade::dsp::DemodMode::AM) {
        sam_->process(chanBuf_.data(), m, audioBuf_.data());
        mirrorSamLocked_.store(sam_->locked(), std::memory_order_relaxed);
        mirrorSamOffsetHz_.store(sam_->carrierOffsetHz(), std::memory_order_relaxed);
        mirrorSamPresence_.store(sam_->carrierPresence(), std::memory_order_relaxed);
    } else {
        demod_.process(chanBuf_.data(), m, audioBuf_.data());
        if (mirrorSamLocked_.load(std::memory_order_relaxed)) { mirrorSamLocked_.store(false, std::memory_order_relaxed); }
    }

    const cascade::dsp::DemodMode mode = demod_.mode();
    const bool wfm = (mode == cascade::dsp::DemodMode::WFM);

    // THE MULTIPLEX, AND ONLY WHEN THERE IS ONE. In WFM audioBuf_ currently
    // holds the composite: the discriminator's output, flat, before the stereo
    // decoder below has taken the pilot and the difference sidebands out of
    // it and before any de-emphasis. That is the one instant in the chain
    // where the multiplex exists as a thing to look at, which is why the tap
    // is here and not two lines further down.
    //
    // NOT PUSHED IN ANY OTHER MODE, deliberately. An AM or SSB chain has the
    // demodulated audio in this buffer and pushing that would give the scope a
    // "multiplex" to draw over a signal that has none - the labels would be
    // furniture, and this application does not draw furniture. The scope's own
    // liveness rule watches written(), so a mode change simply stops the tube.
    if (wfm) { scopeMpx_.push(audioBuf_.data(), m); }
    // D4: the same instant, resampled to 192 kHz, into the multiplex recorder when one is set.
    if (wfm && mpxRecorder_ != nullptr) {
        const std::size_t cap = mpxResampler_.maxOut(m);
        mpxBuf_.resize(cap);
        const std::size_t got = mpxResampler_.process(audioBuf_.data(), m, mpxBuf_.data(), cap);
        if (got > 0) { mpxRecorder_->writeAudio(mpxBuf_.data(), got); }
    }

    // RDS gets the RAW discriminator output: no de-emphasis, no scaling, no
    // AGC, no squelch — bit-for-bit the signal the --rds-check bench path
    // feeds the same decoder, which is the only configuration proven off air.
    // (Scale is irrelevant to it anyway: both its loops normalise by the
    // running mean power.)
    if (wfm) {
        rds_->process(audioBuf_.data(), m);
        publishRds();
    }

    // FM modes: rad/sample -> ~0.5 full scale at +/-75 kHz deviation (see the
    // kFmDeviationHz comment). Other modes already emit signal-amplitude
    // scale, which the AGC normalizes.
    if (mode == cascade::dsp::DemodMode::NFM || wfm) {
        for (std::size_t i = 0; i < m; ++i) { audioBuf_[i] *= fmScale_; }
    }

    // --- TONE SQUELCH: NFM only, nothing at all when it is off -----------------------------------------------------------------------------------
    // The detector listens to the discriminator output as it is here (de-emphasised and scaled; both detectors normalise by the band's own power, so the
    // scale does not matter), before the AGC and the squelch. The squelch's gate is told the verdict once a block and ramps to it like the carrier's.
    bool toneRequired = false;
    bool toneOpen = true;
    if (toneKind_ != cascade::dsp::tone::kOff && mode == cascade::dsp::DemodMode::NFM) {
        toneRequired = true;
        if (toneKind_ == cascade::dsp::tone::kCtcss) {
            ctcss_.process(audioBuf_.data(), m);
            toneOpen = ctcss_.gateOpen();
            toneDetectedHz_.store(ctcss_.detectedHz(), std::memory_order_relaxed);
            toneDetectedCode_.store(0, std::memory_order_relaxed);
            toneDetectedPol_.store(0, std::memory_order_relaxed);
        } else {
            dcs_.process(audioBuf_.data(), m);
            toneOpen = dcs_.gateOpen();
            const unsigned octal = dcs_.detectedCode();
            toneDetectedHz_.store(0.0, std::memory_order_relaxed);
            toneDetectedCode_.store(octal != 0u ? cascade::dsp::tone::octalToDigits(octal) : 0, std::memory_order_relaxed);
            toneDetectedPol_.store(octal != 0u ? dcs_.detectedPolarity() : 0, std::memory_order_relaxed);
        }
    } else {
        toneDetectedHz_.store(0.0, std::memory_order_relaxed);
        toneDetectedCode_.store(0, std::memory_order_relaxed);
        toneDetectedPol_.store(0, std::memory_order_relaxed);
    }
    squelch_.setToneGate(toneRequired, toneOpen);
    // --- FM NOISE SQUELCH: NFM only. The detector is the discriminator output; the block's gain is read off a buffer of ones and applied to the audio after the level squelch below.
    bool noiseSqApply = false;
    if (mode == cascade::dsp::DemodMode::NFM && noiseSq_) {
        noiseSqGain_.assign(m, 1.0f);
        noiseSq_->process(audioBuf_.data(), m, noiseSqGain_.data());
        noiseSqApply = noiseSqOn_ || noiseSq_->gain() < 1.0;
        noiseSqLevelDb_.store(static_cast<double>(noiseSq_->levelDb()), std::memory_order_relaxed);
        noiseSqOpen_.store(noiseSq_->isOpen(), std::memory_order_relaxed);
    } else {
        noiseSqLevelDb_.store(-200.0, std::memory_order_relaxed);
        noiseSqOpen_.store(false, std::memory_order_relaxed);
    }
    toneGateOpen_.store(toneOpen, std::memory_order_relaxed);

    // --- One channel or two -------------------------------------------------
    leftBuf_.resize(m);
    rightBuf_.resize(m);
    if (wfm) {
        // ALWAYS through the stereo decoder, even when the user forced mono
        // or no pilot is present: that is what makes the transition
        // click-free and tone-identical, because both sides of the switch
        // carry the same 15 kHz low-pass and the same de-emphasis, and the
        // difference channel is ramped in and out by StereoFm's own gate
        // (with the gate shut it emits L == R bit-exactly).
        //
        // THE STEREO SYSTEM (setStereoSystem): the OIRT polar-modulation decoder replaces the pilot-tone one when the engine says the tuned signal is OIRT. Both
        // run on the same composite, both keep the 15 kHz low-pass and the de-emphasis, and a decoder that cannot decode at this channel rate (below 100 kHz) is
        // a permanent mono one, so the pilot-tone decoder stays in the path then, as it would have.
        if (stereoSystem_ == 2 && oirt_ && oirt_->stereoCapable()) {
            // audioBuf_ is the discriminator already scaled by fmScale_ so that 0.5 is the broadcast deviation (kFmDeviationHz, 75 kHz); the OIRT decoder wants +-1 at the
            // OIRT system's maximum deviation (kOirtMaxDeviationHz): the factor between the two is fixed.
            const float toUnit = static_cast<float>(kFmDeviationHz / (0.5 * kOirtMaxDeviationHz));
            oirtIn_.resize(m);
            for (std::size_t i = 0; i < m; ++i) { oirtIn_[i] = audioBuf_[i] * toUnit; }
            oirtL_.resize(oirt_->outputsFor(m));
            oirtR_.resize(oirt_->outputsFor(m));
            const std::size_t k = oirt_->process(oirtIn_.data(), m, oirtL_.data(), oirtR_.data());
            for (std::size_t i = 0; i < m; ++i) {
                leftBuf_[i] = i < k ? oirtL_[i] : 0.0f;
                rightBuf_[i] = i < k ? oirtR_[i] : 0.0f;
            }
            pilotLocked_.store(oirt_->stereoLamp(), std::memory_order_relaxed);
            pilotLevel_.store(oirt_->carrierLevel(), std::memory_order_relaxed);
            stereoActive_.store(stereoEnabled_ && oirt_->stereoLamp(), std::memory_order_relaxed);
            oirtActive_.store(true, std::memory_order_relaxed);
        } else {
            stereo_->process(audioBuf_.data(), m, leftBuf_.data(), rightBuf_.data());
            pilotLocked_.store(stereo_->pilotLocked(), std::memory_order_relaxed);
            pilotOffsetHz_.store(stereo_->pilotOffsetHz(), std::memory_order_relaxed);
            pilotLevel_.store(stereo_->pilotLevel(), std::memory_order_relaxed);
            stereoActive_.store(stereoEnabled_ && stereo_->pilotLocked() &&
                                    stereo_->stereoCapable(),
                                std::memory_order_relaxed);
            oirtActive_.store(false, std::memory_order_relaxed);
        }
    } else {
        // Every other mode is mono by nature: duplicate, so the rest of the
        // chain has exactly one shape.
        std::copy(audioBuf_.begin(), audioBuf_.begin() + static_cast<std::ptrdiff_t>(m),
                  leftBuf_.begin());
        std::copy(audioBuf_.begin(), audioBuf_.begin() + static_cast<std::ptrdiff_t>(m),
                  rightBuf_.begin());
        pilotLocked_.store(false, std::memory_order_relaxed);
        pilotLevel_.store(0.0f, std::memory_order_relaxed);
        stereoActive_.store(false, std::memory_order_relaxed);
        oirtActive_.store(false, std::memory_order_relaxed);   // (no composite decoder is in the path in any other mode)
    }

    // --- AGC + squelch on the interleaved pair ------------------------------
    // One instance of each over L,R,L,R... so both channels get the identical
    // gain and the identical gate envelope (header: two per-channel AGCs
    // would each normalise their own channel and flatten the stereo image).
    // gateBuf_ repeats every channel sample so the squelch's power source
    // stays index-aligned with the audio it gates.
    // --- DECODER TAP, BEFORE the AGC and the squelch ------------------------
    //
    // Both of those exist to make audio comfortable to LISTEN to, and a
    // decoder does not listen - it measures. They are two consumers of the
    // same signal with opposite requirements, so each gets what it needs
    // rather than the user being made to mediate.
    //
    // The AGC is not a theoretical objection. Morse is on-off keyed, so during
    // the gaps between elements the AGC ramps its gain up and amplifies the
    // channel filter's ringing at the tone frequency, keeping the tone bin
    // energised through what should be silence. Measured through this path,
    // the CW decoder saw an audio peak of 1.10 - above full scale, the AGC's
    // fingerprint - and read "CQ DE G0ABC" as "TT", every element merged into
    // one long mark. The same mechanism damages any decoder that keys on
    // amplitude.
    //
    // The squelch goes with it for the same reason and one of its own: a weak
    // signal is exactly the one worth decoding, and gating it to digital
    // silence to spare the user a hiss they are not listening to serves
    // nobody. A user who sets a squelch threshold is asking for quiet
    // speakers, not for the decoders to stop.
    //
    // Still AFTER demodulation and BEFORE notch, auto-notch and noise
    // reduction - see the note further down, which is unchanged: those three
    // are perceptual processing and every one of them damages data.
    if (PluginRunner* runner = pluginRunner_.load(std::memory_order_acquire)) {
        preAgcBuf_.resize(m);
        for (std::size_t i = 0; i < m; ++i) {
            preAgcBuf_[i] = 0.5f * (leftBuf_[i] + rightBuf_[i]);
        }
        // AM only, on the tap's copy: the DC blocker leads 30 Hz by 3.8 degrees and a VOR bearing is that phase (dsp/demod.hpp AmPhaseTrim).
        if (mode == cascade::dsp::DemodMode::AM) { amPhaseTrim_.process(preAgcBuf_.data(), m, channelRateHz()); } else { amPhaseTrim_.reset(); }
        const std::size_t dcap = resamplerD_.maxOut(m);
        decoderFeed_.resize(dcap);
        const std::size_t dk =
            resamplerD_.process(preAgcBuf_.data(), m, decoderFeed_.data(), dcap);
        dspBeat(kPhPluginAudio);
        if (dk > 0) { runner->processAudio(decoderFeed_.data(), dk); }
    }
    // FROM HERE THE HOST'S OWN AUDIO CHAIN (AGC, squelch, resampler, notch, noise reduction, equaliser): its own phase word, so a long gap in
    // it is not named for a plugin (review of 70d16f00, finding 6).
    dspBeat(kPhHostAudio);
    if (g_dspBlockSeam.load(std::memory_order_relaxed) != 0) {   // (test seam only: one relaxed load a block)
        if (const int hostMs = g_dspHostAudioDelayMs.load(std::memory_order_relaxed); hostMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(hostMs));
        }
    }

    ilvBuf_.resize(2 * m);
    gateBuf_.resize(2 * m);
    for (std::size_t i = 0; i < m; ++i) {
        ilvBuf_[2 * i] = leftBuf_[i];
        ilvBuf_[2 * i + 1] = rightBuf_[i];
        gateBuf_[2 * i] = chanBuf_[i];
        gateBuf_[2 * i + 1] = chanBuf_[i];
    }
    agc_.process(ilvBuf_.data(), ilvBuf_.data(), 2 * m);
    agcGainDb_.store(agc_.gainDb(), std::memory_order_relaxed);
    // Squelch measures the pre-demod channel and gates the (AGC'd) audio, so
    // closed-squelch output is exact digital silence after the ramp.
    squelch_.process(gateBuf_.data(), 2 * m, ilvBuf_.data());
    if (noiseSqApply) {
        for (std::size_t i = 0; i < m; ++i) {
            ilvBuf_[2 * i] *= noiseSqGain_[i];
            ilvBuf_[2 * i + 1] *= noiseSqGain_[i];
        }
    }
    // The gate's own state, once per block, for the diagnostics bundle and any
    // other reader that wants to know whether silence is the squelch's doing
    // (see squelchOpen()). A relaxed store of one bool: nothing is added to the
    // per-sample loop above.
    squelchOpen_.store(squelch_.carrierOpen(), std::memory_order_relaxed);   // (the carrier alone: the auto-squelch and the heard-time counters read it)
    audioGateOpen_.store(squelch_.isOpen(), std::memory_order_relaxed);      // (the carrier and the tone: what the listener hears)
    for (std::size_t i = 0; i < m; ++i) {
        leftBuf_[i] = ilvBuf_[2 * i];
        rightBuf_[i] = ilvBuf_[2 * i + 1];
    }

    // --- Channel rate -> 48 kHz, one resampler per channel -------------------
    const std::size_t cap = resampler_.maxOut(m);
    outL_.resize(cap);
    outR_.resize(cap);
    const std::size_t kL =
        resampler_.process(leftBuf_.data(), m, outL_.data(), cap);
    const std::size_t kR =
        resamplerR_.process(rightBuf_.data(), m, outR_.data(), cap);
    // Identical configuration driven by identical input counts from identical
    // initial state: the two can only ever produce the same count. The min is
    // a belt-and-braces guard so a future divergence truncates instead of
    // reading past an end.
    const std::size_t k = std::min(kL, kR);
    if (k == 0) { return; }

    // The decoders were fed further up, before the AGC and the squelch - see
    // the note there. They are deliberately fed before notch, auto-notch and
    // noise reduction too: those three are perceptual processing, and every
    // one of them damages data. The auto-notch hunts continuous tones and
    // would attack an AFSK mark tone or a POCSAG carrier as if it were
    // interference; the noise reduction is spectral subtraction, which smears
    // exactly the sharp transitions a slicer keys on. Feeding decoders the
    // ear-facing audio would make the product's own audio settings silently
    // change decode rates.

    // --- Audio post-processing: notch -> auto-notch -> noise reduction ------
    // Order rationale in the header. All three are bypasses when disabled.
    // THE TONE REMOVER, when asked: a 300 Hz high-pass that takes the sub-audible tone out of what is heard (the decoder tap above is upstream of it).
    if (toneRemove_) {
        toneHpL_.process(outL_.data(), outL_.data(), k);
        toneHpR_.process(outR_.data(), outR_.data(), k);
    }
    notchL_->process(outL_.data(), k);
    notchR_->process(outR_.data(), k);
    notchBankL_.process(outL_.data(), k);   // (a single atomic load and a return while no slot is on: bit-exact passthrough)
    notchBankR_.process(outR_.data(), k);
    autoNotchL_->process(outL_.data(), k);
    autoNotchR_->process(outR_.data(), k);
    autoNotchEngaged_.store(autoNotchL_->isEngaged(), std::memory_order_relaxed);
    autoNotchHz_.store(autoNotchL_->frequencyHz(), std::memory_order_relaxed);
    {
        // THE NOISE-REDUCTION METHOD: the chosen alternative runs while the switch is on (the line enhancer in CW and RAW only); otherwise the standard one, as it always did.
        const bool alt = nrOn_ && nrAltL_ != nullptr &&
                         (nrMethod_ == 1 || (nrMethod_ == 2 && (mode == cascade::dsp::DemodMode::CW || mode == cascade::dsp::DemodMode::RAW)));
        if (alt) {
            nrAltL_->process(outL_.data(), k, outL_.data());
            nrAltR_->process(outR_.data(), k, outR_.data());
        } else {
            nrL_->process(outL_.data(), k, outL_.data());
            nrR_->process(outR_.data(), k, outR_.data());
        }
        nrMethodActive_.store(alt ? nrMethod_ : 0, std::memory_order_relaxed);
    }
    // THE EQUALISER AND THE AUDIO FILTERS, after the noise reduction (bit-exact passthrough while everything is flat and off).
    eqL_.process(outL_.data(), k);
    eqR_.process(outR_.data(), k);
    // STEREO PLACEMENT (F20, D5): a mono receiver's audio into the pair of ears; a stereo decode keeps its own two channels.
    if (mirrorPlaceMode_.load(std::memory_order_relaxed) != 0 && !stereoActive_.load(std::memory_order_relaxed)) {
        placeIn_.assign(outL_.data(), outL_.data() + k);
        placer_.process(placeIn_.data(), k, outL_.data(), outR_.data());
    }
    // THE CW PEAK FILTER (F8), CW mode only: a peaking section at the pitch on the finished audio.
    if (mode == cascade::dsp::DemodMode::CW) {
        cwPeakL_.process(outL_.data(), k);
        cwPeakR_.process(outR_.data(), k);
        // wire-a second pass: CW SURROUND, one call - the pitch of the signal places it between the ears (off by default; a stereo placement or a stereo decode of its own wins)
        if (mirrorSurroundOn_.load(std::memory_order_relaxed) && mirrorPlaceMode_.load(std::memory_order_relaxed) == 0 && !stereoActive_.load(std::memory_order_relaxed)) {
            surroundIn_.assign(outL_.data(), outL_.data() + k);
            cwSurround_.process(surroundIn_.data(), outL_.data(), outR_.data(), k);
            mirrorSurroundPitch_.store(cwSurround_.pitchHz(), std::memory_order_relaxed);
            mirrorSurroundPan_.store(cwSurround_.pan(), std::memory_order_relaxed);
        }
    }

    // --- IN-CHAIN AUDIO PROCESSOR PLUGINS (host API level 1) ----------------
    //
    // HERE, and the position is the design (plugin_abi.h,
    // CascadeAudioProcessorApi): AFTER the host's own ear-facing processing,
    // so a processor refines what the notch and the noise reduction made
    // rather than being undone by them; AFTER the decoder tap far above, so
    // no third party can reshape what a decoder measures; and BEFORE the patch
    // page's audio, a plugin's AUDIO_OUT takeover and the hard mute, so the
    // mute lamp, the recorder, the web stream and the speakers all carry the
    // processed audio and never disagree about what is playing. A no-op with
    // no processor loaded; stereo at 48 kHz, in place.
    if (PluginRunner* runner = pluginRunner_.load(std::memory_order_acquire)) {
        dspBeat(kPhPluginChain);
        runner->processAudioChain(outL_.data(), outR_.data(), k);
    }

    // A data decoder's preset quiets the demodulated carrier only. Decoded
    // programme audio below must survive this automatic mute; DAB otherwise
    // silenced its own PCM merely by running on its preset. The user's mute
    // and transmit mute still apply to the finished output below.
    if (demodAudioMuted_.load(std::memory_order_relaxed)) {
        std::fill(outL_.begin(), outL_.begin() + static_cast<std::ptrdiff_t>(k), 0.0f);
        std::fill(outR_.begin(), outR_.begin() + static_cast<std::ptrdiff_t>(k), 0.0f);
    }

    // --- A PLUGIN'S OWN AUDIO, WHICH REPLACES THE DEMODULATED AUDIO ---------
    //
    // A digital broadcast decoder's whole output is sound (DAB and DAB+ decode
    // to PCM), and what the analog chain makes of the same carrier is the hiss
    // the decoder exists to replace. So this is a REPLACEMENT and not a mix:
    // playing both would put that hiss under the programme.
    //
    // ABOVE the hard mute, deliberately, and that is the one decision here
    // worth arguing about. "Replaces the audio in the sink" would have been the
    // narrower change, and it would have left the mute lamp, the audio
    // recorder, the web audio stream and the test tap all describing a
    // different signal from the one coming out of the speakers - four ways for
    // the application to contradict itself about what is playing. Everything
    // below this line is downstream of one signal, whoever made it.
    //
    // NOT through the AGC, the squelch, the notch, the auto-notch or the noise
    // reduction: those sit above this point on purpose. They exist to make a
    // noisy analog channel comfortable, and every one of them would only damage
    // finished PCM from an error-corrected stream. The volume dial and the mute
    // are the user's controls that still apply, which is what the ABI promises
    // a plugin author.
    // --- THE PATCH'S AUDIO, if one is listening -----------------------------
    //
    // Just ABOVE the plugin's takeover, with a fade of the same length, and
    // that ordering IS the precedence: a plugin holding the speakers still
    // wins, so nothing about the existing behaviour changes, and a patch plays
    // whenever no plugin is claiming them. Below the plugin block it could
    // silence a DAB decoder mid-programme.
    //
    // Above the hard mute for the same reason everything else here is: the
    // mute lamp, the recorder, the web stream and the test tap must all
    // describe the signal that actually reaches the speakers, whoever made it.
    bool patchAudio = false;
    {
        patchL_.resize(k);
        patchR_.resize(k);
        const bool patching = patch_.pullAudio(patchL_.data(), patchR_.data(), k);
        patchAudio = patching;
        if (patching || patchFade_ > 0.0f) {
            const float target = patching ? 1.0f : 0.0f;
            const float step = 1.0f / static_cast<float>(kPluginFadeFrames);
            for (std::size_t i = 0; i < k; ++i) {
                if (patchFade_ < target) {
                    patchFade_ = std::min(target, patchFade_ + step);
                } else if (patchFade_ > target) {
                    patchFade_ = std::max(target, patchFade_ - step);
                }
                const float f = patchFade_;
                const float pl = patching ? patchL_[i] : patchLastL_;
                const float pr = patching ? patchR_[i] : patchLastR_;
                outL_[i] = (1.0f - f) * outL_[i] + f * pl;
                outR_[i] = (1.0f - f) * outR_[i] + f * pr;
            }
            if (patching && k != 0) {
                patchLastL_ = patchL_[k - 1];
                patchLastR_ = patchR_[k - 1];
            }
        }
    }

    bool pluginAudio = false;
    if (PluginRunner* runner = pluginRunner_.load(std::memory_order_acquire)) {
        plugL_.resize(k);
        plugR_.resize(k);
        const bool playing = runner->pullPluginAudio(plugL_.data(), plugR_.data(), k);
        pluginAudio = playing;
        if (playing || pluginFade_ > 0.0f) {
            const float target = playing ? 1.0f : 0.0f;
            const float step = 1.0f / static_cast<float>(kPluginFadeFrames);
            for (std::size_t i = 0; i < k; ++i) {
                if (pluginFade_ < target) {
                    pluginFade_ = std::min(target, pluginFade_ + step);
                } else if (pluginFade_ > target) {
                    pluginFade_ = std::max(target, pluginFade_ - step);
                }
                const float f = pluginFade_;
                // Held at the last played sample while fading out - see
                // pluginLastL_. During a fade IN the plugin's own samples are
                // already there.
                const float pl = playing ? plugL_[i] : pluginLastL_;
                const float pr = playing ? plugR_[i] : pluginLastR_;
                outL_[i] = (1.0f - f) * outL_[i] + f * pl;
                outR_[i] = (1.0f - f) * outR_[i] + f * pr;
            }
            if (playing && k != 0) {
                pluginLastL_ = plugL_[k - 1];
                pluginLastR_ = plugR_[k - 1];
            }
        }
    } else if (pluginFade_ != 0.0f) {
        // The runner was detached mid-takeover (a rescan, a shutdown). There is
        // nothing left to fade with, so drop the weight rather than leave the
        // held sample ringing as DC for ever.
        pluginFade_ = 0.0f;
    }

    programmeAudio_.store(patchAudio || pluginAudio, std::memory_order_relaxed);

    // --- HARD MUTE, at the one point every consumer is downstream of --------
    //
    // See setAudioMuted for why the mute lives in the pipeline rather than at
    // the sink. This line is where "every consumer" is actually true: below it
    // are the mono downmix, the rolling tap (which the web server's audio
    // stream is pumped from), the audio recorder and the sound device, and
    // there is no fifth. Above it are the plugin decoder feed, the spectrum,
    // the S-meter and RDS - none of which the user asked to silence, and one
    // of which is the whole reason the mute exists.
    //
    // WRITTEN RATHER THAN SKIPPED. Returning early would be cheaper and would
    // be a bug: the tap would stop advancing, audioSamplesProduced() would
    // freeze, and the web audio pump reads the difference between successive
    // values of that counter to decide what to send. A frozen counter means
    // the browser is sent nothing at all and simply stalls, which is not the
    // same thing as being sent silence - and the audio-output watchdog reads
    // the same counter to decide whether the chain is alive. Silence has to be
    // produced, not withheld.
    //
    // Read once per block, not per sample, so a mute that arrives mid-block
    // takes effect on the next one - at 48 kHz that is under a millisecond and
    // it keeps the branch out of the inner loop.
    if (audioMuted_.load(std::memory_order_relaxed)) {
        std::fill(outL_.begin(), outL_.begin() + static_cast<std::ptrdiff_t>(k), 0.0f);
        std::fill(outR_.begin(), outR_.begin() + static_cast<std::ptrdiff_t>(k), 0.0f);
    }

    // --- OUTPUT PEAK LIMITER, the last stage before anything quantizes -------
    //
    // WHY THIS EXISTS (a beta report on 0.99.43): "widen the filter bandwidth
    // and the audio starts to crackle". Widening the channel filter (the VFO
    // bandwidth control on the spectrum view) admits more of whatever sits
    // either side of the tuned signal — for AM/SSB that is more noise power,
    // which raises the demodulated audio's CREST FACTOR even where the Agc
    // above holds its near-target level steady (Agc measures the OUTPUT and
    // corrects sample by sample, but only converges without overshoot for a
    // CONSTANT-amplitude input — see agc.hpp). A high-crest-factor burst can
    // ride well above 1.0 for many samples in a row while the feedback loop
    // catches up, and every one of those samples used to reach the int16
    // quantizer (core/recorder.cpp writeAudio) and the sound device's own
    // hard clip (sink/audio_out.cpp, paNoFlag) with nothing in between to
    // round the peaks off — a run of samples truncated flat at full scale,
    // which is what a listener hears as crackle rather than one clipped peak.
    //
    // HERE, and not earlier: below the mute, the patch audio and the plugin
    // takeover, so — like them — the recorder, the sink and every tap agree
    // about what "the audio" actually is; above the mono downmix, so both the
    // stereo sink and the mono recorder are covered by one call.
    //
    // softLimit is the identity below kLimiterKnee (0.97), so ordinary
    // listening — anywhere near the Agc's 0.5 target — is bit-for-bit
    // unaffected; only the sliver of amplitude that would otherwise clip is
    // smoothly compressed onto (kLimiterKnee, kLimiterCeiling), which is
    // mathematically bounded strictly inside [-1, 1] for ANY input, unlike
    // the Agc's convergence guarantee. See tests/test_audio_clip.cpp.
    for (std::size_t i = 0; i < k; ++i) {
        outL_[i] = cascade::dsp::softLimit(outL_[i]);
        outR_[i] = cascade::dsp::softLimit(outR_[i]);
    }

    // Mono downmix for the test tap's readers and the recorder, which stays
    // the documented mono 16-bit WAV.
    monoOut_.resize(k);
    for (std::size_t i = 0; i < k; ++i) {
        monoOut_[i] = 0.5f * (outL_[i] + outR_[i]);
    }
    // SESSIONS (RB1): the taps take the radio's own sound, then a session being played takes its place (the carrier radio: the session's sound; any other radio: silence).
    // Neither is set unless the person switched the feature on: two atomic loads and two null tests.
    if (cascade::core::session::SoundTap* st = sessionTap_[0].load(std::memory_order_acquire)) { st->write(monoOut_.data(), k); }
    if (cascade::core::session::SoundTap* st = sessionTap_[1].load(std::memory_order_acquire)) { st->write(monoOut_.data(), k); }
    if (cascade::core::session::SessionPlayer* pb = playback_.load(std::memory_order_acquire)) {
        if (playbackCarrier_.load(std::memory_order_acquire)) { pb->pull(monoOut_.data(), k); }
        else { std::fill(monoOut_.begin(), monoOut_.begin() + static_cast<std::ptrdiff_t>(k), 0.0f); }
        for (std::size_t i = 0; i < k; ++i) { outL_[i] = monoOut_[i]; outR_[i] = monoOut_[i]; }
    }

    // Test tap + counter BEFORE the sink, so --selftest sees the chain output
    // even with no device open; then the non-blocking push to the sink (a
    // full ring drops the overflow — the device, not this thread, is behind).
    const std::size_t tapFrames = tapBuf_.size() / 2;
    {
        // audioMutex_ is held (above); tapMutex_ nests inside it for this copy
        // only, so audioTap()/audioTapStereo() never wait for a whole block.
        // Order audioMutex_ -> tapMutex_ here, tapMutex_ alone in the readers.
        std::lock_guard<std::mutex> tapLk(tapMutex_);
        for (std::size_t i = 0; i < k; ++i) {
            tapBuf_[2 * tapWrite_] = outL_[i];
            tapBuf_[2 * tapWrite_ + 1] = outR_[i];
            tapWrite_ = (tapWrite_ + 1) % tapFrames;
        }
        tapFilled_ = std::min(tapFrames, tapFilled_ + k);
    }
    // THE DEMOD SCOPE'S AUDIO TAP, at the same instant and from the same
    // downmix the recorder takes - which is the whole reason it is HERE and
    // not at the sink. Everything above this line has already happened: a
    // plugin's own audio has replaced the demodulated audio if one is playing
    // (CASCADE_CAP_AUDIO_OUT), and the hard mute has been applied. So the
    // scope shows what is actually being played, whoever made it, and cannot
    // contradict the speakers - the same argument the mute's own comment
    // makes about the four consumers below it.
    //
    // A SECOND TAP RATHER THAN A WIDER tapBuf_, because that one is a locked
    // copy (tapMutex_, taken by this thread for each block's frames) and a
    // render thread must not queue behind even that for a picture. It is also
    // 4096 frames, 85 ms, where the scope's longest sweep is half a second.
    scopeAudio_.push(monoOut_.data(), k);
    // Counted in FRAMES, unchanged in meaning: one per 48 kHz instant.
    audioSamples_.fetch_add(k, std::memory_order_relaxed);
    // Audio recorder tap (P6): the same post-chain 48 kHz samples the test
    // tap above just captured — post-squelch, pre-AudioOut, so the recording
    // is independent of the output device and its volume.
    dspBeat(kPhSink);
    if (audioRecorder_ != nullptr) { audioRecorder_->writeAudio(monoOut_.data(), k); }
    if (replayRing_ != nullptr) { replayRing_->write(monoOut_.data(), k, squelchOpen_.load(std::memory_order_relaxed)); }   // screen lane S3: the replay buffer, with the carrier gate
    // THE SOUND CARD RUNS ON ITS OWN CLOCK. Everything above is in the
    // radio's time; the sink's ring is drained in the sound card's. The
    // DriftMatcher steers the ring's lead back to its target by resampling
    // this copy very slightly (sink/drift_matcher.hpp has the tester report
    // and the bench measurement), so a lead lost to a hiccup is rebuilt
    // instead of staying lost until the ring runs dry.
    const std::size_t chan = audioChannels_.load(std::memory_order_relaxed) == 2 ? 2 : 1;
    // The target is the SINK's (its lead plus 40 ms), read here on every block:
    // the lead is raised from the window's thread while this one runs, and a
    // matcher still steering to 160 ms would bleed a deeper lead back down.
    driftMatcher_.observe(audio_->ringFrames(), audio_->running() && audio_->primed(), k,
                          static_cast<double>(audio_->targetFrames()));
    const float* block = monoOut_.data();
    if (chan == 2) {
        outIlv_.resize(2 * k);
        for (std::size_t i = 0; i < k; ++i) {
            outIlv_[2 * i] = outL_[i];
            outIlv_[2 * i + 1] = outR_[i];
        }
        block = outIlv_.data();
    }
    const std::size_t matchCap = cascade::sink::DriftMatcher::maxOut(k);
    matchedOut_.resize(matchCap * chan);
    const std::size_t matched =
        driftMatcher_.process(block, k, chan, matchedOut_.data(), matchCap);
    if (chan == 2) {
        audio_->writeStereo(matchedOut_.data(), matched);
    } else {
        audio_->write(matchedOut_.data(), matched);
    }
}

}  // namespace cascade::core
