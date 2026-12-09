// THE USAGE RECORD NAMES THE LAST RADIO OPENED THIS SESSION (lane NR3, 0.99.120).
//
// The usage record's `sdr` field used to be whatever radio 1 had open at the moment the record was made, so a radio that was stopped, dropped off USB,
// swapped for the generator or opened on radio 2 to 8 or the Patch page left it blank (43 % of the records of November and December). The owner's
// decision of 9 December 2026: the SAME field, the SAME kind of content (the sanitised model, no serial and no address), taken from the last REAL radio that
// opened successfully in this session, radio 1 first, kept until the program quits. Here the REAL engine opens stand-in radios through the real open paths
// (a pick on radio 1, the start-up restore, an added radio's restore, a Patch page radio part) and the record the engine builds is read.
//
// What the record must NOT do: name the generator, a recording, a sound card or a network source that has no model as a "model"; carry a serial number or
// a network address; hold anything while Usage reporting is OFF; carry the last radio into the next session.
//
// HERMETIC: the radios are stand-ins (nothing lists or opens a real one), the report transport is a vector, the per-user folders are scratch, telemetry
// points at a closed local port and no sound output is opened.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/patch_graph.hpp"
#include "core/radio_reporter.hpp"
#include "core/telemetry.hpp"
#include "engine/engine.hpp"
#include "engine/wire_b_sources.hpp"
#include "gui/app_window.hpp"
#include "pass_seam.hpp"
#include "radio_report_rig.hpp"
#include "source/device_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace pc = cascade::core::patch;
namespace rr = cascade::core::radioreport;
using nlohmann::json;

namespace {

// What the stand-ins are told, and the one text that must never reach a record.
const std::string kSerial = "00000001";
const std::string kSoapySerial = "ABCD1234";
const std::string kAddress = "192.168.77.5";
const std::string kNativeArgs = "serial=00000001";
const std::string kSecondArgs = "serial=00000002";

std::atomic<int> g_failures{0};   // fail this many more opens of a stand-in radio

class FakeRadio final : public cascade::source::DeviceSource {
public:
    explicit FakeRadio(const char* key) : key_(key) {}
    bool start() override { abort_ = false; return true; }
    void stop() override { abort_ = true; }
    bool running() const override { return !abort_; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return rate_; }
    bool setSampleRateHz(double hz) override { rate_ = hz; return true; }
    double centerFrequencyHz() const override { return centre_; }
    bool setCenterFrequencyHz(double hz) override { centre_ = hz; return true; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (abort_) { return 0; }
        for (std::size_t i = 0; i < n; ++i) { dst[i] = {0.0f, 0.0f}; }
        return n;
    }
    const char* name() const override { return "Fake radio"; }
    const char* lastError() const override { return error_.c_str(); }
    const char* driverKey() const override { return key_; }
    bool open(const std::string&) override {
        if (g_failures.load() > 0) {
            --g_failures;
            error_ = "the radio would not open";
            return false;
        }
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
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 24.0e6; hi = 1766.0e6; return true; }
    bool deviceDead() const override { return false; }
    std::string faultedWhile() const override { return {}; }

private:
    const char* key_;
    std::atomic<bool> abort_{true};
    double rate_ = 2.4e6;
    double centre_ = 100.0e6;
    bool open_ = false;
    std::string error_;
};

std::unique_ptr<cascade::source::DeviceSource> makeFake(const std::string& kind) {
    // every kind the tests open answers with a stand-in that carries its key (a real driver is never made)
    static const char* const kKinds[] = {"rtlsdr", "soapy", "rtltcp", "spyserver", "hackrf", "airspy", "soundcard"};
    for (const char* k : kKinds) {
        if (kind == k) { return std::make_unique<FakeRadio>(k); }
    }
    return nullptr;
}

std::mutex g_scanMutex;
std::vector<cascade::source::NativeDeviceInfo> g_native;
std::vector<cascade::source::NativeDeviceInfo> fakeScan() {
    std::lock_guard<std::mutex> lk(g_scanMutex);
    return g_native;
}
void setNative(std::vector<cascade::source::NativeDeviceInfo> v) {
    std::lock_guard<std::mutex> lk(g_scanMutex);
    g_native = std::move(v);
}
std::vector<cascade::source::SoapyDeviceInfo> g_soapyList;
std::vector<cascade::source::SoapyDeviceInfo> fakeSoapy() { return g_soapyList; }

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

fs::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_usage_last_radio_" + std::to_string(pid));
    fs::create_directories(g_scratch);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");
    setEnv("CASCADE_CONFIG_TEST", "1");
    setEnv("FOXSDR_INSTANCE_SCOPE", "nr3last" + std::to_string(pid));
}

