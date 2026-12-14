// test_pipeline_recorders_slow_disk.cpp - A SLOW DISK COSTS THE RECORDING, NEVER THE RADIO'S SAMPLES (0.99.120, lane RC1).
//
// A real Pipeline, a free-running source at 1 MS/s (the pipeline paces it in real time and drops what its ring cannot hold when the DSP thread stands still: the ring holds
// about a quarter of a second), and each of the four recorder taps the DSP thread feeds in turn: the raw I/Q tap, the audio tap, the IF tap and the FM multiplex tap.
// The disk stand-in is the recorder's test seam (setRecorderWriteHookForTest): the first block the take hands to the disk after the stall is armed blocks for 2 s.
//
//   per tap  the radio's samples lost at the pipeline's ring while the disk stalled: 0 (the old code stood still for the whole stall: well over a million samples)
//            and the take is still a valid WAV afterwards (header sizes match the data), with something in it
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

#include "core/pipeline.hpp"
#include "core/recorder.hpp"
#include "dsp/demod.hpp"
#include "source/iq_source.hpp"
#include "test_check.hpp"

namespace cascade::core {
void setRecorderWriteHookForTest(void (*hook)(std::size_t bytes));
}

namespace fs = std::filesystem;
using cascade::core::Pipeline;
using cascade::core::RecordKind;
using cascade::core::Recorder;

namespace {

constexpr double kRate = 1.0e6;
constexpr double kPi = 3.14159265358979323846;
constexpr int kStallMs = 2000;

std::atomic<int> g_stallMs{0};
void hook(std::size_t) {
    const int ms = g_stallMs.exchange(0);
    if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

class Tone final : public cascade::source::IqSource {
public:
    bool start() override { running_ = true; return true; }
    void stop() override { running_ = false; }
    bool running() const override { return running_; }
    bool selfPaced() const override { return false; }
    double sampleRateHz() const override { return kRate; }
    bool setSampleRateHz(double hz) override { return hz == kRate; }
    double centerFrequencyHz() const override { return 0.0; }
    bool setCenterFrequencyHz(double) override { return true; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::normal_distribution<double> noise(0.0, 0.01);
        for (std::size_t i = 0; i < n; ++i, ++k_) {
            const double a = 2.0 * kPi * 3000.0 * static_cast<double>(k_) / kRate;
            dst[i] = {static_cast<float>(0.3 * std::cos(a) + noise(rng_)), static_cast<float>(0.3 * std::sin(a) + noise(rng_))};
        }
        return n;
    }
    const char* name() const override { return "tone"; }
    const char* lastError() const override { return ""; }

private:
    bool running_ = false;
    std::uint64_t k_ = 0;
    std::mt19937_64 rng_{0x2b};
};

template <typename Pred>
bool waitFor(Pred pred, int timeoutMs) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

std::vector<unsigned char> slurp(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

enum class Tap { Iq, Audio, If, Mpx };

void runTap(Tap tap, const char* name, const fs::path& dir) {
    Pipeline::Config cfg;
    cfg.sampleRateHz = kRate;
    cfg.fftSize = 1024;
    cfg.audioEnabled = false;
    Pipeline p(cfg);
    p.setSource(std::make_unique<Tone>());
    p.setDemodMode(tap == Tap::Mpx ? cascade::dsp::DemodMode::WFM : cascade::dsp::DemodMode::AM);
    p.setVfoBandwidthHz(tap == Tap::Mpx ? 150000.0 : 6000.0);
    p.setSquelchDb(-120.0f);
    p.start();
    const bool up = waitFor([&] { return p.audioSamplesProduced() > 48000; }, 30000);
    CHECK(up);

    Recorder rec;
    const bool audioKind = tap == Tap::Audio || tap == Tap::Mpx;
    std::string err;
    const double rate = tap == Tap::Iq ? kRate : (tap == Tap::Audio ? 48000.0 : (tap == Tap::Mpx ? 192000.0 : p.channelRateHz()));
    CHECK(rec.start(audioKind ? RecordKind::Audio : RecordKind::BasebandIq, dir.string(), rate, err, name));
    const std::string path = rec.path();
    switch (tap) {
        case Tap::Iq: p.setIqRecorder(&rec); break;
        case Tap::Audio: p.setAudioRecorder(&rec); break;
        case Tap::If: p.setIfRecorder(&rec); break;
        case Tap::Mpx: p.setMpxRecorder(&rec); break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));   // the take is running and the pipeline is steady
    const std::uint64_t before = p.ringDroppedSamples();
    const std::uint64_t producedBefore = p.audioSamplesProduced();
    g_stallMs.store(kStallMs);
    std::this_thread::sleep_for(std::chrono::milliseconds(kStallMs + 1500));
    const std::uint64_t lost = p.ringDroppedSamples() - before;
    const std::uint64_t produced = p.audioSamplesProduced() - producedBefore;
    switch (tap) {
        case Tap::Iq: p.setIqRecorder(nullptr); break;
        case Tap::Audio: p.setAudioRecorder(nullptr); break;
        case Tap::If: p.setIfRecorder(nullptr); break;
        case Tap::Mpx: p.setMpxRecorder(nullptr); break;
    }
    rec.stop();
    p.stop();
    std::printf("  %-6s radio samples lost at the ring during a %d ms disk stall: %llu (audio produced meanwhile: %llu)\n", name, kStallMs,
                static_cast<unsigned long long>(lost), static_cast<unsigned long long>(produced));
    if (lost != 0) { std::printf("FAIL %s: %llu radio samples lost while the disk stood still\n", name, static_cast<unsigned long long>(lost)); }
    CHECK(lost == 0);
    const auto f = slurp(path);
    CHECK(f.size() > 44);
    if (f.size() >= 44) {
        std::uint32_t data = 0;
        std::memcpy(&data, f.data() + 40, 4);
        CHECK(static_cast<std::size_t>(data) + 44u == f.size());
    }
}

}  // namespace

int main() {
    std::printf("test_pipeline_recorders_slow_disk\n");
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_test_pipe_slowdisk_" + std::to_string(TEST_GETPID()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    cascade::core::setRecorderWriteHookForTest(&hook);
    runTap(Tap::Iq, "iq", dir);
    runTap(Tap::Audio, "audio", dir);
    runTap(Tap::If, "if", dir);
    runTap(Tap::Mpx, "mpx", dir);
    cascade::core::setRecorderWriteHookForTest(nullptr);
    fs::remove_all(dir, ec);
    return testSummary("test_pipeline_recorders_slow_disk");
}
