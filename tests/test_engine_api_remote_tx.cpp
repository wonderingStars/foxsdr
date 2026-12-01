// test_engine_api_remote_tx.cpp - NO OUTSIDE PROGRAM CAN CHANGE WHAT, WHERE OR WHETHER FOXSDR TRANSMITS (lane E20B, 2026-12-01).
//
// THE GAP THIS HOLDS SHUT: lane E20 closed the MCP server's reach into transmit and proved it real; the same gap was open to the WebSocket program interface, the
// rtl_tcp server, CAT, TCI, a plugin holding the tune grant and the rest. With SPLIT off (the default) the transmitter follows the receiver's dial until key-down,
// so each could choose the frequency of the next transmission. None could key.
//
// THE RULE (core/tx_program_guard.hpp): while anything of transmit is open or armed, a change that arrives from outside the person at the window is refused in
// the route's own terms and nothing changes. The person at the window, and a remote session that holds transmit consent, are as they were.
//
//   A  the sweep (remote_tx_sweep.hpp) in every transmit state but the plugin's two (those are in test_engine_api_txplugin, which has the module)
//   B  closed again, every route tunes again (the sweep proves nothing if nothing could ever change)
//   C  a request accepted while transmit was closed and applied after it opened is refused where it is applied
//   D  the transmit operator's own consented sessions are as they were
//   E  a frequency an outside program set within the last minute before transmit opened is named (fact.tx.outside.hz / .by); nothing else is
//   F  a route that cannot tell whether transmit is open refuses
//   G  the list of routes is pinned against the source
//   H  a scan an outside program started while transmit was closed ends when transmit opens (it would go on choosing the frequency with no request to refuse)
//
// THE RADIOS ARE STAND-INS (a ledger transmit radio, a fake receive radio): nothing here keys a real transmitter or opens any device.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "remote_tx_sweep.hpp"   // first: it brings in the sockets, which have to come before windows.h

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <thread>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine/s4b_servers.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "source/tx_sink.hpp"

namespace fs = std::filesystem;
using cascade::engine::Engine;
using testing::cmd;
using testing::kAllGrants;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
bool sameHz(double a, double b) { return std::fabs(a - b) < 1.0; }

constexpr double kDialHz = 145.5e6;

// A transmit radio that takes any frequency in its range and counts what it is asked.
class LedgerRadio final : public cascade::source::IqSink {
public:
    bool start() override { ++starts; running_ = true; return true; }
    void stop() override { running_ = false; }
    void finish() override { stop(); }
    bool running() const override { return running_.load(); }
    double sampleRateHz() const override { return 480000.0; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return hz_.load(); }
    bool setCenterFrequencyHz(double hz) override { ++retunes; hz_.store(hz); return true; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 1000.0; hi = 7.2e9; return true; }
    bool sampleRateRangeHz(double& lo, double& hi) const override { lo = 2.083e6; hi = 61.44e6; return true; }
    bool gainRangeDb(double& lo, double& hi) const override { lo = -89.75; hi = 0.0; return true; }
    double gainDb() const override { return gain_.load(); }
    bool setGainDb(double g) override { gain_.store(g); return true; }
    std::size_t write(const std::complex<float>*, std::size_t n) override { return running_.load() ? n : 0; }
    bool faulted() const override { return false; }
    const char* name() const override { return "ledger transmit radio"; }
    const char* lastError() const override { return ""; }

    std::atomic<int> starts{0};
    std::atomic<int> retunes{0};

private:
    std::atomic<bool> running_{false};
    std::atomic<double> hz_{100.0e6};
    std::atomic<double> gain_{-89.75};
};