// A two-channel 16-bit WAV: the smallest recording the real file source opens (the "file" source of the tests).
std::string writeWav() {
    const fs::path p = g_scratch / "tiny.wav";
    std::ofstream o(p, std::ios::binary);
    const std::uint32_t frames = 2000, rate = 48000, dataBytes = frames * 4;
    auto u32 = [&](std::uint32_t v) { o.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](std::uint16_t v) { o.write(reinterpret_cast<const char*>(&v), 2); };
    o.write("RIFF", 4); u32(36 + dataBytes); o.write("WAVE", 4);
    o.write("fmt ", 4); u32(16); u16(1); u16(2); u32(rate); u32(rate * 4); u16(4); u16(16);
    o.write("data", 4); u32(dataBytes);
    std::string zeros(dataBytes, '\0');
    o.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    return p.string();
}

void resetWorld() {
    g_failures = 0;
    g_soapyList.clear();
    setNative({{"rtlsdr", "RTL-SDR Blog V4 (serial " + kSerial + ")", kNativeArgs},
               {"rtlsdr", "Generic RTL2832U (serial 00000002)", kSecondArgs}});
    cascade::core::DiagLog::instance().resetForTest();
}

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    static void installHooks() {
        cascade::engine::Engine::testHooks_.makeDevice = &makeFake;
        cascade::engine::Engine::testHooks_.nativeScan = &fakeScan;
        cascade::engine::Engine::testHooks_.soapyScan = &fakeSoapy;
    }
    static bool pending(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).deviceOpenPending_; }); }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (pending(a)) {
            passseam::custom(th::engine(a), [&] { th::engine(a).pollSourceAsync(); });
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    }
    static bool deviceOpen(AppWindow& a) { return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).device_ != nullptr; }); }
    static void scanNative(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).scanNative(); }); }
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
    static void selectNative(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(cascade::engine::kNativeRowBase + i); }); }
    static void selectSoapy(AppWindow& a, int i) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(th::engine(a).soapyRowBase() + i); }); }
    static void selectGenerator(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).selectSource(0); }); }
    static void stopReceiver(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).stopReceiver("test"); }); }
    static void openTcp(AppWindow& a, const std::string& addr) { passseam::on(th::engine(a), [&] { th::engine(a).openRtlTcpAt("rtltcp=" + addr); }); }
    static void openSpyServer(AppWindow& a, const std::string& addr) {
        passseam::on(th::engine(a), [&] {
            const auto* k = cascade::engine::wireb::findSourceByKey("spyserver");
            if (k != nullptr) { th::engine(a).openWireBSourceAt(*k, addr); }
        });
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& c) { passseam::on(th::engine(a), [&] { th::applyConfig(a, c); }); }
    static void restoreFile(AppWindow& a, const std::string& path) { passseam::on(th::engine(a), [&] { th::engine(a).restoreExtraRadioFile(path, 48000.0, 100.0e6); }); }
    static std::string kind(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).sourceKind_; }); }
    // RADIO 2: an added test radio (the real command), then the radio's start-up restore of a device, as the engine does it for radios 2 to 8
    static bool addRadio2(AppWindow& a) {
        const auto q = cascade::core::cmd::makeText(FOXAPI_OP_RADIO_ADD, "generator", 2);
        passseam::on(th::engine(a), [&] { (void)th::engine(a).applyCommand(q.c, q.longText); });
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[1] != nullptr; });
    }
    static void restoreOnRadio2(AppWindow& a, const std::string& kind, const std::string& args) {
        passseam::on(th::engine(a), [&] {
            cascade::engine::Engine::SlotScope scope(&th::engine(a), 1);
            th::engine(a).restoreExtraRadioDevice(kind, args, 2.4e6, std::string(), 100.0e6);
        });
    }
    static bool radio2Open(AppWindow& a) {
        return passseam::read<bool>(th::engine(a), [&] { return th::engine(a).receivers_[1] != nullptr && th::engine(a).receivers_[1]->device_ != nullptr; });
    }
    // THE PATCH PAGE: a radio part on a device key, run until the patch has opened it
    static bool openPatchRadio(AppWindow& a, const std::string& deviceKey) {
        a.patchSeeded_ = true;
        const pc::NodeId id = passseam::read<pc::NodeId>(th::engine(a), [&] {
            const pc::NodeId n = th::engine(a).patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
            if (pc::Node* node = th::engine(a).patchGraph_.mutableNode(n)) {
                node->device = deviceKey;
                node->rateHz = 2.4e6;
                node->on = true;
            }
            th::engine(a).patchRunning_ = true;
            th::engine(a).patchWasOpen_ = true;
            return n;
        });
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) {
            passseam::custom(th::engine(a), [&] { th::engine(a).patchReconcile(); });
            if (passseam::read<bool>(th::engine(a), [&] { return th::engine(a).patchRadios_.count(id) != 0 && th::engine(a).patchRadioPending_.count(id) == 0; })) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    // THE RECORD the engine would send now, and what the save would write into the settings file
    static std::string usageJson(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).telemetrySnapshot().toJson(); }); }
    static std::string pendingInSettings(AppWindow& a, bool enabled) {
        return passseam::read<std::string>(th::engine(a), [&] {
            auto& e = th::engine(a);
            e.telemetryEnabled_ = enabled;
            e.telemetryInstallId_ = enabled ? "a1b2c3d4e5f60718293a4b5c6d7e8f90" : "";
            cascade::core::AppConfig cfg;
            e.telemetryJournal(cfg);
            return cfg.telemetryPending;
        });
    }
    static std::string firstSessionJson(AppWindow& a) { return passseam::read<std::string>(th::engine(a), [&] { return th::engine(a).telemetrySnapshot(true).toJson(); }); }
    static void usageSwitchOff(AppWindow& a) { passseam::on(th::engine(a), [&] { th::engine(a).usageFamilyClear(cascade::engine::Engine::UsageEdge::Off); }); }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

