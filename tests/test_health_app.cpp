// THE FAILURE COUNTS INSIDE THE REAL APPLICATION (core/health_events.hpp, 0.99.64).
//
// test_health_events.cpp holds the vocabulary and the ledger; test_health_paths.cpp
// drives the failures that live below the window (a sound output, a driver, the
// updater, the plugin installer, the plugin host, a recording). What only the
// application can show is the WIRING: that the places AppWindow decides things -
// the worker that opens a radio, the restore of the saved radio, the patch page's
// radios, the scan, the update and the plugin rescan - are the places that count,
// that "samples flowed" and "the speakers played" are read off state the window
// already has, and that the real binary arms, journals, keeps and clears the
// ledger, and does not lose a failure to a process that is ended. It drives the
// real AppWindow through the same friend and hooks the other *_app tests use
// (AppWindow::testHooks_), with the radio a REAL RTL-SDR driver asked for a serial that is
// not there where a refusal is wanted and a fake that opens where a success is,
// and the real cascade binary for the file and the crash.
//
// Hermetic like test_converter_app_paths: per-user directories pointed at a
// scratch folder, telemetry at a black hole, and nothing reaches a network.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/crash_handler.hpp"
#include "core/event_trail.hpp"
#include "core/health_events.hpp"
#include "core/issue_report.hpp"
#include "core/patch_io.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "core/telemetry.hpp"
#include "engine/engine.hpp"
#include "gui/app_window.hpp"
#include "test_host.hpp"
#include "service_keeper_access.hpp"
#include "pass_seam.hpp"
#include "sink/audio_out.hpp"
#include "source/device_source.hpp"
#include "source/rtlsdr_source.hpp"
#include "source/sdrplay_source.hpp"
#include "source/soundcard_source.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
namespace health = cascade::core::health;
using health::Counts;
using health::HealthLedger;

namespace {

// --- the radios -------------------------------------------------------------------

struct Script {
    // The real RTL-SDR driver, asked for a serial that is not there: its refusal is the driver's own.
    std::atomic<bool> realRtl{false};
    // The fake radio opens and starts and never hands over a sample.
    std::atomic<bool> mute{false};
};
Script g_script;

class FakeRadio final : public cascade::source::DeviceSource {
public:
    explicit FakeRadio(std::string kind) : kind_(std::move(kind)), mute_(g_script.mute.load()) {}
    bool start() override {
        abort_ = false;
        return true;
    }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override {
        rate_ = hz;
        return true;
    }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override {
        centre_ = hz;
        return true;
    }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (abort_ || mute_) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override { return "Fake radio"; }
    const char* lastError() const override { return ""; }
    const char* driverKey() const override { return kind_.c_str(); }
    bool open(const std::string&) override {
        open_ = true;
        return true;
    }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {}; }
    bool setAntenna(const std::string&) override { return false; }
    std::string antenna() const override { return {}; }
    std::vector<double> supportedSampleRatesHz() const override { return {2.4e6}; }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = 24.0e6;
        hi = 1766.0e6;
        return true;
    }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    std::string kind_;
    const bool mute_;   // as g_script.mute stood when this radio was made
    std::atomic<bool> abort_{true};
    double rate_ = 2.4e6;
    double centre_ = 100.0e6;
    bool open_ = false;
};

// A driver whose read() never returns until released - what the receiver's stop abandons a thread to.
struct HungWorld {
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
};
HungWorld g_hung;