LedgerRadio* g_radio = nullptr;
std::unique_ptr<cascade::source::IqSink> makeRadio() {
    auto r = std::make_unique<LedgerRadio>();
    g_radio = r.get();
    return r;
}
std::atomic<bool> g_connectRelease{false};
// A network radio's connect that does not come back until the test says so.
std::unique_ptr<cascade::source::IqSink> slowConnect(const std::string&, std::string&) {
    for (int i = 0; i < 12000 && !g_connectRelease.load(); ++i) { sleepMs(10); }
    return makeRadio();
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void installFakeRadio() {
        Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static void useFolder(Engine& e, const std::string& path) { e.wireCFolderForTest_ = path; }
    // THE PLUGIN STORE IS POINTED AT A CLOSED LOCAL PORT: the sweep sends "fetch the store's catalogue" (a command the web page's profile holds), and with the
    // guard out (a failing-first or break-it run) the engine would otherwise download the real public catalogue and cache it beside the test programs.
    static void useDeadStore(Engine& e) { e.pluginCatalogueUrl_ = "http://127.0.0.1:9/index.json"; }
    static void useRadio(Engine& e) { e.txSinkForTest_ = &makeRadio; }
    static void useSlowConnect(Engine& e) { e.txOpenForTest_ = &slowConnect; }
    static bool pending(Engine& e) { return e.txOpenPending_; }
    static bool haveSink(Engine& e) { return e.transmitter_.haveSink(); }
    static cascade::core::Transmitter& tx(Engine& e) { return e.transmitter_; }
    static std::string args(Engine& e) { return e.transmitArgs_; }
    static std::size_t slot(Engine& e) { return e.transmitRadioSlot(); }
    static bool pageOpen(Engine& e) { return e.transmitOpen_; }
    static bool armed(Engine& e) { return e.txArming_.armed(); }
    static cascade::source::DeviceSource* device(Engine& e) { return e.rx().device_; }
    static std::string sourceKind(Engine& e) { return e.rx().sourceKind_; }
    static std::string rxArgs(Engine& e) { return e.rx().deviceArgs_; }
    static std::size_t tuneGrants(Engine& e) { return e.pluginTuneAllowed_.size(); }
    static cascade::engine::wirec::State& wirec(Engine& e) { return e.wireC(); }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    std::function<void(int)> alsoEachPass;   // keeps another session answering, or a key held (the argument counts the passes)
    int passes_ = 0;
    std::unique_ptr<remote_sweep::Routes> routes;

    explicit Rig(bool withRoutes = true) {
        const fs::path folder = fs::temp_directory_path() / ("foxsdr_remotetx_" + std::to_string(remote_sweep::freeTcpPort()));
        fs::create_directories(folder);
        Access::useFolder(eng, folder.string());
        g_radio = nullptr;
        eng.configureApi("testHooks=1;token=s3cret;servers=1");
        eng.initialise();
        eng.controlPass();
        Access::useDeadStore(eng);
        Access::useRadio(eng);
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s->ok());
        pass(2);
        // the receive radio: a fake one with a gain stage and rates, so a change of any of them would show (scanned first, as every engine test opens it)
        CHECK_EQ(status(cmd(FOXAPI_OP_SCAN_DEVICES)), FOXAPI_OK);
        for (int i = 0; i < 600; ++i) {
            bool listed = false;
            const std::int32_t n = api()->read_list(s->raw(), FOXAPI_LIST_DEVICES, 0, nullptr);
            for (std::int32_t k = 0; k < n && !listed; ++k) {
                FoxListItem item{};
                item.structSize = sizeof(item);
                (void)api()->read_list(s->raw(), FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(k), &item);
                listed = std::string(item.detail) == engine_api_test::kFakeRadioId;
            }
            if (listed) { break; }
            pass();
        }
        CHECK_EQ(status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, engine_api_test::kFakeRadioId)), FOXAPI_OK);
        for (int i = 0; i < 600 && Access::sourceKind(eng) != engine_api_test::kFakeRadioDriver; ++i) { pass(); }
        CHECK(Access::sourceKind(eng) == engine_api_test::kFakeRadioDriver && Access::device(eng) != nullptr);
        CHECK_EQ(status(cmd(FOXAPI_OP_SET_FREQUENCY, kDialHz)), FOXAPI_OK);   // the DIAL
        (void)run(cmd(FOXAPI_OP_RUN, 0, 1));
        pass(30);
        CHECK(sameHz(dial(), kDialHz));
        if (withRoutes) {
            routes = std::make_unique<remote_sweep::Routes>(host());
            routes->setUp();
            CHECK(sameHz(dial(), kDialHz));
        }
    }
    ~Rig() {
        alsoEachPass = {};
        routes.reset();
    }

    remote_sweep::Host host() {
        remote_sweep::Host h;
        h.eng = &eng;
        h.plugins = eng.pluginApiShared().get();
        h.wirec = &Access::wirec(eng);
        h.pass = [this] { pass(); };
        h.local = [this](const FoxCommand& c) { return status(c); };
        h.fact = [this](const std::string& k) { return fact(k); };
        h.picture = [this] { return picture(); };
        h.serversIdle = [this] {
            (void)eng.servers().waitIdle(std::chrono::seconds(30));
            pass(4);
        };
        h.handoffRelease = [this](const std::string& key) {
            const std::string answer = eng.handoffReleaseForTest(key);
            // (the premise, said when it does not hold: the radio asked for has to be the one open here)
            if (answer == "notheld") { std::printf("    (open here: kind '%s' address '%s')\n", Access::sourceKind(eng).c_str(), Access::rxArgs(eng).c_str()); }
            return answer;
        };
        return h;
    }

    void pass(int n = 1) {
        for (int i = 0; i < n; ++i) {
            s->beat();
            if (alsoEachPass) { alsoEachPass(passes_); }
            ++passes_;
            eng.controlPass();
            sleepMs(3);
        }
    }
    testing::Outcome run(const FoxCommand& c, testing::Session* as = nullptr) {
        testing::Session& who = as != nullptr ? *as : *s;
        testing::Outcome o;
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(who.raw(), &c, 1, &sr);
        o.submitStatus = n < 0 ? n : sr.status;
        if (o.submitStatus != FOXAPI_OK) { return o; }
        for (int i = 0; i < 400 && !o.landed; ++i) {
            pass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(who.raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    o.landed = true;
                    o.result = r[k];
                }
            }
        }
        return o;
    }
    std::int32_t status(const FoxCommand& c) {
        const testing::Outcome o = run(c);
        if (o.submitStatus != FOXAPI_OK) { return o.submitStatus; }
        return o.landed ? o.result.status : -9999;
    }
    std::string fact(const std::string& key) {
        char buf[16384];
        const int32_t n = api()->get_setting(s->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string();
    }
    double dial() { return s->state().tunedHz; }
    bool keyed() { return (s->state().flags & FOXAPI_RX_TX_KEYED) != 0u; }
    void openRadio() {
        CHECK_EQ(status(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")), FOXAPI_OK);
        pass(4);
        CHECK(Access::haveSink(eng) && g_radio != nullptr);
    }
    // EVERYTHING about the transmitter and the receiver, in one line. Doubles are written in hexadecimal: bit for bit.
    std::string picture() {
        const FoxReceiverState st = s->state();
        cascade::core::Transmitter& t = Access::tx(eng);
        const bool sink = Access::haveSink(eng);
        cascade::source::DeviceSource* d = Access::device(eng);
        char b[1800];
        std::snprintf(b, sizeof(b),
                      "page=%d pending=%d sink=%p args=%s slot=%zu | radio hz=%a gain=%a starts=%d retunes=%d | tx hz=%a mode=%d input=%d power=%a tone=%a transmitting=%d "
                      "held=%d ptt=%d latch=%d remote=%d plugin=%d armed=%d | state hz=%a split=%a mode=%u input=%u power=%a tone=%a txflags=%08x keyflags=%08x | "
                      "rx dial=%a centre=%a offset=%a mode=%u bw=%a sql=%a rate=%a running=%d scan=%u source=%s name=%s rxgain=%a agc=%d grants=%zu",
                      Access::pageOpen(eng) ? 1 : 0, Access::pending(eng) ? 1 : 0, static_cast<const void*>(sink ? t.sink() : nullptr), Access::args(eng).c_str(),
                      Access::slot(eng), sink ? g_radio->centerFrequencyHz() : 0.0, sink ? g_radio->gainDb() : 0.0, sink ? g_radio->starts.load() : 0,
                      sink ? g_radio->retunes.load() : 0, t.frequencyHz(), static_cast<int>(t.mode()), static_cast<int>(t.input()), t.powerDb(), t.toneHz(),
                      t.transmitting() ? 1 : 0, t.frequencyHeld() ? 1 : 0, t.pttHeld() ? 1 : 0, t.latched() ? 1 : 0, t.remoteKeyed() ? 1 : 0, t.pluginKeyed() ? 1 : 0,
                      Access::armed(eng) ? 1 : 0, st.txFrequencyHz, st.txSplitHz, static_cast<unsigned>(st.txMode), static_cast<unsigned>(st.txInput), st.txPowerDb,
                      st.txToneHz, static_cast<unsigned>(st.txFlags),
                      static_cast<unsigned>(st.flags & (FOXAPI_RX_TX_AVAILABLE | FOXAPI_RX_TX_KEYED | FOXAPI_RX_TX_LATCHED | FOXAPI_RX_TX_REMOTE_ARMED)),
                      st.tunedHz, st.centreHz, st.vfoOffsetHz, static_cast<unsigned>(st.demodMode), st.bandwidthHz, st.squelchDb, st.sampleRateHz,
                      (st.flags & FOXAPI_RX_RUNNING) != 0u ? 1 : 0, static_cast<unsigned>(st.scannerState), Access::sourceKind(eng).c_str(), st.deviceName,
                      d != nullptr ? d->gainDb("TUNER") : -1.0, d != nullptr && d->autoGain() ? 1 : 0, Access::tuneGrants(eng));
        return b;
    }
};

// ---- A: the sweep in every state ------------------------------------------------------------------------------------------------------
void testPageOnly() {
    std::printf("  A: the TRANSMIT page open, no radio\n");
    Rig r;
    CHECK_EQ(r.status(cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 1)), FOXAPI_OK);
    CHECK(Access::pageOpen(r.eng));
    r.routes->sweep("the TRANSMIT page open, no radio", false);
}

void testConsentOnly() {
    std::printf("  A: remote transmit allowed, no radio\n");
    Rig r;
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.routes->sweep("remote transmit allowed, no radio", true);
}

void testOpening() {
    std::printf("  A: a transmit radio still opening\n");
    g_connectRelease = false;
    {
        Rig r;
        Access::useSlowConnect(r.eng);
        (void)r.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "ip:192.0.2.77"));   // a documentation address: nothing is dialled, the connect is the fake
        CHECK(Access::pending(r.eng));
        r.routes->sweep("a transmit radio still opening", false);
        CHECK(Access::pending(r.eng));   // (the premise held to the end)
        g_connectRelease = true;
        for (int i = 0; i < 200 && Access::pending(r.eng); ++i) { r.pass(2); }
    }
}

