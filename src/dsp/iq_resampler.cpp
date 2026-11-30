// Complex polyphase down-converter for raw I/Q (dsp/iq_resampler.hpp has the rules).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "dsp/iq_resampler.hpp"

#include <algorithm>
#include <cmath>
#include <numeric>

#if defined(_M_X64) || defined(__x86_64__) || defined(__SSE2__)
#include <emmintrin.h>
#define FOXSDR_IQRS_SSE2 1
#endif

namespace cascade::dsp {
namespace {

constexpr double kPi = 3.14159265358979323846;

// The most branches a table has before it interpolates between them, and the most taps an exact table may hold.
constexpr std::uint64_t kMaxExactPhases = 1024;
constexpr std::size_t kMaxExactTaps = std::size_t{1} << 21;
constexpr std::size_t kInterpTableTaps = std::size_t{1} << 20;
constexpr std::size_t kMinInterpPhases = 64;

// The zeroth-order modified Bessel function, by its series (the Kaiser window's only special function).
double besselI0(double x) {
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 200; ++k) {
        const double f = x / (2.0 * k);
        term *= f * f;
        sum += term;
        if (term < sum * 1e-17) { break; }
    }
    return sum;
}

// The dot product of one branch (2 * taps floats, each tap twice) with `taps` interleaved complex samples. taps is a multiple of 8.
inline std::complex<float> branchDot(const float* h, const float* x, std::size_t taps) {
#if defined(FOXSDR_IQRS_SSE2)
    __m128 a0 = _mm_setzero_ps();
    __m128 a1 = _mm_setzero_ps();
    __m128 a2 = _mm_setzero_ps();
    __m128 a3 = _mm_setzero_ps();
    for (std::size_t k = 0; k < 2 * taps; k += 16) {
        a0 = _mm_add_ps(a0, _mm_mul_ps(_mm_loadu_ps(h + k), _mm_loadu_ps(x + k)));
        a1 = _mm_add_ps(a1, _mm_mul_ps(_mm_loadu_ps(h + k + 4), _mm_loadu_ps(x + k + 4)));
        a2 = _mm_add_ps(a2, _mm_mul_ps(_mm_loadu_ps(h + k + 8), _mm_loadu_ps(x + k + 8)));
        a3 = _mm_add_ps(a3, _mm_mul_ps(_mm_loadu_ps(h + k + 12), _mm_loadu_ps(x + k + 12)));
    }
    const __m128 s = _mm_add_ps(_mm_add_ps(a0, a1), _mm_add_ps(a2, a3));   // I, Q, I, Q
    const __m128 p = _mm_add_ps(s, _mm_movehl_ps(s, s));
    float out[4];
    _mm_storeu_ps(out, p);
    return {out[0], out[1]};
#else
    // Sixteen independent lanes, so a compiler may vectorise this without being allowed to reorder floating-point sums.
    float acc[16] = {};
    for (std::size_t k = 0; k < 2 * taps; k += 16) {
        for (std::size_t j = 0; j < 16; ++j) { acc[j] += h[k + j] * x[k + j]; }
    }
    float re = 0.0f;
    float im = 0.0f;
    for (std::size_t j = 0; j < 16; j += 2) {
        re += acc[j];
        im += acc[j + 1];
    }
    return {re, im};
#endif
}

}  // namespace

