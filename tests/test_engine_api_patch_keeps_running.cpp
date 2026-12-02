// test_engine_api_patch_keeps_running.cpp - A RUNNING PATCH SURVIVES ANOTHER PAGE BEING SHOWN (0.99.118, lane E38), in the real engine through the C table and its own passes, on a
// fake radio (no USB, no driver).
//
// THE OWNER'S CASE (1 Dec 2026, 18:08:51, a real radio): "patch: view closed while running - every patch radio closes and the receiver gets its radio back": he had only looked at
// another page, and the patch had to be started again by hand with nothing saying so.
//
// THE RULE. A window that shows a running patch wherever the person is says so with FOXAPP_OP_SET_PATCH_PAGE_OPEN ival[1] = 1. For such a window a running patch is NOT stopped when
// the view is left. It stops at STOP, at quit, or when the receiver is asked to use a radio the patch holds (the engine refuses that choice and the window asks the person). A window that
// says nothing in ival[1] (the classic window, a remote client) keeps the old rule.
//
//   K1  the view is left while the patch runs: it runs on, the same open radio (never opened twice), the receiver still on the generator, the radio still the patch's;
//   K2  the view is shown again: the same radio, still reading;           K3  STOP while another page is shown: the patch's radio closes and the receiver gets it back, once;
//   K4  a window that does not say keeps the old rule: leaving the view stops the patch;
//   K5  the receiver choosing the radio the running patch holds is refused as "the running patch" (kHolderPatchRunning), nothing is opened, and the patch runs on;
//   K6  LISTEN needs the receiver's radio, so with a patch running it says why and starts nothing (it used to stop the patch);
//   K7  QUIT with the patch running and another page shown closes the radio;
//   K8  (review R3-3) the receiver choosing a DIFFERENT radio that no part names, while the patch runs, is refused as "the running patch" too (it used to open, be taken away a pass later and
//       fall back to the generator with only a log line);
//   K9  (review R3-4) a timed recording on radio 1 while the patch has radio 1 on the generator is refused in words and records nothing (it used to record the generator's test signal).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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
#include "core/app_commands.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_graph.hpp"
#include "core/radio_refusal.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace fs = std::filesystem;
namespace pc = cascade::core::patch;

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installFakeRadio() {
        Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static std::uint32_t addPart(Engine& e, const std::string& device, bool on, const std::string& caption = "Radio") {
        const pc::NodeId id = e.patchGraph_.addNode(pc::NodeKind::Radio, caption);
        pc::Node* n = e.patchGraph_.mutableNode(id);
        n->device = device;
        n->on = on;
        return id;
    }
    static std::vector<cascade::source::NativeDeviceInfo> twoRadioScan() {
        return {{engine_api_test::kFakeRadioDriver, "Mock RTL-SDR (serial 00000001)", engine_api_test::kFakeRadioArgs},
                {engine_api_test::kFakeRadioDriver, "Mock RTL-SDR (serial 00000002)", "serial=00000002"}};
    }
    static void installTwoRadioScan() { Engine::testHooks_.nativeScan = &twoRadioScan; }
    static bool patchRunning(const Engine& e) { return e.patchRunning_; }
    static bool patchPageOpen(const Engine& e) { return e.patchPageOpen_; }
    static std::size_t patchRadiosOpen(const Engine& e) { return e.patchRadios_.size(); }
    static bool patchMainKept(const Engine& e) { return e.patchMainKeep_.valid; }
    static const void* patchRadioPtr(const Engine& e, std::uint32_t node) {
        const auto it = e.patchRadios_.find(node);
        return it == e.patchRadios_.end() ? nullptr : static_cast<const void*>(it->second.get());
    }
    static std::uint64_t patchBlocks(const Engine& e, std::uint32_t node) {
        const auto it = e.patchRadios_.find(node);
        return it == e.patchRadios_.end() ? 0u : it->second->blocksRead();
    }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
constexpr std::uint64_t kLocalGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

fs::path g_scratch;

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
    g_scratch = fs::temp_directory_path() / ("fox_keeps_running_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, g_scratch.string()); }
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

template <class F>
bool passUntil(Engine& eng, F done, int ms = 10000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        eng.controlPass();
        if (done()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}
void passes(Engine& eng, int n) {
    for (int i = 0; i < n; ++i) { eng.controlPass(); }
}

testing::Outcome pumped(Engine& eng, testing::Session& s, const FoxCommand& c) {
    testing::Outcome o;
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    o.submitStatus = n < 0 ? n : sr.status;
    if (o.submitStatus != FOXAPI_OK) { return o; }
    for (int pass = 0; pass < 20 && !o.landed; ++pass) {
        eng.controlPass();
        FoxCommandResult r[16];
        for (auto& x : r) { x.structSize = sizeof(x); }
        const int32_t got = api()->poll_results(s.raw(), r, 16);
        for (int32_t i = 0; i < got; ++i) {
            if (r[i].ticket == sr.ticket) {
                o.landed = true;
                o.result = r[i];
            }
        }
    }
    return o;
}

std::string fact(testing::Session& s, const char* name) {
    char buf[1024] = {};
    const int32_t n = api()->get_setting(s.raw(), (std::string("fact.") + name).c_str(), buf, sizeof(buf));
    return n >= 0 ? std::string(buf) : std::string("<absent>");
}

// THE WINDOW'S OWN WORDS: the view is showing (or not), and - when `keeps` - this window shows a running patch wherever the person is.
FoxCommand viewOp(bool shown, bool keeps) {
    FoxCommand c = testing::cmd(FOXAPP_OP_SET_PATCH_PAGE_OPEN, 0, shown ? 1 : 0);
    c.ival[1] = keeps ? 1 : 0;
    return c;
}
FoxCommand patchRun(bool on) { return testing::cmd(FOXAPI_OP_PATCH_RUN, 0, on ? 1 : 0); }
FoxCommand selectFake() { return testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, engine_api_test::kFakeRadioId); }

const std::string kKey = pc::makeDeviceKey(engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);

struct Direct {
    Engine eng;
    Direct() {
        engine_api_test::resetFakeRadioCounters();
        Access::installFakeRadio();
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
    }
};

bool radio1Open(testing::Session& s) { return (s.state().flags & FOXAPI_RX_DEVICE_OPEN) != 0u; }
bool patchRunningFlag(testing::Session& s) { return (s.state().flags & FOXAPI_RX_PATCH_RUNNING) != 0u; }

// The receiver is on the fake radio, a patch Radio part names that radio, the window (that keeps, or not) shows the patch view, START: the patch has taken the receiver's radio.
std::uint32_t startedPatch(Direct& d, testing::Session& s, bool keeps) {
    CHECK_EQ(pumped(d.eng, s, testing::cmd(FOXAPI_OP_SCAN_DEVICES)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] {
        for (int32_t i = 0; i < api()->read_list(s.raw(), FOXAPI_LIST_DEVICES, 0, nullptr); ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            (void)api()->read_list(s.raw(), FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it);
            if (std::string(it.detail) == engine_api_test::kFakeRadioId) { return true; }
        }
        return false;
    }));
    CHECK_EQ(pumped(d.eng, s, selectFake()).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return radio1Open(s); }));
    CHECK_EQ(pumped(d.eng, s, viewOp(true, keeps)).status(), FOXAPI_OK);
    const std::uint32_t part = Access::addPart(d.eng, kKey, true);
    CHECK_EQ(pumped(d.eng, s, patchRun(true)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return Access::patchRadiosOpen(d.eng) == 1u && Access::patchMainKept(d.eng); }));
    CHECK(patchRunningFlag(s));
    CHECK(!radio1Open(s));   // the receiver is on the signal generator while the patch has its radio
    return part;
}

