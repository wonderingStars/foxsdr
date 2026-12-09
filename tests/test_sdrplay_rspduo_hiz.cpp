// test_sdrplay_rspduo_hiz.cpp - THE RSPduo's Hi-Z INPUT CAN BE CHOSEN (0.99.119 lane M5; one user's request: the RSP2 offered "Hi-Z", the RSPduo only its two
// tuners). The real SDRplay driver and the real engine over the fake vendor API (tests/sdrplay_fake_api.hpp). NO SDRplay API, service or radio is touched.
//
// WHAT THE VENDOR SAYS (SDRplay API Specification 3.15), which is what the cases below hold the driver to:
//   2.8.2  sdrplay_api_RspDuo_AMPORT_1 = 1, sdrplay_api_RspDuo_AMPORT_2 = 0; 2.8.3 tuner1AmPortSel defaults to AMPORT_2.
//   2.8.1  RSPDUO_NUM_LNA_STATES_AMPORT 5 - "Number of LNA states for HiZ port" (the other inputs have 10).
//   3.17   sdrplay_api_Update_RspDuo_AmPortSelect applies rspDuoTunerParams->tuner1AmPortSel.
//   3.18   SwapRspDuoActiveTuner (single-tuner mode) takes "whether to use the HiZ port when switching to TunerA".
// AMPORT_1 BEING THE Hi-Z PORT is not said in so many words there: it is read from SoapySDRPlay3 (MIT), Settings.cpp getAntenna/setAntenna, which also puts that port
// on tuner A only.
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

namespace {

const char* const kSerial = "FAKEDUO01";
const std::string kArgs = std::string("serial=") + kSerial;

std::string portUpdate() { return FakeSdrPlayApi::updateCall(abi::Update_RspDuo_AmPortSelect, abi::Update_Ext1_None); }
std::string gainUpdate() { return FakeSdrPlayApi::updateCall(abi::Update_Tuner_Gr, abi::Update_Ext1_None); }

bool openOn(SdrPlaySource& s, FakeSdrPlayApi& fake, const std::string& args = std::string()) {
    s.setApiForTest(&fake.table);
    return s.open(args);
}

double lnaMax(const std::vector<src::GainInfo>& all) {
    for (const src::GainInfo& g : all) {
        if (g.name == "LNA") { return g.maxDb; }
    }
    return -1.0;
}

void sayCalls(const char* what, const FakeSdrPlayApi& fake) {
    std::printf("    %-34s", what);
    for (const std::string& c : fake.calls) { std::printf(" %s", c.c_str()); }
    std::printf("\n");
}

// --- the driver ------------------------------------------------------------

void offeredOnlyWhereItIsValid() {
    std::printf("  offered in single-tuner mode only; an RSP2's list is as it was\n");
    CHECK((src::sdrPlayAntennas(abi::kRspDuo, abi::RspDuoMode_Single_Tuner) == Names{"Tuner 1", "Tuner 2", "Hi-Z"}));
    for (const abi::RspDuoModeT m : {abi::RspDuoMode_Dual_Tuner, abi::RspDuoMode_Master, abi::RspDuoMode_Slave}) {
        CHECK((src::sdrPlayAntennas(abi::kRspDuo, m) == Names{"Tuner 1"}));
    }
    CHECK((src::sdrPlayAntennas(abi::kRsp2, abi::RspDuoMode_Unknown) == Names{"Antenna A", "Antenna B", "Hi-Z"}));
}

void chosenBeforeTheStreamStarts() {
    std::printf("  chosen on a stopped radio: written to the block that Init programs, nothing sent\n");
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.antenna() == "Tuner 1");
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    sayCalls("stopped, Tuner 1 -> Hi-Z", fake);
    CHECK(s.antenna() == "Hi-Z");
    CHECK(fake.calls.empty());
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    CHECK(s.start());
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    s.stop();
    s.closeDevice();
}

