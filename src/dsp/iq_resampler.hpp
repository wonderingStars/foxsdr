// Complex (I/Q) rate conversion DOWNWARDS: a radio running faster than a raw-I/Q decoder needs, brought to the decoder's rate (lane E21).
//
// WHY NOT RationalResampler TWICE. dsp/resampler.hpp is the audio converter: 16 taps per phase whatever the ratio, a cutoff at the output's
// Nyquist and a scalar double accumulator. For audio that is right. For a raw band it is not: with a fixed 16 taps the transition band is about
// 8 * inputRate / 16 wide - 5 MHz at 10 MS/s, wider than the whole 2.048 MS/s output - and two scalar real converters cost far more than one
// complex one. Here the filter is designed from the two RATES, so its width in hertz is the same on every radio, and the dot product is float SIMD.
//
// THE FILTER (a Kaiser windowed sinc), in hertz of the output rate R:
//   flat to            +/- kPassbandFraction * R   (0.40 R; 819.2 kHz at 2.048 MS/s - DAB's carriers reach 768 kHz)
//   -6 dB at           +/- R / 2
//   stopped from       +/- kStopbandFraction * R   (0.60 R), designed for kAttenuationDb
// The stop edge is 0.60 R and not 0.50 R because only what lands INSIDE the flat band matters: after conversion to R a frequency f above R/2
// appears at f - R, which is inside +/-0.40 R exactly when f >= 0.60 R. Whatever lies between 0.50 R and 0.60 R folds into the 0.40..0.50 R
// edge of the output, outside the flat band.
//
// THE ARITHMETIC IS EXACT. Rates are rounded to whole hertz and reduced to L/M; output k sits at input position k*M/L, carried as an integer
// sample index plus an integer numerator over L, so no drift builds up and N inputs give exactly ceil(N*L/M) outputs, however the stream is cut
// into blocks. Small L gets one filter branch per phase; a large L (two rates with a small common divisor, such as 2 083 333) gets a bounded
// number of branches and a straight line between the two nearest, which is far below the filter's own stop band.
//
// NOT THREAD-SAFE. One owner at a time. process() does not allocate for blocks of up to kReservedBlock samples.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace cascade::dsp {

class IqResampler {
public:
    static constexpr double kPassbandFraction = 0.40;
    static constexpr double kStopbandFraction = 0.60;
    static constexpr double kAttenuationDb = 80.0;
    static constexpr std::size_t kReservedBlock = 8192;

    // Preconditions: outRateHz >= 1, inRateHz > outRateHz (once both are rounded to whole hertz, inRateHz >= outRateHz; equal rates give a
    // 1/1 converter, which still filters - the caller's job is not to build one).
    IqResampler(double inRateHz, double outRateHz);

    // Converts nIn complex samples into `out` and returns how many were written. History and phase carry across calls, so any split of a
    // stream gives the same samples as one call. outCap must be at least maxOut(nIn); outputs beyond it are dropped, never written past.
    std::size_t process(const std::complex<float>* in, std::size_t nIn, std::complex<float>* out, std::size_t outCap);

    // The most outputs process() can produce from nIn inputs, at any phase.
    std::size_t maxOut(std::size_t nIn) const;

    // Forgets all history: the next process() behaves like a new converter.
    void reset();

    std::size_t tapsPerPhase() const { return taps_; }
    std::size_t phases() const { return phases_; }
    bool interpolatesPhases() const { return phases_ != interp_; }
    std::uint64_t interp() const { return interp_; }   // L, reduced
    std::uint64_t decim() const { return decim_; }     // M, reduced

private:
    std::uint64_t interp_ = 1;
    std::uint64_t decim_ = 1;
    std::size_t taps_ = 8;     // per branch, a multiple of 8 (zero-padded)
    std::size_t phases_ = 1;   // branches in the table are phases_ + 1 (the last one is for the straight line between branches)
    // Branch p at bank_[p * 2 * taps_]: taps in the order they meet the samples (oldest first), each stored TWICE (h, h) so that one SIMD
    // register multiplies I and Q of interleaved samples together.
    std::vector<float> bank_;
    std::vector<std::complex<float>> hist_;   // the last taps_ - 1 inputs, oldest first
    std::vector<std::complex<float>> work_;   // hist_ + the current block
    std::uint64_t phaseNum_ = 0;              // the next output's position past a whole sample, in 1/interp_
    std::size_t skip_ = 0;                    // inputs of the next block to pass over before the next output's newest sample
};

}  // namespace cascade::dsp
