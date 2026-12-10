// test_engine_plugin_pressure.cpp - THE "THIS COMPUTER IS SHORT" OFFER IN THE REAL ENGINE (lane TB1, 0.99.120; core/plugin_pressure.hpp is the policy, proved
// separately with a made-up clock; this is the wiring).
//
// THE OWNER'S ORDER (9 Dec 2026): the program never closes a plugin because processors are short; it tells the user, lists the running plugins nothing is using,
// and the USER decides. So what is held here, with real plugin modules (tests/fixture_fz1_plugin.cpp: fz1-iq-<x> is an I/Q decoder) in a real engine with a
// window attached and a stand-in for the load (Engine::testHooks_.pressureLoad):
//   A  short + three pins kept from an earlier run: the offer appears (fact.pluginPressure) with the three pre-ticked, and NOTHING is stopped;
//   B  "close these" with two of them and one id the offer does not hold: exactly the two stop (the stored STOP, startable again), the others do not;
//   C  "keep everything running": the offer goes, is not made again while the shortage goes on, and nothing stops;
//   D  the setting "do not offer": nothing is offered; and it is saved (pluginPressureOfferOff);
//   E  a pin made in THIS run is listed as in use (not pre-ticked) below the unused one;
//   F  not short: no offer; no window at all (a headless host): no offer;
//   G  an answer naming an offer that has gone (wrong serial): nothing changes.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "core/diag_log.hpp"
#include "core/plugin_pressure.hpp"
#include "core/plugin_ui.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/plugin_ui_port.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace cascade::gui {
struct AppWindowTestAccess {
    static void setPluginDir(std::string (*dir)()) { cascade::engine::Engine::testHooks_.pluginDir = dir; }
    static void setLoad(bool (*f)(cascade::core::PressureLoad&)) { cascade::engine::Engine::testHooks_.pressureLoad = f; }
    static void installWindow(cascade::engine::Engine& e, cascade::core::PluginUi& ui) {
        e.setPluginUiApplier([&ui](const cascade::core::PluginDirective& d) { ui.apply(d); });
    }
    static void removeWindow(cascade::engine::Engine& e) { e.setPluginUiApplier({}); }
    // The pins the settings file held at launch are not "made in this run": forget the ones the test's commands made.
    static void forgetSessionPins(cascade::engine::Engine& e) { e.pluginPinnedThisSession_.clear(); }
    static bool offerOffSaved(cascade::engine::Engine& e) {
        cascade::core::AppConfig cfg;
        e.fillConfig(cfg);
        return cfg.pluginPressureOfferOff;
    }
};
}  // namespace cascade::gui