class HungRadio final : public cascade::source::DeviceSource {
public:
    bool start() override { return true; }
    void stop() override {}   // an abort the driver ignores
    bool running() const override { return true; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2.4e6; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    std::size_t read(std::complex<float>*, std::size_t) override {
        g_hung.entered = true;
        while (!g_hung.release.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        return 0;
    }
    const char* name() const override { return "Hung radio"; }
    const char* lastError() const override { return ""; }
    const char* driverKey() const override { return "hung"; }
    bool open(const std::string&) override { open_ = true; return true; }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {}; }
    bool setAntenna(const std::string&) override { return false; }
    std::string antenna() const override { return {}; }
    std::vector<double> supportedSampleRatesHz() const override { return {2.4e6}; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    bool open_ = false;
};

// A radio that hands over samples as fast as memory goes, with a DSP thread behind it that cannot keep
// up: the ring fills and the source thread drops what does not fit.
class FloodRadio final : public cascade::source::DeviceSource {
public:
    bool start() override { abort_ = false; return true; }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2.4e6; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        if (abort_) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override { return "Flooding radio"; }
    const char* lastError() const override { return ""; }
    const char* driverKey() const override { return "flood"; }
    bool open(const std::string&) override { open_ = true; return true; }
    void closeDevice() override { open_ = false; }
    bool isOpen() const override { return open_; }
    std::vector<cascade::source::GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {}; }
    bool setAntenna(const std::string&) override { return false; }
    std::string antenna() const override { return {}; }
    std::vector<double> supportedSampleRatesHz() const override { return {2.4e6}; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    std::atomic<bool> abort_{true};
    bool open_ = false;
};

std::unique_ptr<cascade::source::DeviceSource> makeRadio(const std::string& kind) {
    if (kind == "rtlsdr" && g_script.realRtl.load()) {
        return std::make_unique<cascade::source::RtlSdrSource>();
    }
    if (kind == "hung") { return std::make_unique<HungRadio>(); }
    if (kind == "flood") { return std::make_unique<FloodRadio>(); }
    return std::make_unique<FakeRadio>(kind);
}

// --- the sound cards -----------------------------------------------------------------

struct CardWorld {
    std::mutex m;
    std::vector<cascade::source::SoundCardDevice> devices;
    std::atomic<bool> refuse{false};
};
CardWorld g_cards;

class FakeCard final : public cascade::source::SoundCardBackend {
public:
    ~FakeCard() override { close(); }
    std::vector<cascade::source::SoundCardDevice> listDevices() override {
        std::lock_guard<std::mutex> lk(g_cards.m);
        return g_cards.devices;
    }
    bool open(const cascade::source::SoundCardDevice&, int, double, bool, PushFn, void*,
              std::string& error) override {
        if (g_cards.refuse.load()) {
            error = "fake refused";
            return false;
        }
        open_ = true;
        return true;
    }
    void close() override { open_ = false; }
    bool alive() override { return open_.load(); }

private:
    std::atomic<bool> open_{false};
};

std::shared_ptr<cascade::source::SoundCardBackend> makeCard() { return std::make_shared<FakeCard>(); }

std::mutex g_nativeMutex;
std::vector<cascade::source::NativeDeviceInfo> g_native;

std::vector<cascade::source::NativeDeviceInfo> fakeScan() {
    std::lock_guard<std::mutex> lk(g_nativeMutex);
    return g_native;
}
void setNative(std::vector<cascade::source::NativeDeviceInfo> v) {
    std::lock_guard<std::mutex> lk(g_nativeMutex);
    g_native = std::move(v);
}

const std::string kArgs = "serial=0000000A";
// A count by token, 0 when it is not there - a missing token is a failed check,
// never an exception that ends the run (and hides every check after it).
std::uint32_t countOf(const Counts& c, const std::string& token) {
    const auto it = c.find(token);
    return it == c.end() ? 0u : it->second;
}


// --- isolation and small helpers --------------------------------------------------

void setEnv(const char* name, const char* value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value);
    _putenv_s(name, value != nullptr ? value : "");
#else
    if (value != nullptr) { ::setenv(name, value, 1); } else { ::unsetenv(name); }
#endif
}

fs::path g_scratch;

unsigned long pidNow() {
#if defined(_WIN32)
    return ::GetCurrentProcessId();
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

void isolate() {
    g_scratch = fs::temp_directory_path() / ("foxsdr_health_app_" + std::to_string(pidNow()));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME",
                          "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, s.c_str());
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9/api/update");   // refused before any socket
    // THIS PROCESS'S OWN PLUGIN FOLDER. The folder beside the executable is shared by this test and its stepped run, and the plugin cases put modules that
    // will not load into it: run together, one counted the other's.
    setEnv("CASCADE_PLUGIN_DIR_TEST", (g_scratch / "plugins").string().c_str());
    // The Soapy scan's child is the real application, beside this test.
    const std::string helper = std::string(CASCADE_APP_BINDIR) +
#if defined(_WIN32)
                               "\\cascade.exe";
#else
                               "/cascade";
#endif
    setEnv("CASCADE_ENUM_HELPER", helper.c_str());
}

std::shared_ptr<HealthLedger> fresh() {
    auto g = health::globalLedger();
    g->reset();
    g->arm("", cascade::core::newInstallId(), false);
    return g;
}

// What the ledger holds under `prefix` - a driver's refusal is the driver's own
// sentence, so its reason is bind or absent depending on what the machine has.
std::string only(const std::shared_ptr<HealthLedger>& g, const char* prefix) {
    std::string found;
    for (const auto& kv : g->counts()) {
        if (kv.first.rfind(prefix, 0) == 0) {
            found += (found.empty() ? "" : ",") + kv.first + "=" + std::to_string(kv.second);
        }
    }
    return found;
}

// The STAGES a session reaches (`reached.*`, health::Milestone) are counted by the same call sites
// and are held by their own test below; the tests of the failure counts compare what they are about.
inline Counts withoutStages(Counts c) {
    for (auto it = c.begin(); it != c.end();) {
        it = it->first.rfind("reached.", 0) == 0 ? c.erase(it) : std::next(it);
    }
    return c;
}
// THE REAL BINARY'S LEDGER ALSO HOLDS THE FIRST-RUN RADIO CHECK'S FINDINGS (`setup.<kind>.<family>`, 0.99.107), which say what THIS machine has on its
// USB bus (a run on a computer with a UHD radio counts setup.usable.usrp). The tests of the real application's failure counts set them aside as well;
// the findings are held by the synthetic-machine tests (radioSetupJudged), which control the machine.
// A START that took more than 250 ms is counted too (`slow.startup.250ms`, the application's own stopwatch): on a machine that is busy with other work the real binary's
// start does take that long, so the count says how loaded the PC was, not what the failure counts are about. It is set aside here (engine merge 6: it failed this test and
// test_health_app_stepped alone on a loaded build PC with only that key extra, `the real application left ...,slow.startup.250ms=1`); the stopwatch itself is held by test_health_events and test_health_paths,
// which set the thresholds and the clock.
// `scan_none` IS ANOTHER FACT ABOUT THIS MACHINE (radio reports, L1): the real binary run here, on a computer with nothing listed, now counts that its scan found no
// radio - it could not before, because the two address rows every scan appends kept the list from ever being empty (engine.cpp, foundNativeRows). It is set aside
// with the setup findings; tests/test_radio_reports_engine.cpp holds it where the machine is controlled.
inline Counts withoutStagesOrMachine(Counts c) {
    c = withoutStages(std::move(c));
    for (auto it = c.begin(); it != c.end();) {
        it = (it->first.rfind("setup.", 0) == 0 || it->first.rfind("slow.startup.", 0) == 0 || it->first == "scan_none") ? c.erase(it) : std::next(it);
    }
    return c;
}

// A count that is not what was wanted says what it WAS.
#define EXPECT_COUNTS(ledger, ...)                                                       \
    do {                                                                                 \
        const Counts want_ = __VA_ARGS__;                                                \
const Counts got_ = withoutStages((ledger)->counts());                                       \
        if (got_ != want_) {                                                             \
            std::printf("FAIL %s:%d counted \"%s\", wanted \"%s\"\n", __FILE__, __LINE__, \
                        health::encode(got_).c_str(), health::encode(want_).c_str());    \
        }                                                                                \
        CHECK(got_ == want_);                                                            \
    } while (0)

bool isBindOrAbsent(const std::string& s, const char* driver) {
    return s == std::string("radio_fail.") + driver + ".bind=1" ||
           s == std::string("radio_fail.") + driver + ".absent=1";
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    // EVERY READ AND WRITE OF THE ENGINE GOES THROUGH THE SEAM (tests/pass_seam.hpp), as tests/test_converter_app_paths.cpp does. What is
    // still the WINDOW's - the settings writer, the update check and the installer launch - is called on the test's thread as before.
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeRadio;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soundCardBackend = &makeCard;
    }
    // The Source section's Open on the Sound card row, settled as the frame loop settles it.
    static bool openCard(AppWindow& a, const cascade::source::SoundCardSettings& s) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).sourceSel_ = AppWindow::kSoundCardRow;
            th::engine(a).soundCard_ = s;
            th::engine(a).launchSoundCardOpen(false, s);
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] {
            return th::engine(a).soundCardOpenPending_ || th::engine(a).soundCardScanPending_;
        })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSoundCard(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static bool waitOpen(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static bool selectNative(AppWindow& a, const std::string& args) {
        int row = -1;
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            for (std::size_t i = 0; i < th::engine(a).nativeDevices_.size(); ++i) {
                if (th::engine(a).nativeDevices_[i].args == args) {
                    row = AppWindow::kNativeRowBase + static_cast<int>(i);
                    break;
                }
            }
            if (row >= 0) { th::engine(a).selectSource(row); }
        });
        return row >= 0 && waitOpen(a);
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& cfg) { passseam::on(th::engine(a), [&] { th::applyConfig(a, cfg); }); }
    static bool watching(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).healthWatching_; });
    }
    static void poll(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).healthPoll(); }); }
    // Waits for the radio in `slot` to have made several new spectrum pictures, with its own cursor and WITHOUT a healthPoll.
    static bool framesFlow(AppWindow& a, std::size_t slot = 0) {
        cascade::core::SpectrumFrame f;
        const auto look = [&] {
            return passseam::read<std::uint64_t>(th::engine(a), [&] {
                (void)th::engine(a).receivers_[slot]->pipeline_.getLatestFrame(f);
                return static_cast<std::uint64_t>(f.seq);
            });
        };
        const std::uint64_t first = look();
        const auto t0 = std::chrono::steady_clock::now();
        while (look() < first + 3) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static void generator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }
    static void command(AppWindow& a, std::uint32_t op, int value, std::uint32_t radio) {
        passseam::on(th::engine(a), [&] {
            FoxCommand c = cascade::core::cmd::makeInt(op, value);
            c.target = radio;
            (void)th::engine(a).applyCommand(c);
        });
    }
    // Whether the patch radio of `id` has made a spectrum, asked of the radio itself.
    static bool patchPictured(AppWindow& a, cascade::core::patch::NodeId id) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!passseam::read<bool>(th::engine(a), [&] {
            const auto it = th::engine(a).patchRadios_.find(id);
            std::vector<float> db;
            std::uint64_t seq = 0;
            return it != th::engine(a).patchRadios_.end() && it->second->spectrum(db, seq);
        })) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static void start(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).startReceiver(); }); }
    static void stop(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("test_health_app"); }); }
    static void setMode(AppWindow& a, int index) { passseam::on(th::engine(a), [&] { th::engine(a).setModeIndex(index); }); }
    static cascade::sink::AudioOut& audio(AppWindow& a) { return th::engine(a).pipeline_.audio(); }

    // The patch page's radio.
    static cascade::core::patch::NodeId addRadioNode(AppWindow& a, const std::string& device) {
        namespace pc = cascade::core::patch;
        a.patchSeeded_ = true;
        return passseam::read<pc::NodeId>(th::engine(a), [&] {
            const pc::NodeId id = th::engine(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            if (pc::Node* n = th::engine(a).patchGraph_.mutableNode(id)) {
                n->device = device;
                n->freqHz = 100.0e6;
                n->rateHz = 2.4e6;
                n->on = true;
            }
            return id;
        });
    }
    // One reconcile per frame until the radio runs or its open has failed.
    static bool patchUntilSettled(AppWindow& a, cascade::core::patch::NodeId id) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).patchRunning_ = true;
            th::engine(a).patchWasOpen_ = true;
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] {
            return th::engine(a).patchRadios_.count(id) == 0 && th::engine(a).patchRadioError_.count(id) == 0;
        })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).patchReconcile(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static void stopPatch(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).patchRunning_ = false;
            th::engine(a).patchStopAll(true);
        });
        waitOpen(a);
    }

    // The scan (both halves, as the Source list's Refresh asks).
    static bool scanBoth(AppWindow& a) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).scanNative();
            th::engine(a).scanSoapy();
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).soapyScanPending_; })) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(90)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static bool listed(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] {
            return !th::engine(a).soapyDevices_.empty() || !th::engine(a).nativeDevices_.empty();
        });
    }
    static void seedWorking(AppWindow& a, unsigned seconds) { passseam::on(th::engine(a), [&] { th::engine(a).workingClock_.seedFlowingSecondsForTest(seconds); }); }
    static void forgetWorkingTick(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).workingLastSec_ = -1.0; }); }

    // The first-run radio check, on a synthetic machine (the member FOXSDR_FAKE_RADIO_SETUP
    // sets in a bounded run; set here directly, since this window is not one): frames until it
    // has judged. `again` runs CHECK AGAIN on `machine` after the first judgement, and waits for
    // that probe.
    static bool radioSetupJudged(AppWindow& a, const std::string& machine, bool again = false) {
        a.radioSetupFake_ = machine;
        if (again) { a.radioSetupCheckAgain(); }
        const auto t0 = std::chrono::steady_clock::now();
        while (true) {
            a.radioSetupFrame();
            if (a.radioSetupDecided_ && !a.radioSetupProbe_.running()) { return true; }
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(30)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    // The update check (the window's).
    static bool check(AppWindow& a) {
        a.updateCheckEnabled_ = true;
        a.startUpdateCheck();
        const auto t0 = std::chrono::steady_clock::now();
        while (a.updatePending_) {
            a.pollUpdateAsync();
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return true;
    }
    static bool launch(AppWindow& a, const std::string& path) { return a.launchInstaller(path); }

    static void rescan(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).rescanPlugins(); }); }

    // --- what the program recovered from (0.99.65) ---
    static void reopenAfterFault(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).reopenAfterDriverFault(); }); }
    // A settings save, through the engine service's writer (the window's own was deleted by shell retirement R8) made to refuse (a read-only profile, a full
    // disk, a file another program holds) or to accept; waits for the worker the way the keeper's look does.
    static bool save(AppWindow& a, bool accepted) {
        using KA = cascade::engine::EngineServiceTestAccess;
        cascade::engine::EngineService& s = svc::of(a);
        KA::bindWriter(s, [accepted](const std::string&, const std::string&, std::string& error) {
            if (!accepted) { error = "the disk refused it"; }
            return accepted;
        });
        const unsigned before = KA::completed(s);
        KA::requestSave(s, cascade::core::AppConfig{});
        const auto t0 = std::chrono::steady_clock::now();
        while (KA::completed(s) == before) {
            KA::pollWriter(s);
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    // The audio watchdog's reopen (or the user's own pick), with the open made to succeed or fail.
    static void audioOpen(AppWindow& a, bool byWatchdog, bool opens) {
        passseam::on(th::engine(a), [&] {
            th::engine(a).audioOpen_.bind([opens](int) { return opens; }, [] {}, [] {});
            (void)th::engine(a).requestAudioOpen(-1, byWatchdog);
        });
    }
    static int audioRecoveries(AppWindow& a) {
        return passseam::read<int>(th::engine(a), [&] { return th::engine(a).audioRecoveries_; });
    }
    static void sdrPlayPoll(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).pollSdrPlayTrouble(); }); }
    static std::uint64_t ringDropped(AppWindow& a) {
        return passseam::read<std::uint64_t>(th::engine(a), [&] { return th::engine(a).pipeline_.ringDroppedSamples(); });
    }
    // A minute of audio closes (the once-a-minute poll's own body, without the clock), and the Sinks rail's AUDIO BUFFER setting.
    static void closeAudioMinute(AppWindow& a) {
        passseam::on(th::engine(a), [&] { th::engine(a).closeAudioMinute(th::engine(a).pipeline_.audio().ringFrames()); });
    }
    static void setAudioBuffer(AppWindow& a, int ms) { passseam::on(th::engine(a), [&] { th::engine(a).setAudioBufferMs(ms); }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

// ---------------------------------------------------------------------------
// A RADIO THAT WOULD NOT OPEN, on every way the application opens one.
// ---------------------------------------------------------------------------
void testTheSourceListsOpenCountsFailureAndSuccess() {
    // THE REAL RTL-SDR DRIVER, asked for a serial that is not there: the worker that
    // opens the radio the Source list chose counts its own refusal.
    {
        auto g = fresh();
        g_script.realRtl = true;
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        const std::string fail = only(g, "radio_fail.");
        std::printf("health: the real RTL-SDR driver, serial not there: %s\n", fail.c_str());
        CHECK(isBindOrAbsent(fail, "rtlsdr"));
        CHECK(only(g, "radio_open.").empty());
        CHECK(!Access::watching(app));    // nothing opened, nothing to watch for
        g_script.realRtl = false;
    }
    // A RADIO THAT OPENS is the denominator, and the watch for its samples starts.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}}));
        CHECK(Access::watching(app));
    }
    g_script.realRtl = false;
}

void testSamplesFlowedIsCountedOnceTheRadioDelivers() {
    // THE RECEIVER STOPPED: a radio is open and nothing arrives - not counted, however long we look.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        CHECK(Access::watching(app));
        for (int i = 0; i < 80; ++i) {
            Access::poll(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(only(g, "radio_data.").empty());
        CHECK(Access::watching(app));
    }
    // THE RECEIVER RUNNING: the first spectrum picture made from the radio's samples counts, once.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        Access::start(app);
        bool seen = false;
        for (int i = 0; i < 2000 && !seen; ++i) {
            Access::poll(app);
            seen = !Access::watching(app);
            if (!seen) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        }
        Access::stop(app);
        CHECK(seen);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
        // Polling on does not count it again.
        for (int i = 0; i < 20; ++i) { Access::poll(app); }
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
    }
}

// ---------------------------------------------------------------------------
// EVERY OPEN IS COUNTED ON ONE SIDE OR THE OTHER (0.99.119): `radio_open` - `radio_data` is read as "opened, samples never arrived", so a radio that delivered and was
// then replaced or removed before the poll looked must still be counted, and one that never delivered must not be counted by what came after it.
// ---------------------------------------------------------------------------
void testEveryOpenIsCountedOnOneSide() {
    const std::string argsB = "serial=0000000B";
    const std::string argsC = "serial=0000000C";
    // Three radios in quick succession, each delivering, and no look between them.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}, {"rtlsdr", "RTL-SDR B", argsB}, {"rtlsdr", "RTL-SDR C", argsC}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        Access::start(app);
        CHECK(Access::framesFlow(app));
        CHECK(Access::selectNative(app, argsB));
        CHECK(Access::framesFlow(app));
        CHECK(Access::selectNative(app, argsC));
        CHECK(Access::framesFlow(app));
        Access::poll(app);
        Access::stop(app);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 3}, {"radio_data.rtlsdr", 3}}));
    }
    // A radio that never delivers, replaced by the generator: the generator's pictures are not its samples.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        g_script.mute = true;
        CHECK(Access::selectNative(app, kArgs));
        g_script.mute = false;
        // (the generator has a tone: the output is turned right down and silenced before anything plays)
        Access::audio(app).setVolume(0.0f);
        Access::audio(app).setSilenced(true);
        Access::start(app);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        Access::audio(app).close();
        Access::generator(app);
        CHECK(Access::framesFlow(app));
        Access::poll(app);
        Access::stop(app);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}}));
        CHECK(!Access::watching(app));
    }
    // A saved radio 2: its own watch, on its own pipeline - and counted when it is removed before a look.
    cascade::core::AppConfig cfg;
    cascade::core::SavedRadio second;
    second.number = 2;
    second.sourceKind = "rtlsdr";
    second.args = kArgs;
    second.sampleRateHz = 2.4e6;
    second.running = true;
    cfg.radios.push_back(second);
    for (const bool removedBeforeTheLook : {false, true}) {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        Access::restore(app, cfg);
        Access::command(app, FOXAPI_OP_RUN, 1, 2);
        CHECK(Access::framesFlow(app, 1));
        if (removedBeforeTheLook) { Access::command(app, FOXAPI_OP_RADIO_REMOVE, 2, 1); }
        Access::poll(app);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
    }
}