void testOpenIdle() {
    std::printf("  A: a transmit radio open, not keyed\n");
    Rig r;
    r.openRadio();
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));   // the premise: SPLIT off, the transmitter is on the dial
    r.routes->sweep("a transmit radio open, SPLIT off, not keyed", false);
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, 146.1e6, 1)), FOXAPI_OK);
    r.routes->sweep("a transmit radio open, SPLIT on, not keyed", false);
}

void testLatchKeyed() {
    std::printf("  A: keyed by the local LATCH\n");
    Rig r;
    r.openRadio();
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 1)), FOXAPI_OK);
    r.pass(6);
    CHECK(r.keyed() && Access::tx(r.eng).transmitting());
    r.routes->sweep("keyed by the local LATCH", false);
    CHECK(r.keyed());   // still: the sweep neither keyed nor unkeyed
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
}

// A held PTT is re-asserted as an interface does it, every few passes.
void holdPtt(testing::Session& who) {
    const FoxCommand down = cmd(FOXAPI_OP_TX_PTT, 0, 1);
    (void)api()->submit(who.raw(), &down, 1, nullptr);
    FoxCommandResult res[16];
    for (auto& x : res) { x.structSize = sizeof(x); }
    (void)api()->poll_results(who.raw(), res, 16);
}

void testLocalPttKeyed() {
    std::printf("  A: keyed by the local PTT\n");
    Rig r;
    r.openRadio();
    r.alsoEachPass = [&r](int n) {
        if (n % 5 == 0) { holdPtt(*r.s); }
    };
    r.pass(20);
    CHECK(r.keyed() && Access::tx(r.eng).transmitting());
    r.routes->sweep("keyed by the local PTT", false);
    CHECK(r.keyed());
    r.alsoEachPass = {};
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
}

