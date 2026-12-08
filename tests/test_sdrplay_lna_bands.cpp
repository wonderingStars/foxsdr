// test_sdrplay_lna_bands.cpp - THE LNA CONTROL OFFERS ONLY WHAT THE TUNED BAND HAS (0.99.119 lane FX1). The control offered each model's broadest band
// everywhere, and the SDRplay service answered sdrplay_api_OutOfRange in the bands with fewer states ("LNA state change failed"). The real SDRplay driver and
// the real engine over the fake vendor API (tests/sdrplay_fake_api.hpp). NO SDRplay API, service or radio is touched.
//
// WHAT THE VENDOR SAYS (SDRplay API Specification 3.15, section 5 "Gain Reduction Tables", and the constants of 2.6.1 to 2.9.1). Number of LNA states:
//   RSP1             4 everywhere
//   RSP1A            0-60 MHz 7; 60-1000 MHz 10; 1000-2000 MHz 9
//   RSP1B            0-50 MHz 7; 50-1000 MHz 10; 1000-2000 MHz 9
//   RSP2             0-420 MHz 9; 420-2000 MHz 6; Hi-Z port 5
//   RSPduo           0-60 MHz 7; 60-1000 MHz 10; 1000-2000 MHz 9; Hi-Z port 5
//   RSPdx, RSPdx-R2  0-2 MHz in HDR mode 22; 0-12 19; 12-50 20; 50-60 25; 60-250 27; 250-420 28; 420-1000 21; 1000-2000 19
// The tables do not say which band a boundary frequency belongs to, so on a boundary the smaller count is the one offered.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "engine/engine.hpp"
#include "engine_api_fake_radio.hpp"
#include "gui/app_window.hpp"
#include "imgui.h"
#include "pass_seam.hpp"
#include "sdrplay_fake_api.hpp"
#include "source/sdrplay_source.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace src = cascade::source;
namespace abi = cascade::source::sdrplay_abi;
namespace cmd = cascade::core::cmd;
using fakesdrplay::FakeSdrPlayApi;
using src::SdrPlaySource;
using Ms = std::chrono::milliseconds;
using Names = std::vector<std::string>;
using Bands = std::vector<std::pair<double, int>>;