// K1 + K2 + K3 ---------------------------------------------------------------------------------------------------------------------------------------------
void testLeavingTheViewKeepsThePatch() {
    std::printf("K1-K3: another page shown, the view back, STOP\n");
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    const std::uint32_t part = startedPatch(d, s, true);
    const void* const radio = Access::patchRadioPtr(d.eng, part);
    CHECK(radio != nullptr);
    CHECK_EQ(engine_api_test::fakeRadioOverlapPeak().load(), 1);
    const int opensBefore = engine_api_test::fakeRadioOpens().load();

    // K1: the person shows another page
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 5);
    CHECK(!Access::patchPageOpen(d.eng));
    CHECK(Access::patchRunning(d.eng));                            // RED today: the view closing stopped it
    CHECK(patchRunningFlag(s));
    CHECK(Access::patchRadioPtr(d.eng, part) == radio);            // the same open radio
    CHECK(Access::patchMainKept(d.eng));                           // and the receiver has not been handed it back
    CHECK(!radio1Open(s));
    const std::uint64_t b0 = Access::patchBlocks(d.eng, part);
    CHECK(passUntil(d.eng, [&] { return Access::patchBlocks(d.eng, part) > b0 + 5u; }));   // still reading
    CHECK_EQ(engine_api_test::fakeRadioOpens().load(), opensBefore);   // never opened again
    CHECK_EQ(engine_api_test::fakeRadioOverlapPeak().load(), 1);

    // K2: the view comes back
    CHECK_EQ(pumped(d.eng, s, viewOp(true, true)).status(), FOXAPI_OK);
    passes(d.eng, 5);
    CHECK(Access::patchRunning(d.eng));
    CHECK(Access::patchRadioPtr(d.eng, part) == radio);
    CHECK_EQ(engine_api_test::fakeRadioOpens().load(), opensBefore);

    // K3: STOP while another page is shown
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    CHECK(Access::patchRunning(d.eng));
    CHECK_EQ(pumped(d.eng, s, patchRun(false)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return Access::patchRadiosOpen(d.eng) == 0u && radio1Open(s) && !Access::patchMainKept(d.eng); }));
    CHECK(!Access::patchRunning(d.eng));
    CHECK(!patchRunningFlag(s));
    CHECK_EQ(engine_api_test::fakeRadioOverlapPeak().load(), 1);   // never two owners of the one radio
    CHECK_EQ(engine_api_test::fakeRadioLive().load(), 1);          // the receiver has it again, nobody else
}

