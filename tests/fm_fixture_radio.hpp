// fm_fixture_radio.hpp - A MADE-UP RTL-SDR THAT MAKES REAL FM, for the first-sound tests (through Engine::testHooks_, so no test touches the desk's radios): frequency-modulated
// carriers at their places in the band plus noise, at whatever centre and rate it is set to, paced in real time. Used by src/slint/tests/test_slint_first_sound.cpp and
// tests/test_first_sound_app.cpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "source/device_source.hpp"

namespace fmfixture {

// --- the air ------------------------------------------------------------------------
struct Station {
    double hz;
    double amplitude;
};
inline std::vector<Station> g_air;
inline std::atomic<bool> g_refuse2048{false};
inline std::atomic<int> g_opens{0};

// A made-up RTL-SDR that makes real FM: each station within the capture is a carrier frequency-modulated by a 1 kHz tone, 75 kHz deviation.
class FmRadio final : public cascade::source::DeviceSource {
public:
    bool start() override {
        abort_ = false;
        t0_ = std::chrono::steady_clock::now();
        made_ = 0.0;
        return true;
    }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override {
        if (g_refuse2048.load() && std::fabs(hz - 2048000.0) < 1.0) {
            error_ = "the radio refused that sample rate";
            return false;
        }
        rate_ = hz;
        t0_ = std::chrono::steady_clock::now();
        made_ = 0.0;
        return true;
    }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override {
        centre_ = hz;
        return true;
    }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        if (abort_) { return 0; }
        // paced: never ahead of the clock by more than this block
        made_ += static_cast<double>(n);
        const auto due = t0_ + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(made_ / rate_));
        std::this_thread::sleep_until(due);
        const double rate = rate_, centre = centre_;
        for (std::size_t i = 0; i < n; ++i) {
            noise_ = noise_ * 1664525u + 1013904223u;
            const float ni = static_cast<float>(static_cast<int>((noise_ >> 16) & 0xFFu) - 128) * 2.0e-5f;
            const float nq = static_cast<float>(static_cast<int>((noise_ >> 8) & 0xFFu) - 128) * 2.0e-5f;
            dst[i] = {ni, nq};
        }
        for (std::size_t s = 0; s < g_air.size() && s < kMax; ++s) {
            const double off = g_air[s].hz - centre;
            if (std::fabs(off) >= 0.5 * rate - 80000.0) { continue; }
            double phase = phase_[s], tone = tone_[s];
            const float a = static_cast<float>(g_air[s].amplitude);
            const double step = 2.0 * kPi * off / rate, toneStep = 2.0 * kPi * 1000.0 / rate, deviation = 2.0 * kPi * 75000.0 / rate;
            for (std::size_t i = 0; i < n; ++i) {
                dst[i] += std::complex<float>(a * static_cast<float>(std::cos(phase)), a * static_cast<float>(std::sin(phase)));
                phase += step + deviation * std::sin(tone);
                tone += toneStep;
                if (phase > kPi) { phase -= 2.0 * kPi; } else if (phase < -kPi) { phase += 2.0 * kPi; }
                if (tone > kPi) { tone -= 2.0 * kPi; }
            }
            phase_[s] = phase;
            tone_[s] = tone;
        }
        return n;
    }
    const char* name() const override { return "Mock RTL-SDR (serial 00000001)"; }
    const char* lastError() const override { return error_.c_str(); }
    const char* driverKey() const override { return "rtlsdr"; }
    bool open(const std::string&) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));   // about what a real RTL-SDR's open takes
        open_ = true;
        ++g_opens;
        return true;
    }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return true; }
    bool setAutoGain(bool) override { return true; }
    bool autoGain() const override { return true; }
    std::vector<std::string> antennas() const override { return {"RX"}; }
    bool setAntenna(const std::string&) override { return true; }
    std::string antenna() const override { return "RX"; }
    std::vector<double> supportedSampleRatesHz() const override { return {250000.0, 1024000.0, 1800000.0, 2048000.0, 2400000.0, 3200000.0}; }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = 24.0e6;
        hi = 1766.0e6;
        return true;
    }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    static constexpr double kPi = 3.14159265358979323846;
    static constexpr std::size_t kMax = 4;
    std::atomic<bool> abort_{true};
    std::atomic<double> rate_{2400000.0};
    std::atomic<double> centre_{100.0e6};
    std::chrono::steady_clock::time_point t0_{};
    double made_ = 0.0;
    double phase_[kMax] = {};
    double tone_[kMax] = {};
    std::uint32_t noise_ = 22222u;
    std::string error_;
    bool open_ = false;
};

inline std::unique_ptr<cascade::source::DeviceSource> makeFm(const std::string& kind) {
    if (kind != "rtlsdr") { return nullptr; }
    return std::make_unique<FmRadio>();
}

}  // namespace fmfixture