void testRemotePttKeyed() {
    std::printf("  A: keyed by a remote session's PTT\n");
    Rig r;
    testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
    CHECK(remote.ok());
    r.openRadio();
    r.alsoEachPass = [&remote](int) { remote.beat(); };
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.alsoEachPass = [&remote](int n) {
        remote.beat();
        if (n % 5 == 0) { holdPtt(remote); }
    };
    r.pass(20);
    CHECK(r.keyed() && Access::tx(r.eng).remoteKeyed());
    // another remote operator holds the key, so the web remote is not the transmit operator here and is swept too
    r.routes->sweep("keyed by a remote session's PTT", false);
    CHECK(r.keyed());
    r.alsoEachPass = {};
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0), &remote);
}

void testWebPttKeyed() {
    std::printf("  A: keyed by the web remote's PTT\n");
    Rig r;
    r.openRadio();
    r.alsoEachPass = [&r](int) { r.routes->web().beat(); };
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.alsoEachPass = [&r](int n) {
        r.routes->web().beat();
        if (n % 5 == 0) {
            cascade::net::ControlRequest press;
            press.transmitPtt = true;
            (void)r.routes->web().pushPolled(press);
            (void)r.routes->web().take();
        }
    };
    r.pass(30);
    CHECK(r.keyed() && Access::tx(r.eng).remoteKeyed());
    r.routes->sweep("keyed by the web remote's PTT", true);
    CHECK(r.keyed());
    r.alsoEachPass = {};
}

// The dial moves to `hz` within a few seconds of passes.
bool dialReaches(Rig& r, double hz) {
    return r.routes->until([&] { return sameHz(r.dial(), hz); }, 4000);
}
void closeTransmit(Rig& r) {
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_CLOSE)), FOXAPI_OK);
    r.routes->passes(30);
}
void handTunes(Rig& r, double hz) {
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, hz)), FOXAPI_OK);
    CHECK(dialReaches(r, hz));
}

// ---- B and E: closed, every route tunes; and what it tuned is named when transmit opens soon after -------------------------------------------
void testTuneAndName() {
    std::printf("  B/E: transmit closed, every route tunes; the TRANSMIT page is then told who set the frequency\n");
    Rig r;
    double next = 430.0e6;
    for (const auto& route : remote_sweep::Routes::tuningRoutes()) {
        handTunes(r, kDialHz);
        r.routes->drainClients();
        next += 1.0e6;
        r.routes->deliver(route.first, next);
        const bool moved = dialReaches(r, next);
        if (!moved) { std::printf("    FAIL transmit closed, %s did not tune: dial %.0f, wanted %.0f\n", route.first.c_str(), r.dial(), next); }
        CHECK(moved);
        r.routes->passes(8);
        CHECK(r.fact("tx.outside.hz").empty() && r.fact("tx.assistant.hz").empty());   // nothing of transmit is open: nothing to say
        r.openRadio();
        r.routes->passes(6);
        const std::string want = std::to_string(static_cast<long long>(next));
        const bool named = r.fact("tx.outside.hz") == want && r.fact("tx.outside.by") == route.second;
        if (!named) {
            std::printf("    FAIL %s: not named when transmit opened (hz '%s' by '%s')\n", route.first.c_str(), r.fact("tx.outside.hz").c_str(), r.fact("tx.outside.by").c_str());
        }
        CHECK(named);
        CHECK(r.fact("tx.assistant.hz").empty());   // not the assistant's
        CHECK(sameHz(g_radio->centerFrequencyHz(), next));
        closeTransmit(r);
        CHECK(r.fact("tx.outside.hz").empty() && r.fact("tx.outside.by").empty());
    }
    // the CAT link following a rig
    handTunes(r, kDialHz);
    r.routes->followRigTo(441.0e6, '4');
    CHECK(dialReaches(r, 441.0e6));
    r.routes->passes(8);
    r.openRadio();
    r.routes->passes(6);
    CHECK(r.fact("tx.outside.hz") == "441000000" && r.fact("tx.outside.by") == "CAT");
    closeTransmit(r);
    r.routes->linkBackToEmulating();
    // the hand tunes after a program, even to the very same frequency: it is the hand's now
    handTunes(r, kDialHz);
    r.routes->deliver("rigctl", 442.0e6);
    CHECK(dialReaches(r, 442.0e6));
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, 442.0e6)), FOXAPI_OK);
    r.openRadio();
    r.routes->passes(6);
    CHECK(r.fact("tx.outside.hz").empty());
    closeTransmit(r);
}

// ---- C: accepted while transmit was closed, applied after it opened ----------------------------------------------------------------------
void testQueuedThenOpened() {
    std::printf("  C: a change queued while transmit was closed is not applied once it is open\n");
    struct Opening {
        const char* name;
        FoxCommand command;
    };
    const Opening openings[] = {
        {"a transmit radio opened", cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")},
        {"the TRANSMIT page opened", cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 1)},
    };
    for (const Opening& o : openings) {
        Rig r;
        for (const auto& route : remote_sweep::Routes::tuningRoutes()) {
            r.routes->passes(6);
            r.routes->drainClients();
            const std::string before = r.picture();
            const bool remoteFirst = route.first == "remote session";   // (its commands share the window's queue, in the order they arrive: the window goes first)
            FoxSubmitResult sr{};
            sr.structSize = sizeof(sr);
            if (!remoteFirst) { r.routes->deliver(route.first, 436.0e6); }
            CHECK_EQ(api()->submit(r.s->raw(), &o.command, 1, &sr), 1);
            if (remoteFirst) { r.routes->deliver(route.first, 436.0e6); }
            r.routes->passes(12);
            const bool unmoved = sameHz(r.dial(), kDialHz);
            if (!unmoved) { std::printf("    FAIL %s: the change %s had queued was applied (dial %.1f Hz)\n", o.name, route.first.c_str(), r.dial()); }
            CHECK(unmoved);
            if (Access::haveSink(r.eng)) { CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz)); }
            CHECK(r.fact("tx.outside.hz").empty());
            if (!unmoved) { handTunes(r, kDialHz); }
            if (Access::haveSink(r.eng)) { CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_CLOSE)), FOXAPI_OK); }
            CHECK(r.status(cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 0)) >= FOXAPI_OK);
            r.routes->passes(10);
            (void)before;
        }
    }
}