// ---------------------------------------------------------------------------
// HOW FAR THE SESSION GOT (health::Milestone), read off the real window.
// ---------------------------------------------------------------------------
void testTheWindowCountsTheStagesItReaches() {
    // A window that is only drawn reaches `window`; nothing it has not done is counted.
    {
        auto g = fresh();
        health::resetReachedForTest();
        th::TestWindow app;
        for (int i = 0; i < 5; ++i) { Access::poll(app); }
        CHECK(only(g, "reached.") == "reached.window=1");
        // Once a session: more frames count nothing.
        for (int i = 0; i < 50; ++i) { Access::poll(app); }
        CHECK(only(g, "reached.") == "reached.window=1");
    }
    // A radio is listed -> `enumerated`; opened -> `streaming`; its samples flow for a minute and the
    // output has been reached -> `working`. The minute is seeded (a test cannot wait for it); the
    // second that makes it is the window's own once-a-second look at a newer spectrum frame.
    {
        auto g = fresh();
        health::resetReachedForTest();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        Access::start(app);
        Access::seedWorking(app, health::kWorkingSampleSeconds - 1);
        // No output yet: a radio streaming into silence is not "working" however long it streams.
        bool flowed = false;
        for (int i = 0; i < 2000 && !flowed; ++i) {
            Access::poll(app);
            flowed = !Access::watching(app);   // radio_data: the first picture made from its samples
            if (!flowed) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        }
        CHECK(flowed);
        for (int i = 0; i < 20; ++i) {
            Access::forgetWorkingTick(app);
            Access::poll(app);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const std::string before = only(g, "reached.");
        CHECK(before.find("reached.window=1") != std::string::npos);
        CHECK(before.find("reached.streaming=1") != std::string::npos);
        CHECK(Access::listed(app));
        CHECK(before.find("reached.enumerated=1") != std::string::npos);
        // Streaming into silence is not "working" (the clock's own test holds that rule); on a machine
        // whose speakers play, the window reaches the output by itself and the session works at once.
        CHECK(before.find("reached.working") == std::string::npos ||
              before.find("reached.audio=1") != std::string::npos);
        // The output is reached (here: a browser was served the spectrum, which the web server counts
        // itself): the next second that sees the samples flowing makes the session working.
        health::noteReached(health::Milestone::WebSpectrum);
        bool working = false;
        for (int i = 0; i < 2000 && !working; ++i) {
            Access::forgetWorkingTick(app);
            Access::poll(app);
            working = health::reached(health::Milestone::Working);
            if (!working) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        Access::stop(app);
        CHECK(working);
        CHECK(only(g, "reached.").find("reached.working=1") != std::string::npos);
    }
    health::resetReachedForTest();
}

void testTheRestoreOfTheSavedRadioIsCounted() {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "rtlsdr";
    cfg.nativeArgs = kArgs;
    cfg.sampleRateHz = 2.4e6;
    // The saved radio would not open (the real driver, a serial that is not there).
    {
        auto g = fresh();
        g_script.realRtl = true;
        setNative({});
        th::TestWindow app;
        Access::restore(app, cfg);
        const std::string fail = only(g, "radio_fail.");
        std::printf("health: the saved radio, serial not there: %s\n", fail.c_str());
        CHECK(isBindOrAbsent(fail, "rtlsdr"));
        CHECK(only(g, "radio_open.").empty());
        g_script.realRtl = false;
    }
    // The saved radio opened.
    {
        auto g = fresh();
        setNative({});
        th::TestWindow app;
        Access::restore(app, cfg);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}}));
        CHECK(Access::watching(app));
    }
}

void testThePatchPagesRadiosAreCounted() {
    const std::string device = "rtlsdr|" + kArgs;
    {
        auto g = fresh();
        g_script.realRtl = true;
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        const auto id = Access::addRadioNode(app, device);
        CHECK(Access::patchUntilSettled(app, id));
        const std::string fail = only(g, "radio_fail.");
        std::printf("health: the patch page's radio, serial not there: %s\n", fail.c_str());
        CHECK(isBindOrAbsent(fail, "rtlsdr"));
        CHECK(only(g, "radio_open.").empty());
        Access::stopPatch(app);
        g_script.realRtl = false;
    }
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        const auto id = Access::addRadioNode(app, device);
        CHECK(Access::patchUntilSettled(app, id));
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}}));
        // Its samples arrive and the poll sees them.
        CHECK(Access::patchPictured(app, id));
        Access::poll(app);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
        Access::stopPatch(app);
        EXPECT_COUNTS(g, (Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
    }
    // Stopped before any poll: counted by what it had delivered, one way or the other.
    for (const bool mute : {false, true}) {
        auto g = fresh();
        g_script.mute = mute;
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        const auto id = Access::addRadioNode(app, device);
        CHECK(Access::patchUntilSettled(app, id));
        g_script.mute = false;
        if (mute) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        } else {
            CHECK(Access::patchPictured(app, id));
        }
        Access::stopPatch(app);
        Access::poll(app);
        EXPECT_COUNTS(g, (mute ? Counts{{"radio_open.rtlsdr", 1}} : Counts{{"radio_open.rtlsdr", 1}, {"radio_data.rtlsdr", 1}}));
    }
}

