// test_slint_first_sound.cpp - SOUND ON A FIRST RUN, end to end (FI4, core/first_sound.hpp), on the REAL engine: its device list, its open, its sample rate and tune
// commands, its pipeline, its spectrum and its demodulator, driven by the window's own adapter (../first_sound_host.cpp) through the C API, as a window does it.
//
// THE RADIO IS A FIXTURE: a made-up RTL-SDR (through Engine::testHooks_, so no test touches the desk's radios) that really makes FM broadcast stations - three
// frequency-modulated carriers at their own places in the band, plus noise - at whatever centre and rate it is set to, paced in real time. The engine's spectrum is
// made from those samples and the demodulator really plays the station it ends on: "audio" below is the engine's own FINISHED AUDIO, the samples it plays, read as
// an interface reads them (read_audio), and for the fixture it has to be the station's own 1 kHz tone.
//
//   A  the strongest of the three is found, tuned and played as WFM, at 2.048 MS/s; the line says so; the time from the engine's start to audio is printed
//   B  a radio that refuses 2.048 MS/s ends at 2.4 MS/s and still plays
//   C  no station on the air: the plain sentence
//   D  no radio at all: nothing is touched, nothing is said, the signal generator goes on; the time from start to audio on the generator is printed
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/first_sound.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_client.hpp"
#include "first_sound_host.hpp"
#include "foxsdr_api.h"
#include "kit_logic.hpp"
#include "source/device_source.hpp"

namespace fs = std::filesystem;
namespace fsn = cascade::core::firstsound;
using cascade::engine::Engine;

namespace {

// --- the air ------------------------------------------------------------------------
struct Station {
    double hz;
    double amplitude;
};
std::vector<Station> g_air;
std::atomic<bool> g_refuse2048{false};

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

std::unique_ptr<cascade::source::DeviceSource> makeFm(const std::string& kind) {
    if (kind != "rtlsdr") { return nullptr; }
    return std::make_unique<FmRadio>();
}
std::vector<cascade::source::NativeDeviceInfo> oneRadio() { return engine_api_test::fakeNativeScan(); }
std::vector<cascade::source::NativeDeviceInfo> noRadio() { return {}; }

// The table as a window reads it, over the C API.
class Table final : public foxsdr::slintkit::TableReader {
public:
    Table(const FoxEngineApi* api, FoxSession* session) : api_(api), session_(session) {}
    std::int32_t readList(std::uint32_t list, std::uint32_t index, FoxListItem* out) override {
        if (out != nullptr) {
            *out = FoxListItem{};
            out->structSize = sizeof(FoxListItem);
        }
        return api_->read_list(session_, list, index, out);
    }
    bool fact(const std::string& key, std::string& out) override {
        char buf[512] = {0};
        const std::int32_t n = api_->get_setting(session_, key.c_str(), buf, sizeof(buf));
        out = n >= 0 ? std::string(buf) : std::string();
        return n >= 0;
    }

private:
    const FoxEngineApi* api_;
    FoxSession* session_;
};

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void install(bool withRadio) {
        Engine::testHooks_.makeDevice = &makeFm;
        Engine::testHooks_.nativeScan = withRadio ? &oneRadio : &noRadio;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
};
}  // namespace cascade::gui

namespace {

constexpr std::uint64_t kGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_AUDIO;

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

// The audio the engine has finished since the last read: its level, and how much of it is a tone at `hz` (Goertzel).
struct Heard {
    std::size_t frames = 0;
    double db = -200.0;
    double toneShare = 0.0;
};
Heard listen(FoxSession* session, std::uint64_t& cursor) {
    std::vector<float> all;
    double rate = 48000.0;
    std::uint32_t channels = 1;
    for (int i = 0; i < 16; ++i) {
        std::vector<float> block(8192 * 2);
        FoxStreamInfo info{};
        info.structSize = sizeof(info);
        const std::int32_t got = api()->read_audio(session, &cursor, block.data(), 8192, &info);
        if (got <= 0) { break; }
        channels = info.channels > 0 ? info.channels : 1;
        rate = info.rateHz > 0 ? info.rateHz : rate;
        for (std::int32_t k = 0; k < got; ++k) { all.push_back(block[static_cast<std::size_t>(k) * channels]); }
    }
    Heard h;
    h.frames = all.size();
    if (all.size() < 480) { return h; }
    double power = 0.0, mean = 0.0;
    for (float v : all) { mean += v; }
    mean /= static_cast<double>(all.size());
    const double w = 2.0 * 3.14159265358979323846 * 1000.0 / rate, k = 2.0 * std::cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (float v : all) {
        const double x = v - mean;
        power += x * x;
        const double s0 = x + k * s1 - s2;
        s2 = s1;
        s1 = s0;
    }
    const double n = static_cast<double>(all.size());
    h.db = 10.0 * std::log10(power / n + 1e-20);
    const double tone = (s1 * s1 + s2 * s2 - k * s1 * s2) * 2.0 / n;  // the energy at the bin
    h.toneShare = power > 0.0 ? tone / power : 0.0;
    return h;
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_slint_firstsound_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, scratch.string()); }
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