std::string sdrOf(cascade::gui::AppWindow& app) {
    const json j = json::parse(Access::usageJson(app), nullptr, false);
    return j.is_object() ? j.value("sdr", std::string()) : std::string("<not json>");
}

bool has(const std::string& hay, const std::string& needle) { return hay.find(needle) != std::string::npos; }

// Nothing the record holds may carry a serial or an address.
void recordIsClean(cascade::gui::AppWindow& app) {
    const std::string rec = Access::usageJson(app);
    for (const std::string& bad : {kSerial, kSoapySerial, kAddress, std::string("serial"), std::string("tcp://")}) {
        if (has(rec, bad)) { std::printf("    RECORD HOLDS \"%s\": %s\n", bad.c_str(), rec.c_str()); }
        CHECK(!has(rec, bad));
    }
}

void pickRadio1(cascade::gui::AppWindow& app, int row) {
    Access::selectNative(app, row);
    CHECK(Access::settle(app));
    CHECK(Access::deviceOpen(app));
}

// --- radio 1 -------------------------------------------------------------------------------------------------------------------------------------

void openedThenStopped() {
    std::printf("  a radio opened and then stopped: the record still names it\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(sdrOf(app).empty());   // nothing opened yet
    Access::scanNative(app);
    pickRadio1(app, 0);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    Access::stopReceiver(app);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    recordIsClean(app);
}

void openedThenGenerator() {
    std::printf("  a radio opened and then the generator selected: the record still names the radio\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::scanNative(app);
    pickRadio1(app, 0);
    Access::selectGenerator(app);
    CHECK(Access::kind(app) == "siggen");
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    recordIsClean(app);
}

void radioAThenRadioB() {
    std::printf("  radio A, then radio B on radio 1: the record names B (a SoapySDR radio, driver and model only)\n");
    resetWorld();
    g_soapyList = {{"Airspy R2", "driver=airspy, serial=" + kSoapySerial}};
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(Access::scanBoth(app));
    pickRadio1(app, 0);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    Access::selectSoapy(app, 0);
    CHECK(Access::settle(app));
    CHECK(sdrOf(app) == "airspy");
    Access::selectGenerator(app);
    CHECK(sdrOf(app) == "airspy");
    recordIsClean(app);
}

void startupRestoreThenStopped() {
    std::printf("  the saved radio restored at start-up, then the generator: the record names the saved radio\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "rtlsdr";
    cfg.nativeArgs = kNativeArgs;
    cfg.sampleRateHz = 2.4e6;
    cfg.centerHz = 100.0e6;
    cfg.volume = 0.0f;
    Access::restore(app, cfg);
    CHECK(Access::deviceOpen(app));
    Access::selectGenerator(app);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    recordIsClean(app);
}

// --- radios 2 to 8 and the Patch page --------------------------------------------------------------------------------------------------------------

void radioTwoAlone() {
    std::printf("  nothing opened on radio 1, a radio opened on radio 2: the record names it\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::scanNative(app);
    CHECK(Access::addRadio2(app));
    CHECK(sdrOf(app).empty());   // a test radio on the generator is not a radio
    Access::restoreOnRadio2(app, "rtlsdr", kSecondArgs);
    CHECK(Access::radio2Open(app));
    CHECK(sdrOf(app) == "Generic RTL2832U");
    recordIsClean(app);
}

void radioOneComesFirst() {
    std::printf("  radio 1 opened first and radio 2 later: radio 1's model; radio 1 opened after radio 2: radio 1's model\n");
    resetWorld();
    {
        th::TestWindow app;
        rrrig::Rig rig;
        Access::scanNative(app);
        pickRadio1(app, 0);
        CHECK(Access::addRadio2(app));
        Access::restoreOnRadio2(app, "rtlsdr", kSecondArgs);
        CHECK(Access::radio2Open(app));
        CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    }
    resetWorld();
    {
        th::TestWindow app;
        rrrig::Rig rig;
        Access::scanNative(app);
        CHECK(Access::addRadio2(app));
        Access::restoreOnRadio2(app, "rtlsdr", kSecondArgs);
        CHECK(sdrOf(app) == "Generic RTL2832U");
        pickRadio1(app, 0);
        CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    }
}

void patchPageAlone() {
    std::printf("  nothing opened on radio 1, a radio opened on the Patch page: the record names it (and radio 1 wins once it opens one)\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::scanNative(app);
    CHECK(sdrOf(app).empty());
    CHECK(Access::openPatchRadio(app, pc::makeDeviceKey("rtlsdr", kSecondArgs)));
    CHECK(sdrOf(app) == "Generic RTL2832U");
    recordIsClean(app);
}

// --- what is NOT a radio -------------------------------------------------------------------------------------------------------------------------

void notRadios() {
    std::printf("  the generator and a recording alone: the record is blank\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(sdrOf(app).empty());   // the generator since the start
    Access::selectGenerator(app);
    CHECK(sdrOf(app).empty());
    Access::restoreFile(app, writeWav());
    CHECK(Access::kind(app) == "file");
    CHECK(sdrOf(app).empty());
    recordIsClean(app);
}

void sourceWithNoModelIsOther() {
    std::printf("  a network source opened by address (no model): the record says \"other\", as before, also after it is stopped; a real radio then replaces it\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::openSpyServer(app, kAddress + ":5555");
    CHECK(Access::settle(app));
    CHECK(Access::deviceOpen(app));
    CHECK(sdrOf(app) == "other");   // what 0.99.119 sends while it is open
    Access::selectGenerator(app);
    CHECK(sdrOf(app) == "other");   // ...and now still after it is stopped (the point of the change)
    recordIsClean(app);
    Access::scanNative(app);
    pickRadio1(app, 0);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
}

void patchSoundCardIsNotARadio() {
    std::printf("  a sound card on the Patch page is not a radio: the record stays blank (0.99.119 never named a sound card)\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(Access::openPatchRadio(app, pc::makeDeviceKey("soundcard", "device=Line In,api=Windows WASAPI")));
    CHECK(sdrOf(app).empty());
}

void networkRadioNeverShowsItsAddress() {
    std::printf("  a network radio (rtl_tcp): the record names the kind of server, never its address\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::openTcp(app, kAddress + ":1234");
    CHECK(Access::settle(app));
    CHECK(Access::deviceOpen(app));
    CHECK(sdrOf(app) == "rtl_tcp server (network)");
    Access::selectGenerator(app);
    CHECK(sdrOf(app) == "rtl_tcp server (network)");
    recordIsClean(app);
    // a radio the search found on the network is listed as "model (at address)": the address is cut off at the open
    resetWorld();
    setNative({{"rtlsdr", "Hermes Lite 2 (at " + kAddress + ")", kNativeArgs}});
    th::TestWindow app2;
    rrrig::Rig rig2;
    Access::scanNative(app2);
    pickRadio1(app2, 0);
    CHECK(sdrOf(app2) == "Hermes Lite 2");
    recordIsClean(app2);
}

void failedOpenNeverSetsIt() {
    std::printf("  an open that fails never sets the field, and never takes a name already held away\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::scanNative(app);
    g_failures = 1;
    Access::selectNative(app, 0);
    CHECK(Access::settle(app));
    CHECK(!Access::deviceOpen(app));
    CHECK(sdrOf(app).empty());
    pickRadio1(app, 0);   // the same radio, now answering
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    g_failures = 1;
    Access::selectNative(app, 1);   // another radio that will not open
    CHECK(Access::settle(app));
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
}

void serialNeverAppears() {
    std::printf("  a device text with a serial and a name goes through the real open and the record has neither\n");
    resetWorld();
    setNative({{"rtlsdr", "RTL-SDR Blog V4 (serial " + kSerial + ")", kNativeArgs}});
    g_soapyList = {{"Anna's Airspy", "driver=airspy, label=Anna's Airspy, serial=" + kSoapySerial + ", remote=tcp://" + kAddress + ":55132"}};
    th::TestWindow app;
    rrrig::Rig rig;
    CHECK(Access::scanBoth(app));
    pickRadio1(app, 0);
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    recordIsClean(app);
    Access::selectSoapy(app, 0);
    CHECK(Access::settle(app));
    CHECK(sdrOf(app) == "airspy");
    CHECK(!has(Access::usageJson(app), "Anna"));
    recordIsClean(app);
}

// --- Usage reporting OFF, and the next session -----------------------------------------------------------------------------------------------------

void usageOffCollectsNothing() {
    std::printf("  Usage reporting OFF: nothing is collected, nothing is written to the settings file; the OFF edge empties what was kept\n");
    resetWorld();
    {
        th::TestWindow app;
        rrrig::Rig rig;
        rr::global().setIdentity(rr::Identity{});   // no install id: the switch is OFF
        Access::scanNative(app);
        pickRadio1(app, 0);
        CHECK(sdrOf(app).empty());   // the radio is open, and the record has no name for it from the session
        Access::selectGenerator(app);
        CHECK(sdrOf(app).empty());
        CHECK(Access::pendingInSettings(app, false).empty());   // nothing is written for a later send
    }
    resetWorld();
    {
        th::TestWindow app;
        rrrig::Rig rig;
        Access::scanNative(app);
        pickRadio1(app, 0);
        Access::selectGenerator(app);
        CHECK(sdrOf(app) == "RTL-SDR Blog V4");
        CHECK(has(Access::pendingInSettings(app, true), "RTL-SDR Blog V4"));   // ON: the record the save keeps is the same one
        Access::usageSwitchOff(app);                                            // the OFF edge
        CHECK(sdrOf(app).empty());
        CHECK(Access::pendingInSettings(app, false).empty());
    }
}

void firstSessionRecordKeepsItsOwnRule() {
    std::printf("  the first-session record is unchanged: it names the radio open when it is made, not the last one opened\n");
    resetWorld();
    th::TestWindow app;
    rrrig::Rig rig;
    Access::scanNative(app);
    pickRadio1(app, 0);
    CHECK(json::parse(Access::firstSessionJson(app)).value("sdr", std::string()) == "RTL-SDR Blog V4");
    Access::selectGenerator(app);
    CHECK(json::parse(Access::firstSessionJson(app)).value("sdr", std::string()).empty());
    CHECK(sdrOf(app) == "RTL-SDR Blog V4");
}

void newSessionStartsBlank() {
    std::printf("  a new session starts blank\n");
    resetWorld();
    {
        th::TestWindow app;
        rrrig::Rig rig;
        Access::scanNative(app);
        pickRadio1(app, 0);
        CHECK(sdrOf(app) == "RTL-SDR Blog V4");
    }
    th::TestWindow next;
    rrrig::Rig rig;
    CHECK(sdrOf(next).empty());
}

}  // namespace

int main() {
    std::printf("test_usage_last_radio\n");
    isolate();
    Access::installHooks();
    openedThenStopped();
    openedThenGenerator();
    radioAThenRadioB();
    startupRestoreThenStopped();
    radioTwoAlone();
    radioOneComesFirst();
    patchPageAlone();
    notRadios();
    sourceWithNoModelIsOther();
    patchSoundCardIsNotARadio();
    networkRadioNeverShowsItsAddress();
    failedOpenNeverSetsIt();
    serialNeverAppears();
    usageOffCollectsNothing();
    firstSessionRecordKeepsItsOwnRule();
    newSessionStartsBlank();
    const int rc = testSummary("test_usage_last_radio");
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return rc;
}
