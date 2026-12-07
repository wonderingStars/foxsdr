// A DECODER THAT NEEDS A FIXED RAW I/Q RATE GETS IT ON ANY RADIO THAT IS FAST ENOUGH (lane E21).
//
// A tester's Airspy R2 could not run DAB+: the DAB plugin declares requiredRateHz 2 048 000 on its I/Q decoder, the radio runs at 2.5 or 10 MS/s,
// and the runner only COMPARED the two and idled the decoder. Audio decoders have been resampled since 0.83.0; these tests pin the same for I/Q.
// No DLL, no radio: fake decoders that record what they are handed, and generated I/Q.
//
// What is pinned: the sentences; that the samples arrive at the right frequency and level, with the alias rejection measured; that no sample is
// lost or duplicated however the stream is cut into blocks; that an equal rate has no converter in its path and a slower radio is still
// refused; that start, stop and a rate change leave no converter behind; that a retune never delivers old samples afterwards; and that a
// converter that cannot keep up loses only its own decoders' samples, never makes the DSP thread wait.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#include "core/iq_rate_feed.hpp"
#include "core/plugin_runner.hpp"
#include "dsp/iq_resampler.hpp"
#include "test_check.hpp"

namespace {

using cascade::core::DecoderIdleReason;
using cascade::core::DecoderStatus;
using cascade::core::IqRateFeed;
using cascade::core::LoadedPlugin;
using cascade::core::PluginRunner;
using cascade::dsp::IqResampler;
using cf = std::complex<float>;

constexpr double kDabRate = 2048000.0;
constexpr double kCentre = 227360000.0;  // Band III block 12C
constexpr double kPi = 3.14159265358979323846;

// --- Fake decoders: every instance records the samples it is handed ----------------------------------------------------------------------

struct Capture {
    double rate = 0.0;
    std::vector<cf> samples;
    std::size_t calls = 0;
    std::size_t largest = 0;
    const float* firstPointer = nullptr;
    std::size_t atRetune = 0;   // samples captured when retune() was called
    int retunes = 0;
    bool destroyed = false;
};

std::vector<std::unique_ptr<Capture>> g_caps;
bool g_keepSamples = true;

void* capCreate(double rateHz, double) {
    g_caps.push_back(std::make_unique<Capture>());
    g_caps.back()->rate = rateHz;
    return g_caps.back().get();
}
void capProcess(void* h, const float* iq, size_t frames) {
    Capture& c = *static_cast<Capture*>(h);
    ++c.calls;
    c.largest = std::max(c.largest, frames);
    if (c.firstPointer == nullptr) { c.firstPointer = iq; }
    if (!g_keepSamples) { return; }
    const cf* x = reinterpret_cast<const cf*>(iq);
    c.samples.insert(c.samples.end(), x, x + frames);
}
void capRetune(void* h, double) {
    Capture& c = *static_cast<Capture*>(h);
    c.atRetune = c.samples.size();
    ++c.retunes;
}
int32_t capPoll(void*, char*, size_t) { return 0; }
int32_t capPollImage(void*, CascadeImage*) { return 0; }
void capRelease(void*, const CascadeImage*) {}
void capDestroy(void* h) { static_cast<Capture*>(h)->destroyed = true; }

CascadeIqDecoderApi makeIqApi(double requiredHz) {
    CascadeIqDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeIqDecoderApi));
    a.requiredRateHz = requiredHz;
    a.create = &capCreate;
    a.process = &capProcess;
    a.retune = &capRetune;
    a.poll_text = &capPoll;
    a.destroy = &capDestroy;
    return a;
}

CascadeImageDecoderApi makeImgApi(double requiredHz) {
    CascadeImageDecoderApi a{};
    a.structSize = static_cast<uint32_t>(sizeof(CascadeImageDecoderApi));
    a.inputKind = CASCADE_INPUT_IQ;
    a.requiredRateHz = requiredHz;
    a.create = &capCreate;
    a.process = &capProcess;
    a.retune = &capRetune;
    a.poll_image = &capPollImage;
    a.release_image = &capRelease;
    a.poll_text = &capPoll;
    a.destroy = &capDestroy;
    return a;
}

LoadedPlugin makePlugin(const char* name, const CascadeIqDecoderApi* iq, const CascadeImageDecoderApi* img = nullptr) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.path = std::string("C:/plugins/") + name + ".dll";
    p.iqDecoder = iq;
    p.imageDecoder = img;
    return p;
}