struct Run {
    FoxReceiverState state{};
    fsn::Result result = fsn::Result::Pending;
    std::string line;
    double doneS = -1.0;    // from the engine's start to the first-sound answer
    double audioS = -1.0;   // from the engine's start to the first block of audio louder than -40 dBFS read after the answer
    double bestAudioDb = -200.0;
    double toneShare = 0.0;  // of that audio's power, how much is the 1 kHz tone the fixture's stations carry
    double firstAnyAudioS = -1.0;   // from the engine's start to the first finished audio of any kind louder than -60 dBFS
    double firstFramesS = -1.0;     // from the engine's start to the first finished audio samples at all, however quiet
    int commands = 0;
    // WHERE THE TIME GOES, from the engine's start: the engine ready (the window is up), the radio asked for, open, and the look begun
    double readyS = -1.0, openAskedS = -1.0, openedS = -1.0, lookS = -1.0;
    std::string lineAfterTuningAway = "(not tried)";
};

// One first run: a new engine (the start is time zero, as a window's opening is), the window's adapter ticked 30 times a second. `thenTuneHz` > 0: after the
// answer the person tunes there, and what is left of the line is kept.
Run firstRun(bool withRadio, double thenTuneHz = 0.0) {
    cascade::gui::AppWindowTestAccess::install(withRadio);
    const auto t0 = std::chrono::steady_clock::now();
    const auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); };
    Engine eng;
    eng.configureApi("testHooks=1;token=s3cret");
    eng.initialise();
    eng.controlPass();
    testing::Session s(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kGrants);
    CHECK(s.ok());
    Table table(api(), s.raw());
    Run out;
    foxsdr::slintfirst::FirstSoundHost::Io io;
    io.table = &table;
    io.submit = [&](const FoxCommand& c) {
        FoxSubmitResult r{};
        r.structSize = sizeof(r);
        ++out.commands;
        if (c.op == FOXAPI_OP_SELECT_SOURCE && out.openAskedS < 0.0) { out.openAskedS = since(); }
        if (c.op == FOXAPI_OP_SET_CENTRE && out.lookS < 0.0) { out.lookS = since(); }
        (void)api()->submit(s.raw(), &c, 1, &r);
    };
    io.spectrum = [&](std::uint64_t since_, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) { return api()->read_spectrum(s.raw(), since_, &info, bins, cap); };
    foxsdr::slintfirst::FirstSoundHost host(io, fsn::Band{});
    // the window starts the receiver as it opens
    {
        FoxCommand run = testing::cmd(FOXAPI_OP_RUN, 0.0, 1);
        FoxSubmitResult r{};
        r.structSize = sizeof(r);
        (void)api()->submit(s.raw(), &run, 1, &r);
    }
    std::uint64_t cursor = 0;
    out.readyS = since();
    while (since() < out.readyS + 40.0) {
        eng.controlPass();
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        CHECK_EQ(api()->read_state(s.raw(), &st), FOXAPI_OK);
        host.tick(st, since());
        out.state = st;
        if ((st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u && out.openedS < 0.0) { out.openedS = since(); }
        const Heard heard = listen(s.raw(), cursor);
        if (heard.db > -60.0 && out.firstAnyAudioS < 0.0) { out.firstAnyAudioS = since(); }
        if (heard.frames > 0 && out.firstFramesS < 0.0) { out.firstFramesS = since(); }
        if (host.finished() && out.doneS < 0.0) {
            out.doneS = since();
            out.result = host.result();
            out.line = host.line();
        }
        if (host.finished()) {
            // the blocks read before the final tune had landed are the old frequency's: the station is judged once the dial has settled
            if (since() - out.doneS > 0.4 && heard.frames >= 480) {
                if (heard.db > -40.0 && out.audioS < 0.0) { out.audioS = since(); }
                if (heard.db > -40.0) {
                    out.bestAudioDb = std::max(out.bestAudioDb, heard.db);
                    out.toneShare = std::max(out.toneShare, heard.toneShare);
                }
            }
            // settle: the final tune lands and the demodulator fills
            if (since() - out.doneS > 2.0 && out.audioS >= 0.0) { break; }
            if (since() - out.doneS > 6.0) { break; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
    if (thenTuneHz > 0.0) {
        const int before = out.commands;
        FoxCommand tune = testing::cmd(FOXAPI_OP_SET_FREQUENCY, thenTuneHz);
        FoxSubmitResult r{};
        r.structSize = sizeof(r);
        (void)api()->submit(s.raw(), &tune, 1, &r);
        for (int i = 0; i < 30; ++i) {
            eng.controlPass();
            FoxReceiverState st{};
            st.structSize = sizeof(st);
            (void)api()->read_state(s.raw(), &st);
            host.tick(st, since());
            out.lineAfterTuningAway = host.line();
            std::this_thread::sleep_for(std::chrono::milliseconds(33));
        }
        CHECK(out.commands == before);   // it is over: nothing is tuned back
    }
    return out;
}

void print(const char* what, const Run& r) {
    std::printf("      %s steps: engine ready %.1f s | radio asked for %.1f s | open %.1f s | look began %.1f s | answer %.1f s after ready\n", what, r.readyS, r.openAskedS, r.openedS, r.lookS,
                r.doneS - r.readyS);
    std::printf("      %s: %s | answer %.1f s after the engine started | audio %.1f s, level %.1f dBFS, 1 kHz share %.2f | first audio of any kind %.1f s | tuned %.1f MHz, %.3f MS/s, mode %u\n",
                what, fsn::resultName(r.result), r.doneS, r.audioS, r.bestAudioDb, r.toneShare, r.firstAnyAudioS, r.state.tunedHz / 1e6, r.state.sampleRateHz / 1e6, r.state.demodMode);
}

}  // namespace

int main() {
    isolate();
    std::printf("A  an RTL-SDR fixture with three stations\n");
    g_air = {{91.3e6, 0.04}, {98.8e6, 0.20}, {104.9e6, 0.08}};
    Run a = firstRun(true, 101.7e6);
    print("fixture", a);
    CHECK(a.lineAfterTuningAway.empty());   // "tune anywhere" has been done: the line goes
    CHECK(a.result == fsn::Result::Playing);
    CHECK(std::fabs(a.state.tunedHz - 98.8e6) < 2000.0);
    CHECK(a.state.demodMode == FOXAPI_DEMOD_WFM);
    CHECK((a.state.flags & FOXAPI_RX_DEVICE_OPEN) != 0u);
    CHECK((a.state.flags & FOXAPI_RX_RUNNING) != 0u);
    CHECK(std::fabs(a.state.sampleRateHz - 2048000.0) < 1.0);
    CHECK(a.line == "Playing the strongest FM station found. Tune anywhere.");
    CHECK(a.audioS >= 0.0 && a.audioS - a.readyS < 30.0);
    CHECK(a.toneShare > 0.5);   // what plays is the station's own tone

    std::printf("B  the fixture refuses 2.048 MS/s\n");
    g_refuse2048 = true;
    g_air = {{95.8e6, 0.15}};
    Run b = firstRun(true);
    g_refuse2048 = false;
    print("refusing", b);
    CHECK(b.result == fsn::Result::Playing);
    CHECK(std::fabs(b.state.tunedHz - 95.8e6) < 2000.0);
    CHECK(std::fabs(b.state.sampleRateHz - 2400000.0) < 1.0);
    CHECK(b.audioS >= 0.0 && b.audioS - b.readyS < 30.0 && b.toneShare > 0.5);

    std::printf("C  nothing on the air\n");
    g_air.clear();
    Run c = firstRun(true);
    print("silent air", c);
    CHECK(c.result == fsn::Result::NoStation);
    CHECK(c.line == "No FM station was found. Check that an antenna is connected, then tune anywhere.");
    CHECK(c.doneS >= 0.0 && c.doneS - c.readyS < 30.0);

    std::printf("D  no radio: the signal generator\n");
    Run d = firstRun(false);
    print("generator", d);
    CHECK(d.result == fsn::Result::NoRadio);
    CHECK(d.line.empty());
    CHECK((d.state.flags & FOXAPI_RX_DEVICE_OPEN) == 0u);
    CHECK(d.commands == 1);   // one request for a device scan, and nothing else was touched
    // The generator is near-silent in the default WFM mode by design (engine.cpp, Engine::initialise: WFM renders its unmodulated tone as near-silence), so what is
    // timed for it is the first finished audio samples, and the level is printed, not judged.
    std::printf("      generator: first finished audio samples %.2f s after the engine started\n", d.firstFramesS);
    CHECK(d.firstFramesS >= 0.0 && d.firstFramesS < 30.0);

    return check::finish("test_slint_first_sound");
}