void chosenOnALiveStream() {
    std::printf("  live: from Tuner 1 one Update; from Tuner 2 the swap, then the port; and back\n");
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());

    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    sayCalls("Tuner 1 -> Hi-Z", fake);
    CHECK((fake.calls == Names{portUpdate()}));
    CHECK(fake.lastUpdateTuner == abi::Tuner_A);
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    CHECK(s.antenna() == "Hi-Z");

    fake.calls.clear();
    CHECK(s.setAntenna("Tuner 1"));
    sayCalls("Hi-Z -> Tuner 1", fake);
    CHECK((fake.calls == Names{portUpdate()}));
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    CHECK(s.antenna() == "Tuner 1");

    CHECK(s.setAntenna("Tuner 2"));
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    sayCalls("Tuner 2 -> Hi-Z", fake);
    CHECK((fake.calls == Names{"SwapRspDuoActiveTuner", portUpdate()}));
    CHECK(fake.lastSwapAmPort == static_cast<int>(abi::RspDuo_AMPORT_1));
    CHECK(fake.lastUpdateTuner == abi::Tuner_A);
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    CHECK(s.antenna() == "Hi-Z");

    // Leaving Hi-Z for the other tuner: off the AM port first (as the RSP2 does), then the swap.
    fake.calls.clear();
    CHECK(s.setAntenna("Tuner 2"));
    sayCalls("Hi-Z -> Tuner 2", fake);
    CHECK((fake.calls == Names{portUpdate(), "SwapRspDuoActiveTuner"}));
    CHECK(fake.lastSwapAmPort == static_cast<int>(abi::RspDuo_AMPORT_2));
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    CHECK(s.antenna() == "Tuner 2");
    CHECK(fake.releaseCount == 0);
    s.stop();
    s.closeDevice();
}

void chosenFromTunerTwoWhileStopped() {
    std::printf("  stopped on Tuner 2: re-selected on tuner A, then the port\n");
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    SdrPlaySource s;
    CHECK(openOn(s, fake, "tuner=2"));
    CHECK(s.antenna() == "Tuner 2");
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    sayCalls("stopped, Tuner 2 -> Hi-Z", fake);
    CHECK(fake.indexOf("ReleaseDevice") >= 0);
    CHECK(fake.indexStarting("SelectDevice(tuner=1,mode=1)") > fake.indexOf("ReleaseDevice"));
    CHECK(fake.countStarting("Update(") == 0);
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    CHECK(s.antenna() == "Hi-Z");
    s.closeDevice();
}

// Five LNA states on Hi-Z (0..4), ten elsewhere: the state is brought into range BEFORE the port is switched, and the range offered follows the port.
void hiZHasFiveLnaStates() {
    std::printf("  Hi-Z has LNA states 0..4: lowered before the switch, offered as 0..4, back to 0..9 after\n");
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setGainDb("LNA", 7.0));
    CHECK(lnaMax(s.gains()) == 9.0);
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    sayCalls("LNA 7, Tuner 1 -> Hi-Z", fake);
    CHECK((fake.calls == Names{gainUpdate(), portUpdate()}));
    CHECK(s.gainDb("LNA") == 4.0);
    CHECK(fake.chA.tunerParams.gain.LNAstate == 4);
    CHECK(lnaMax(s.gains()) == 4.0);
    CHECK(s.setGainDb("LNA", 9.0));
    CHECK(s.gainDb("LNA") == 4.0);
    CHECK(s.setGainDb("LNA", 2.0));
    CHECK(s.setAntenna("Tuner 1"));
    CHECK(lnaMax(s.gains()) == 9.0);
    CHECK(s.gainDb("LNA") == 2.0);
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));  // already in range: the port alone
    CHECK((fake.calls == Names{portUpdate()}));
    s.stop();
    s.closeDevice();
}