// K4 -------------------------------------------------------------------------------------------------------------------------------------------------------
void testAWindowThatDoesNotSayKeepsTheOldRule() {
    std::printf("K4: a window that does not say: leaving the view stops the patch\n");
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    startedPatch(d, s, false);
    CHECK_EQ(pumped(d.eng, s, viewOp(false, false)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return !Access::patchRunning(d.eng) && Access::patchRadiosOpen(d.eng) == 0u && radio1Open(s); }));
    CHECK_EQ(engine_api_test::fakeRadioOverlapPeak().load(), 1);
}

// K5 -------------------------------------------------------------------------------------------------------------------------------------------------------
void testTheReceiverAsksForTheRadioThePatchHolds() {
    std::printf("K5: the receiver chooses the radio the running patch holds\n");
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    const std::uint32_t part = startedPatch(d, s, true);
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    const int opensBefore = engine_api_test::fakeRadioOpens().load();
    const testing::Outcome o = pumped(d.eng, s, selectFake());
    CHECK(o.landed);
    CHECK_EQ(o.result.status, static_cast<int32_t>(FOXAPI_BUSY));
    CHECK_EQ(static_cast<int>(o.result.applied[0]), cascade::core::refusal::kHolderPatchRunning);   // "the running patch", not "a part of a stopped patch"
    CHECK_EQ(static_cast<int>(o.result.applied[1]), static_cast<int>(part));
    passes(d.eng, 5);
    CHECK(Access::patchRunning(d.eng));                       // nothing was stopped by being refused
    CHECK_EQ(Access::patchRadiosOpen(d.eng), std::size_t{1});
    CHECK_EQ(engine_api_test::fakeRadioOpens().load(), opensBefore);   // and nothing was opened
    CHECK(fact(s, "status.sourceError").find("running patch") != std::string::npos);
    // the person says "stop the patch": the window sends the same STOP, and the receiver may then have the radio
    CHECK_EQ(pumped(d.eng, s, patchRun(false)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return radio1Open(s) && Access::patchRadiosOpen(d.eng) == 0u; }));
    CHECK_EQ(engine_api_test::fakeRadioOverlapPeak().load(), 1);
}