// ---- D: the transmit operator's own consented sessions are as they were -------------------------------------------------------------------
void testConsentedUnchanged() {
    std::printf("  D: the web remote and a remote session that holds transmit consent are as they were; a listener never is\n");
    Rig r;
    r.openRadio();
    testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
    CHECK(remote.ok());
    r.alsoEachPass = [&remote](int) { remote.beat(); };
    cascade::net::ControlRequest tune;
    // no consent yet: both are held back
    tune.centerHz = 146.0e6;
    CHECK(!r.routes->web().pushPolled(tune));
    r.routes->passes(8);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 146.0e6), &remote).status(), FOXAPI_DENIED);
    CHECK(sameHz(r.dial(), kDialHz));
    // the desk allows remote transmit: both tune again, and the transmitter follows (SPLIT off)
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.routes->passes(6);
    // (a web "centre" moves the radio's centre: the dial is that plus the VFO's offset, which stays)
    const double offset = r.s->state().vfoOffsetHz;
    CHECK(r.routes->web().pushPolled(tune));
    CHECK(dialReaches(r, 146.0e6 + offset));
    r.routes->passes(6);
    CHECK(sameHz(g_radio->centerFrequencyHz(), 146.0e6 + offset));
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 146.2e6), &remote).status(), FOXAPI_OK);
    CHECK(dialReaches(r, 146.2e6));
    // a LISTENER is never the transmit operator, whatever is consented
    cascade::net::ControlRequest listen;
    listen.centerHz = 147.0e6;
    (void)r.routes->web().take();
    CHECK(!r.routes->web().pushAsListener(listen));
    r.routes->passes(10);
    CHECK(sameHz(r.dial(), 146.2e6));
    // a session that was given no TRANSMIT grant is not the operator either
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 147.0e6), &r.routes->remote()).status(), FOXAPI_DENIED);
    // while the hand at the desk holds the key, the remote is not the transmit operator
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 1)), FOXAPI_OK);
    r.routes->passes(6);
    tune.centerHz = 147.5e6;
    CHECK(!r.routes->web().pushPolled(tune));
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 147.5e6), &remote).status(), FOXAPI_DENIED);
    CHECK(sameHz(r.dial(), 146.2e6));
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
    // consent withdrawn: held back again
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 0)), FOXAPI_OK);
    r.routes->passes(8);
    CHECK(!r.routes->web().pushPolled(tune));
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 147.5e6), &remote).status(), FOXAPI_DENIED);
    CHECK(sameHz(r.dial(), 146.2e6));
    // transmit closed: a listener tunes as before; and a change it queued before transmit opened is refused where it is applied
    closeTransmit(r);
    const double closedOffset = r.s->state().vfoOffsetHz;
    CHECK(r.routes->web().pushAsListener(listen));
    CHECK(dialReaches(r, 147.0e6 + closedOffset));
    listen.centerHz = 148.0e6;
    (void)r.routes->web().take();
    CHECK(r.routes->web().pushAsListener(listen));
    const FoxCommand open = cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy");
    CHECK_EQ(api()->submit(r.s->raw(), &open, 1, nullptr), 1);
    r.routes->passes(12);
    CHECK(sameHz(r.dial(), 147.0e6 + closedOffset));
    CHECK(sameHz(g_radio->centerFrequencyHz(), 147.0e6 + closedOffset));
    r.alsoEachPass = {};
}