namespace {

const Bands kRsp1ABands = {{60e6, 7}, {1000e6, 10}, {2000e6, 9}};
const Bands kRsp1BBands = {{50e6, 7}, {1000e6, 10}, {2000e6, 9}};
const Bands kRsp2Bands = {{420e6, 9}, {2000e6, 6}};
const Bands kRspDxBands = {{12e6, 19}, {50e6, 20}, {60e6, 25}, {250e6, 27}, {420e6, 28}, {1000e6, 21}, {2000e6, 19}};

std::string gainUpdate() { return FakeSdrPlayApi::updateCall(abi::Update_Tuner_Gr, abi::Update_Ext1_None); }
std::string tuneUpdate() { return FakeSdrPlayApi::updateCall(abi::Update_Tuner_Frf, abi::Update_Ext1_None); }

bool openOn(SdrPlaySource& s, FakeSdrPlayApi& fake) {
    s.setApiForTest(&fake.table);
    return s.open("");
}

double lnaMax(const std::vector<src::GainInfo>& all) {
    for (const src::GainInfo& g : all) {
        if (g.name == "LNA") { return g.maxDb; }
    }
    return -1.0;
}

// --- what is offered, band by band -----------------------------------------

struct Row {
    unsigned char hw;
    const char* name;
    const char* antenna;  // "" = leave it
    double mhz;
    double top;           // the highest LNA state, states - 1
};

void theRangeFollowsTheBand() {
    std::printf("  the offered range, band by band, against the vendor's tables\n");
    const Row rows[] = {
        {abi::kRsp1, "RSP1", "", 14.2, 3},          {abi::kRsp1, "RSP1", "", 1500, 3},
        {abi::kRsp1A, "RSP1A", "", 14.2, 6},        {abi::kRsp1A, "RSP1A", "", 55, 6},         {abi::kRsp1A, "RSP1A", "", 60, 6},
        {abi::kRsp1A, "RSP1A", "", 100, 9},         {abi::kRsp1A, "RSP1A", "", 433, 9},        {abi::kRsp1A, "RSP1A", "", 1090, 8},
        {abi::kRsp1B, "RSP1B", "", 14.2, 6},        {abi::kRsp1B, "RSP1B", "", 55, 9},         {abi::kRsp1B, "RSP1B", "", 1090, 8},
        {abi::kRsp1B, "RSP1B", "", 1000, 8},
        {abi::kRsp2, "RSP2", "", 100, 8},           {abi::kRsp2, "RSP2", "", 433, 5},          {abi::kRsp2, "RSP2", "", 1090, 5},
        {abi::kRsp2, "RSP2", "Hi-Z", 14.2, 4},
        {abi::kRspDuo, "RSPduo", "", 14.2, 6},      {abi::kRspDuo, "RSPduo", "", 100, 9},      {abi::kRspDuo, "RSPduo", "", 1090, 8},
        {abi::kRspDuo, "RSPduo", "Hi-Z", 14.2, 4},
        {abi::kRspDx, "RSPdx", "", 1.0, 18},        {abi::kRspDx, "RSPdx", "", 7.1, 18},       {abi::kRspDx, "RSPdx", "", 28.0, 19},
        {abi::kRspDx, "RSPdx", "", 55, 24},         {abi::kRspDx, "RSPdx", "", 145, 26},       {abi::kRspDx, "RSPdx", "", 300, 27},
        {abi::kRspDx, "RSPdx", "", 433, 20},        {abi::kRspDx, "RSPdx", "", 1090, 18},
        {abi::kRspDxR2, "RSPdx-R2", "", 145, 26},   {abi::kRspDxR2, "RSPdx-R2", "", 1090, 18},
    };
    for (const Row& r : rows) {
        FakeSdrPlayApi fake;
        if (r.hw == abi::kRspDuo) {
            fake.addRspDuo("FAKELNA01");
        } else {
            fake.addDevice("FAKELNA01", r.hw);
        }
        SdrPlaySource s;
        CHECK(openOn(s, fake));
        if (r.antenna[0] != '\0') { CHECK(s.setAntenna(r.antenna)); }
        CHECK(s.setCenterFrequencyHz(r.mhz * 1e6));
        const double got = lnaMax(s.gains());
        if (got != r.top) { std::printf("    %s %s %.2f MHz: top %.0f, expected %.0f\n", r.name, r.antenna, r.mhz, got, r.top); }
        CHECK(got == r.top);
        s.closeDevice();
    }
}

// --- the control never asks for a state the service refuses ----------------

void theTopOfTheControlIsAccepted(unsigned char hw, const Bands& bands, double mhz, int top) {
    std::printf("  %.2f MHz: asking for the broadest band's top is brought to %d, not refused\n", mhz, top);
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", hw);
    fake.lnaBands = bands;
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setCenterFrequencyHz(mhz * 1e6));
    CHECK(s.setGainDb("LNA", 27.0));
    CHECK(fake.chA.tunerParams.gain.LNAstate == top);
    CHECK(s.gainDb("LNA") == static_cast<double>(top));
    CHECK(std::string(s.lastError()).empty());
    s.stop();
    s.closeDevice();
}

void aRetuneIntoANarrowerBandBringsTheStateDown() {
    std::printf("  a retune into a narrower band: the state is lowered first, the retune succeeds, nothing is said\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRsp1B);
    fake.lnaBands = kRsp1BBands;
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setGainDb("LNA", 9.0));
    fake.calls.clear();
    CHECK(s.setCenterFrequencyHz(14.2e6));
    CHECK((fake.calls == Names{gainUpdate(), tuneUpdate()}));
    CHECK(fake.chA.tunerParams.rfFreq.rfHz == 14.2e6);
    CHECK(fake.chA.tunerParams.gain.LNAstate == 6);
    CHECK(s.centerFrequencyHz() == 14.2e6);
    CHECK(s.gainDb("LNA") == 6.0);
    CHECK(std::string(s.lastError()).empty());

    // Back to the broad band: the range opens again, the state stays where it was put.
    fake.calls.clear();
    CHECK(s.setCenterFrequencyHz(100e6));
    CHECK((fake.calls == Names{tuneUpdate()}));
    CHECK(s.gainDb("LNA") == 6.0);
    CHECK(lnaMax(s.gains()) == 9.0);
    s.stop();
    s.closeDevice();
}