// A refusal leaves antenna() saying where the radio really is.
void refusedHalfWay() {
    std::printf("  refused: antenna() says where the radio stopped\n");
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());

    fake.refuseUpdateAfter = 0;  // the port itself
    CHECK(!s.setAntenna("Hi-Z"));
    CHECK(s.antenna() == "Tuner 1");
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);

    CHECK(s.setAntenna("Tuner 2"));
    fake.refuseUpdateAfter = 0;  // the swap is taken, the port after it refused
    CHECK(!s.setAntenna("Hi-Z"));
    CHECK(s.antenna() == "Tuner 1");
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);

    CHECK(s.setAntenna("Hi-Z"));
    fake.calls.clear();
    fake.refuseUpdateAfter = 0;  // coming off Hi-Z refused: no swap is tried
    CHECK(!s.setAntenna("Tuner 2"));
    CHECK(fake.countStarting("SwapRspDuoActiveTuner") == 0);
    CHECK(s.antenna() == "Hi-Z");
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);

    fake.swapResult = abi::Fail;  // off Hi-Z taken, the swap refused
    CHECK(!s.setAntenna("Tuner 2"));
    CHECK(s.antenna() == "Tuner 1");
    CHECK(!s.deviceDead());
    s.stop();
    s.closeDevice();
}

void theRsp2IsUnchanged() {
    std::printf("  an RSP2's Hi-Z: the same port call, the LNA brought to that port's five states, nothing of the RSPduo's written\n");
    FakeSdrPlayApi fake;
    fake.addDevice("1706012347", abi::kRsp2);
    SdrPlaySource s;
    CHECK(openOn(s, fake));
    CHECK(s.start());
    CHECK(s.setGainDb("LNA", 7.0));
    fake.calls.clear();
    CHECK(s.setAntenna("Hi-Z"));
    // RSPII_NUM_LNA_STATES_AMPORT 5: the state is lowered before the port is moved (0.99.119 lane FX1; this case expected 7 of 0..8, which the vendor's tables do not have).
    CHECK((fake.calls == Names{gainUpdate(), FakeSdrPlayApi::updateCall(abi::Update_Rsp2_AmPortSelect, abi::Update_Ext1_None)}));
    CHECK(s.gainDb("LNA") == 4.0);
    CHECK(lnaMax(s.gains()) == 4.0);
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    s.stop();
    s.closeDevice();
}

// --- the engine: chosen, saved, restored ------------------------------------

FakeSdrPlayApi* g_fake = nullptr;

std::unique_ptr<src::DeviceSource> makeRadio(const std::string& kind) {
    if (kind != "sdrplay") { return nullptr; }
    auto s = std::make_unique<SdrPlaySource>();
    s->setApiForTest(&g_fake->table);
    return s;
}

std::vector<src::NativeDeviceInfo> scan() { return {{"sdrplay", "SDRplay RSPduo", kArgs}}; }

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