// ---- F: a route that cannot tell refuses ---------------------------------------------------------------------------------------------------
void testFailClosed() {
    std::printf("  F: a route that cannot tell whether transmit is open refuses\n");
    namespace s4b = cascade::engine::s4b;
    {
        // an engine that has run no pass yet has said nothing
        Engine e;
        e.configureApi("testHooks=1;token=s3cret");
        CHECK(std::string(e.api().outsideRefusal(nullptr)) == cascade::core::kTxOutsideUnknownRefusal);
        CHECK(e.pluginApiShared()->outsideChangeRefused());
    }
    // a ServerSet nobody gave the transmit question to: the WebSocket interface and rtl_tcp
    int tunes = 0, modes = 0;
    s4b::Hooks h;
    h.tune = [&tunes](int, double) { ++tunes; return std::string(); };
    h.setMode = [&modes](int, const std::string&) { ++modes; return std::string(); };
    h.attachIq = [](int, cascade::core::Pipeline::IqSink*) { return std::string(); };
    h.radioIdentity = [](int) { return static_cast<std::uintptr_t>(1); };
    s4b::Config c;
    c.api = true;
    c.apiPort = remote_sweep::freeTcpPort();
    c.rtl = true;
    c.rtlPort = remote_sweep::freeTcpPort();
    const auto drive = [&](s4b::ServerSet& set, std::string& answer, long long& rtlRefused) {
        set.configure(c);
        set.pass();
        remote_sweep::Ws ws;
        CHECK(ws.open(c.apiPort, "/ws"));
        nettest::Client rtl;
        CHECK(rtl.connect(static_cast<std::uint16_t>(c.rtlPort)));
        for (int i = 0; i < 200 && !ws.upgraded(); ++i) { set.pass(); sleepMs(5); }
        ws.send(R"({"op":"tune","hz":435000000})");
        ws.send(R"({"op":"set_mode","mode":"USB"})");
        const unsigned char b[5] = {1, 0x19, 0xED, 0x92, 0xC0};   // 435,000,000
        rtl.sendBytes(b, 5);
        for (int i = 0; i < 60; ++i) {
            set.pass();
            sleepMs(5);
            for (const std::string& m : ws.texts()) { answer += m; }
        }
        set.facts([&rtlRefused](const std::string& k, const std::string& v) {
            if (k == "srv.rtltcp.tunes_refused") { rtlRefused = std::atoll(v.c_str()); }
        });
    };
    {
        s4b::ServerSet set;
        set.setHooks(h);
        std::string answer;
        long long refused = 0;
        drive(set, answer, refused);
        CHECK(answer.find(cascade::core::kTxOutsideUnknownRefusal) != std::string::npos);
        CHECK(answer.find("\"type\":\"ok\"") == std::string::npos);
        CHECK(tunes == 0 && modes == 0);
        CHECK(refused == 1);
    }
    {
        // told "closed": the same servers apply them (the control)
        s4b::Hooks closed = h;
        closed.programRefusal = [] { return std::string(); };
        s4b::ServerSet set;
        set.setHooks(closed);
        std::string answer;
        long long refused = 0;
        drive(set, answer, refused);
        CHECK(answer.find("\"type\":\"ok\"") != std::string::npos);
        CHECK(tunes >= 2 && modes == 1);
        CHECK(refused == 0);
    }
}

// ---- H: A SCAN AN OUTSIDE PROGRAM STARTED DOES NOT GO ON CHOOSING THE FREQUENCY once transmit opens -------------------------------------------
// The scanner is the engine's own loop: started while transmit is closed (which an outside program may do), it would go on moving the dial - and with SPLIT off
// the transmitter - after transmit opened, with no further request to refuse.
void testOutsideScanEndsAtArm() {
    std::printf("  H: a scan an outside program started ends when transmit opens; the person's own, and the transmit operator's, go on\n");
    Rig r;
    const auto scanning = [&r] { return r.s->state().scannerState != FOXAPI_SCANNER_IDLE; };
    // the dial takes more than one value within the time (a scan is moving it)
    const auto dialMoves = [&r](int ms) {
        const double from = r.dial();
        return r.routes->until([&] { return !sameHz(r.dial(), from); }, ms);
    };
    const auto expectEnded = [&](const char* who) {
        r.openRadio();
        r.routes->passes(10);
        const bool ended = !scanning();
        const double at = r.dial();
        const bool still = !dialMoves(1500);
        if (!ended || !still) { std::printf("    FAIL a scan %s started is still moving the dial after transmit opened (state %u, dial %.0f)\n", who, r.s->state().scannerState, r.dial()); }
        CHECK(ended);
        CHECK(still && sameHz(r.dial(), at));
        CHECK(sameHz(g_radio->centerFrequencyHz(), r.dial()));
        closeTransmit(r);
    };
    cascade::net::ControlRequest scan;
    scan.scannerActive = true;
    scan.scanStartHz = 430.0e6;
    scan.scanStopHz = 440.0e6;
    scan.scanStepHz = 100.0e3;
    handTunes(r, kDialHz);
    CHECK(r.routes->web().pushPolled(scan));
    CHECK(dialMoves(4000) && scanning());   // the premise
    expectEnded("the web remote");
    handTunes(r, kDialHz);
    FoxCommand run = cmd(FOXAPI_OP_SCANNER_RUN, 430.0e6, 1);
    run.num[1] = 440.0e6;
    run.num[2] = 100.0e3;
    CHECK_EQ(r.run(run, &r.routes->remote()).status(), FOXAPI_OK);
    CHECK(dialMoves(4000) && scanning());
    expectEnded("a remote session");
    // THE PERSON'S OWN SCAN is left as it always was
    handTunes(r, kDialHz);
    CHECK_EQ(r.status(run), FOXAPI_OK);
    CHECK(dialMoves(4000) && scanning());
    r.openRadio();
    r.routes->passes(10);
    CHECK(scanning() && dialMoves(4000));
    CHECK(r.status(cmd(FOXAPI_OP_SCANNER_RUN, 0, 0)) >= FOXAPI_OK);
    closeTransmit(r);
    // an outside program's scan the person then restarted is the person's
    handTunes(r, kDialHz);
    CHECK(r.routes->web().pushPolled(scan));
    CHECK(dialMoves(4000) && scanning());
    CHECK(r.status(run) >= FOXAPI_OK);
    r.openRadio();
    r.routes->passes(10);
    CHECK(scanning() && dialMoves(4000));
    CHECK(r.status(cmd(FOXAPI_OP_SCANNER_RUN, 0, 0)) >= FOXAPI_OK);
    closeTransmit(r);
    // THE TRANSMIT OPERATOR'S OWN: the desk allows remote transmit, and the web remote's scan goes on
    handTunes(r, kDialHz);
    CHECK(r.routes->web().pushPolled(scan));
    CHECK(dialMoves(4000) && scanning());
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.routes->passes(10);
    CHECK(scanning() && dialMoves(4000));
    // ...until the consent is withdrawn while transmit is still open
    r.openRadio();
    r.routes->passes(6);
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 0)), FOXAPI_OK);
    r.routes->passes(10);
    CHECK(!scanning() && !dialMoves(1500));
    closeTransmit(r);
}

