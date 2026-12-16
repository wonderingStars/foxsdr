// engine_api_fake_radio.hpp - the radio the engine-API conformance ports scan
// and open in place of the reference engine's "Mock RTL-SDR": no USB walk, no
// SoapySDR probe and no driver, through the Engine's own test hooks
// (Engine::testHooks_) - so no test ever touches the desk's radios. Its
// figures are the mock's: six rates, one gain stage "TUNER" of 0..49.6 dB in
// 0.1 dB steps. A rate it does not offer is coerced to the nearest it does,
// as a real driver does.
//
// Include this from inside a test that defines cascade::gui::
// AppWindowTestAccess (the Engine's friend) AFTER including it, and call
// installFakeRadioHooks() from there.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "source/device_source.hpp"
#include "source/soapy_source.hpp"

namespace engine_api_test {

constexpr const char* kFakeRadioDriver = "rtlsdr";
constexpr const char* kFakeRadioArgs = "serial=00000001";
constexpr const char* kFakeRadioId = "rtlsdr:serial=00000001";

// A name a test may give the open radio (empty: the mock's own), to show that
// the engine notices a radio's NAME changing when nothing else about it does
// (tests/test_engine_api_03.cpp, the bias tee dialog's radio line). Only a test
// that drives the engine from its own thread sets it.
inline std::string& fakeRadioNameOverride() {
    static std::string name;
    return name;
}

// The sentence a fake radio whose arguments contain "ERRTEXT" fails its open with (see FakeRadio::open). Set by one test, from the thread that drives the engine.
inline std::string& fakeRadioOpenError() {
    static std::string text;
    return text;
}

// A switch for a test that needs a radio to DIE mid-stream (multi-radio stage 4: a fault on one radio leaves the others running): while it is set, a fake radio of the
// kind "hackrf" throws from read(), which is what the pipeline's source thread reports as the radio's fault. Never set by any other test; the kinds "rtlsdr" and the rest never throw.
inline std::atomic<bool>& fakeRadioThrows() {
    static std::atomic<bool> on{false};
    return on;
}

// WHAT THE ENGINE DID WITH THE RADIO, for the tests that ask whether one physical radio was ever open twice at once (tests/test_engine_api_radio_holder.cpp): every
// successful open() counts, every close (closeDevice() or the radio's destruction, whichever comes first) ends one, and the highest number open at the same moment is
// kept. A test resets them before it starts. `fakeRadioOpenDelayMs` makes open() take that long (a B200 takes seconds), so a test can act while an open is in flight.
// Nothing here changes how the radio behaves for any other test: with the delay at 0 the counters only count.
inline std::atomic<int>& fakeRadioOpens() {
    static std::atomic<int> n{0};
    return n;
}
inline std::atomic<int>& fakeRadioLive() {
    static std::atomic<int> n{0};
    return n;
}
inline std::atomic<int>& fakeRadioPeak() {
    static std::atomic<int> n{0};
    return n;
}
// CF3: a driver that refuses a gain or a tune without saying so itself, after taking `fakeRadioGainDelayMs` over it.
inline std::atomic<bool>& fakeRadioRefuses() {
    static std::atomic<bool> n{false};
    return n;
}
// KM2: a driver that takes a tune and lands somewhere else (a B200 asked for 7 MHz landed at 30.8 MHz): the centre it lands on, in Hz; 0 = it lands where it was asked.
inline std::atomic<double>& fakeRadioLandsAt() {
    static std::atomic<double> n{0.0};
    return n;
}
// CF3: how long the fake driver takes over a gain write (a slow driver other than the SDRplay one).
// A rate the radio refuses, and one it takes its time over (test_engine_api_retune_undo).
inline std::atomic<bool>& fakeRadioRefusesRate() {
    static std::atomic<bool> v{false};
    return v;
}
inline std::atomic<int>& fakeRadioRateDelayMs() {
    static std::atomic<int> v{0};
    return v;
}
inline std::atomic<int>& fakeRadioGainDelayMs() {
    static std::atomic<int> n{0};
    return n;
}
// A DELAY IS READ ON THE THREAD THE CALL IS MADE ON, which a loaded PC may not have started when the caller's own wait is over: a test that wants one slow call
// sets the delay with fakeRadioDelayCalls and clears it with fakeRadioClearDelayOnceTaken, never straight after the command.
inline std::atomic<int>& fakeRadioDelayedCalls() {
    static std::atomic<int> n{0};
    return n;
}
inline int& fakeRadioDelayMark() {  // the test's thread only
    static int n = 0;
    return n;
}
inline void fakeRadioDelayCalls(int ms) {
    fakeRadioDelayMark() = fakeRadioDelayedCalls().load();
    fakeRadioGainDelayMs().store(ms);
}
inline void fakeRadioClearDelayOnceTaken() {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (fakeRadioDelayedCalls().load() == fakeRadioDelayMark() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    if (fakeRadioDelayedCalls().load() == fakeRadioDelayMark()) { std::printf("    NOTE: no call took the fake radio's delay within 20 s\n"); }
    fakeRadioGainDelayMs().store(0);
}
// WHICH THREAD EACH DRIVER CALL ARRIVED ON, IN ORDER (CF3, tests/test_radio_settings_thread.cpp): while `on` is set, a fake radio notes every setter and the
// readbacks a setting path might make around one. Off for every other test.
struct FakeRadioCalls {
    std::atomic<bool> on{false};
    std::mutex mutex;
    std::vector<std::pair<std::string, std::thread::id>> calls;
    void note(const char* what) {
        if (!on.load()) { return; }
        std::lock_guard<std::mutex> lk(mutex);
        calls.emplace_back(what, std::this_thread::get_id());
    }
    void begin() {
        std::lock_guard<std::mutex> lk(mutex);
        calls.clear();
        on = true;
    }
    std::vector<std::pair<std::string, std::thread::id>> end() {
        on = false;
        std::lock_guard<std::mutex> lk(mutex);
        return calls;
    }
};
inline FakeRadioCalls& fakeRadioCalls() {
    static FakeRadioCalls c;
    return c;
}
inline std::atomic<int>& fakeRadioOpenDelayMs() {
    static std::atomic<int> n{0};
    return n;
}
// THE OVERLAP DETECTOR (review of the radio holder fix, D-tests): counted AT ENTRY to open(), before any delay, so two opens in flight at the same moment show as 2 whatever
// the timing - `fakeRadioPeak` above counts after the delay and an abandoned open is closed the moment it returns, so it sees two opens at once only by luck. The figure is
// opens still on their way plus radios open now; its highest value is `fakeRadioOverlapPeak` (1 = never two at once, one physical radio). An open that fails does not count.
inline std::atomic<int>& fakeRadioBusy() {
    static std::atomic<int> n{0};
    return n;
}
inline std::atomic<int>& fakeRadioOverlapPeak() {
    static std::atomic<int> n{0};
    return n;
}
inline void resetFakeRadioCounters() {
    fakeRadioOpens() = 0;
    fakeRadioLive() = 0;
    fakeRadioPeak() = 0;
    fakeRadioOpenDelayMs() = 0;
    fakeRadioBusy() = 0;
    fakeRadioOverlapPeak() = 0;
}

class FakeRadio : public cascade::source::DeviceSource {   // (not final: test_engine_api_remote_tx makes one that moves between two reads)
public:
    explicit FakeRadio(std::string kind) : kind_(std::move(kind)) {}
    ~FakeRadio() override { closeDevice(); }
    bool start() override {
        abort_ = false;
        return true;
    }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override {
        fakeRadioCalls().note("setSampleRateHz");
        if (const int delay = fakeRadioRateDelayMs().load(); delay > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(delay)); }
        if (fakeRadioRefusesRate().load()) { return false; }
        const auto& r = rates();
        rate_ = *std::min_element(r.begin(), r.end(),
                                  [hz](double a, double b) { return std::fabs(a - hz) < std::fabs(b - hz); });
        return true;
    }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override {
        fakeRadioCalls().note("setCenterFrequencyHz");
        if (const int delay = fakeRadioGainDelayMs().load(); delay > 0) {
            fakeRadioDelayedCalls().fetch_add(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        if (fakeRadioRefuses().load()) { return false; }
        if (const double lands = fakeRadioLandsAt().load(); lands > 0.0) {
            centre_ = lands;
            return true;
        }
        centre_ = hz;
        return true;
    }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (kind_ == "hackrf" && fakeRadioThrows().load()) { throw std::runtime_error("the fake radio died"); }
        if (abort_) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override {
        const std::string& given = fakeRadioNameOverride();
        return given.empty() ? "Mock RTL-SDR (serial 00000001)" : given.c_str();
    }
    const char* lastError() const override { return lastError_.c_str(); }
    const char* driverKey() const override { return kind_.c_str(); }
    // A radio whose arguments contain "MISSING" is a radio that is not plugged in (multi-radio stage 5: the saved-radios restore's missing-device section).
    bool open(const std::string& args) override {
        if (args.find("MISSING") != std::string::npos) {
            lastError_ = "no such device";
            return false;
        }
        // A radio whose arguments contain "ERRTEXT" fails with the sentence a test put in fakeRadioOpenError() (tests/test_engine_api_rtl_driver_fix.cpp: the open's own
        // "no radio" sentences reach the engine's fact through the restore and a user's pick).
        if (args.find("ERRTEXT") != std::string::npos) {
            lastError_ = fakeRadioOpenError();
            return false;
        }
        // (only the ONE radio the tests share - serial 00000001 - is counted: a test may open another serial beside it on purpose)
        if (!open_ && !counted_ && args == kFakeRadioArgs) {
            counted_ = true;
            const int busy = fakeRadioBusy().fetch_add(1) + 1;   // (counted at entry: the open is on its way from here)
            int top = fakeRadioOverlapPeak().load();
            while (busy > top && !fakeRadioOverlapPeak().compare_exchange_weak(top, busy)) {}
        }
        if (const int delay = fakeRadioOpenDelayMs().load(); delay > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(delay)); }
        if (!open_) {
            open_ = true;
            fakeRadioOpens().fetch_add(1);
            const int live = fakeRadioLive().fetch_add(1) + 1;
            int peak = fakeRadioPeak().load();
            while (live > peak && !fakeRadioPeak().compare_exchange_weak(peak, live)) {}
        }
        return true;
    }
    void closeDevice() override {
        if (open_) {
            open_ = false;
            fakeRadioLive().fetch_sub(1);
        }
        if (counted_) {
            counted_ = false;
            fakeRadioBusy().fetch_sub(1);
        }
    }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override {
        cascade::source::GainInfo g;
        g.name = "TUNER";
        g.minDb = 0.0;
        g.maxDb = 49.6;
        g.stepDb = 0.1;
        return {g};
    }
    bool setGainDb(const std::string& name, double db) override {
        fakeRadioCalls().note("setGainDb");
        if (name != "TUNER") { return false; }
        if (const int delay = fakeRadioGainDelayMs().load(); delay > 0) {
            fakeRadioDelayedCalls().fetch_add(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
        }
        if (fakeRadioRefuses().load()) { return false; }
        gain_ = std::clamp(std::round(db * 10.0) / 10.0, 0.0, 49.6);
        return true;
    }
    double gainDb(const std::string&) const override {
        fakeRadioCalls().note("gainDb");
        return gain_;
    }
    bool autoGainSupported() const override { return true; }
    bool setAutoGain(bool on) override {
        fakeRadioCalls().note("setAutoGain");
        agc_ = on;
        return true;
    }
    bool autoGain() const override { return agc_; }
    std::vector<std::string> antennas() const override { return {"RX"}; }
    bool setAntenna(const std::string& name) override {
        fakeRadioCalls().note("setAntenna");
        return name == "RX";
    }
    std::string antenna() const override {
        fakeRadioCalls().note("antenna");
        return "RX";
    }
    std::vector<double> supportedSampleRatesHz() const override { return rates(); }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        fakeRadioCalls().note("frequencyRangeHz");
        lo = 24.0e6;
        hi = 1766.0e6;
        return true;
    }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    static const std::vector<double>& rates() {
        static const std::vector<double> r = {250000.0, 1024000.0, 1400000.0, 2048000.0, 2400000.0, 3200000.0};
        return r;
    }
    std::string kind_;
    std::string lastError_;
    std::atomic<bool> abort_{true};
    double rate_ = 2048000.0;
    double centre_ = 100.0e6;
    double gain_ = 29.7;
    bool agc_ = false;
    bool open_ = false;
    bool counted_ = false;   // this object is counted in fakeRadioBusy (from the entry to open() until it is closed)
};

inline std::unique_ptr<cascade::source::DeviceSource> makeFakeRadio(const std::string& kind) {
    return std::make_unique<FakeRadio>(kind);
}

inline std::vector<cascade::source::NativeDeviceInfo> fakeNativeScan() {
    return {{kFakeRadioDriver, "Mock RTL-SDR (serial 00000001)", kFakeRadioArgs}};
}

inline std::vector<cascade::source::SoapyDeviceInfo> noSoapyRadios() { return {}; }

}  // namespace engine_api_test