bool contains(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

// --- Generated I/Q and measurement -------------------------------------------------------------------------------------------------------

struct Tone {
    double hz = 0.0;
    double amp = 0.0;
    double phase = 0.0;
};

std::vector<cf> makeTones(const std::vector<Tone>& tones, double rate, std::size_t n) {
    std::vector<cf> x(n, cf{});
    for (const Tone& t : tones) {
        const double step = 2.0 * kPi * t.hz / rate;
        for (std::size_t i = 0; i < n; ++i) {
            const double a = step * static_cast<double>(i) + t.phase;
            x[i] += cf(static_cast<float>(t.amp * std::cos(a)), static_cast<float>(t.amp * std::sin(a)));
        }
    }
    return x;
}

// The complex amplitude of the component at `hz` in y[0..n) sampled at `rate` (exact when the window holds whole periods).
std::complex<double> fitTone(const cf* y, std::size_t n, double hz, double rate) {
    std::complex<double> sum{};
    const double step = -2.0 * kPi * hz / rate;
    for (std::size_t i = 0; i < n; ++i) {
        const double a = step * static_cast<double>(i);
        sum += std::complex<double>(y[i].real(), y[i].imag()) * std::complex<double>(std::cos(a), std::sin(a));
    }
    return sum / static_cast<double>(n);
}

double rms(const cf* y, std::size_t n) {
    double s = 0.0;
    for (std::size_t i = 0; i < n; ++i) { s += std::norm(std::complex<double>(y[i].real(), y[i].imag())); }
    return std::sqrt(s / static_cast<double>(n));
}

// RMS of what is left of y after the fitted components at `tones` are taken away.
double residualRms(const cf* y, std::size_t n, const std::vector<double>& tones, double rate) {
    std::vector<std::complex<double>> r(n);
    for (std::size_t i = 0; i < n; ++i) { r[i] = {y[i].real(), y[i].imag()}; }
    for (const double hz : tones) {
        const std::complex<double> a = fitTone(y, n, hz, rate);
        const double step = 2.0 * kPi * hz / rate;
        for (std::size_t i = 0; i < n; ++i) {
            const double ph = step * static_cast<double>(i);
            r[i] -= a * std::complex<double>(std::cos(ph), std::sin(ph));
        }
    }
    double s = 0.0;
    for (const auto& v : r) { s += std::norm(v); }
    return std::sqrt(s / static_cast<double>(n));
}

double db(double ratio) { return 20.0 * std::log10(std::max(ratio, 1e-12)); }

// Settled output only: the first kSkip samples are the filter filling up.
constexpr std::size_t kSkip = 256;
constexpr std::size_t kWindow = 8192;  // 8192 samples at 2.048 MS/s hold whole periods of every multiple of 250 Hz

std::vector<cf> convert(const std::vector<cf>& x, double inRate, double outRate) {
    IqResampler rs(inRate, outRate);
    std::vector<cf> y(rs.maxOut(x.size()));
    y.resize(rs.process(x.data(), x.size(), y.data(), y.size()));
    return y;
}

std::vector<cf> convertTones(const std::vector<Tone>& tones, double inRate) {
    const std::size_t need = static_cast<std::size_t>(static_cast<double>(kSkip + kWindow + 64) * inRate / kDabRate) + 64;
    return convert(makeTones(tones, inRate, need), inRate, kDabRate);
}

// --- 1. The filter: passband level and frequency, and alias rejection, measured ----------------------------------------------------------

void filterFigures() {
    // (2 083 333 and 10 000 019 share almost nothing with 2 048 000: the table interpolates between phases; the second has an alias band.)
    for (const double inRate : {2500000.0, 10000000.0, 2083333.0, 2400000.0, 10000019.0}) {
        const IqResampler shape(inRate, kDabRate);
        double worstGain = 0.0;      // dB away from 0, over the flat band
        double worstResidual = -300.0;
        double worstMirror = -300.0;
        for (double hz = -819000.0; hz <= 819000.0; hz += 21000.0) {
            const std::vector<cf> y = convertTones({{hz, 0.5, 0.3}}, inRate);
            CHECK(y.size() >= kSkip + kWindow);
            const cf* w = y.data() + kSkip;
            const double gain = db(std::abs(fitTone(w, kWindow, hz, kDabRate)) / 0.5);
            if (std::fabs(gain) > std::fabs(worstGain)) { worstGain = gain; }
            worstResidual = std::max(worstResidual, db(residualRms(w, kWindow, {hz}, kDabRate) / 0.5));
            if (hz != 0.0) { worstMirror = std::max(worstMirror, db(std::abs(fitTone(w, kWindow, -hz, kDabRate)) / 0.5)); }
        }
        // Everything the radio can deliver from the stop edge (0.60 of 2.048 MS/s = 1.2288 MHz) to its own band edge, both sides.
        double worstAlias = -300.0;
        double worstAliasHz = 0.0;
        const double edge = IqResampler::kStopbandFraction * kDabRate;
        if (inRate / 2.0 > edge) {
            const double step = std::max(500.0, (inRate / 2.0 - edge) / 400.0);
            for (double f = edge; f < inRate / 2.0; f += step) {
                for (const double hz : {f, -f}) {
                    const std::vector<cf> y = convertTones({{hz, 0.5, 1.1}}, inRate);
                    const double level = db(rms(y.data() + kSkip, kWindow) / 0.5);
                    if (level > worstAlias) { worstAlias = level; worstAliasHz = hz; }
                }
            }
        }
        std::printf("      %.0f -> 2048000: L/M %llu/%llu, %zu taps x %zu phases%s; flat to +/-819 kHz within %.4f dB, other products %.1f dB, "
                    "mirror %.1f dB; worst alias %.1f dB (at %.0f Hz)\n",
                    inRate, static_cast<unsigned long long>(shape.interp()), static_cast<unsigned long long>(shape.decim()), shape.tapsPerPhase(),
                    shape.phases(), shape.interpolatesPhases() ? " (interpolated)" : "", std::fabs(worstGain), worstResidual, worstMirror,
                    worstAlias, worstAliasHz);
        CHECK(std::fabs(worstGain) <= 0.05);
        CHECK(worstResidual <= -70.0);
        CHECK(worstMirror <= -70.0);
        if (inRate / 2.0 > edge) { CHECK(worstAlias <= -70.0); }
    }
}

// A wideband signal shaped like a DAB ensemble (97 carriers, 16 kHz apart, across +/-768 kHz) with strong signals outside the band:
// every carrier comes through at its own frequency and level, and everything else together stays far below them.
void widebandSignal() {
    for (const double inRate : {2500000.0, 10000000.0}) {
        std::vector<Tone> tones;
        std::vector<double> inBand;
        for (int k = -48; k <= 48; ++k) {
            const double hz = 16000.0 * k;
            tones.push_back({hz, 0.005, 0.37 * k * k});
            inBand.push_back(hz);
        }
        // Neighbours 20 dB above the whole ensemble's strongest carrier: they must not fold into it.
        if (inRate > 4.0e6) {
            tones.push_back({1500000.0, 0.05, 0.0});
            tones.push_back({-2250000.0, 0.05, 1.0});
            tones.push_back({3904000.0, 0.05, 2.0});
            tones.push_back({-4800000.0, 0.05, 3.0});
        } else {
            tones.push_back({1240000.0, 0.05, 0.0});
            tones.push_back({-1245000.0, 0.05, 1.0});
        }
        const std::vector<cf> y = convertTones(tones, inRate);
        const cf* w = y.data() + kSkip;
        double worstGain = 0.0;
        for (std::size_t k = 0; k < inBand.size(); ++k) {
            const double gain = db(std::abs(fitTone(w, kWindow, inBand[k], kDabRate)) / 0.005);
            if (std::fabs(gain) > std::fabs(worstGain)) { worstGain = gain; }
        }
        const double ensemble = 0.005 * std::sqrt(97.0);
        const double rest = db(residualRms(w, kWindow, inBand, kDabRate) / ensemble);
        std::printf("      wideband %.0f -> 2048000: 97 carriers within %.4f dB; everything else %.1f dB below the ensemble\n", inRate,
                    std::fabs(worstGain), -rest);
        CHECK(std::fabs(worstGain) <= 0.05);
        CHECK(rest <= -55.0);
    }
}

// --- 2. Through the runner: fed, at the rate asked for, no sample lost or duplicated -----------------------------------------------------

void fasterRadioFeedsTheDecoder() {
    for (const double radio : {2500000.0, 10000000.0}) {
        g_caps.clear();
        const CascadeIqDecoderApi api = makeIqApi(kDabRate);
        PluginRunner r;
        r.rebuild({makePlugin("DAB", &api)}, 48000.0, radio, kCentre);
        const std::vector<DecoderStatus> st = r.status();
        CHECK(st.size() == 1u);
        if (st.size() != 1u) { continue; }
        std::printf("      radio %.0f: %s\n", radio, st[0].detail.c_str());
        CHECK(st[0].reason == DecoderIdleReason::Running);
        CHECK(r.activeCount() == 1u);
        CHECK(r.isFeeding("DAB.dll"));
        CHECK(contains(st[0].detail, radio == 2500000.0 ? "resampled from 2.5 MS/s to 2.048 MS/s" : "resampled from 10 MS/s to 2.048 MS/s"));
        CHECK(st[0].detail.size() < 159u);
        CHECK(g_caps.size() == 1u);
        if (g_caps.size() != 1u) { continue; }
        CHECK(g_caps[0]->rate == kDabRate);  // the rate it asked for is the rate it is told
        const std::vector<PluginRunner::IqConversion> conv = r.iqConversions();
        CHECK(conv.size() == 1u);
        if (!conv.empty()) {
            CHECK(conv[0].inRateHz == radio);
            CHECK(conv[0].outRateHz == kDabRate);
        }

        // A tone at +300 kHz, handed over in blocks that divide into nothing: ones, primes, and a large one.
        const std::size_t total = 1000003;
        const std::vector<cf> x = makeTones({{300000.0, 0.5, 0.0}}, radio, total);
        const std::size_t sizes[] = {1, 3, 997, 4096, 65536, 12345, 7, 31, 8191, 8193};
        std::size_t at = 0;
        bool settled = true;
        for (std::size_t k = 0; at < total; ++k) {
            const std::size_t n = std::min(sizes[k % 10], total - at);
            r.processIq(reinterpret_cast<const float*>(x.data() + at), n);
            r.processIq(reinterpret_cast<const float*>(x.data() + at), 0);   // an empty block changes nothing
            at += n;
            if (k % 3 == 0) { settled = r.settleIqConversionsForTest() && settled; }
        }
        settled = r.settleIqConversionsForTest() && settled;
        CHECK(settled);
        CHECK(r.iqFramesFed() == total);

        // The count, exactly: N inputs at input rate F give ceil(N * L / M) outputs.
        const IqResampler shape(radio, kDabRate);
        const std::size_t expected = static_cast<std::size_t>((static_cast<std::uint64_t>(total) * shape.interp() + shape.decim() - 1) / shape.decim());
        std::printf("      %zu radio samples in -> %zu samples at the decoder (expected %zu), largest block %zu, dropped %llu\n", total,
                    g_caps[0]->samples.size(), expected, g_caps[0]->largest,
                    static_cast<unsigned long long>(r.iqConversions().empty() ? 0 : r.iqConversions()[0].droppedFrames));
        CHECK(g_caps[0]->samples.size() == expected);
        CHECK(g_caps[0]->largest <= 16384u);
        CHECK(!r.iqConversions().empty() && r.iqConversions()[0].droppedFrames == 0u);
        // ...and every one of them is the sample one single call would have made: nothing moved, nothing repeated, nothing skipped.
        const std::vector<cf> whole = convert(x, radio, kDabRate);
        CHECK(whole.size() == expected);
        CHECK(g_caps[0]->samples.size() == whole.size() &&
              std::memcmp(g_caps[0]->samples.data(), whole.data(), whole.size() * sizeof(cf)) == 0);
        if (g_caps[0]->samples.size() >= kSkip + kWindow) {
            const cf* w = g_caps[0]->samples.data() + kSkip;
            CHECK_NEAR(db(std::abs(fitTone(w, kWindow, 300000.0, kDabRate)) / 0.5), 0.0, 0.05);
            CHECK(db(residualRms(w, kWindow, {300000.0}, kDabRate) / 0.5) <= -70.0);
        }
    }
}

// Without a settle between blocks: processIq() alone delivers, as in the running application.
void processIqAloneDelivers() {
    g_caps.clear();
    const CascadeIqDecoderApi api = makeIqApi(kDabRate);
    PluginRunner r;
    r.rebuild({makePlugin("DAB", &api)}, 48000.0, 2500000.0, kCentre);
    const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, 2500000.0, 25000);
    for (int k = 0; k < 40; ++k) {   // 400 ms at the radio's own pace
        r.processIq(reinterpret_cast<const float*>(x.data()), x.size());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::size_t made = g_caps.empty() ? 0 : g_caps[0]->samples.size();
    std::printf("      paced: 1000000 radio samples, %zu delivered by processIq alone (819200 in all)\n", made);
    CHECK(made > 700000u);
    CHECK(made <= 819200u);
}

// --- 3. Equal rates: no converter in the path --------------------------------------------------------------------------------------------

void equalRatesHaveNoConverter() {
    // Twice: on the decoder's own thread, where it is handed a copy of the block, and inline, where it is handed the block itself.
    for (const bool workers : {true, false}) for (const double radio : {kDabRate, kDabRate + 0.2}) {
        PluginRunner::setIqWorkersEnabledForTest(workers);
        g_caps.clear();
        const CascadeIqDecoderApi api = makeIqApi(kDabRate);
        PluginRunner r;
        const int before = IqRateFeed::liveCount();
        r.rebuild({makePlugin("DAB", &api)}, 48000.0, radio, kCentre);
        CHECK(r.iqConversions().empty());
        CHECK(IqRateFeed::liveCount() == before);
        const std::vector<cf> x = makeTones({{1000000.0, 0.5, 0.0}}, radio, 5000);
        r.processIq(reinterpret_cast<const float*>(x.data()), x.size());
        CHECK(g_caps.size() == 1u && g_caps[0]->samples.size() == x.size() &&
              std::memcmp(g_caps[0]->samples.data(), x.data(), x.size() * sizeof(cf)) == 0);
        if (!workers) {
            CHECK(g_caps.size() == 1u && g_caps[0]->firstPointer == reinterpret_cast<const float*>(x.data()));  // the radio's own block, not a copy
        }
        CHECK(!r.status().empty() && !contains(r.status()[0].detail, "resampled"));
    }
    PluginRunner::setIqWorkersEnabledForTest(true);
    // "Any rate" decoders are never converted, at any radio rate.
    g_caps.clear();
    const CascadeIqDecoderApi any = makeIqApi(0.0);
    PluginRunner r;
    r.rebuild({makePlugin("Any", &any)}, 48000.0, 10000000.0, kCentre);
    CHECK(r.iqConversions().empty());
    CHECK(g_caps.size() == 1u && g_caps[0]->rate == 10000000.0);
}

// --- 4. A slower radio is still refused, and the sentence says why -----------------------------------------------------------------------

void slowerRadioIsRefusedInPlainWords() {
    g_caps.clear();
    const CascadeIqDecoderApi api = makeIqApi(kDabRate);
    const CascadeImageDecoderApi img = makeImgApi(kDabRate);
    PluginRunner r;
    const int before = IqRateFeed::liveCount();
    r.rebuild({makePlugin("DAB", &api, &img)}, 48000.0, 1024000.0, kCentre);
    const std::vector<DecoderStatus> st = r.status();
    CHECK(st.size() == 2u);   // the text decoder and the picture decoder
    for (const DecoderStatus& s : st) {
        std::printf("      slow radio: %s\n", s.detail.c_str());
        CHECK(s.reason == DecoderIdleReason::RateMismatch);
        CHECK(s.wantRateHz == kDabRate);
        CHECK(contains(s.detail, "too low"));
        CHECK(contains(s.detail, "needs raw I/Q at 2.048 MS/s or more"));
        CHECK(contains(s.detail, "1.024 MS/s"));
        CHECK(s.detail.size() < 159u);
    }
    CHECK(g_caps.empty());
    CHECK(r.activeCount() == 0u);
    CHECK(!r.isFeeding("DAB.dll"));
    CHECK(r.iqConversions().empty());
    CHECK(IqRateFeed::liveCount() == before);
    // A hair under is still under: 2 000 000 is not 2 048 000.
    r.rebuild({makePlugin("DAB", &api)}, 48000.0, 2000000.0, kCentre);
    CHECK(!r.status().empty() && r.status()[0].reason == DecoderIdleReason::RateMismatch);
    CHECK(g_caps.empty());
}

// --- 5. Picture decoders, and one conversion per rate ------------------------------------------------------------------------------------

void oneConversionPerRate() {
    g_caps.clear();
    const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
    const CascadeImageDecoderApi dabPicture = makeImgApi(kDabRate);
    const CascadeImageDecoderApi otherPicture = makeImgApi(kDabRate);
    const CascadeIqDecoderApi narrow = makeIqApi(192000.0);
    const CascadeIqDecoderApi native = makeIqApi(0.0);
    const int before = IqRateFeed::liveCount();
    {
        PluginRunner r;
        r.rebuild({makePlugin("DAB", &dab, &dabPicture), makePlugin("Pic", nullptr, &otherPicture), makePlugin("AIS", &narrow),
                   makePlugin("Raw", &native)},
                  48000.0, 2500000.0, kCentre);
        CHECK(r.activeCount() == 5u);
        const std::vector<PluginRunner::IqConversion> conv = r.iqConversions();
        CHECK(conv.size() == 2u);
        CHECK(IqRateFeed::liveCount() == before + 2);
        for (const auto& c : conv) { CHECK(c.decoders == (c.outRateHz == kDabRate ? 3u : 1u)); }
        bool pictureSaysSo = false;
        for (const DecoderStatus& s : r.status()) {
            if (s.output == cascade::core::DecoderOutput::Image) {
                CHECK(contains(s.detail, "building an image from the raw receiver band, resampled from 2.5 MS/s to 2.048 MS/s"));
                pictureSaysSo = true;
            }
        }
        CHECK(pictureSaysSo);
        const std::vector<cf> x = makeTones({{50000.0, 0.5, 0.0}}, 2500000.0, 250000);
        r.processIq(reinterpret_cast<const float*>(x.data()), 100000);
        r.processIq(reinterpret_cast<const float*>(x.data() + 100000), 150000);
        CHECK(r.settleIqConversionsForTest());
        // create() order: DAB text, DAB picture, Pic picture, AIS, Raw.
        CHECK(g_caps.size() == 5u);
        if (g_caps.size() == 5u) {
            CHECK(g_caps[0]->samples.size() == 204800u);
            CHECK(g_caps[1]->samples.size() == 204800u);
            CHECK(g_caps[2]->samples.size() == 204800u);
            CHECK(g_caps[0]->samples == g_caps[1]->samples);
            CHECK(g_caps[0]->samples == g_caps[2]->samples);
            CHECK(g_caps[3]->samples.size() == 19200u);
            CHECK(g_caps[4]->samples == x);   // the native decoder: the radio's samples, all of them
        }
        // Stopping the one whose build made the shared conversion leaves it running for the others.
        r.stopPlugin("DAB.dll");
        CHECK(r.iqConversions().size() == 2u);
        const std::size_t had = g_caps.size() == 5u ? g_caps[2]->samples.size() : 0;
        r.processIq(reinterpret_cast<const float*>(x.data()), x.size());
        CHECK(r.settleIqConversionsForTest());
        CHECK(g_caps.size() == 5u && g_caps[2]->samples.size() == had + 204800u);
        r.stopPlugin("Pic.dll");
        CHECK(r.iqConversions().size() == 1u);
        CHECK(IqRateFeed::liveCount() == before + 1);
    }
    CHECK(IqRateFeed::liveCount() == before);
}

// --- 6. Start, stop and a rate change leave no converter behind ---------------------------------------------------------------------------

void noStaleConverter() {
    g_caps.clear();
    const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
    const LoadedPlugin plugin = makePlugin("DAB", &dab);
    const int before = IqRateFeed::liveCount();
    {
        PluginRunner r;
        const auto only = [&](double in) {
            const auto c = r.iqConversions();
            return c.size() == 1u && c[0].inRateHz == in && IqRateFeed::liveCount() == before + 1;
        };
        r.rebuild({plugin}, 48000.0, 2500000.0, kCentre);
        CHECK(only(2500000.0));
        r.rebuild({plugin}, 48000.0, 10000000.0, kCentre);   // the radio's rate changed
        CHECK(only(10000000.0));
        r.rebuild({plugin}, 48000.0, kDabRate, kCentre);     // to the decoder's own: no converter at all
        CHECK(r.iqConversions().empty());
        CHECK(IqRateFeed::liveCount() == before);
        r.rebuild({plugin}, 48000.0, 1024000.0, kCentre);    // too slow: none either
        CHECK(IqRateFeed::liveCount() == before);
        r.rebuild({plugin}, 48000.0, 2500000.0, kCentre);
        CHECK(only(2500000.0));
        r.stopPlugin("DAB.dll");
        CHECK(r.iqConversions().empty());
        CHECK(IqRateFeed::liveCount() == before);
        CHECK(r.startPlugin(plugin));
        CHECK(only(2500000.0));
        r.clear();
        CHECK(r.iqConversions().empty());
        CHECK(IqRateFeed::liveCount() == before);

        // A RATE CHANGE WHILE SAMPLES ARE FLOWING: the DSP thread keeps calling processIq while the rate is changed under it.
        r.rebuild({plugin}, 48000.0, 2500000.0, kCentre);
        g_keepSamples = false;
        std::atomic<bool> run{true};
        const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, 2500000.0, 16384);
        std::thread dsp([&] {
            while (run.load()) {
                r.processIq(reinterpret_cast<const float*>(x.data()), x.size());
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        for (int k = 0; k < 40; ++k) {
            r.rebuild({plugin}, 48000.0, (k % 3 == 0) ? 10000000.0 : (k % 3 == 1) ? kDabRate : 2500000.0, kCentre);
            if (k % 5 == 0) {
                r.stopPlugin("DAB.dll");
                r.startPlugin(plugin);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        r.rebuild({plugin}, 48000.0, 10000000.0, kCentre);
        run.store(false);
        dsp.join();
        CHECK(only(10000000.0));
        CHECK(r.activeCount() == 1u);
        g_keepSamples = true;
        // What is running is the conversion for the LAST rate: 10 MS/s in, so 100 000 samples make 20 480.
        CHECK(r.settleIqConversionsForTest());
        CHECK(!g_caps.empty());
        if (g_caps.empty()) { return; }
        Capture* last = g_caps.back().get();
        const std::size_t had = last->samples.size();
        const std::vector<cf> ten = makeTones({{100000.0, 0.5, 0.0}}, 10000000.0, 100000);
        const std::size_t fed = r.iqFramesFed();
        r.processIq(reinterpret_cast<const float*>(ten.data()), ten.size());
        CHECK(r.settleIqConversionsForTest());
        CHECK(r.iqFramesFed() == fed + ten.size());
        const std::size_t got = last->samples.size() - had;
        CHECK(got >= 20479u && got <= 20481u);   // (the phase carried over from the earlier blocks)
        bool allEarlierDestroyed = true;
        for (std::size_t k = 0; k + 1 < g_caps.size(); ++k) { allEarlierDestroyed = allEarlierDestroyed && g_caps[k]->destroyed; }
        CHECK(allEarlierDestroyed);
    }
    CHECK(IqRateFeed::liveCount() == before);
}

// --- 7. After a retune, nothing received at the old frequency arrives --------------------------------------------------------------------

void retuneDeliversNothingOld() {
    // Two ways old samples can be waiting when the tune moves: not yet converted (the converter is held), and converted but not yet
    // handed to the decoder (it ran on after the last block).
    for (const bool held : {true, false}) {
        g_caps.clear();
        const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
        PluginRunner r;
        r.rebuild({makePlugin("DAB", &dab)}, 48000.0, 2500000.0, kCentre);
        const std::vector<cf> oldTone = makeTones({{200000.0, 0.5, 0.0}}, 2500000.0, 100000);
        const std::vector<cf> newTone = makeTones({{-400000.0, 0.5, 0.0}}, 2500000.0, 100000);
        r.processIq(reinterpret_cast<const float*>(oldTone.data()), 50000);
        CHECK(r.settleIqConversionsForTest());
        if (held) { r.setIqConversionsStalledForTest(true); }
        r.processIq(reinterpret_cast<const float*>(oldTone.data() + 50000), 50000);
        if (!held) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
        r.retune(kCentre + 1712000.0);
        if (held) { r.setIqConversionsStalledForTest(false); }
        r.processIq(reinterpret_cast<const float*>(newTone.data()), newTone.size());
        CHECK(r.settleIqConversionsForTest());
        CHECK(g_caps.size() == 1u && g_caps[0]->retunes == 1);
        if (g_caps.size() != 1u) { continue; }
        const std::size_t from = g_caps[0]->atRetune;
        const std::size_t after = g_caps[0]->samples.size() - from;
        const std::size_t expected = 81920;   // the new block alone, from a converter started afresh
        std::printf("      retune (%s): %zu samples before it, %zu after\n", held ? "converter held" : "converter ran on", from, after);
        CHECK(after == expected);
        const std::vector<cf> fresh = convert(newTone, 2500000.0, kDabRate);
        CHECK(after == fresh.size() && std::memcmp(g_caps[0]->samples.data() + from, fresh.data(), fresh.size() * sizeof(cf)) == 0);
    }
}

// --- 8. A converter that cannot keep up loses only its own decoders' samples; the DSP thread never waits for it ---------------------------

void aStarvedConverterNeverHoldsUpTheRadio() {
    g_caps.clear();
    const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
    const CascadeIqDecoderApi native = makeIqApi(0.0);
    PluginRunner r;
    r.rebuild({makePlugin("DAB", &dab), makePlugin("Raw", &native)}, 48000.0, 2500000.0, kCentre);
    r.setIqConversionsStalledForTest(true);
    const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, 2500000.0, 65536);
    const std::size_t blocks = 48;   // 3 145 728 samples: three times what the input ring holds
    const auto began = std::chrono::steady_clock::now();
    for (std::size_t k = 0; k < blocks; ++k) { r.processIq(reinterpret_cast<const float*>(x.data()), x.size()); }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    const auto conv = r.iqConversions();
    const std::uint64_t dropped = conv.empty() ? 0 : conv[0].droppedFrames;
    std::printf("      converter held: %zu blocks in %.3f s; the conversion dropped %llu of %zu samples; the native decoder got %zu\n",
                blocks, seconds, static_cast<unsigned long long>(dropped), blocks * x.size(),
                g_caps.size() == 2u ? g_caps[1]->samples.size() : 0u);
    CHECK(seconds < 5.0);   // it never waited for a converter that was not going to answer
    CHECK(dropped == static_cast<std::uint64_t>(blocks * x.size() - (std::size_t{1} << 20)));
    CHECK(g_caps.size() == 2u && g_caps[1]->samples.size() == blocks * x.size());
    r.pollAudioDiagnostics();   // says so in the log, once
    r.setIqConversionsStalledForTest(false);
    CHECK(r.settleIqConversionsForTest());
    CHECK(g_caps.size() == 2u && g_caps[0]->samples.size() == (std::size_t{1} << 20) * 512u / 625u + 1u);
}

// THE RADIO'S OWN RING HOLDS AT LEAST A QUARTER OF A SECOND (pipeline.cpp, kRingSeconds). After a stall that long the DSP thread loses no
// radio sample: it drains the backlog faster than real time, handing the blocks over one after another. A conversion with less room than the
// radio's ring would then lose, for its decoders, what the radio itself had ridden through. The converter is held here, so the burst has
// to fit its ring whole and the result does not depend on how fast this machine is.
void aBurstTheRadioRingHeldIsNotLost() {
    for (const double radio : {2500000.0, 10000000.0}) {
        g_caps.clear();
        const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
        PluginRunner r;
        r.rebuild({makePlugin("DAB", &dab)}, 48000.0, radio, kCentre);
        r.setIqConversionsStalledForTest(true);
        const std::size_t burst = static_cast<std::size_t>(radio * 0.25);
        const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, radio, 65536);
        for (std::size_t at = 0; at < burst; at += x.size()) {
            r.processIq(reinterpret_cast<const float*>(x.data()), std::min(x.size(), burst - at));
        }
        const auto conv = r.iqConversions();
        const std::uint64_t dropped = conv.empty() ? 1 : conv[0].droppedFrames;
        std::printf("      a quarter of a second at %.0f in one burst: %llu of %zu samples dropped\n", radio,
                    static_cast<unsigned long long>(dropped), burst);
        CHECK(dropped == 0u);
        r.setIqConversionsStalledForTest(false);
        CHECK(r.settleIqConversionsForTest());
        const IqResampler shape(radio, kDabRate);
        const std::size_t expected = static_cast<std::size_t>((static_cast<std::uint64_t>(burst) * shape.interp() + shape.decim() - 1) / shape.decim());
        CHECK(g_caps.size() == 1u && g_caps[0]->samples.size() == expected);
    }
}

// --- 9. What it costs --------------------------------------------------------------------------------------------------------------------

double threadCpuSeconds() {
#if defined(_WIN32)
    FILETIME created{}, exited{}, kernel{}, user{};
    GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user);
    const auto s = [](const FILETIME& f) {
        return static_cast<double>((static_cast<unsigned long long>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 1e-7;
    };
    return s(kernel) + s(user);
#else
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
#endif
}

// A FIGURE, NOT A PASS MARK: printed for the record. A time limit here would fail on a busy or sanitised build and say nothing.
void cost() {
    for (const double inRate : {10000000.0, 2500000.0}) {
        IqResampler rs(inRate, kDabRate);
        const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, inRate, IqResampler::kReservedBlock);
        std::vector<cf> y(rs.maxOut(x.size()));
        const double signalSeconds = 20.0;
        const std::size_t blocks = static_cast<std::size_t>(signalSeconds * inRate / static_cast<double>(x.size()));
        double energy = 0.0;
        const double cpu0 = threadCpuSeconds();
        const auto wall0 = std::chrono::steady_clock::now();
        for (std::size_t k = 0; k < blocks; ++k) {
            const std::size_t n = rs.process(x.data(), x.size(), y.data(), y.size());
            energy += static_cast<double>(std::norm(y[n / 2]));
        }
        const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - wall0).count();
        const double cpu = threadCpuSeconds() - cpu0;
        CHECK(energy > 0.0);
        std::printf("      COST %.0f -> 2048000: %.0f s of signal took %.3f s of processor time (%.1f %% of one core; %.3f s wall)\n", inRate,
                    signalSeconds, cpu, 100.0 * cpu / signalSeconds, wall);
    }
    // What the DSP thread itself pays per second of a 10 MS/s radio: the copies in and out. Not waiting for the decoder's thread here.
    PluginRunner::setIqSettleForTest(false);
    g_caps.clear();
    g_keepSamples = false;
    const CascadeIqDecoderApi dab = makeIqApi(kDabRate);
    PluginRunner r;
    r.rebuild({makePlugin("DAB", &dab)}, 48000.0, 10000000.0, kCentre);
    const std::vector<cf> x = makeTones({{100000.0, 0.5, 0.0}}, 10000000.0, 65536);
    double inside = 0.0;
    const std::size_t blocks = 458;   // 3 s of signal, at the radio's own pace (6.55 ms a block)
    auto next = std::chrono::steady_clock::now();
    for (std::size_t k = 0; k < blocks; ++k) {
        const auto began = std::chrono::steady_clock::now();
        r.processIq(reinterpret_cast<const float*>(x.data()), x.size());
        inside += std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
        next += std::chrono::microseconds(6554);
        std::this_thread::sleep_until(next);
    }
    const auto conv = r.iqConversions();
    std::printf("      COST on the DSP thread at 10 MS/s: %.1f ms per second of signal (%.2f %% of real time); the conversion dropped %llu\n",
                1000.0 * inside / 3.0, 100.0 * inside / 3.0,
                static_cast<unsigned long long>(conv.empty() ? 0 : conv[0].droppedFrames));
    PluginRunner::setIqSettleForTest(true);
    g_keepSamples = true;
}

}  // namespace

int main() {
    // This file's checks are made the moment processIq()/retune() return: the decoders' own threads are waited for there (0.99.119).
    cascade::core::PluginRunner::setIqSettleForTest(true);
    filterFigures();
    widebandSignal();
    fasterRadioFeedsTheDecoder();
    processIqAloneDelivers();
    equalRatesHaveNoConverter();
    slowerRadioIsRefusedInPlainWords();
    oneConversionPerRate();
    noStaleConverter();
    retuneDeliversNothingOld();
    aStarvedConverterNeverHoldsUpTheRadio();
    aBurstTheRadioRingHeldIsNotLost();
    cost();
    return testSummary("test_iq_decoder_rate");
}