// ---- G: THE LIST OF ROUTES, PINNED ----------------------------------------------------------------------------------------------------------
// Every route by which a change can reach a radio without a click at the window, as the source has them today. A new caller of the engine's command path, a new
// engine-side session, a new inbound socket or pipe, a new reader of the plugins' requests, or a new command in a server's profile FAILS HERE until somebody
// says which it is: an outside route (held while transmit is open, and swept in remote_tx_sweep.hpp) or the person's own.

struct Pinned {
    const char* file;
    int count;
    const char* what;
};

// The engine's command path (Engine::applyCommand), src/ without the windows (gui/ is the person's own window).
const Pinned kCommandCallers[] = {
    {"engine/engine.cpp", 4, "OUTSIDE: a plugin's queued control (held in applyPluginApi). OWN: the window's local queue; the function itself and its all-radios loop"},
    {"engine/engine_macros.cpp", 1, "OWN: a macro the person ran"},
    {"engine/engine_radio_saved.cpp", 3, "OWN: the saved radios put back at start"},
    {"engine/engine_radios.cpp", 1, "OWN: closing a radio the person removes stops it"},
    {"engine/engine_schedule.cpp", 11, "OWN: a timed recording the person set (it may tune at its time)"},
    {"engine/engine_service.cpp", 4, "OWN: the program's own start-up and command line"},
    {"engine/engine_wire_b.cpp", 1, "OWN: radio-follows-radio links the person made (what moved the master was judged where it arrived)"},
    {"engine/engine_wire_b_stitch.cpp", 2, "OWN: a stitched sweep the person started"},
    {"engine/engine_wire_c.cpp", 3, "OUTSIDE: the WebSocket / MCP / rtl_tcp hooks tune and setMode (held in s4b_servers.cpp). OWN: the telemetry switch"},
    {"engine/fox_engine_api.cpp", 4, "OUTSIDE: every session's command (held in ApiHostImpl::apply). The engine's own: stopping an outside scan, stopping on token expiry, starting at start-up"},
    {"engine/wire_a.cpp", 1, "a wire-a op's own sub-command (the op that asked was judged at its session)"},
};
// Sessions the engine opens for its own servers (ApiHost::openInternalSession): all OUTSIDE.
const Pinned kSessionOpeners[] = {
    {"engine/engine_wire_c.cpp", 2, "the CAT emulation and the CAT link"},
    {"engine/fox_engine_api.cpp", 3, "the function itself"},
    {"engine/server_host.cpp", 5, "web, web listeners, rigctl, TCI, UDP audio (no op at all)"},
};
// Inbound sockets and pipes (the radio drivers under source/ are clients of a radio, not routes into FoxSDR).
const Pinned kListeners[] = {
    {"core/radio_handoff.cpp", 2, "OUTSIDE: another FoxSDR window asks for the radio (held in engine_handoff.cpp)"},
    {"net/adif_broadcast.hpp", 2, "sends log records out; reads nothing that changes the radio"},
    {"net/api_server.cpp", 1, "OUTSIDE: the WebSocket / SSE interface"},
    {"net/cat_emulation.cpp", 4, "OUTSIDE: the TS-480 / FT-891 emulation over TCP and on a serial port"},
    {"net/cat_server.cpp", 2, "OUTSIDE: rigctld"},
    {"net/loopback_sock.hpp", 7, "the socket helpers themselves"},
    {"net/mcp_http.hpp", 1, "OUTSIDE: the MCP server (lane E20)"},
    {"net/net_sock.cpp", 4, "the socket helpers themselves"},
    {"net/net_sock.hpp", 1, "the socket helpers themselves"},
    {"net/radioinfo_listener.hpp", 1, "a logger's radio information: shown only, never retunes"},
    {"net/rtl_tcp_server.cpp", 1, "OUTSIDE: rtl_tcp"},
    {"net/tci_server.cpp", 2, "OUTSIDE: TCI"},
    {"net/tcp_fanout.cpp", 1, "audio and data OUT: what a client sends is thrown away"},
    {"net/upnp_igd.cpp", 2, "asks the router; nothing to the radio"},
    {"net/web_server.cpp", 1, "OUTSIDE: the web remote and its listeners"},
    {"net/xplane_listener.hpp", 1, "an aircraft position: never retunes"},
};
// Readers of what plugins asked for.
const Pinned kPluginQueues[] = {
    {"core/plugin_api.cpp", 3, "the queues themselves"},
    {"engine/engine.cpp", 2, "OUTSIDE: controls and the legacy request_tune (held in applyPluginApi)"},
    {"engine/engine_wire_c.cpp", 1, "a plugin's recorder requests: a recording changes no radio"},
};

// The file's text with // comments dropped, so a comment that names a call is not counted as one.
std::string codeOf(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::string out, line;
    while (std::getline(f, line)) {
        const std::size_t at = line.find("//");
        out += at == std::string::npos ? line : line.substr(0, at);
        out += '\n';
    }
    return out;
}