// K6 -------------------------------------------------------------------------------------------------------------------------------------------------------
void testListenWithAPatchRunning() {
    std::printf("K6: LISTEN needs the receiver's radio: with a patch running it says why and starts nothing\n");
    Direct d;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    startedPatch(d, s, true);
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    FoxCommand listen = testing::cmd(FOXAPP_OP_AIRBAND, 0, 1);
    listen.ival[1] = 0;
    (void)pumped(d.eng, s, listen);
    passes(d.eng, 5);
    CHECK(Access::patchRunning(d.eng));                          // RED today: LISTEN closed the view and stopped the patch
    CHECK_EQ(fact(s, "airband.listening"), std::string("0"));
    CHECK(fact(s, "airband.note").find("patch is running") != std::string::npos);
    CHECK_EQ(fact(s, "airband.pending"), std::string("0"));
}

// K7 -------------------------------------------------------------------------------------------------------------------------------------------------------
void testQuitWithThePatchRunning() {
    std::printf("K7: quit with the patch running and another page shown\n");
    {
        Direct d;
        testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
        CHECK(s.ok());
        startedPatch(d, s, true);
        CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
        passes(d.eng, 3);
        CHECK(Access::patchRunning(d.eng));
        CHECK_EQ(engine_api_test::fakeRadioLive().load(), 1);
    }   // the engine goes out of scope: the quit path
    CHECK_EQ(engine_api_test::fakeRadioLive().load(), 0);   // no radio left open
}

// K8 -------------------------------------------------------------------------------------------------------------------------------------------------------
void testTheReceiverAsksForAnotherRadioWhilePatchRuns() {
    std::printf("K8: the receiver chooses a radio no part names while the patch runs\n");
    Direct d;
    Access::installTwoRadioScan();
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kLocalGrants);
    CHECK(s.ok());
    const std::uint32_t part = startedPatch(d, s, true);
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    // the scan now lists the second radio too
    CHECK_EQ(pumped(d.eng, s, testing::cmd(FOXAPI_OP_SCAN_DEVICES)).status(), FOXAPI_OK);
    passes(d.eng, 20);
    const int opensBefore = engine_api_test::fakeRadioOpens().load();
    const testing::Outcome o = pumped(d.eng, s, testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, "rtlsdr:serial=00000002"));
    CHECK(o.landed);
    CHECK_EQ(o.result.status, static_cast<int32_t>(FOXAPI_BUSY));   // RED today: FOXAPI_OK, the radio opens and is taken away a pass later
    CHECK_EQ(static_cast<int>(o.result.applied[0]), cascade::core::refusal::kHolderPatchRunning);
    CHECK_EQ(static_cast<int>(o.result.applied[1]), static_cast<int>(part));
    passes(d.eng, 10);
    CHECK(Access::patchRunning(d.eng));
    CHECK(!radio1Open(s));
    CHECK_EQ(engine_api_test::fakeRadioOpens().load(), opensBefore);   // nothing was opened
    CHECK(fact(s, "status.sourceError").find("running patch") != std::string::npos);
    // After STOP the receiver is handed the radio the patch lent (not the one refused), and may then choose the other.
    CHECK_EQ(pumped(d.eng, s, patchRun(false)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return radio1Open(s) && Access::patchRadiosOpen(d.eng) == 0u && !Access::patchMainKept(d.eng); }));
    const testing::Outcome o2 = pumped(d.eng, s, testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, "rtlsdr:serial=00000002"));
    CHECK_EQ(o2.result.status, static_cast<int32_t>(FOXAPI_OK));
}