void testASoundCardInputIsCountedLikeARadio() {
    cascade::source::SoundCardDevice d;
    d.index = 0;
    d.name = "Line In (Fake Audio)";
    d.hostApi = "Windows WASAPI";
    d.maxInputChannels = 2;
    d.defaultRateHz = 48000.0;
    d.isDefault = true;
    d.rates = {{48000.0, false}, {96000.0, false}};
    cascade::source::SoundCardSettings s;
    s.device = d.name;
    s.hostApi = d.hostApi;
    s.cardRateHz = 48000.0;
    s.format = cascade::source::SoundCardFormat::RealMono;
    s.pickedFromList = true;
    // THE HOST API REFUSES the stream.
    {
        auto g = fresh();
        {
            std::lock_guard<std::mutex> lk(g_cards.m);
            g_cards.devices = {d};
        }
        g_cards.refuse = true;
        th::TestWindow app;
        CHECK(Access::openCard(app, s));
        EXPECT_COUNTS(g, (Counts{{"radio_fail.soundcard.other", 1}}));
        // The card's name is never in a count.
        CHECK(health::encode(g->counts()).find("Line In") == std::string::npos);
    }
    // THE CARD IS NOT THERE any more.
    {
        auto g = fresh();
        {
            std::lock_guard<std::mutex> lk(g_cards.m);
            g_cards.devices.clear();
        }
        g_cards.refuse = false;
        th::TestWindow app;
        CHECK(Access::openCard(app, s));
        EXPECT_COUNTS(g, (Counts{{"radio_fail.soundcard.absent", 1}}));
    }
    // IT OPENS.
    {
        auto g = fresh();
        {
            std::lock_guard<std::mutex> lk(g_cards.m);
            g_cards.devices = {d};
        }
        g_cards.refuse = false;
        th::TestWindow app;
        CHECK(Access::openCard(app, s));
        EXPECT_COUNTS(g, (Counts{{"radio_open.soundcard", 1}}));
    }
}

// ---------------------------------------------------------------------------
// WHAT THE FIRST-RUN RADIO CHECK FOUND (0.99.107): the real application, judging a synthetic
// machine, counts the kind and the family of each finding and nothing else.
// ---------------------------------------------------------------------------
void testTheRadioSetupCheckCountsWhatItFound() {
    struct Row { const char* machine; const char* token; };
    const Row rows[] = {
        {"rtl-dvbt", "setup.wrong-driver.rtlsdr"},   {"rtl-nodriver", "setup.wrong-driver.rtlsdr"},
        {"rsp-noapi", "setup.vendor-missing.sdrplay"}, {"usrp-nouhd", "setup.vendor-missing.usrp"},
        {"usrp-unlisted", "setup.not-visible.usrp"}, {"rtl-winusb-listed", "setup.usable.rtlsdr"},
        {"none", "setup.no-device.none"},            {"unreadable", "setup.not-checked.none"},
    };
    for (const Row& r : rows) {
        auto g = fresh();
        th::TestWindow app;
        CHECK(Access::radioSetupJudged(app, r.machine));
        std::printf("health: machine %s counted %s\n", r.machine, only(g, "setup.").c_str());
        EXPECT_COUNTS(g, (Counts{{r.token, 1}}));
    }
    // CHECK AGAIN on the same machine counts nothing new (once a session for each finding)...
    {
        auto g = fresh();
        th::TestWindow app;
        CHECK(Access::radioSetupJudged(app, "rtl-dvbt"));
        CHECK(Access::radioSetupJudged(app, "rtl-dvbt", true));
        EXPECT_COUNTS(g, (Counts{{"setup.wrong-driver.rtlsdr", 1}}));
        // ...and one that finds the radio usable after a fix counts that as its own fact.
        CHECK(Access::radioSetupJudged(app, "rtl-winusb-listed", true));
        EXPECT_COUNTS(g, (Counts{{"setup.wrong-driver.rtlsdr", 1}, {"setup.usable.rtlsdr", 1}}));
    }
}

// ---------------------------------------------------------------------------
// THE SCAN THAT FOUND NOTHING.
// ---------------------------------------------------------------------------
void testAScanThatFindsNoRadioIsCountedOnceASession() {
    // Nothing listed natively.
    {
        auto g = fresh();
        setNative({});
        th::TestWindow app;
        CHECK(Access::scanBoth(app));
        const bool anything = Access::listed(app);
        std::printf("health: the whole-bus scan listed %s\n", anything ? "something" : "nothing");
        if (!anything) {
            EXPECT_COUNTS(g, (Counts{{"scan_none", 1}}));
            // A Refresh that finds nothing again is not a second.
            CHECK(Access::scanBoth(app));
            EXPECT_COUNTS(g, (Counts{{"scan_none", 1}}));
        } else {
            // A machine with a SoapySDR radio on it: the count must stay out of it.
            CHECK(only(g, "scan_none").empty());
        }
    }
    // A radio listed natively: a scan that found one found a radio.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::scanBoth(app));
        CHECK(only(g, "scan_none").empty());
    }
    setNative({});
}

// ---------------------------------------------------------------------------
// THE SPEAKERS THAT PLAYED.
// ---------------------------------------------------------------------------
void testSoundOkIsCountedWhenTheOutputHasPlayed() {
    auto g = fresh();
    th::TestWindow app;
    cascade::sink::AudioOut& out = Access::audio(app);
    if (!out.open(-1, 48000.0, 1)) {
        std::printf("SKIP the speakers that played: no output device on this machine\n");
        ++g_checksSkipped;
        return;
    }
    g->reset();
    g->arm("", cascade::core::newInstallId(), false);
    // BEFORE ANYTHING IS PLAYED the output is open and not primed: not counted.
    for (int i = 0; i < 10; ++i) { Access::poll(app); }
    CHECK(only(g, "sound_ok.").empty());
    // Feed it a lead; the device's own callback primes it and plays.
    std::vector<float> lead(cascade::sink::AudioOut::kPrimeFrames * 2, 0.0f);
    const std::size_t accepted = out.write(lead.data(), lead.size());
    bool primed = false;
    for (int i = 0; i < 1000 && !primed; ++i) {
        primed = out.primed();
        if (!primed) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
    if (!primed) {
        // AN OUTPUT THAT NEVER PLAYED IS NOT COUNTED - which is the other half of
        // the rule, and the only half a machine like this one can show. Priming is
        // the DEVICE's doing: its callback has to run with the lead in the ring.
        // The build server's output is ALSA's `null` device, and there the latch
        // was not raised in two seconds (first seen on the 0.99.64 Linux build).
        // What the device did is printed so that the reason can be read off the
        // log: no callbacks at all, or callbacks that did not find a whole lead.
        std::printf("SKIP the speakers that played: the output opened and never primed in 5 s "
                    "(host api \"%s\", %d channel(s), %zu of %zu samples accepted, %zu frames "
                    "in the ring, %llu priming callbacks)\n",
                    out.openedHostApi().c_str(), out.channels(), accepted, lead.size(),
                    out.ringFrames(),
                    static_cast<unsigned long long>(out.primingCallbacks()));
        for (int i = 0; i < 20; ++i) { Access::poll(app); }
        CHECK(only(g, "sound_ok.").empty());
        ++g_checksSkipped;
        out.close();
        return;
    }
    Access::poll(app);
    const std::string api = out.openedHostApi();
    const health::AudioApi kind = health::audioApiFromName(api);
    std::printf("health: the output played through \"%s\" -> sound_ok.%s\n", api.c_str(),
                health::audioApiWord(kind));
    EXPECT_COUNTS(g, (Counts{{std::string("sound_ok.") + health::audioApiWord(kind), 1}}));
    // Once a session.
    for (int i = 0; i < 20; ++i) { Access::poll(app); }
    CHECK(health::sumOf(g->counts(), "sound_ok") == 1);
    out.close();
}

// ---------------------------------------------------------------------------
// THE UPDATE.
// ---------------------------------------------------------------------------
void testAnUpdateCheckThatFailsIsCounted() {
    auto g = fresh();
    th::TestWindow app;
    CHECK(Access::check(app));
    EXPECT_COUNTS(g, (Counts{{"upd_check", 1}}));
    g->reset();
}

void testAnInstallerThatCannotBeStartedIsCounted() {
#if defined(_WIN32)
    auto g = fresh();
    th::TestWindow app;
    // The path the Install key was given is not a path the shell is asked to run:
    // nothing starts, and that is a failure the user caused by pressing the key.
    CHECK(!Access::launch(app, std::string()));
    EXPECT_COUNTS(g, (Counts{{"upd_run", 1}}));
    g->reset();
#else
    std::printf("SKIP the installer that cannot be started: there is no installer on this platform\n");
    ++g_checksSkipped;
#endif
}

// ---------------------------------------------------------------------------
// PLUGINS refused before they are loaded: retired by the catalogue, or built for another ABI.
// ---------------------------------------------------------------------------
void testPluginsBlockedBeforeLoadAreCounted() {
    auto g = fresh();
    th::TestWindow app;
    const fs::path dir = cascade::core::PluginHost::defaultPluginDir();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string ext =
#if defined(_WIN32)
        ".dll";
#else
        ".so";
#endif
    std::vector<cascade::core::InstalledPlugin> plugins;
    std::vector<cascade::core::CachedPolicy> policies;
    auto add = [&](const std::string& id, std::uint32_t abi, const std::string& floor) {
        const std::string file = id + ext;
        const std::string bytes = "not a module, only a file the manifest names: " + id;
        {
            std::ofstream out(dir / file, std::ios::binary);
            out << bytes;
        }
        cascade::core::InstalledPlugin p;
        p.id = id;
        p.name = id;
        p.version = "1.0.0";
        p.file = file;
        p.abiVersion = abi;
        std::string err;
        CHECK(cascade::core::PluginRepo::sha256Hex(bytes.data(), bytes.size(), p.sha256, err));
        plugins.push_back(p);
        cascade::core::CachedPolicy c;
        c.id = id;
        c.known = true;
        c.minSupportedVersion = floor;
        c.catalogueVersion = "2.0.0";
        c.abiVersion = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
        policies.push_back(c);
    };
    add("healthretired", static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION), "2.0.0");  // below the floor
    add("healthabi", static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION) + 5u, "");      // another ABI
    add("healthfine", static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION), "");          // neither
    std::string err;
    CHECK(cascade::core::PluginRepo::saveManifest(dir.string(), plugins, policies, err));
    Access::rescan(app);
    // The reason class of each blocked plugin, once each a session; a plugin that is not blocked counts nothing.
    const Counts c = g->counts();
    std::printf("health: the rescan counted %s\n", health::encode(c).c_str());
    CHECK(c.count("plug_load.retired") == 1 && countOf(c, "plug_load.retired") == 1);
    CHECK(c.count("plug_load.abi") == 1 && countOf(c, "plug_load.abi") == 1);
    // (the file the manifest names is not a module, so the host's own load may add a "load" - never more)
    for (const auto& kv : c) {
        CHECK(kv.first == "plug_load.retired" || kv.first == "plug_load.abi" || kv.first == "plug_load.load");
    }
    // A rescan meets them again: still one of each.
    Access::rescan(app);
    CHECK(countOf(g->counts(), "plug_load.retired") == 1);
    CHECK(countOf(g->counts(), "plug_load.abi") == 1);
    g->reset();
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// A PLUGIN THAT WOULD NOT LOAD IS NAMED (0.99.119): one issue report a plugin, with its catalogue id, version and a reason word - for the official catalogue's
// plugins only, behind BOTH switches (Usage and Diagnostics), once a session, with no path, file name or log line in it.
// ---------------------------------------------------------------------------
std::vector<std::string> pluginReports(const fs::path& dir) {
    (void)cascade::core::issue::waitForWritesForTest(3000);
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("issue-", 0) != 0 || e.path().extension() != ".txt") { continue; }
        const std::string text = readFile(e.path());
        if (text.find("pluginload") != std::string::npos) { out.push_back(text); }
    }
    return out;
}