namespace {

using Access = cascade::gui::AppWindowTestAccess;
using testing::cmd;
using testing::kAllGrants;
using Clock = std::chrono::steady_clock;

constexpr const char* kHooks = "testHooks=1;token=s3cret";

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

// The stand-in load: while g_short is set the dropped-stream counter rises at every reading.
std::atomic<bool> g_short{false};
std::uint64_t g_dropped = 0;
bool standInLoad(cascade::core::PressureLoad& out) {
    if (g_short.load()) { g_dropped += 100; }
    out.droppedTotal = g_dropped;
    out.busyWorkers = 0;
    out.processorsForDecoders = 8;
    return true;
}

struct World {
    static std::string hook;
    std::filesystem::path dir;
    explicit World(const std::vector<std::string>& names) {
        static int n = 0;
        dir = std::filesystem::temp_directory_path() / ("foxsdr_tb1_" + std::to_string(Clock::now().time_since_epoch().count()) + "_" + std::to_string(++n));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::filesystem::path src(FIXTURE_FZ1_PLUGIN);
        for (const std::string& name : names) {
            std::filesystem::copy_file(src, dir / (name + src.extension().string()), std::filesystem::copy_options::overwrite_existing, ec);
            CHECK(!ec);
        }
        hook = dir.string();
        Access::setPluginDir(&World::path);
        Access::setLoad(&standInLoad);
        g_short = false;
    }
    ~World() {
        Access::setPluginDir(nullptr);
        Access::setLoad(nullptr);
        g_short = false;
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
    static std::string path() { return hook; }
    static std::string file(const std::string& name) { return name + std::filesystem::path(FIXTURE_FZ1_PLUGIN).extension().string(); }
};
std::string World::hook;

struct Windowed {
    cascade::engine::Engine eng;
    cascade::core::PluginUi ui;
    bool window;
    explicit Windowed(bool withWindow = true) : ui(eng.pluginApiShared()), window(withWindow) {
        eng.configureApi(kHooks);
        if (window) { Access::installWindow(eng, ui); }
        eng.initialise();
        eng.controlPass();
    }
    ~Windowed() {
        if (window) { Access::removeWindow(eng); }
    }
};

void submit(cascade::engine::Engine& e, testing::Session& s, const FoxCommand& c, int32_t* status = nullptr) {
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    CHECK_EQ(n, 1);
    e.controlPass();
    e.controlPass();
    if (status != nullptr) {
        *status = sr.status;
        FoxCommandResult r[8];
        for (auto& x : r) { x.structSize = sizeof(x); }
        const int32_t got = api()->poll_results(s.raw(), r, 8);
        for (int32_t i = 0; i < got; ++i) {
            if (r[i].ticket == sr.ticket) { *status = r[i].status; }
        }
    }
}

// Passes for `ms`, a pass every 20 ms (the offer reads the load four times a second).
void passFor(cascade::engine::Engine& e, int ms) {
    const Clock::time_point end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
        e.controlPass();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

std::string fact(testing::Session& s, const char* key) {
    char buf[8192];
    const int32_t n = api()->get_setting(s.raw(), (std::string("fact.") + key).c_str(), buf, sizeof(buf));
    return n >= 0 ? std::string(buf) : std::string("<absent>");
}

cascade::core::WireOffer offerOf(testing::Session& s) {
    cascade::core::WireOffer o;
    const std::string t = fact(s, "pluginPressure");
    if (t == "<absent>" || !cascade::core::decodeOffer(t, o)) { o = cascade::core::WireOffer{}; }
    return o;
}

// PLUGINS value[3]: bits 0-1 how it runs (0 auto, 1 always, 2 stopped).
int runWord(testing::Session& s, const std::string& name) {
    const int32_t count = api()->read_list(s.raw(), FOXAPI_LIST_PLUGINS, 0, nullptr);
    for (int32_t i = 0; i < count; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        api()->read_list(s.raw(), FOXAPI_LIST_PLUGINS, static_cast<uint32_t>(i), &item);
        if (name == item.name) { return static_cast<int>(item.value[3]) & 3; }
    }
    return -1;
}

std::size_t logged(const std::string& needle) {
    std::size_t n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { ++n; }
    }
    return n;
}

const std::vector<std::string> kThree = {"fz1-iq-a", "fz1-iq-b", "fz1-iq-c"};

void pin(cascade::engine::Engine& e, testing::Session& s, const std::string& name) {
    submit(e, s, cmd(FOXAPP_OP_PLUGIN_RUN_MODE, 0, 1, World::file(name).c_str()));   // 1: ALWAYS
}

FoxCommand answer(int what, std::uint64_t serial, const std::string& ids) {
    FoxCommand c = cmd(FOXAPP_OP_PLUGIN_PRESSURE, 0, what, ids.empty() ? nullptr : ids.c_str());
    c.ival[1] = static_cast<std::int64_t>(serial);
    return c;
}

constexpr int kConfirmMs = 6500;   // the shortage is confirmed after 4 s; this is the margin

// A + B: the offer appears and changes nothing; the answer stops exactly what was named and offered.
void testOfferThenClose() {
    World world(kThree);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passFor(w.eng, 200);
    for (const std::string& n : kThree) { pin(w.eng, s, n); }
    Access::forgetSessionPins(w.eng);   // as if the pins had been in the settings file at launch
    CHECK(offerOf(s).items.empty());
    const std::size_t closedBefore = logged("closed at the user's request");
    g_short = true;
    passFor(w.eng, kConfirmMs);
    const cascade::core::WireOffer o = offerOf(s);
    std::printf("A: offer serial %llu with %zu rows\n", static_cast<unsigned long long>(o.serial), o.items.size());
    CHECK_EQ(o.items.size(), 3u);
    for (const auto& it : o.items) {
        CHECK(it.preTicked);                                       // pins from an earlier run, nothing using them: unused, pre-ticked
        CHECK(it.reason == cascade::core::UseReason::None);
        CHECK(it.pinnedEarlier);
    }
    for (const std::string& n : kThree) { CHECK_EQ(runWord(s, n), 1); }   // NOTHING CHANGES UNTIL A KEY IS PRESSED
    CHECK_EQ(logged("closed at the user's request") - closedBefore, 0u);
    CHECK(logged("nothing was closed") >= 1u);
    passFor(w.eng, 1500);
    for (const std::string& n : kThree) { CHECK_EQ(runWord(s, n), 1); }   // still nothing, however long the shortage lasts

    // G: an answer naming another offer does nothing.
    int32_t status = FOXAPI_OK;
    std::string ids;
    for (const auto& it : o.items) { ids += it.id + "\n"; }
    submit(w.eng, s, answer(1, o.serial + 7, ids), &status);
    CHECK_EQ(status, FOXAPI_NO_CHANGE);
    for (const std::string& n : kThree) { CHECK_EQ(runWord(s, n), 1); }

    // B: close two of them, and name one the offer does not hold.
    const std::string two = o.items[0].id + "\n" + o.items[1].id + "\nfz1-iq-zzz\n";
    submit(w.eng, s, answer(1, o.serial, two), &status);
    CHECK_EQ(status, FOXAPI_OK);
    int stopped = 0;
    int running = 0;
    for (const std::string& n : kThree) {
        const int rw = runWord(s, n);
        stopped += rw == 2 ? 1 : 0;
        running += rw == 1 ? 1 : 0;
    }
    CHECK_EQ(stopped, 2);
    CHECK_EQ(running, 1);
    CHECK_EQ(logged("closed at the user's request") - closedBefore, 2u);
    CHECK(offerOf(s).items.empty());   // the offer is gone
    passFor(w.eng, 1500);
    CHECK(offerOf(s).items.empty());   // and is not made again in the same shortage
    g_short = false;
}

// C: Keep everything running.
void testKeep() {
    World world(kThree);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passFor(w.eng, 200);
    for (const std::string& n : kThree) { pin(w.eng, s, n); }
    Access::forgetSessionPins(w.eng);
    g_short = true;
    passFor(w.eng, kConfirmMs);
    const cascade::core::WireOffer o = offerOf(s);
    CHECK_EQ(o.items.size(), 3u);
    int32_t status = FOXAPI_FAILED;
    submit(w.eng, s, answer(2, o.serial, ""), &status);
    CHECK_EQ(status, FOXAPI_OK);
    CHECK(offerOf(s).items.empty());
    passFor(w.eng, 3000);
    CHECK(offerOf(s).items.empty());   // not offered again for the same plugins, shortage or not
    for (const std::string& n : kThree) { CHECK_EQ(runWord(s, n), 1); }
    g_short = false;
}

// D: the one setting.
void testSetting() {
    World world(kThree);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passFor(w.eng, 200);
    CHECK_EQ(fact(s, "pluginPressureOff"), std::string("0"));
    int32_t status = FOXAPI_FAILED;
    submit(w.eng, s, answer(3, 0, ""), &status);
    CHECK_EQ(status, FOXAPI_OK);
    CHECK_EQ(fact(s, "pluginPressureOff"), std::string("1"));
    CHECK(Access::offerOffSaved(w.eng));   // saved: it is the user's choice, kept across a restart
    for (const std::string& n : kThree) { pin(w.eng, s, n); }
    Access::forgetSessionPins(w.eng);
    g_short = true;
    passFor(w.eng, kConfirmMs);
    CHECK(offerOf(s).items.empty());       // short, three unused pins, and the user asked not to be offered
    submit(w.eng, s, answer(4, 0, ""), &status);
    CHECK_EQ(status, FOXAPI_OK);
    CHECK(!Access::offerOffSaved(w.eng));
    g_short = false;
}

// E: a pin made in this run is in use, listed apart and not ticked.
void testPinThisRunIsInUse() {
    World world(kThree);
    Windowed w;
    testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
    CHECK(s.ok());
    passFor(w.eng, 200);
    pin(w.eng, s, "fz1-iq-a");
    pin(w.eng, s, "fz1-iq-b");
    Access::forgetSessionPins(w.eng);
    pin(w.eng, s, "fz1-iq-c");              // pressed in THIS run
    g_short = true;
    passFor(w.eng, kConfirmMs);
    const cascade::core::WireOffer o = offerOf(s);
    CHECK_EQ(o.items.size(), 3u);
    if (o.items.size() == 3u) {
        CHECK(o.items[0].preTicked && o.items[1].preTicked);   // the unused ones first...
        CHECK(!o.items[2].preTicked);                           // ...the one the user just pinned last, not ticked
        CHECK(o.items[2].reason == cascade::core::UseReason::Pinned);
    }
    g_short = false;
}

// F: not short, and no window.
void testNotShortAndNoWindow() {
    {
        World world(kThree);
        Windowed w;
        testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s.ok());
        passFor(w.eng, 200);
        for (const std::string& n : kThree) { pin(w.eng, s, n); }
        Access::forgetSessionPins(w.eng);
        passFor(w.eng, kConfirmMs);          // not short: the counter does not rise
        CHECK(offerOf(s).items.empty());
    }
    {
        World world(kThree);
        Windowed w(false);                   // a headless host: nobody to offer to
        testing::Session s(api(), w.eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s.ok());
        passFor(w.eng, 200);
        for (const std::string& n : kThree) { pin(w.eng, s, n); }
        Access::forgetSessionPins(w.eng);
        g_short = true;
        passFor(w.eng, kConfirmMs);
        CHECK(offerOf(s).items.empty());
        for (const std::string& n : kThree) { CHECK_EQ(runWord(s, n), 1); }
        g_short = false;
    }
}

}  // namespace

int main() {
    engine_api_test::hermetic("plugin_pressure");
    testOfferThenClose();
    testKeep();
    testSetting();
    testPinThisRunIsInUse();
    testNotShortAndNoWindow();
    return check::finish("test_engine_plugin_pressure");
}