// What the engine publishes for the radio: its antenna, and the LNA stage's value and top.
struct Shown {
    std::string antenna;
    Names antennas;
    double lna = -1.0;
    double lnaTop = -1.0;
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
    static void poll(AppWindow& a) {
        passseam::custom(eng(a), [&] {
            eng(a).pollSourceAsync();
            eng(a).pollRadioOps();
        });
    }
    static void restore(AppWindow& a, const cascade::core::AppConfig& c) { passseam::on(eng(a), [&] { th::applyConfig(a, c); }); }
    static bool settle(AppWindow& a) {
        const auto t0 = std::chrono::steady_clock::now();
        while (msSince(t0) < 20000) {
            poll(a);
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
    static void send(AppWindow& a, const cmd::QueuedCommand& q) {
        passseam::on(eng(a), [&] { (void)eng(a).applyCommand(q.c, q.longText); });
    }
    static cascade::core::AppConfig saved(AppWindow& a) {
        return passseam::read<cascade::core::AppConfig>(eng(a), [&] {
            cascade::core::AppConfig c;
            eng(a).fillConfig(c);
            return c;
        });
    }
    static Shown shown(AppWindow& a) {
        return passseam::read<Shown>(eng(a), [&] {
            Shown s;
            s.antenna = eng(a).rx().deviceAntenna_;
            s.antennas = eng(a).rx().deviceAntennas_;
            for (std::size_t i = 0; i < eng(a).rx().deviceGainNames_.size(); ++i) {
                if (eng(a).rx().deviceGainNames_[i] != "LNA") { continue; }
                s.lna = static_cast<double>(eng(a).rx().deviceGainsDb_[i]);
                s.lnaTop = eng(a).rx().deviceGainRanges_[i].maxDb;
            }
            return s;
        });
    }
};

}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

void chosenSavedAndRestored() {
    std::printf("  the engine: chosen, published, saved with the radio, restored\n");
    cascade::core::AppConfig saved;
    {
        FakeSdrPlayApi fake;
        fake.addRspDuo(kSerial);
        g_fake = &fake;
        th::TestWindow app;
        Access::choose(app);
        CHECK(Access::settle(app));
        Shown s = Access::shown(app);
        CHECK((s.antennas == Names{"Tuner 1", "Tuner 2", "Hi-Z"}));
        CHECK(s.antenna == "Tuner 1");
        Access::send(app, cmd::makeText(FOXAPI_OP_SET_GAIN, "LNA", 0, 0, 7.0));
        CHECK(Access::settle(app));
        Access::send(app, cmd::makeText(FOXAPI_OP_SET_ANTENNA, "Hi-Z"));
        CHECK(Access::settle(app));
        s = Access::shown(app);
        std::printf("    chosen: antenna \"%s\", LNA %.0f of 0..%.0f\n", s.antenna.c_str(), s.lna, s.lnaTop);
        CHECK(s.antenna == "Hi-Z");
        CHECK(s.lna == 4.0);
        CHECK(s.lnaTop == 4.0);
        CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
        saved = Access::saved(app);
        CHECK(saved.sourceKind == "sdrplay");
        CHECK(saved.soapyAntenna == "Hi-Z");
    }
    {
        FakeSdrPlayApi fake;
        fake.addRspDuo(kSerial);
        g_fake = &fake;
        th::TestWindow app;
        Access::restore(app, saved);
        CHECK(Access::settle(app));
        const Shown s = Access::shown(app);
        std::printf("    restored: antenna \"%s\", LNA %.0f of 0..%.0f\n", s.antenna.c_str(), s.lna, s.lnaTop);
        CHECK(s.antenna == "Hi-Z");
        CHECK(s.lnaTop == 4.0);
        CHECK(s.lna <= 4.0);
        CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_1);
    }
}

// A settings file written by 0.99.118 names "Tuner 1" or "Tuner 2": it opens on that input, on the 50 ohm port, with no port call and no swap.
void anOldProfileOpensAsBefore(const char* antenna) {
    std::printf("  a 0.99.118 profile on \"%s\" opens as it did\n", antenna);
    FakeSdrPlayApi fake;
    fake.addRspDuo(kSerial);
    g_fake = &fake;
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "sdrplay";
    cfg.nativeArgs = kArgs;
    cfg.soapyAntenna = antenna;
    cfg.sampleRateHz = 2.0e6;
    cfg.centerHz = 100.0e6;
    th::TestWindow app;
    Access::restore(app, cfg);
    CHECK(Access::settle(app));
    const Shown s = Access::shown(app);
    CHECK(s.antenna == antenna);
    CHECK(s.lnaTop == 9.0);
    CHECK(fake.chA.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    CHECK(fake.chB.rspDuoTunerParams.tuner1AmPortSel == abi::RspDuo_AMPORT_2);
    CHECK(fake.countStarting("SwapRspDuoActiveTuner") == 0);
    CHECK(fake.countStarting(portUpdate().c_str()) == 0);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_sdrplay_rspduo_hiz\n");
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("foxsdr_sdrplay_rspduo_hiz_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, scratch.string());
    }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL"}) { setEnv(url, "http://127.0.0.1:9"); }

    offeredOnlyWhereItIsValid();
    chosenBeforeTheStreamStarts();
    chosenOnALiveStream();
    chosenFromTunerTwoWhileStopped();
    hiZHasFiveLnaStates();
    refusedHalfWay();
    theRsp2IsUnchanged();

    Access::installHooks();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    chosenSavedAndRestored();
    anOldProfileOpensAsBefore("Tuner 1");
    anOldProfileOpensAsBefore("Tuner 2");
    ImGui::DestroyContext();
    fs::remove_all(scratch, ec);
    return testSummary("test_sdrplay_rspduo_hiz");
}