std::size_t reportsSaying(const std::vector<std::string>& reports, const std::string& needle) {
    std::size_t n = 0;
    for (const std::string& r : reports) { n += r.find(needle) != std::string::npos ? 1u : 0u; }
    return n;
}

void testAPluginThatWillNotLoadIsNamedOnce() {
    namespace issue = cascade::core::issue;
    const fs::path dir = cascade::core::PluginHost::defaultPluginDir();
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string ext =
#if defined(_WIN32)
        ".dll";
#else
        ".so";
#endif
    std::vector<cascade::core::InstalledPlugin> plugins;
    std::vector<cascade::core::CachedPolicy> policies;
    auto add = [&](const std::string& id, std::uint32_t abi, const std::string& floor, const std::string& source, bool recorded) {
        const std::string file = id + ext;
        const std::string bytes = "not a module, only a file: " + id;
        {
            std::ofstream out(dir / file, std::ios::binary);
            out << bytes;
        }
        if (!recorded) { return; }
        cascade::core::InstalledPlugin p;
        p.id = id;
        p.name = id;
        p.version = "1.0.0";
        p.file = file;
        p.abiVersion = abi;
        p.source = source;
        std::string err;
        CHECK(cascade::core::PluginRepo::sha256Hex(bytes.data(), bytes.size(), p.sha256, err));
        plugins.push_back(p);
        cascade::core::CachedPolicy c;
        c.id = id;
        c.known = true;
        c.minSupportedVersion = floor;
        c.catalogueVersion = "2.0.0";
        c.abiVersion = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
        policies.push_back(c);
    };
    auto writeFolder = [&] {
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        plugins.clear();
        policies.clear();
        const auto abi = static_cast<std::uint32_t>(CASCADE_PLUGIN_ABI_VERSION);
        add("namedbroken", abi, "", "", true);          // not a module at all
        add("namedretired", abi, "2.0.0", "", true);    // below the catalogue's floor
        add("namedabi", abi + 5u, "", "", true);        // built for another ABI
        add("namedsite", abi, "", "https://example.invalid/catalogue.json", true);   // a plugin site's: its id is not public
        add("namedstray", abi, "", "", false);          // no install record: no catalogue id to say
        std::string err;
        CHECK(cascade::core::PluginRepo::saveManifest(dir.string(), plugins, policies, err));
    };

    const fs::path reports = g_scratch / "plugin-reports";
    fs::remove_all(reports, ec);
    fs::create_directories(reports, ec);
    cascade::core::CrashHandlerConfig on;
    on.crashDir = reports.string();
    on.enabled = true;
    on.minidump = false;
    on.exitAfterReport = false;
    cascade::core::installCrashHandlers(on);
    auto clearReports = [&] {
        (void)issue::waitForWritesForTest(3000);
        issue::resetIssueReportsForTest();
        for (const auto& e : fs::directory_iterator(reports, ec)) { fs::remove(e.path(), ec); }
    };
    // The start's reading of the two switches, on the pass as the service's restore makes it.
    auto readSwitches = [](th::TestWindow& a, bool reporting) {
        cascade::core::AppConfig cfg;
        cfg.telemetryEnabled = reporting;
        cfg.telemetryInstallId = reporting ? cascade::core::newInstallId() : std::string();
        cfg.diagnosticsEnabled = true;
        passseam::on(th::engine(a), [&] { th::engine(a).telemetryStartup(cfg); });
    };

    // ON: three official plugins would not load - one report each, and a rescan adds none.
    {
        auto g = fresh();
        th::TestWindow app;
        readSwitches(app, true);
        writeFolder();
        clearReports();
        Access::rescan(app);
        Access::rescan(app);
        const std::vector<std::string> got = pluginReports(reports);
        std::printf("health: %zu report(s) name a plugin that would not load\n", got.size());
        CHECK(got.size() == 3u);
        CHECK(reportsSaying(got, "(namedbroken 1.0.0 not-a-module)") == 1u);
        CHECK(reportsSaying(got, "(namedretired 1.0.0 retired)") == 1u);
        CHECK(reportsSaying(got, "(namedabi 1.0.0 wrong-abi)") == 1u);
        CHECK(reportsSaying(got, "namedsite") == 0u);
        CHECK(reportsSaying(got, "namedstray") == 0u);
        for (const std::string& r : got) {
            CHECK(r.find("namedbroken" + ext) == std::string::npos);   // no file name
            CHECK(r.find(dir.string()) == std::string::npos);          // no path
        }
    }
    // BEFORE THE SWITCH HAS BEEN READ (the first scan runs in the config restore): held, then said if it is ON.
    {
        auto g = fresh();
        th::TestWindow app;
        writeFolder();
        clearReports();
        Access::rescan(app);
        CHECK(pluginReports(reports).empty());
        readSwitches(app, true);
        CHECK(pluginReports(reports).size() == 3u);
    }
    // USAGE OFF sends nothing: not what was held, not what a later scan meets.
    {
        auto g = fresh();
        th::TestWindow app;
        writeFolder();
        clearReports();
        Access::rescan(app);
        readSwitches(app, false);
        Access::rescan(app);
        CHECK(pluginReports(reports).empty());
    }
    // DIAGNOSTICS OFF: no report of any kind is written.
    {
        auto g = fresh();
        th::TestWindow app;
        readSwitches(app, true);
        writeFolder();
        clearReports();
        cascade::core::setCrashCaptureEnabled(false, false);
        Access::rescan(app);
        CHECK(pluginReports(reports).empty());
    }
    cascade::core::setCrashCaptureEnabled(false, false);
    clearReports();
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// THE REAL BINARY: arms the ledger, journals it, keeps it, clears it, and
// does not lose a failure to a process that is ended.
// ---------------------------------------------------------------------------
#if defined(_WIN32)
#define APP_EXE "\\cascade.exe"
#else
#define APP_EXE "/cascade"
#endif

struct AppRun {
    int frames = 30;
    std::string args;
};

void setAppEnv(const fs::path& config) {
    setEnv("CASCADE_CONFIG_TEST", config.string().c_str());
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
}

void clearAppEnv() {
    setEnv("CASCADE_CONFIG_TEST", nullptr);
}

void runApp(const fs::path& config, const AppRun& run = AppRun()) {
    setAppEnv(config);
    const std::string exe = std::string(CASCADE_APP_BINDIR) + APP_EXE;
    const std::string tail =
        " --frames " + std::to_string(run.frames) + (run.args.empty() ? std::string() : " " + run.args);
#if defined(_WIN32)
    const std::string cmd = "\"\"" + exe + "\"" + tail + " 2>&1\"";
    FILE* p = _popen(cmd.c_str(), "r");
#else
    const std::string cmd = "\"" + exe + "\"" + tail + " 2>&1";
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof buf, p) != nullptr) {}
#if defined(_WIN32)
    if (p != nullptr) { _pclose(p); }
#else
    if (p != nullptr) { pclose(p); }
#endif
    clearAppEnv();
}

fs::path scratchDir(const char* tag) {
    const fs::path d = g_scratch / tag;
    std::error_code ec;
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
    return d;
}