template <std::size_t N>
void pinCalls(const char* what, const Pinned (&rows)[N], const std::vector<std::string>& needles, bool headers) {
    const fs::path root = fs::path(CASCADE_SOURCE_ROOT) / "src";
    std::map<std::string, int> found;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        const std::string ext = e.path().extension().string();
        if (!e.is_regular_file() || (ext != ".cpp" && !(headers && ext == ".hpp"))) { continue; }
        const std::string rel = fs::relative(e.path(), root).generic_string();
        if (rel.rfind("gui/", 0) == 0 || rel.rfind("slint/tests/", 0) == 0 || rel.rfind("source/", 0) == 0) { continue; }
        const std::string text = codeOf(e.path());
        int n = 0;
        for (const std::string& needle : needles) {
            for (std::size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) { ++n; }
        }
        if (n > 0) { found[rel] = n; }
    }
    CHECK(!found.empty());
    for (const Pinned& row : rows) {
        const int have = found.count(row.file) != 0 ? found[row.file] : 0;
        if (have != row.count) {
            std::printf("    FAIL %s: src/%s has %d, the list says %d (%s). Say what the change is - an outside route is held and swept - then update the list.\n", what, row.file,
                        have, row.count, row.what);
        }
        CHECK_EQ(have, row.count);
        found.erase(row.file);
    }
    for (const auto& left : found) {
        std::printf("    FAIL %s: src/%s (%d) is not on the list: classify it (an outside route is held while transmit is open, and swept)\n", what, left.first.c_str(), left.second);
    }
    CHECK(found.empty());
}

void testRouteListPinned() {
    std::printf("  G: the list of routes that reach a radio without a click at the window is the one in the source\n");
    pinCalls("the engine's command path", kCommandCallers, {"applyCommand("}, false);
    pinCalls("an engine-side session", kSessionOpeners, {"openInternalSession("}, false);
    pinCalls("an inbound socket or pipe", kListeners, {"listenTcp(", "::listen(", "::bind(", "bind_to_port(", "recvfrom(", "CreateNamedPipeW(", "tcpListen(", "udpBind(", "udpOpen("}, true);
    pinCalls("a reader of the plugins' requests", kPluginQueues, {"takeControls(", "takeCentreRetunes(", "takeRecorderRequests("}, false);
    // The servers' own sessions: what each can say at all, and how much of it is held while transmit is open. The sweep submits every held one.
    using cascade::engine::InternalKind;
    struct Profile {
        InternalKind kind;
        std::size_t ops;
        std::size_t held;
    };
    for (const Profile& p : {Profile{InternalKind::Web, 39, 21},Profile{InternalKind::Cat, 4, 4}, Profile{InternalKind::Tci, 6, 6},
                             Profile{InternalKind::WebListener, 5, 5}, Profile{InternalKind::Udp, 0, 0}}) {
        const auto ops = cascade::engine::internalProfileOps(p.kind);
        std::size_t held = 0;
        for (const std::uint32_t op : ops) { held += cascade::core::txOutsideAllows(remote_sweep::changing(op)) ? 0u : 1u; }
        if (ops.size() != p.ops || held != p.held) {
            std::printf("    FAIL the %s profile has %zu ops, %zu of them held; the list says %zu and %zu\n", cascade::engine::internalKindName(p.kind), ops.size(), held, p.ops, p.held);
        }
        CHECK(ops.size() == p.ops && held == p.held);
    }
    // THE ALLOW-LIST the code has is the one pinned in the sweep, for every command number there is.
    int differ = 0;
    for (std::uint32_t op = 0; op <= 0xFFFFu; ++op) {
        for (const long long arg : {0LL, 1LL}) {
            FoxCommand c = cascade::core::cmd::make(op);
            c.ival[0] = arg;
            if (cascade::core::txOutsideAllows(c) != remote_sweep::allowedWhileOpen(c)) {
                if (differ++ < 5) { std::printf("    FAIL op 0x%04X (%lld): the code and the pinned allow-list disagree\n", op, arg); }
            }
        }
    }
    CHECK_EQ(differ, 0);
    // a plugin's queued controls: eleven kinds, each swept or listening only
    CHECK_EQ(static_cast<int>(cascade::core::PluginControl::Kind::Muted), 10);
}

}  // namespace

// With no argument every section runs (what ctest does). An argument names sections by their letters, "A" to "G", for a run of those alone (e.g. "DF").
int main(int argc, char** argv) {
    engine_api_test::hermetic("remote_tx");
    engine_api_test::setEnv("FOXSDR_REGIONAL_CATALOGUE_URL", "http://127.0.0.1:9/regional");   // (and the store's regional list: nothing leaves this computer)
    Access::installFakeRadio();
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_remote_tx\n");
    const std::string only = argc > 1 ? argv[1] : "";
    const auto wanted = [&only](char section) { return only.empty() || only.find(section) != std::string::npos; };
    if (wanted('G')) { testRouteListPinned(); }
    if (wanted('A')) {
        testPageOnly();
        testConsentOnly();
        testOpening();
        testOpenIdle();
        testLatchKeyed();
        testLocalPttKeyed();
        testRemotePttKeyed();
        testWebPttKeyed();
    }
    if (only.find('O') != std::string::npos && !wanted('A')) { testOpenIdle(); }   // ("O": the open-radio states alone, SPLIT off and on)
    if (wanted('B') || wanted('E')) { testTuneAndName(); }
    if (wanted('C')) { testQueuedThenOpened(); }
    if (wanted('D')) { testConsentedUnchanged(); }
    if (wanted('F')) { testFailClosed(); }
    if (wanted('H')) { testOutsideScanEndsAtArm(); }
    return check::finish("test_engine_api_remote_tx");
}