IqResampler::IqResampler(double inRateHz, double outRateHz) {
    const std::uint64_t in = std::max<std::uint64_t>(1u, static_cast<std::uint64_t>(inRateHz + 0.5));
    const std::uint64_t out = std::max<std::uint64_t>(1u, static_cast<std::uint64_t>(outRateHz + 0.5));
    const std::uint64_t g = std::gcd(in, out);
    interp_ = out / g;
    decim_ = in / g;

    // Kaiser's length formula, per branch: it depends on the two rates only, not on how many branches there are.
    const double ratio = static_cast<double>(in) / static_cast<double>(out);
    const double widthOverOut = kStopbandFraction - kPassbandFraction;
    const double need = (kAttenuationDb - 7.95) / (2.285 * 2.0 * kPi * widthOverOut) * ratio;
    taps_ = std::max<std::size_t>(8u, (static_cast<std::size_t>(std::ceil(need)) + 7u) / 8u * 8u);

    if (interp_ <= kMaxExactPhases && static_cast<std::size_t>(interp_) * taps_ <= kMaxExactTaps) {
        phases_ = static_cast<std::size_t>(interp_);
    } else {
        phases_ = std::min<std::size_t>(static_cast<std::size_t>(kMaxExactPhases), std::max(kMinInterpPhases, kInterpTableTaps / taps_));
        if (static_cast<std::uint64_t>(phases_) > interp_) { phases_ = static_cast<std::size_t>(interp_); }
    }

    // The prototype, at phases_ times the input rate: phases_ * taps_ + 1 points, centred, cut off at half the OUTPUT rate.
    const std::size_t len = phases_ * taps_ + 1;
    const double centre = static_cast<double>(len - 1) / 2.0;
    const double cutoff = 0.5 / (ratio * static_cast<double>(phases_));   // cycles per prototype sample
    const double beta = 0.1102 * (kAttenuationDb - 8.7);
    const double i0Beta = besselI0(beta);
    std::vector<double> proto(len);
    for (std::size_t n = 0; n < len; ++n) {
        const double t = static_cast<double>(n) - centre;
        const double arg = 2.0 * kPi * cutoff * t;
        const double sinc = std::fabs(arg) < 1e-12 ? 1.0 : std::sin(arg) / arg;
        const double r = t / centre;
        const double w = besselI0(beta * std::sqrt(std::max(0.0, 1.0 - r * r))) / i0Beta;
        proto[n] = 2.0 * cutoff * sinc * w;
    }

    // Branch p holds proto[p], proto[p + phases_], ... ; branch phases_ is branch 0 one input sample later, for the interpolated case. Each
    // branch sums to exactly 1, so DC (and so the passband) comes through at the level it went in at, whatever the phase.
    bank_.assign((phases_ + 1) * 2 * taps_, 0.0f);
    for (std::size_t p = 0; p <= phases_; ++p) {
        double sum = 0.0;
        for (std::size_t t = 0; t < taps_; ++t) { sum += proto[p + t * phases_]; }
        for (std::size_t t = 0; t < taps_; ++t) {
            const float h = static_cast<float>(proto[p + t * phases_] / sum);
            const std::size_t at = p * 2 * taps_ + 2 * (taps_ - 1 - t);
            bank_[at] = h;
            bank_[at + 1] = h;
        }
    }
    hist_.assign(taps_ - 1, std::complex<float>{});
    work_.reserve(taps_ - 1 + kReservedBlock);
}

std::size_t IqResampler::process(const std::complex<float>* in, std::size_t nIn, std::complex<float>* out, std::size_t outCap) {
    const std::size_t histLen = hist_.size();
    work_.resize(histLen + nIn);
    std::copy(hist_.begin(), hist_.end(), work_.begin());
    if (nIn != 0) { std::copy(in, in + nIn, work_.begin() + static_cast<std::ptrdiff_t>(histLen)); }

    // std::complex<float> is laid out as float[2] (guaranteed by the standard).
    const float* samples = reinterpret_cast<const float*>(work_.data());
    const std::size_t stride = 2 * taps_;
    const bool exact = static_cast<std::uint64_t>(phases_) == interp_;
    std::size_t produced = 0;
    std::size_t i = skip_;
    while (i < nIn) {
        if (produced < outCap) {
            // The window of the output whose newest sample is block sample i starts at work_[i].
            const float* x = samples + 2 * i;
            if (exact) {
                out[produced++] = branchDot(bank_.data() + static_cast<std::size_t>(phaseNum_) * stride, x, taps_);
            } else {
                const std::uint64_t pos = phaseNum_ * static_cast<std::uint64_t>(phases_);
                const std::size_t p = static_cast<std::size_t>(pos / interp_);
                const float a = static_cast<float>(static_cast<double>(pos % interp_) / static_cast<double>(interp_));
                const std::complex<float> y0 = branchDot(bank_.data() + p * stride, x, taps_);
                const std::complex<float> y1 = branchDot(bank_.data() + (p + 1) * stride, x, taps_);
                out[produced++] = y0 + (y1 - y0) * a;
            }
        }
        const std::uint64_t next = phaseNum_ + decim_;
        i += static_cast<std::size_t>(next / interp_);
        phaseNum_ = next % interp_;
    }
    skip_ = i - nIn;
    if (histLen != 0) {
        std::copy(work_.end() - static_cast<std::ptrdiff_t>(histLen), work_.end(), hist_.begin());
    }
    return produced;
}

std::size_t IqResampler::maxOut(std::size_t nIn) const {
    if (nIn == 0) { return 0; }
    return static_cast<std::size_t>((static_cast<std::uint64_t>(nIn) * interp_ + decim_ - 1) / decim_);
}

void IqResampler::reset() {
    std::fill(hist_.begin(), hist_.end(), std::complex<float>{});
    phaseNum_ = 0;
    skip_ = 0;
}

}  // namespace cascade::dsp