// K9 -------------------------------------------------------------------------------------------------------------------------------------------------------
std::string scheduleEntryFact(testing::Session& s, int id) { return fact(s, ("schedule.entry." + std::to_string(id)).c_str()); }

void testTimedRecordingWhilePatchHoldsRadio1() {
    std::printf("K9: a timed recording on radio 1 while the patch has radio 1\n");
    constexpr std::int64_t T0 = 1790000000;
    Direct d;
    constexpr std::uint64_t kAll = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_TRANSMIT | FOXAPI_GRANT_ADMIN | FOXAPI_GRANT_AUDIO | FOXAPI_GRANT_IQ;
    testing::Session s(api(), d.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAll);
    CHECK(s.ok());
    startedPatch(d, s, true);
    CHECK_EQ(pumped(d.eng, s, viewOp(false, true)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    CHECK(Access::patchMainKept(d.eng));
    // radio 1 is RUNNING (on the generator the patch left it): the person had it listening, and it is what a timed recording would find
    CHECK_EQ(pumped(d.eng, s, testing::cmd(FOXAPI_OP_RUN, 0, 1)).status(), FOXAPI_OK);
    passes(d.eng, 3);
    CHECK((s.state().flags & FOXAPI_RX_RUNNING) != 0u);
    // the schedule clock, then one entry due at T0 + 10 on radio 1 (recordAudio)
    FoxCommand clk = testing::cmd(FOXAPI_OP_SETTING_SET);
    std::snprintf(clk.text, sizeof(clk.text), "test.scheduleClock=%lld", static_cast<long long>(T0 * 1000));
    CHECK_EQ(pumped(d.eng, s, clk).status(), FOXAPI_OK);
    const std::string body = "{\"name\":\"test\",\"radio\":1,\"startUnix\":" + std::to_string(T0 + 10) + ",\"lengthS\":30,\"repeat\":\"once\",\"recordAudio\":true}";
    FoxCommand add{};
    add.structSize = sizeof(add);
    add.op = FOXAPP_OP_SCHEDULE_SET;
    add.ival[0] = 0;
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    CHECK(api()->submit_text(s.raw(), &add, body.data(), static_cast<uint32_t>(body.size()), &sr) >= 0);
    passes(d.eng, 5);
    FoxCommand due = testing::cmd(FOXAPI_OP_SETTING_SET);
    std::snprintf(due.text, sizeof(due.text), "test.scheduleClock=%lld", static_cast<long long>((T0 + 10) * 1000));
    CHECK_EQ(pumped(d.eng, s, due).status(), FOXAPI_OK);
    passes(d.eng, 10);
    const std::string e1 = scheduleEntryFact(s, 1);
    std::printf("K9 entry: %s\n", e1.c_str());
    CHECK(e1.find("\"state\":\"refused\"") != std::string::npos);   // RED today: "starting" - it records the signal generator
    CHECK(e1.find("patch") != std::string::npos);                     // and says why, in words
    CHECK_EQ(fact(s, "schedule.active"), std::string("0"));
    CHECK((s.state().flags & FOXAPI_RX_RECORDING_AUDIO) == 0u);
    CHECK(Access::patchRunning(d.eng));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_patch_keeps_running\n");
    isolate();
    testLeavingTheViewKeepsThePatch();
    testAWindowThatDoesNotSayKeepsTheOldRule();
    testTheReceiverAsksForTheRadioThePatchHolds();
    testListenWithAPatchRunning();
    testQuitWithThePatchRunning();
    testTheReceiverAsksForAnotherRadioWhilePatchRuns();
    testTimedRecordingWhilePatchHoldsRadio1();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_patch_keeps_running");
}