std::string u8(const fs::path& p) {
    const std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// A config whose saved radio is an RTL-SDR with a serial that is not there.
void writeConfig(const fs::path& config, const std::string& id, bool reporting, bool diagnostics) {
    cascade::core::AppConfig cfg;
    cfg.telemetryEnabled = reporting;
    cfg.telemetryInstallId = reporting ? id : std::string();
    cfg.telemetryLaunches = 4;
    cfg.telemetryCleanExit = true;
    cfg.diagnosticsEnabled = diagnostics;
    cfg.sourceKind = "rtlsdr";
    cfg.nativeArgs = kArgs;
    cfg.sampleRateHz = 2.4e6;
    std::string err;
    CHECK(cascade::core::ConfigStore::writeFile(config.string(),
                                                cascade::core::ConfigStore::serialize(cfg), err));
}

std::string pendingHealth(const fs::path& config) {
    cascade::core::AppConfig back;
    std::string err;
    if (!cascade::core::ConfigStore::load(config.string(), back, err)) { return "(unreadable)"; }
    const nlohmann::json p = nlohmann::json::parse(back.telemetryPending, nullptr, false);
    if (p.is_discarded() || !p.is_object() || !p.contains("health")) { return "(none)"; }
    return p["health"].get<std::string>();
}

bool bindOrAbsentCount(const Counts& c, std::uint32_t n) {
    return c.size() == 1 &&
           ((c.count("radio_fail.rtlsdr.bind") == 1 && countOf(c, "radio_fail.rtlsdr.bind") == n) ||
            (c.count("radio_fail.rtlsdr.absent") == 1 && countOf(c, "radio_fail.rtlsdr.absent") == n));
}

void testTheRealApplicationCountsKeepsAndClears() {
    const std::string id = cascade::core::newInstallId();

    // ON: the saved radio would not open - the very first thing the application does, before
    // it has read whether reporting is on - and the failure is in the ledger's file AND in the
    // record the session journals, under this run's own identity.
    {
        const fs::path dir = scratchDir("app-on");
        const fs::path config = dir / "config.json";
        writeConfig(config, id, true, true);
        runApp(config);
        const std::string file = HealthLedger::pathIn(u8(dir));
        Counts onDisk;
        const std::string text = readFile(file);
        CHECK(HealthLedger::parseFileText(text, id, onDisk));
        std::printf("health: the real application left %s\n", health::encode(onDisk).c_str());
        // THE STAGES the real application reached (health::Milestone): it started and drew a frame; the
        // saved radio did not open, so it got no further.
        CHECK(countOf(onDisk, "reached.launched") == 1 && countOf(onDisk, "reached.window") == 1);
        CHECK(countOf(onDisk, "reached.streaming") == 0 && countOf(onDisk, "reached.working") == 0);
        const Counts withStages = onDisk;
        onDisk = withoutStagesOrMachine(onDisk);
        CHECK(bindOrAbsentCount(onDisk, 1));
        // The journalled record carries it too (as of that save; what is SENT is the ledger's at the next start).
        Counts journalled;
        CHECK(health::decode(pendingHealth(config), journalled));
        CHECK(journalled == withStages);
    }

    // OFF: nothing counted, nothing kept, nothing journalled, and a file an earlier opted-in run left is removed.
    {
        const fs::path dir = scratchDir("app-off");
        const fs::path config = dir / "config.json";
        writeConfig(config, id, false, true);
        {
            std::ofstream(HealthLedger::pathIn(u8(dir)), std::ios::binary)
                << HealthLedger::fileText(id, Counts{{"upd_dl", 3}});
        }
        runApp(config);
        CHECK(!fs::exists(HealthLedger::pathIn(u8(dir))));
        CHECK(pendingHealth(config) == "(none)");
        CHECK(readFile(config).find("\"health\"") == std::string::npos);
    }

    // DIAGNOSTICS OFF (the second gate): reporting is on and nothing new is counted.
    {
        const fs::path dir = scratchDir("app-nodiag");
        const fs::path config = dir / "config.json";
        writeConfig(config, id, true, false);
        runApp(config);
        const std::string file = HealthLedger::pathIn(u8(dir));
        CHECK(!fs::exists(file));
        CHECK(pendingHealth(config) == "");
    }

    // EARLIER SESSIONS' COUNTS ARE KEPT and this run's are added to them (the send is refused by
    // the black hole, so nothing is taken off).
    {
        const fs::path dir = scratchDir("app-prior");
        const fs::path config = dir / "config.json";
        writeConfig(config, id, true, true);
        {
            std::ofstream(HealthLedger::pathIn(u8(dir)), std::ios::binary)
                << HealthLedger::fileText(id, Counts{{"upd_dl", 2}});
        }
        cascade::core::AppConfig cfg;
        std::string err;
        CHECK(cascade::core::ConfigStore::load(config.string(), cfg, err));
        cfg.telemetryPending = "{\"id\":\"" + id + "\",\"v\":\"0.0.0\",\"sessionSec\":9}";
        CHECK(cascade::core::ConfigStore::writeFile(config.string(),
                                                    cascade::core::ConfigStore::serialize(cfg), err));
        runApp(config);
        Counts onDisk;
        CHECK(HealthLedger::parseFileText(readFile(HealthLedger::pathIn(u8(dir))), id, onDisk));
        onDisk = withoutStagesOrMachine(onDisk);
        CHECK(onDisk.size() == 2 && countOf(onDisk, "upd_dl") == 2);
        std::uint32_t radio = 0;
        for (const auto& kv : onDisk) {
            if (kv.first.rfind("radio_fail.rtlsdr.", 0) == 0) { radio = kv.second; }
        }
        CHECK(radio == 1);
    }

    // A LEDGER LEFT BY ANOTHER IDENTITY is not attributed to this one.
    {
        const fs::path dir = scratchDir("app-other");
        const fs::path config = dir / "config.json";
        writeConfig(config, id, true, true);
        {
            std::ofstream(HealthLedger::pathIn(u8(dir)), std::ios::binary)
                << HealthLedger::fileText(cascade::core::newInstallId(), Counts{{"upd_dl", 7}});
        }
        runApp(config);
        Counts onDisk;
        CHECK(HealthLedger::parseFileText(readFile(HealthLedger::pathIn(u8(dir))), id, onDisk));
        CHECK(bindOrAbsentCount(withoutStagesOrMachine(onDisk), 1));   // no upd_dl in it
    }
}

// ---------------------------------------------------------------------------
// WHICH STEPS OF AN UPDATE HAPPENED (0.99.118), in the real program: a newer version offered by a canned answer, and the Updates tick off - each with both
// switches on, with Usage reporting off, and with Diagnostics off. With either switch off no step reaches the ledger's file or the settings file.
// ---------------------------------------------------------------------------
void testTheRealApplicationCountsUpdateStepsBehindBothSwitches() {
    const std::string id = cascade::core::newInstallId();
    const fs::path answer = scratchDir("app-upd-answer") / "manifest.json";
    std::ofstream(answer, std::ios::binary)
        << "{\"version\":\"999.0.0\",\"url\":\"https://foxsdr.com/download/foxsdr-setup-999.0.0.exe\",\"sha256\":\"" << std::string(64, 'a') << "\"}";
    setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", u8(answer).c_str());
    struct Case {
        const char* tag;
        bool reporting, diagnostics, updatesTick;
    };
    for (const Case& k : {Case{"upd-on", true, true, true}, Case{"upd-tick-off", true, true, false}, Case{"upd-usage-off", false, true, true},
                          Case{"upd-usage-off-tick-off", false, true, false}, Case{"upd-diag-off", true, false, true},
                          Case{"upd-diag-off-tick-off", true, false, false}}) {
        const fs::path dir = scratchDir(k.tag);
        const fs::path config = dir / "config.json";
        writeConfig(config, id, k.reporting, k.diagnostics);
        {
            cascade::core::AppConfig cfg;
            std::string err;
            CHECK(cascade::core::ConfigStore::load(config.string(), cfg, err));
            cfg.updateCheckEnabled = k.updatesTick;
            CHECK(cascade::core::ConfigStore::writeFile(config.string(), cascade::core::ConfigStore::serialize(cfg), err));
        }
        AppRun run;
        run.frames = 120;
        runApp(config, run);
        const std::string file = HealthLedger::pathIn(u8(dir));
        Counts onDisk;
        if (fs::exists(file)) { CHECK(HealthLedger::parseFileText(readFile(file), id, onDisk)); }
        Counts steps;
        for (const auto& kv : onDisk) {
            if (kv.first.rfind("upd_step.", 0) == 0) { steps.insert(kv); }
        }
        std::printf("health: %s: the real application counted these update steps: \"%s\"\n", k.tag, health::encode(steps).c_str());
        if (k.reporting && k.diagnostics) {
            CHECK((steps == (k.updatesTick ? Counts{{"upd_step.shown", 1}} : Counts{{"upd_step.off", 1}})));
        } else {
            CHECK(steps.empty());
            CHECK(readFile(file).find("upd_step") == std::string::npos);
            CHECK(readFile(config).find("upd_step") == std::string::npos);
        }
        if (!k.reporting) { CHECK(!fs::exists(file)); }
    }
    setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", nullptr);
}

// ---------------------------------------------------------------------------
// WHAT THE PROGRAM RECOVERED FROM (0.99.65), counted where the window decides it. Each word is
// driven through its real trigger where one can be made here and through the nearest seam where
// not; the header of each block says which.
// ---------------------------------------------------------------------------
void testRecoveriesAreCountedWhereTheWindowMeetsThem() {
    // `reopen` - SEAM: reopenAfterDriverFault() itself, with a radio installed; what DECIDES it is due
    // (a Soapy vendor fault latched on a real driver) needs a vendor module and is held by
    // test_soapy_vendor_guard / test_converter_app_paths. Once a session: it repeats by itself.
    {
        auto g = fresh();
        setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
        th::TestWindow app;
        CHECK(Access::selectNative(app, kArgs));
        CHECK(countOf(g->counts(), "recovered.reopen") == 0);    // opening a radio is not a recovery
        Access::reopenAfterFault(app);
        CHECK(Access::waitOpen(app));
        CHECK(countOf(g->counts(), "recovered.reopen") == 1);
        Access::reopenAfterFault(app);
        CHECK(Access::waitOpen(app));
        CHECK(countOf(g->counts(), "recovered.reopen") == 1);    // once a session
    }
    // `cfgsave` - SEAM: the window's own writer made to refuse. A save that works counts nothing.
    {
        auto g = fresh();
        th::TestWindow app;
        CHECK(Access::save(app, true));
        CHECK(countOf(g->counts(), "recovered.cfgsave") == 0);
        CHECK(Access::save(app, false));
        CHECK(countOf(g->counts(), "recovered.cfgsave") == 0);   // 0.99.118: ONE refused save is not yet a fault (13 reports at uptime 0-25 s were first failures the next try cured)
        CHECK(Access::save(app, false));
        CHECK(countOf(g->counts(), "recovered.cfgsave") == 1);   // the keeper's own retry was refused too
        CHECK(Access::save(app, false));
        CHECK(countOf(g->counts(), "recovered.cfgsave") == 1);   // the debounce retries by itself: once
    }
    // `audio` - SEAM: the watchdog's reopen with the open made to succeed. The user's own pick, and a
    // reopen that fails, are not "stopped and came back".
    {
        auto g = fresh();
        th::TestWindow app;
        Access::audioOpen(app, /*byWatchdog=*/false, /*opens=*/true);
        CHECK(countOf(g->counts(), "recovered.audio") == 0);
        Access::audioOpen(app, /*byWatchdog=*/true, /*opens=*/false);
        CHECK(countOf(g->counts(), "recovered.audio") == 0);
        CHECK(Access::audioRecoveries(app) == 0);
        Access::audioOpen(app, /*byWatchdog=*/true, /*opens=*/true);
        CHECK(Access::audioRecoveries(app) == 1);
        CHECK(countOf(g->counts(), "recovered.audio") == 1);
        Access::audioOpen(app, /*byWatchdog=*/true, /*opens=*/true);
        CHECK(Access::audioRecoveries(app) == 2);
        CHECK(countOf(g->counts(), "recovered.audio") == 1);     // once a session
    }
    // `audiolead` (0.99.73) - REAL starved callbacks in the window's own sink (its stream closed so
    // that no device thread reads the ring; each is a primed ring asked for more than it holds), and
    // the close of the minute they were in, which is where the buffer deepens. A quiet minute and a
    // minute that was too mild count nothing; a FIXED buffer never deepens and so never counts. Once
    // a session: the lead steps up to three times and "this session had it" is the fact.
    {
        auto starve = [](cascade::sink::AudioOut& out, int times) {
            // (a stereo sink counts its lead in frames of two samples)
            const std::size_t chan = out.channels() == 2 ? 2 : 1;
            for (int i = 0; i < times; ++i) {
                const std::size_t lead = out.leadFrames();
                std::vector<float> pad(lead * chan, 0.0f);
                CHECK(out.write(pad.data(), pad.size()) == pad.size());
                std::vector<float> dst((lead + 480) * chan);
                CHECK(cascade::sink::AudioOut::pullBlock(&out, dst.data(), lead) == pad.size());
                cascade::sink::AudioOut::pullBlock(&out, dst.data(), 480);
            }
        };
        auto g = fresh();
        th::TestWindow app;
        cascade::sink::AudioOut& out = Access::audio(app);
        out.close();
        Access::closeAudioMinute(app);                           // a quiet minute
        CHECK(countOf(g->counts(), "recovered.audiolead") == 0);
        starve(out, 2);
        Access::closeAudioMinute(app);                           // two: a stutter, not a machine that fell behind
        CHECK(countOf(g->counts(), "recovered.audiolead") == 0);
        CHECK(out.leadFrames() == cascade::sink::AudioOut::kPrimeFrames);
        starve(out, 3);
        Access::closeAudioMinute(app);                           // three: the buffer deepens, and it is counted
        CHECK(out.leadFrames() == 11520u);
        CHECK(countOf(g->counts(), "recovered.audiolead") == 1);
        starve(out, 3);
        Access::closeAudioMinute(app);                           // deepens again: still one this session
        CHECK(out.leadFrames() == 23040u);
        CHECK(countOf(g->counts(), "recovered.audiolead") == 1);
        CHECK(g->counts().size() == 1);                          // and nothing else was counted

        auto g2 = fresh();
        Access::setAudioBuffer(app, 240);                        // the person's own fixed buffer
        starve(out, 20);
        Access::closeAudioMinute(app);
        CHECK(out.leadFrames() == 11520u);
        CHECK(g2->counts().empty());
    }
    // `patchload` - REAL: restoring a saved patch whose wire the rules forbid (the loader offers every
    // wire to connect() and drops what it refuses) - the very path the start-up restore takes.
    {
        auto g = fresh();
        th::TestWindow app;
        cascade::core::AppConfig cfg;
        cfg.patch = std::string(cascade::core::patch::kPatchMagic) + " 1\n" +
                    "node 1 0 0 0 0 Radio\nnode 2 3 1 200 0 ACARS\nwire 1 0 2 0\n";
        Access::restore(app, cfg);
        CHECK(countOf(g->counts(), "recovered.patchload") == 1);
        // A patch that loads whole counts nothing.
        auto g2 = fresh();
        cascade::core::AppConfig clean;
        clean.patch = std::string(cascade::core::patch::kPatchMagic) + " 1\n" + "node 1 0 0 0 0 Radio\n";
        Access::restore(app, clean);
        CHECK(countOf(g2->counts(), "recovered.patchload") == 0);
    }
    // `iqfilegone` - REAL (the 0.99.100 merge): the saved I/Q file that does not reopen at start-up. Master counted it in AppWindow::applyConfig; on this
    // branch the restore is Engine::applyConfig, so the engine counts it. A file that opens counts nothing. (The other sites master counted in the window
    // - the radio's gain and correction, the catalogues, the damaged files, the takes - moved the same way; test_health_paths holds which file counts each.)
    {
        auto g = fresh();
        th::TestWindow app;
        cascade::core::AppConfig cfg;
        cfg.sourceKind = "file";
        cfg.iqFilePath = (scratchDir("app-iqgone") / "no-such-recording.iq").string();
        CHECK(countOf(g->counts(), "recovered.iqfilegone") == 0);
        Access::restore(app, cfg);
        CHECK(countOf(g->counts(), "recovered.iqfilegone") == 1);
        // Restored again with the same missing file: the word is "once a session by nature" (it is a start-up fact).
        Access::restore(app, cfg);
        CHECK(countOf(g->counts(), "recovered.iqfilegone") == 1);
    }
    // `sdrenum` and `sdrlost` - SEAM: the process-wide SDRplay table's own trouble word, which the
    // service poll reads (an abandoned scan worker, a lost session). An open that was refused
    // (trouble 1) is a radio failure, counted as one, and is not a recovery.
    {
        auto g = fresh();
        th::TestWindow app;
        const auto& api = cascade::source::processSdrPlayApi();
        api.serviceTrouble.store(1);
        Access::sdrPlayPoll(app);
        CHECK(g->counts().empty());
        api.serviceTrouble.store(2);
        Access::sdrPlayPoll(app);
        Access::sdrPlayPoll(app);
        CHECK(countOf(g->counts(), "recovered.sdrenum") == 1);
        CHECK(countOf(g->counts(), "recovered.sdrlost") == 0);
        api.serviceTrouble.store(3);
        Access::sdrPlayPoll(app);
        CHECK(countOf(g->counts(), "recovered.sdrlost") == 1);
        api.serviceTrouble.store(0);
        Access::sdrPlayPoll(app);
        CHECK(g->counts().size() == 2);
    }
    // `ringdrop` - REAL: a radio that hands over samples faster than the DSP thread takes them off. The
    // window's poll reads the pipeline's own dropped-samples counter; once a session.
    {
        auto g = fresh();
        setNative({{"flood", "Flood", kArgs}});
        th::TestWindow app;
        Access::poll(app);                                       // the first look is the baseline
        CHECK(Access::selectNative(app, kArgs));
        Access::start(app);
        const auto t0 = std::chrono::steady_clock::now();
        while (Access::ringDropped(app) == 0 &&
               std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(Access::ringDropped(app) > 0);
        Access::poll(app);
        CHECK(countOf(g->counts(), "recovered.ringdrop") == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        Access::poll(app);
        CHECK(countOf(g->counts(), "recovered.ringdrop") == 1);
        Access::stop(app);
    }
    // `srcthread` - REAL: a driver whose read() never returns. The receiver's stop lets the thread go after
    // 3 s rather than freeze the window, and the poll reads the pipeline's own abandoned-threads counter.
    {
        auto g = fresh();
        g_hung.entered = false;
        g_hung.release = false;
        setNative({{"hung", "Hung", kArgs}});
        th::TestWindow app;
        Access::poll(app);                                       // the baseline
        CHECK(Access::selectNative(app, kArgs));
        Access::start(app);
        const auto t0 = std::chrono::steady_clock::now();
        while (!g_hung.entered.load() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(g_hung.entered.load());
        CHECK(countOf(g->counts(), "recovered.srcthread") == 0);
        Access::stop(app);                                       // abandons the thread
        Access::poll(app);
        CHECK(countOf(g->counts(), "recovered.srcthread") == 1);
        Access::poll(app);
        CHECK(countOf(g->counts(), "recovered.srcthread") == 1); // not counted again by being looked at again
        g_hung.release = true;                                   // let the abandoned thread end
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

// ---------------------------------------------------------------------------
// SLOW FRAMES THROUGH THE REAL WINDOW (0.99.65): a frame held inside a named scope by the
// application's own test hook (FOXSDR_FRAME_STALL, as tests/test_slow_frames_app.cpp does) ends
// in the ledger's FILE, which is where the next start-up's record reads it.
// ---------------------------------------------------------------------------

// A config with no saved radio, so that nothing but what the test provokes is counted beside it.
void writeBareConfig(const fs::path& config, const std::string& id, bool reporting, bool diagnostics) {
    cascade::core::AppConfig cfg;
    cfg.telemetryEnabled = reporting;
    cfg.telemetryInstallId = reporting ? id : std::string();
    cfg.telemetryLaunches = 4;
    cfg.telemetryCleanExit = true;
    cfg.diagnosticsEnabled = diagnostics;
    std::string err;
    CHECK(cascade::core::ConfigStore::writeFile(config.string(),
                                                cascade::core::ConfigStore::serialize(cfg), err));
}

// The counts of every tier of one scope.
std::uint32_t slowIn(const Counts& c, const std::string& scope) {
    std::uint32_t n = 0;
    for (const auto& kv : c) {
        if (kv.first.rfind("slow." + scope + ".", 0) == 0) { n += kv.second; }
    }
    return n;
}

Counts ledgerFile(const fs::path& dir, const std::string& id) {
    Counts c;
    const std::string text = readFile(HealthLedger::pathIn(u8(dir)));
    if (!text.empty()) { HealthLedger::parseFileText(text, id, c); }
    return c;
}

void testASlowFrameOfTheRealWindowEndsInTheLedgerFile() {
    const std::string id = cascade::core::newInstallId();

    // ON, three scopes and three tiers: a stutter in the rail, a freeze in the saves, 5 s in render.
    {
        const fs::path dir = scratchDir("slow-on");
        const fs::path config = dir / "config.json";
        writeBareConfig(config, id, true, true);
        setEnv("FOXSDR_FRAME_STALL", "rail=300@45,saves=1200@60,render=5000@75");
        runApp(config, AppRun{150, ""});
        setEnv("FOXSDR_FRAME_STALL", nullptr);
        const Counts onDisk = ledgerFile(dir, id);
        std::printf("health: the real window left %s\n", health::encode(onDisk).c_str());
        CHECK(slowIn(onDisk, "rail") >= 1);
        CHECK(slowIn(onDisk, "saves") >= 1);
        CHECK(countOf(onDisk, "slow.render.5s") >= 1);
        // The 5 s stall is a freeze of its own tier, the 1.2 s one is not in the stutter tier.
        CHECK(countOf(onDisk, "slow.saves.1s") >= 1);
        for (const auto& kv : withoutStagesOrMachine(onDisk)) { CHECK(kv.first.rfind("slow.", 0) == 0); }   // and nothing else but the stages
        // The record the session journals carries them too (as of that save).
        Counts journalled;
        CHECK(health::decode(pendingHealth(config), journalled));
        CHECK(!journalled.empty());
        for (const auto& kv : withoutStagesOrMachine(journalled)) { CHECK(kv.first.rfind("slow.", 0) == 0); }
    }

    // A PERSON'S OWN TIME is not counted: a modal loop (dragging the window) inside the message pump
    // moves the whole of a 400 ms stall in `events` to user-wait.
    {
        const fs::path dir = scratchDir("slow-userwait");
        const fs::path config = dir / "config.json";
        writeBareConfig(config, id, true, true);
        setEnv("FOXSDR_FRAME_STALL", "events=400@50");
        setEnv("FOXSDR_FRAME_SITUATION", "modal@50");
        runApp(config, AppRun{90, ""});
        setEnv("FOXSDR_FRAME_STALL", nullptr);
        setEnv("FOXSDR_FRAME_SITUATION", nullptr);
        const Counts onDisk = ledgerFile(dir, id);
        std::printf("health: with the stall moved to user-wait the window left %s\n",
                    health::encode(onDisk).c_str());
        CHECK(slowIn(onDisk, "events") == 0);
        CHECK(slowIn(onDisk, "user-wait") == 0);
    }

    // OFF and DIAGNOSTICS OFF: nothing counted, nothing kept.
    {
        const fs::path dir = scratchDir("slow-off");
        const fs::path config = dir / "config.json";
        writeBareConfig(config, id, false, true);
        setEnv("FOXSDR_FRAME_STALL", "rail=300@45");
        runApp(config, AppRun{90, ""});
        CHECK(!fs::exists(HealthLedger::pathIn(u8(dir))));
        const fs::path dir2 = scratchDir("slow-nodiag");
        const fs::path config2 = dir2 / "config.json";
        writeBareConfig(config2, id, true, false);
        runApp(config2, AppRun{90, ""});
        setEnv("FOXSDR_FRAME_STALL", nullptr);
        CHECK(!fs::exists(HealthLedger::pathIn(u8(dir2))));
    }
}

#if defined(_WIN32)
struct Child {
    HANDLE process = nullptr;
    HANDLE thread = nullptr;
    HANDLE readEnd = nullptr;
    std::string seen;
    bool started = false;
};

Child startFrozenApp(const fs::path& config) {
    Child c;
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE writeEnd = nullptr;
    if (!::CreatePipe(&c.readEnd, &writeEnd, &sa, 0)) { return c; }
    ::SetHandleInformation(c.readEnd, HANDLE_FLAG_INHERIT, 0);
    setAppEnv(config);
    const std::string exe = std::string(CASCADE_APP_BINDIR) + "\\cascade.exe";
    // 60 s: far longer than this test needs, so the process is still frozen when it is ended.
    std::string cmd = "\"" + exe + "\" --frames 600 --diag-stall 60000";
    std::vector<char> mutableCmd(cmd.begin(), cmd.end());
    mutableCmd.push_back('\0');
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = writeEnd;
    si.hStdError = writeEnd;
    si.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    const BOOL ok = ::CreateProcessA(nullptr, mutableCmd.data(), nullptr, nullptr, TRUE,
                                     CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    clearAppEnv();
    ::CloseHandle(writeEnd);
    if (ok) {
        c.process = pi.hProcess;
        c.thread = pi.hThread;
        c.started = true;
    }
    return c;
}

bool waitForOutput(Child& c, const std::string& needle, unsigned timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        DWORD avail = 0;
        if (::PeekNamedPipe(c.readEnd, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
            char buf[4096];
            DWORD got = 0;
            if (::ReadFile(c.readEnd, buf, sizeof(buf), &got, nullptr) && got > 0) { c.seen.append(buf, got); }
        } else if (::WaitForSingleObject(c.process, 0) == WAIT_OBJECT_0) {
            break;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (c.seen.find(needle) != std::string::npos) { return true; }
    }
    return c.seen.find(needle) != std::string::npos;
}

// THE PATH A FAILURE IS MOST AT RISK ON: the radio would not open, the window then froze, and
// the user ended it from the taskbar. End task is TerminateProcess - nothing runs, the GUI
// thread never saves again - and the failure is still reported, by the next start.
void testAFailureSurvivesEndTask() {
    const std::string id = cascade::core::newInstallId();
    const fs::path dir = scratchDir("app-endtask");
    const fs::path config = dir / "config.json";
    writeConfig(config, id, true, true);
    const std::string file = HealthLedger::pathIn(u8(dir));

    Child c = startFrozenApp(config);
    CHECK(c.started);
    if (c.started) {
        CHECK(waitForOutput(c, "--diag-stall wedging the frame loop", 60000));
        // STILL FROZEN: the GUI thread has not come back from its wedge.
        CHECK(::WaitForSingleObject(c.process, 0) == WAIT_TIMEOUT);
        // The ledger's own thread wrote the file; wait for it, not for a time.
        Counts onDisk;
        bool there = false;
        for (int i = 0; i < 200 && !there; ++i) {
            there = HealthLedger::parseFileText(readFile(file), id, onDisk) && !withoutStagesOrMachine(onDisk).empty();
            if (!there) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
        }
        CHECK(there);
        CHECK(bindOrAbsentCount(withoutStagesOrMachine(onDisk), 1));
        // End task.
        ::TerminateProcess(c.process, 1);
        ::WaitForSingleObject(c.process, 10000);
    }
    if (c.thread != nullptr) { ::CloseHandle(c.thread); }
    if (c.process != nullptr) { ::CloseHandle(c.process); }
    if (c.readEnd != nullptr) { ::CloseHandle(c.readEnd); }

    // The dead process saved nothing more, and the failure is still on disk...
    Counts after;
    CHECK(HealthLedger::parseFileText(readFile(file), id, after));
    CHECK(bindOrAbsentCount(withoutStagesOrMachine(after), 1));
    // ...so THE NEXT START finds it as an earlier session's, and its own failure is added.
    runApp(config);
    Counts next;
    CHECK(HealthLedger::parseFileText(readFile(file), id, next));
    const Counts nextFailures = withoutStagesOrMachine(next);
    CHECK(nextFailures.size() == 1 && nextFailures.begin()->second == 2);   // the dead session's, and this one's
    CHECK(countOf(next, "reached.launched") == 2);   // two sessions started, one of them ended from the taskbar
}
#endif  // _WIN32

}  // namespace

// THE BREADCRUMB TRAIL (field-early-warning, core/event_trail.hpp): the window notes its state
// transitions as they happen, and what a crash or freeze report would carry is the ring read back.
// A radio that opens, a mode that changes and a receiver that stops are three of the eight kinds;
// the other writers are pinned to their sites by tests/test_event_trail.cpp.
void testTheTrailFollowsTheWindow() {
    namespace trail = cascade::core::trail;
    trail::resetForTest();
    auto g = fresh();
    setNative({{"rtlsdr", "RTL-SDR A", kArgs}});
    th::TestWindow app;
    CHECK(Access::selectNative(app, kArgs));
    Access::start(app);
    Access::setMode(app, 5);   // CW: a mode the window does not start in
    Access::stop(app);
    const std::string text = trail::formatNow();
    std::printf("trail: the window noted: %s\n", text.c_str());
    const std::size_t opened = text.find(":src-open.rtlsdr");
    const std::size_t moded = text.rfind(":mode.cw");
    const std::size_t closed = text.rfind(":src-close.rtlsdr");
    CHECK(opened != std::string::npos);
    CHECK(moded != std::string::npos);
    CHECK(closed != std::string::npos);
    CHECK(opened < moded && moded < closed);
    CHECK(trail::sanitise(text) == text);
    // A mode index outside the list changes nothing and notes nothing.
    trail::resetForTest();
    Access::setMode(app, 99);
    CHECK(trail::formatNow().empty());
    trail::resetForTest();
}

int main() {
    isolate();
    Access::installHooks();
    testTheSourceListsOpenCountsFailureAndSuccess();
    testSamplesFlowedIsCountedOnceTheRadioDelivers();
    testEveryOpenIsCountedOnOneSide();
    testTheWindowCountsTheStagesItReaches();
    testTheRestoreOfTheSavedRadioIsCounted();
    testThePatchPagesRadiosAreCounted();
    testASoundCardInputIsCountedLikeARadio();
    testAScanThatFindsNoRadioIsCountedOnceASession();
    testTheRadioSetupCheckCountsWhatItFound();
    testSoundOkIsCountedWhenTheOutputHasPlayed();
    testAnUpdateCheckThatFailsIsCounted();
    testAnInstallerThatCannotBeStartedIsCounted();
    testPluginsBlockedBeforeLoadAreCounted();
    testAPluginThatWillNotLoadIsNamedOnce();
    testTheRealApplicationCountsKeepsAndClears();
    testTheRealApplicationCountsUpdateStepsBehindBothSwitches();
    testRecoveriesAreCountedWhereTheWindowMeetsThem();
    testASlowFrameOfTheRealWindowEndsInTheLedgerFile();
    testTheTrailFollowsTheWindow();
#if defined(_WIN32)
    testAFailureSurvivesEndTask();
#else
    SKIP_LINUX("the End-task run uses CreateProcess and TerminateProcess");
#endif
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return testSummary("test_health_app");
}
