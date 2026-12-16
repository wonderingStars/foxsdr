// test_engine_api_open_slow_gain.cpp - THE ENGINE PASS NEVER WAITS FOR THE GAIN WRITES OF AN OPEN (0.99.122, lane DX3).
//
// THE FIELD (16 Dec 2026, the site's alert "new freeze - SoapySource::setGainDb"): the driver's open runs on a worker, but the gains that follow it (a Soapy
// radio's 30 dB in every stage, the person's remembered gains and automatic gain, and after a driver fault the gains they had) were written by the engine's
// pass when the worker answered, with no limit on how long the driver may take.
//
// This is the engine through its own passes, with a stand-in Soapy radio whose gain and automatic-gain writes take seconds:
//   G1  an ordinary open: no pass is held, the radio is primed, the writes arrive on another thread
//   G2  remembered manual and automatic gain are put back, in the order they always were
//   G3  the reopen after a driver fault puts the person's gains back without holding a pass
//   G4  a gain write that hangs shows the slow-radio notice, whose Cancel is taken at once; the late radio is thrown away
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/bias_tee_memory.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_api_test_env.hpp"
#include "foxsdr_api.h"

using Ms = std::chrono::milliseconds;

namespace {

const std::string kArgs = "serial=00000009";

std::atomic<int> g_slowMs{0};        // how long each gain or automatic-gain write takes
std::atomic<bool> g_release{false};  // ends the writes being waited out
std::atomic<int> g_inside{0};        // writes inside the radio now
std::atomic<bool> g_destroyedUnderAWrite{false};  // a radio was destroyed with a write still inside it
std::atomic<int> g_radiosDestroyed{0};
std::mutex g_writesMutex;
std::vector<std::pair<std::string, std::thread::id>> g_writes;

void slowWrite(const std::string& what) {
    {
        std::lock_guard<std::mutex> lk(g_writesMutex);
        g_writes.emplace_back(what, std::this_thread::get_id());
    }
    const auto until = std::chrono::steady_clock::now() + Ms(g_slowMs.load());
    ++g_inside;
    while (!g_release.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(Ms(1)); }
    --g_inside;
}

class SlowGainRadio : public engine_api_test::FakeRadio {
public:
    explicit SlowGainRadio(const std::string& kind) : FakeRadio(kind) {}
    ~SlowGainRadio() override {
        if (g_inside.load() > 0) { g_destroyedUnderAWrite = true; }
        ++g_radiosDestroyed;
    }
    bool setGainDb(const std::string& name, double db) override {
        char buf[64];
        std::snprintf(buf, sizeof buf, "gain %.1f", db);
        slowWrite(buf);
        if (g_destroyedUnderAWrite.load()) { return true; }   // (nothing of this object may be touched: it is gone)
        return FakeRadio::setGainDb(name, db);
    }
    bool setAutoGain(bool on) override {
        slowWrite(on ? "agc 1" : "agc 0");
        return FakeRadio::setAutoGain(on);
    }
};

std::unique_ptr<cascade::source::DeviceSource> makeRadio(const std::string& kind) { return std::make_unique<SlowGainRadio>(kind); }

std::vector<std::string> writes() {
    std::lock_guard<std::mutex> lk(g_writesMutex);
    std::vector<std::string> out;
    for (const auto& w : g_writes) { out.push_back(w.first); }
    return out;
}
// True when there was at least one write and none arrived on the calling thread (which is the one that runs the passes).
bool allWritesElsewhere() {
    std::lock_guard<std::mutex> lk(g_writesMutex);
    for (const auto& w : g_writes) {
        if (w.second == std::this_thread::get_id()) { return false; }
    }
    return !g_writes.empty();
}
void forgetWrites() {
    std::lock_guard<std::mutex> lk(g_writesMutex);
    g_writes.clear();
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installRadio() {
        Engine::testHooks_.makeDevice = &makeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static void chooseSoapy(Engine& e) {
        e.soapyDevices_.clear();
        e.soapyDevices_.push_back({"Mock Soapy radio", kArgs});
        e.selectSource(e.soapyRowBase());
    }
    // The slow-radio notice over an open: its limit for this test, the notice's number (0: not shown), and its Cancel button.
    static void openLimit(int ms) { Engine::testHooks_.openSlowLimitMs = ms; }
    static std::uint64_t noticeSerial(Engine& e) { return e.slowSerialOf(0); }
    static bool cancelNotice(Engine& e) { return e.radioSlowChoice(FOXAPP_RADIO_SLOW_CANCEL, e.slowSerialOf(0)) == FOXAPI_OK; }
    static void reopenAfterFault(Engine& e) { e.reopenAfterDriverFault(); }
    static bool opening(Engine& e) { return e.receivers_[0]->deviceOpenPending_; }
    static bool deviceOpen(Engine& e) { return e.receivers_[0]->device_ != nullptr; }
    static double radioGain(Engine& e) { return e.receivers_[0]->device_->gainDb("TUNER"); }
    static bool radioAgc(Engine& e) { return e.receivers_[0]->device_->autoGain(); }
    static double shownGain(Engine& e) { return e.receivers_[0]->deviceGainsDb_.empty() ? -1.0 : e.receivers_[0]->deviceGainsDb_[0]; }
    static bool shownAgc(Engine& e) { return e.receivers_[0]->deviceAgc_; }
    // The person's hand on the gain slider (the SET_GAIN command).
    static bool setGain(Engine& e, double db) {
        const cascade::core::cmd::QueuedCommand q = cascade::core::cmd::makeText(FOXAPI_OP_SET_GAIN, "TUNER", 0, 0, db);
        return e.applyCommand(q.c, q.longText).status == FOXAPI_OK;
    }
    static std::string sourceKind(Engine& e) { return e.receivers_[0]->sourceKind_; }
    static void remember(Engine& e, double db, bool agc) {
        const std::string key = cascade::core::biasTeeRadioKey("soapy", kArgs);
        e.manualGainMemory_[key] = {{"TUNER", db}};
        e.autoGainMemory_[key] = agc;
    }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";

// No pass waits for a radio longer than the radio lane's 250 ms budget; a write here takes 3 s, so a pass that waited for one is far past this.
constexpr long long kPassBoundMs = 1000;
constexpr int kSlowMs = 3000;

struct Rig {
    cascade::engine::Engine eng;
    long long longestPassMs = 0;
    Rig() {
        g_slowMs = 0;
        g_release = false;
        forgetWrites();
        Access::installRadio();
        eng.configureApi(kHooks);
        eng.initialise();
        for (int i = 0; i < 3; ++i) { pass(); }
    }
    ~Rig() {
        g_release = true;   // nothing may still be inside a radio when the engine goes
        for (int i = 0; i < 2000 && (g_inside.load() > 0 || Access::opening(eng)); ++i) {
            pass();
            std::this_thread::sleep_for(Ms(5));
        }
    }
    long long pass() {
        const auto t0 = std::chrono::steady_clock::now();
        eng.controlPass();
        const long long ms = std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
        if (ms > longestPassMs) { longestPassMs = ms; }
        return ms;
    }
    bool untilOpen() {
        const auto t0 = std::chrono::steady_clock::now();
        while (Access::opening(eng) || !Access::deviceOpen(eng)) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(40)) { return false; }
            pass();
            std::this_thread::sleep_for(Ms(5));
        }
        for (int i = 0; i < 3; ++i) { pass(); }
        return true;
    }
    bool open() {
        Access::chooseSoapy(eng);
        longestPassMs = 0;
        return untilOpen();
    }
};

void testAnOrdinaryOpen() {
    std::printf("  G1 an open whose gain writes take %d ms\n", kSlowMs);
    Rig r;
    g_slowMs = kSlowMs;
    const bool opened = r.open();
    CHECK(opened);
    std::printf("     longest pass %lld ms\n", r.longestPassMs);
    CHECK(r.longestPassMs < kPassBoundMs);
    CHECK(allWritesElsewhere());
    CHECK(writes() == (std::vector<std::string>{"agc 0", "gain 30.0"}));
    if (opened) {
        CHECK(Access::radioGain(r.eng) == 30.0);
        CHECK(Access::shownGain(r.eng) == 30.0);
        CHECK(!Access::shownAgc(r.eng));
    }
}

void testWhatIsRememberedComesBack() {
    std::printf("  G2 remembered manual and automatic gain, slow writes\n");
    Rig r;
    Access::remember(r.eng, 44.0, true);
    g_slowMs = 1500;
    const bool opened = r.open();
    CHECK(opened);
    std::printf("     longest pass %lld ms\n", r.longestPassMs);
    CHECK(r.longestPassMs < kPassBoundMs);
    CHECK(allWritesElsewhere());
    CHECK(writes() == (std::vector<std::string>{"agc 0", "gain 30.0", "gain 44.0", "agc 1"}));
    if (opened) {
        CHECK(Access::radioGain(r.eng) == 44.0);
        CHECK(Access::shownGain(r.eng) == 44.0);
        CHECK(Access::radioAgc(r.eng));
        CHECK(Access::shownAgc(r.eng));
    }
}

void testReopenAfterADriverFault() {
    std::printf("  G3 the reopen after a driver fault, slow writes\n");
    Rig r;
    CHECK(r.open());
    CHECK(Access::setGain(r.eng, 12.0));
    for (int i = 0; i < 200 && Access::shownGain(r.eng) != 12.0; ++i) {
        r.pass();
        std::this_thread::sleep_for(Ms(5));
    }
    CHECK(Access::radioGain(r.eng) == 12.0);
    forgetWrites();
    g_slowMs = kSlowMs;
    Access::reopenAfterFault(r.eng);
    r.longestPassMs = 0;
    const bool opened = r.untilOpen();
    CHECK(opened);
    std::printf("     longest pass %lld ms\n", r.longestPassMs);
    CHECK(r.longestPassMs < kPassBoundMs);
    CHECK(allWritesElsewhere());
    if (opened) {
        CHECK(Access::radioGain(r.eng) == 12.0);
        CHECK(Access::shownGain(r.eng) == 12.0);
    }
}

void testCancelOfAGainWriteThatHangs() {
    std::printf("  G4 the slow-radio notice over a gain write that hangs, and its Cancel\n");
    Access::openLimit(300);
    Rig r;
    g_slowMs = 20000;
    Access::chooseSoapy(r.eng);
    for (int i = 0; i < 1000 && (g_inside.load() == 0 || Access::noticeSerial(r.eng) == 0); ++i) {
        r.pass();
        std::this_thread::sleep_for(Ms(5));
    }
    CHECK(g_inside.load() > 0);   // (still held: the passes above came back while the radio had the write)
    CHECK(Access::noticeSerial(r.eng) != 0);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(Access::cancelNotice(r.eng));
    for (int i = 0; i < 3; ++i) { r.pass(); }
    CHECK(std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count() < kPassBoundMs);
    CHECK(!Access::opening(r.eng));
    g_release = true;
    for (int i = 0; i < 200; ++i) {
        r.pass();
        std::this_thread::sleep_for(Ms(5));
    }
    CHECK(!Access::deviceOpen(r.eng));
    CHECK(Access::sourceKind(r.eng) == "siggen");
    Access::openLimit(0);
}

void testEngineEndsWithAWriteInsideTheRadio() {
    std::printf("  G5 an engine that is destroyed while a gain write is inside the radio\n");
    g_slowMs = 0;
    g_release = false;
    g_destroyedUnderAWrite = false;
    forgetWrites();
    int destroyedBefore = 0;
    {
        cascade::engine::Engine eng;   // not a Rig: nothing here waits for the radio before the engine goes
        Access::installRadio();
        eng.configureApi(kHooks);
        eng.initialise();
        Access::chooseSoapy(eng);
        for (int i = 0; i < 4000 && (Access::opening(eng) || !Access::deviceOpen(eng)); ++i) {
            eng.controlPass();
            std::this_thread::sleep_for(Ms(5));
        }
        CHECK(Access::deviceOpen(eng));
        g_slowMs = 20000;
        CHECK(Access::setGain(eng, 12.0));
        for (int i = 0; i < 1000 && g_inside.load() == 0; ++i) { std::this_thread::sleep_for(Ms(5)); }
        CHECK(g_inside.load() > 0);
        destroyedBefore = g_radiosDestroyed.load();
    }
    CHECK(!g_destroyedUnderAWrite.load());
    CHECK(g_radiosDestroyed.load() == destroyedBefore);   // (still alive: the write holds it)
    g_release = true;
    for (int i = 0; i < 1000 && g_radiosDestroyed.load() == destroyedBefore; ++i) { std::this_thread::sleep_for(Ms(5)); }
    CHECK(g_radiosDestroyed.load() == destroyedBefore + 1);   // and released once the write came back
}

}  // namespace

int main() {
    engine_api_test::hermetic("open_slow_gain");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testAnOrdinaryOpen();
    testWhatIsRememberedComesBack();
    testReopenAfterADriverFault();
    testCancelOfAGainWriteThatHangs();
    testEngineEndsWithAWriteInsideTheRadio();
    return check::finish("test_engine_api_open_slow_gain");
}