void aStoppedRadioStartsWithAStateItsBandHas() {
    std::printf("  tuned while stopped: Init is handed a state the band has\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRsp1A);
    fake.lnaBands = kRsp1ABands;
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.setGainDb("LNA", 9.0));
    fake.calls.clear();
    CHECK(s.setCenterFrequencyHz(7.1e6));
    CHECK(fake.calls.empty());
    CHECK(s.start());
    CHECK(fake.atInit.LNAstate == 6);
    CHECK(s.gainDb("LNA") == 6.0);
    s.stop();
    s.closeDevice();
}

void aRefusedRetuneLeavesTheRadioConsistent() {
    std::printf("  the lowering is taken and the retune refused: the state read back is what the radio holds\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRsp1B);
    fake.lnaBands = kRsp1BBands;
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setGainDb("LNA", 9.0));
    fake.refuseUpdateAfter = 1;  // the gain goes through, the frequency is refused
    CHECK(!s.setCenterFrequencyHz(14.2e6));
    CHECK(s.centerFrequencyHz() == 100e6);
    CHECK(fake.chA.tunerParams.rfFreq.rfHz == 100e6);
    CHECK(fake.chA.tunerParams.gain.LNAstate == 6);
    CHECK(s.gainDb("LNA") == 6.0);

    // ...and a refused lowering sends no retune at all.
    CHECK(s.setGainDb("LNA", 9.0));
    fake.refuseUpdateAfter = 0;
    fake.calls.clear();
    CHECK(!s.setCenterFrequencyHz(14.2e6));
    CHECK((fake.calls == Names{gainUpdate()}));
    CHECK(fake.chA.tunerParams.gain.LNAstate == 9);
    CHECK(s.gainDb("LNA") == 9.0);
    CHECK(s.centerFrequencyHz() == 100e6);
    s.stop();
    s.closeDevice();
}

void theRsp2sHiZPortHasFiveStates() {
    std::printf("  an RSP2 going to Hi-Z: the state is lowered before the port is moved\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRsp2);
    fake.lnaBands = kRsp2Bands;
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setGainDb("LNA", 7.0));
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    CHECK((fake.calls == Names{gainUpdate(), FakeSdrPlayApi::updateCall(abi::Update_Rsp2_AmPortSelect, abi::Update_Ext1_None)}));
    CHECK(s.gainDb("LNA") == 4.0);
    CHECK(lnaMax(s.gains()) == 4.0);
    CHECK(s.setGainDb("LNA", 8.0));
    CHECK(fake.chA.tunerParams.gain.LNAstate == 4);
    s.stop();
    s.closeDevice();
}

void hdrHasItsOwnTableBelowTwoMegahertz() {
    std::printf("  RSPdx HDR below 2 MHz: 22 states; turning HDR off brings the state down first\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRspDx);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setCenterFrequencyHz(0.875e6));
    CHECK(lnaMax(s.gains()) == 18.0);
    CHECK(s.setHdrMode(true));
    CHECK(lnaMax(s.gains()) == 21.0);
    CHECK(s.setGainDb("LNA", 21.0));
    CHECK(fake.chA.tunerParams.gain.LNAstate == 21);
    fake.calls.clear();
    CHECK(s.setHdrMode(false));
    CHECK(fake.calls.size() == 2 && fake.calls.front() == gainUpdate());
    CHECK(fake.chA.tunerParams.gain.LNAstate == 18);
    CHECK(s.gainDb("LNA") == 18.0);
    CHECK(lnaMax(s.gains()) == 18.0);
    s.stop();
    s.closeDevice();
}

// --- the engine: the published control follows the tune --------------------

FakeSdrPlayApi* g_fake = nullptr;
const std::string kArgs = "serial=FAKELNA01";

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return nullptr; }
    auto s = std::make_unique<SdrPlaySource>();
    s->setApiForTest(&g_fake->table);
    return s;
}

std::vector<src::NativeDeviceInfo> scan() { return {{"sdrplay", "SDRplay RSP1B", kArgs}}; }

long long msSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

struct Shown {
    double lna = -1.0;
    double lnaTop = -1.0;
    double centerHz = 0.0;
    std::string error;
};

}  // namespace

namespace cascade::gui {

struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHooks() {
        Engine::testHooks_.makeDevice = &makeRadio;
        Engine::testHooks_.nativeScan = &scan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static Engine& eng(AppWindow& a) { return th::engine(a); }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (msSince(t0) < 20000) {
            passseam::custom(eng(a), [&] {
                eng(a).pollSourceAsync();
                eng(a).pollPendingRetune();
                eng(a).pollRadioOps();
            });
            if (passseam::read<bool>(eng(a), [&] { return !eng(a).rx().deviceOpenPending_ && !eng(a).rx().radioOps_.busy(); })) { return true; }
            std::this_thread::sleep_for(Ms(5));
        }
        return false;
    }
    static void choose(AppWindow& a) {
        passseam::on(eng(a), [&] {
            eng(a).scanNative();
            eng(a).selectSource(AppWindow::kNativeRowBase);
        });
    }
    static void gain(AppWindow& a, double lna) {
        const cmd::QueuedCommand q = cmd::makeText(FOXAPI_OP_SET_GAIN, "LNA", 0, 0, lna);
        passseam::on(eng(a), [&] { (void)eng(a).applyCommand(q.c, q.longText); });
    }
    static void tune(AppWindow& a, double hz) {
        const FoxCommand c = cmd::makeNum(FOXAPI_OP_SET_FREQUENCY, hz);
        passseam::on(eng(a), [&] { (void)eng(a).applyCommand(c, std::string()); });
    }
    static Shown shown(AppWindow& a) {
        return passseam::read<Shown>(eng(a), [&] {
            Shown s;
            for (std::size_t i = 0; i < eng(a).rx().deviceGainNames_.size(); ++i) {
                if (eng(a).rx().deviceGainNames_[i] != "LNA") { continue; }
                s.lna = static_cast<double>(eng(a).rx().deviceGainsDb_[i]);
                s.lnaTop = eng(a).rx().deviceGainRanges_[i].maxDb;
            }
            s.centerHz = eng(a).rx().pipeline_.activeSource().centerFrequencyHz();
            s.error = eng(a).rx().sourceError_;
            return s;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

void theWindowsControlFollowsTheTune() {
    std::printf("  the engine: tuned from FM to 20 m, the published LNA range and value follow, with no error\n");
    FakeSdrPlayApi fake;
    fake.addDevice("FAKELNA01", abi::kRsp1B);
    fake.lnaBands = kRsp1BBands;
    g_fake = &fake;
    th::TestWindow app;
    Access::choose(app);
    CHECK(Access::settle(app));
    Access::tune(app, 100.0e6);
    CHECK(Access::settle(app));
    Access::gain(app, 9.0);
    CHECK(Access::settle(app));
    Shown s = Access::shown(app);
    CHECK(s.lna == 9.0);
    CHECK(s.lnaTop == 9.0);
    // A second tune this soon is held by the engine's coalescer for a moment: wait until the radio has moved (or 3 s have shown it will not).
    Access::tune(app, 14.2e6);
    for (const auto t0 = std::chrono::steady_clock::now(); msSince(t0) < 3000 && Access::shown(app).centerHz > 50e6;) {
        CHECK(Access::settle(app));
        std::this_thread::sleep_for(Ms(10));
    }
    CHECK(Access::settle(app));
    s = Access::shown(app);
    std::printf("    at %.3f MHz: LNA %.0f of 0..%.0f, error \"%s\"\n", s.centerHz / 1e6, s.lna, s.lnaTop, s.error.c_str());
    CHECK(s.centerHz < 50e6);
    CHECK(s.lna == 6.0);
    CHECK(s.lnaTop == 6.0);
    CHECK(s.error.empty());
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_sdrplay_lna_bands\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_sdrplay_lna_bands_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    theRangeFollowsTheBand();
    theTopOfTheControlIsAccepted(abi::kRsp1A, kRsp1ABands, 14.2, 6);
    theTopOfTheControlIsAccepted(abi::kRsp1B, kRsp1BBands, 1090.0, 8);
    theTopOfTheControlIsAccepted(abi::kRspDx, kRspDxBands, 145.0, 26);
    theTopOfTheControlIsAccepted(abi::kRspDxR2, kRspDxBands, 7.1, 18);
    aRetuneIntoANarrowerBandBringsTheStateDown();
    aStoppedRadioStartsWithAStateItsBandHas();
    aRefusedRetuneLeavesTheRadioConsistent();
    theRsp2sHiZPortHasFiveStates();
    hdrHasItsOwnTableBelowTwoMegahertz();

    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    theWindowsControlFollowsTheTune();
    ImGui::DestroyContext();
    fs::remove_all(scratch, ec);
    return testSummary("test_sdrplay_lna_bands");
}
