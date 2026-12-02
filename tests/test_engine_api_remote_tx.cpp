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
//   I  the receiver's own server or driver moves the receiver, with no request to refuse (a SpyServer's synchronisation message): while transmit is open the
//      transmitter follows only a dial that was asked for, in the nine states, and the person's own tune brings it across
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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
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
#include "source/converter_view.hpp"
#include "source/spyserver_source.hpp"
#include "source/tx_sink.hpp"
#include "spy_peer.hpp"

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
    bool setCenterFrequencyHz(double hz) override {
        ++retunes;
        hz_.store(hz);
        if (std::fabs(hz - 435.0e6) < 5000.0) { wentToServer.store(true); }
        if (std::fabs(hz - 100.3e6) < 500.0e3) { wentToGenerator.store(true); }
        return true;
    }
    std::atomic<bool> wentToServer{false};
    std::atomic<bool> wentToGenerator{false};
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
// THE STAND-IN RADIO THAT MOVES BY ITSELF BETWEEN TWO READS of its centre. A server's message arrives on the network's thread: it can land between any two of
// the engine's looks at the radio. Armed, it moves on the n-th read from now (that read already sees the new figure); idle, it is the ordinary fake radio.
std::atomic<int> g_jumpAfterReads{-1};
std::atomic<double> g_jumpToHz{0.0};
std::atomic<bool> g_late{false};          // it takes a tune and answers later: nothing moves until the test lands it
std::atomic<double> g_latePendingHz{0.0};
// LANE E42: A SERVER'S OLD MESSAGE LANDING RIGHT AFTER A TUNE. A SpyServer source stores the figure it was asked for the moment it sends the tune and then takes whatever
// synchronisation message arrives next (src/source/spyserver_source.cpp: setCenterFrequencyHz stores, Session::handle overwrites); the messages the server sent while the
// open was still going on carry the centre it had BEFORE the tune. Armed (g_staleOnTune), the first tune this radio takes reads back as asked - the tune's own readback,
// the one noteTold takes - and the very next read, on that thread, finds g_staleHz instead: a stale message that landed before the engine's next look. Deterministic: no
// thread, no timing.
std::atomic<bool> g_staleOnTune{false};
std::atomic<double> g_staleHz{0.0};
// LANE E44: A DRIVER WHOSE CALL HAS TAKEN THE TUNE BUT HAS NOT RETURNED. Armed (g_holdAfterTune), setCenterFrequencyHz stores the new centre - the radio reads it from now on -
// and then does not return until the test lets it go (g_inDriver says it is in there). The engine's lane call is still in flight, so nothing has been answered, recorded or
// collected yet: deterministic, no sleep standing in for a slow radio.
std::atomic<bool> g_holdAfterTune{false};
std::atomic<bool> g_inDriver{false};
std::atomic<bool> g_spyAsFake{false};   // the kind "spyserver" is this stand-in radio, not the real driver (the stale and late figures are the stand-in's to give)
class JumpyRadio final : public engine_api_test::FakeRadio {
public:
    using engine_api_test::FakeRadio::FakeRadio;
    bool setCenterFrequencyHz(double hz) override {
        if (g_late.load()) {
            g_latePendingHz.store(hz);
            return true;
        }
        const bool ok = engine_api_test::FakeRadio::setCenterFrequencyHz(hz);
        if (ok && g_holdAfterTune.load()) {
            g_inDriver.store(true);
            for (int i = 0; i < 6000 && g_holdAfterTune.load(); ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
            g_inDriver.store(false);
        }
        if (ok && g_staleOnTune.load()) {
            tunedOn_ = std::this_thread::get_id();
            staleStep_.store(1);
        }
        return ok;
    }
    void land(double hz) { (void)engine_api_test::FakeRadio::setCenterFrequencyHz(hz); }
    double centerFrequencyHz() const override {
        if (g_jumpAfterReads.load() >= 0 && g_jumpAfterReads.fetch_sub(1) == 0) {
            (void)const_cast<JumpyRadio*>(this)->engine_api_test::FakeRadio::setCenterFrequencyHz(g_jumpToHz.load());
        }
        if (const int step = staleStep_.load(); step != 0 && std::this_thread::get_id() == tunedOn_) {
            if (step == 1) {
                staleStep_.store(2);   // the tune's own readback: what was asked
            } else {
                staleStep_.store(0);   // the stale message lands: this read, and every one after, sees it
                (void)const_cast<JumpyRadio*>(this)->engine_api_test::FakeRadio::setCenterFrequencyHz(g_staleHz.load());
            }
        }
        return engine_api_test::FakeRadio::centerFrequencyHz();
    }

private:
    mutable std::atomic<int> staleStep_{0};
    std::thread::id tunedOn_;
};
struct AppWindowTestAccess {
    // Every radio is the stand-in one, except the SpyServer: section I opens the real driver against the stand-in server (tests/spy_peer.cpp).
    static std::unique_ptr<cascade::source::DeviceSource> radioFor(const std::string& kind) {
        if (kind == "spyserver" && !g_spyAsFake.load()) { return std::make_unique<cascade::source::SpyServerSource>(); }
        return std::make_unique<JumpyRadio>(kind);
    }
    static void installFakeRadio() {
        Engine::testHooks_.makeDevice = &radioFor;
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
    static bool opening(Engine& e) { return e.rx().deviceOpenPending_; }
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
    // Section I, standing in for things that happen with no command: a source swapped in, and one of the engine's own jobs writing back the centre it just read.
    static void dropToGenerator(Engine& e) {
        e.rx().device_ = nullptr;
        e.rx().soapyView_ = nullptr;
        e.installSource(nullptr);
    }
    static void rewriteCentre(Engine& e) {
        cascade::source::IqSource& src = e.rx().pipeline_.activeSource();
        (void)src.setCenterFrequencyHz(src.centerFrequencyHz());
    }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;
using cascade::gui::g_holdAfterTune;
using cascade::gui::g_inDriver;
using cascade::gui::g_jumpAfterReads;
using cascade::gui::g_jumpToHz;
using cascade::gui::g_late;
using cascade::gui::g_latePendingHz;
using cascade::gui::g_spyAsFake;
using cascade::gui::g_staleHz;
using cascade::gui::g_staleOnTune;
using cascade::gui::JumpyRadio;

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
    const auto expectEnded = [&](const char* who, const char* by) {
        r.openRadio();
        r.routes->passes(10);
        const bool ended = !scanning();
        const double at = r.dial();
        const bool still = !dialMoves(1500);
        if (!ended || !still) { std::printf("    FAIL a scan %s started is still moving the dial after transmit opened (state %u, dial %.0f)\n", who, r.s->state().scannerState, r.dial()); }
        CHECK(ended);
        CHECK(still && sameHz(r.dial(), at));
        CHECK(sameHz(g_radio->centerFrequencyHz(), r.dial()));
        // THE PAGE NAMES WHO SET THE FREQUENCY THE SCAN STOPPED ON (lane E44, review tx-safety finding 2): the scan's own steps were never noted, only the dial at the moment
        // it started, so the transmit frequency it left was far from the one noted and the page named nothing.
        const std::string stoppedOn = std::to_string(static_cast<long long>(std::llround(at)));
        if (r.fact("tx.outside.hz") != stoppedOn || r.fact("tx.outside.by") != by) {
            std::printf("    FAIL the page does not name who set the frequency a scan %s started stopped on: hz \"%s\" (dial %s), by \"%s\"\n", who, r.fact("tx.outside.hz").c_str(),
                        stoppedOn.c_str(), r.fact("tx.outside.by").c_str());
        }
        CHECK_EQ(r.fact("tx.outside.hz"), stoppedOn);
        CHECK_EQ(r.fact("tx.outside.by"), std::string(by));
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
    expectEnded("the web remote", "web");
    handTunes(r, kDialHz);
    FoxCommand run = cmd(FOXAPI_OP_SCANNER_RUN, 430.0e6, 1);
    run.num[1] = 440.0e6;
    run.num[2] = 100.0e3;
    CHECK_EQ(r.run(run, &r.routes->remote()).status(), FOXAPI_OK);
    CHECK(dialMoves(4000) && scanning());
    expectEnded("a remote session", "remote");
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

// ---- I: the receiver's own server, or its driver, moves the receiver --------------------------------------------------------------------
// NOTHING ARRIVES HERE TO BE REFUSED. A SpyServer's synchronisation message carries the centre its radio is on (an Aaronia server's stream packets carry it too and
// SDRconnect pushes it): the receive dial moves for somebody else, and with SPLIT off the transmitter followed it. While transmit is open the transmitter
// follows only a dial that was ASKED for.
constexpr double kServerHz = 435.0e6, kServerAgainHz = 433.0e6, kHandHz = 146.0e6, kSplitHz = 146.1e6;

std::string wholeHz(double hz) { return std::to_string(static_cast<long long>(std::llround(hz))); }

bool waitDial(Rig& r, double hz, int passes = 900) {
    for (int i = 0; i < passes && !sameHz(r.dial(), hz); ++i) { r.pass(); }
    return sameHz(r.dial(), hz);
}

void useSpyServer(Rig& r, spy_peer::Peer& peer) {
    const std::string id = peer.sourceId();
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, id.c_str())), FOXAPI_OK);
    for (int i = 0; i < 900 && Access::sourceKind(r.eng) != "spyserver"; ++i) { r.pass(); }
    CHECK_EQ(Access::sourceKind(r.eng), std::string("spyserver"));
    r.pass(20);
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kDialHz)), FOXAPI_OK);
    CHECK(waitDial(r, kDialHz));
    r.pass(20);   // the server's own answer to that tune is in
}

// The server says its radio is somewhere else. THE PREMISE, CHECKED: the move really reaches the engine's dial.
void serverMoves(Rig& r, spy_peer::Peer& peer, double dialHz) {
    peer.serverMovesTo(static_cast<std::uint32_t>(std::llround(dialHz - r.s->state().vfoOffsetHz)));
    const bool arrived = waitDial(r, dialHz);
    if (!arrived) {
        std::printf("    (push not seen: dial %.1f centre %.1f offset %.1f source %s running %d)\n", r.dial(), r.s->state().centreHz, r.s->state().vfoOffsetHz,
                    Access::sourceKind(r.eng).c_str(), (r.s->state().flags & FOXAPI_RX_RUNNING) != 0u ? 1 : 0);
    }
    CHECK(arrived);
    r.pass(20);
}

// The transmitter, and what the page is told: both on `txHz`, and the held figure and the moved dial said.
void expectHeld(Rig& r, const char* where, double txHz, double movedHz) {
    const bool radio = Access::haveSink(r.eng);
    const double radioHz = radio ? g_radio->centerFrequencyHz() : txHz;
    const double says = r.s->state().txFrequencyHz;
    if (!sameHz(radioHz, txHz) || !sameHz(says, txHz)) {
        std::printf("    FAIL %s: the transmitter followed: radio %.1f Hz, page %.1f Hz, should be %.1f Hz (receive dial %.1f Hz)\n", where, radioHz, says, txHz, r.dial());
    }
    CHECK(sameHz(radioHz, txHz));
    CHECK(sameHz(says, txHz));
    CHECK_EQ(r.fact("tx.dial.held"), wholeHz(txHz));
    CHECK_EQ(r.fact("tx.dial.moved"), wholeHz(movedHz));
}
void expectFollowing(Rig& r, double txHz) {
    r.pass(6);
    const double radioHz = Access::haveSink(r.eng) ? g_radio->centerFrequencyHz() : txHz;
    if (!sameHz(radioHz, txHz) || !sameHz(r.s->state().txFrequencyHz, txHz)) {
        std::printf("    FAIL the transmitter did not follow: radio %.1f Hz, page %.1f Hz, wanted %.1f Hz\n", radioHz, r.s->state().txFrequencyHz, txHz);
    }
    CHECK(sameHz(radioHz, txHz));
    CHECK(sameHz(r.s->state().txFrequencyHz, txHz));
    CHECK(r.fact("tx.dial.held").empty() && r.fact("tx.dial.moved").empty());
}
void personTunes(Rig& r, double hz) {
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, hz)), FOXAPI_OK);
    CHECK(waitDial(r, hz));
    expectFollowing(r, hz);
}

// LANE E44 (the API review of the engine, finding 5): TWO QUICK TUNES ON A RADIO WHOSE CALLS ARE ON A LANE (an RTL-SDR, an SDRplay). The view kept one "asked" figure for a tune
// handed to the lane, so a second tune queued behind a slow first one replaced it, and the radio showing the first frequency was read as moving by itself: the transmitter
// was held on the old frequency while both of the person's tunes landed elsewhere. A person's tune on a held transmitter was judged before the lane had answered it.
void testTwoQuickTunesOnTheLane() {
    std::printf("  Q: two quick tunes on a radio whose calls are on the lane, and a tune of the person's while the lane is still on it\n");
    Rig r(false);
    r.openRadio();
    const double offset = r.s->state().vfoOffsetHz;
    personTunes(r, kHandHz);
    // the first tune is taken by the driver, which does not return; the second is queued behind it on the lane
    g_holdAfterTune.store(true);
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kHandHz + 0.2e6)), FOXAPI_OK);
    for (int i = 0; i < 400 && !g_inDriver.load(); ++i) { r.pass(); }
    CHECK(g_inDriver.load());   // (the premise: the radio has taken the first tune and shows it, and the call is still in flight)
    CHECK(sameHz(Access::device(r.eng)->centerFrequencyHz(), kHandHz + 0.2e6 - offset));
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kHandHz + 0.4e6)), FOXAPI_OK);
    r.pass(30);   // many looks while the radio shows the first frequency and the second is waiting
    g_holdAfterTune.store(false);
    CHECK(waitDial(r, kHandHz + 0.4e6));
    r.pass(30);
    expectFollowing(r, kHandHz + 0.4e6);
    personTunes(r, kHandHz);
    // THE PERSON TUNES A HELD TRANSMITTER WHILE THE LANE IS STILL ON THE TUNE: it is theirs when it lands
    JumpyRadio* radio = dynamic_cast<JumpyRadio*>(Access::device(r.eng));
    CHECK(radio != nullptr);
    if (radio == nullptr) { return; }
    radio->land(kServerHz - offset);   // the radio goes by itself
    CHECK(waitDial(r, kServerHz));
    r.pass(20);
    expectHeld(r, "the radio moved by itself", kHandHz, kServerHz);
    // ...a slow driver: the tune is on the lane and the radio has not moved (the driver takes its time over the call)
    engine_api_test::fakeRadioDelayCalls(1500);
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kHandHz + 0.6e6)), FOXAPI_OK);
    r.pass(30);   // the lane's call is still in flight: nothing is followed yet
    expectHeld(r, "a tune of the person's still on the lane", kHandHz, kServerHz);
    engine_api_test::fakeRadioClearDelayOnceTaken();
    CHECK(waitDial(r, kHandHz + 0.6e6));
    r.pass(30);
    expectFollowing(r, kHandHz + 0.6e6);   // it landed on what they asked: theirs, so it is followed
}

// LANE E44 (review tx-safety finding 3): THE PERSON'S OWN VFO KEYS END A HOLD. The transmitter is held because the radio moved by itself; the person then swaps to the other
// VFO, or selects it, and the receiver goes to that frequency - which is theirs, and the transmitter comes with it.
void testVfoKeysEndTheHold() {
    std::printf("  V: the person's VFO swap and select bring a held transmitter across");
    std::printf("%c", 10);
    Rig r(false);
    r.openRadio();
    const double offset = r.s->state().vfoOffsetHz;
    personTunes(r, kHandHz);
    JumpyRadio* radio = dynamic_cast<JumpyRadio*>(Access::device(r.eng));
    CHECK(radio != nullptr);
    if (radio == nullptr) { return; }
    double hold = kHandHz;   // where the transmitter is
    for (int round = 0; round < 2; ++round) {
        const double other = kHandHz + (round == 0 ? 0.8e6 : 1.0e6);   // the other VFO (B) is somewhere else, set by hand; A stays the one in use
        FoxCommand store = cmd(FOXAPP_OP_VFO_STORE, other, 1);
        store.ival[1] = 1;   // a mode (1-based)
        store.num[1] = 12500.0;
        store.num[2] = 0.0;
        CHECK_EQ(r.status(store), FOXAPI_OK);
        radio->land(kServerHz - offset);   // the radio goes by itself
        CHECK(waitDial(r, kServerHz));
        r.pass(20);
        expectHeld(r, "the radio moved by itself", hold, kServerHz);
        // the person's swap (round 0) or select of B (round 1): the receiver goes to the other VFO's frequency
        const FoxCommand key = round == 0 ? cmd(FOXAPP_OP_VFO_SWAP) : cmd(FOXAPP_OP_VFO_SELECT, 0, 1);
        CHECK_EQ(r.status(key), FOXAPI_OK);
        CHECK(waitDial(r, other));
        r.pass(30);
        expectFollowing(r, other);
        hold = other;
    }
}

// WHAT COUNTS AS ASKED FOR, on the wrapper itself (source/converter_view.hpp): the radios that do not answer at once, so that the hold does not take an ordinary
// tune of theirs for a move of their own.
class SlowRadio final : public cascade::source::IqSource {
public:
    double on = 100.0e6;         // where it says it is
    bool takes = true;           // what the next tune answers
    bool atOnce = true;          // false: it does not move until a test says so
    double settlesAt = 0.0;      // non-zero: it answers a tune with this figure instead
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return false; }
    bool selfPaced() const override { return false; }
    double sampleRateHz() const override { return 2.4e6; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return on; }
    bool setCenterFrequencyHz(double hz) override {
        if (takes && atOnce) { on = settlesAt != 0.0 ? settlesAt : hz; }
        return takes;
    }
    std::size_t read(std::complex<float>*, std::size_t) override { return 0; }
    bool faulted() const override { return false; }
    const char* name() const override { return "slow"; }
    const char* lastError() const override { return ""; }
};

void testWhatCountsAsAsked() {
    std::printf("  I: what counts as asked for, for a radio that answers late, rounds, or refuses and moves anyway\n");
    double from = 0.0;
    const auto fresh = [](cascade::source::ConverterView& v, SlowRadio& radio) {
        v.bind(&radio);
        CHECK(v.lookAtCentre().onAsked);
    };
    {   // at once, and then it moves by itself and back
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        CHECK(v.setCenterFrequencyHz(145.0e6) && v.lookAtCentre().onAsked && !v.takeStray(from));
        radio.on = 435.0e6;
        CHECK(!v.lookAtCentre().onAsked);
        CHECK(v.takeStray(from) && sameHz(from, 145.0e6));
        radio.on = 100.0e6;   // not even back where it was before the tune: that was left behind
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // late: where it was is allowed until the new figure is seen, and not after
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        radio.atOnce = false;
        CHECK(v.setCenterFrequencyHz(145.0e6));
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
        radio.on = 145.0e6;
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
        radio.on = 100.0e6;
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // the tune comes back with a figure far from the one asked (a server's message landed while it was being made): not that tune's answer
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        radio.settlesAt = 435.0e6;
        CHECK(v.setCenterFrequencyHz(145.0e6));
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // it answers with its own tuning step
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        radio.settlesAt = 145.000250e6;
        CHECK(v.setCenterFrequencyHz(145.0e6) && v.lookAtCentre().onAsked && !v.takeStray(from));
    }
    {   // refused, and there later all the same: it is where it was asked to be
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        radio.takes = false;
        CHECK(!v.setCenterFrequencyHz(145.0e6) && v.lookAtCentre().onAsked);
        radio.on = 145.0e6;
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
    }
    {   // it went by itself, and a late radio is then tuned: where it went is not let in as "where it was"
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        radio.on = 435.0e6;
        radio.atOnce = false;
        CHECK(v.setCenterFrequencyHz(145.0e6));
        CHECK(!v.lookAtCentre().onAsked);
        CHECK(v.takeStray(from) && sameHz(from, 100.0e6));
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // LANE E44: two tunes handed to the lane before the first is answered: the radio showing the first is on a frequency asked for, and so is the second after it
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        const cascade::source::ConverterView::TunePlan first = v.planTune(145.0e6);
        v.noteAsking(first);
        const cascade::source::ConverterView::TunePlan second = v.planTune(146.0e6);
        v.noteAsking(second);
        radio.on = 145.0e6;   // the first tune is the one the driver is making
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
        v.finishTune(first, true);   // its answer is collected: the second is still on the lane
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
        radio.on = 146.0e6;
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
        v.finishTune(second, true);
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));   // and the second tune's own answer is no stray either
        radio.on = 145.0e6;   // a figure nobody asked for now (both were answered, nothing is on the lane): a move
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // a tune the lane merged away (a newer one replaced it while it waited) is never answered: once the lane is empty it is not asked for
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        const cascade::source::ConverterView::TunePlan a = v.planTune(145.0e6);
        v.noteAsking(a);
        const cascade::source::ConverterView::TunePlan merged = v.planTune(146.0e6);
        v.noteAsking(merged);
        const cascade::source::ConverterView::TunePlan c = v.planTune(147.0e6);
        v.noteAsking(c);
        radio.on = 146.0e6;
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));   // (still on its way, as far as anyone knows)
        radio.on = 145.0e6;
        v.finishTune(a, true);
        radio.on = 147.0e6;
        v.finishTune(c, true);
        v.forgetLane();
        radio.on = 146.0e6;
        CHECK(!v.lookAtCentre().onAsked);
    }
    {   // a converter put in front moves the dial, not what the radio was told
        SlowRadio radio;
        cascade::source::ConverterView v;
        fresh(v, radio);
        CHECK(v.setCenterFrequencyHz(145.0e6));
        cascade::core::ConverterSetting up{};
        v.setConverter(up);
        CHECK(v.lookAtCentre().onAsked && !v.takeStray(from));
    }
}

struct SpyState {
    const char* name;
    bool routes;
    bool split;
    std::function<void(Rig&)> enter, leave;
};

void spySweep(const SpyState& state) {
    std::printf("  I: the receiver's server moves: %s\n", state.name);
    spy_peer::Peer peer;
    CHECK(peer.start());
    Rig r(state.routes);
    useSpyServer(r, peer);
    state.enter(r);
    const bool keyed = r.keyed();
    for (const double moved : {kServerHz, kServerAgainHz}) {
        serverMoves(r, peer, moved);
        if (state.split) {   // SPLIT on: the transmitter was never on the dial, and there is nothing to say yet
            CHECK(sameHz(g_radio->centerFrequencyHz(), kSplitHz));
            CHECK(r.fact("tx.dial.held").empty());
        } else {
            expectHeld(r, state.name, kDialHz, moved);
        }
        CHECK(r.keyed() == keyed);   // the move neither keyed nor unkeyed
    }
    state.leave(r);
    r.pass(10);
    CHECK(!r.keyed());
    if (!Access::haveSink(r.eng)) {   // a radio opened now opens on what was asked for, not on where the server went
        r.openRadio();
        r.pass(6);
    }
    if (state.split) { CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, 0, 0)), FOXAPI_OK); }
    r.pass(6);
    expectHeld(r, state.name, kDialHz, kServerAgainHz);   // still, with the key up: the next transmission is where it was
    // A NUDGE IS NOT A REQUEST FOR WHERE THE SERVER WENT
    CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_VFO_OFFSET, r.s->state().vfoOffsetHz + 1000.0)), FOXAPI_OK);
    r.pass(10);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
    CHECK(sameHz(r.s->state().txFrequencyHz, kDialHz));
    CHECK_EQ(r.status(cmd(FOXAPI_OP_STEP_TUNE, 25000.0, 1)), FOXAPI_OK);   // a step retunes the centre, from where the server went: still no request for it
    r.pass(30);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
    CHECK(sameHz(r.s->state().txFrequencyHz, kDialHz));
    // SPLIT SWITCHED ON NOW starts where the transmitter is: the receiver's dial the page sends with it is not a frequency anyone asked for
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, r.dial(), 1)), FOXAPI_OK);
    r.pass(10);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, 0, 0)), FOXAPI_OK);
    r.pass(10);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
    // THE PERSON'S OWN FREQUENCY brings it across, and the dial is followed again
    personTunes(r, kHandHz);
    personTunes(r, kHandHz + 0.2e6);
}

void testServerMovesInEveryState() {
    const auto nothing = [](Rig&) {};
    spySweep({"the TRANSMIT page open, no radio", false, false,
              [](Rig& r) { CHECK_EQ(r.status(cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 1)), FOXAPI_OK); }, nothing});
    spySweep({"remote transmit allowed, no radio", false, false,
              [](Rig& r) { CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK); }, nothing});
    spySweep({"a transmit radio still opening", false, false,
              [](Rig& r) {
                  g_connectRelease = false;
                  Access::useSlowConnect(r.eng);
                  (void)r.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "ip:192.0.2.77"));
                  CHECK(Access::pending(r.eng));
              },
              [](Rig& r) {
                  CHECK(Access::pending(r.eng));   // (the premise held to the end)
                  g_connectRelease = true;
                  for (int i = 0; i < 200 && Access::pending(r.eng); ++i) { r.pass(2); }
              }});
    spySweep({"a transmit radio open, SPLIT off, not keyed", false, false, [](Rig& r) { r.openRadio(); }, nothing});
    spySweep({"a transmit radio open, SPLIT on, not keyed", false, true,
              [](Rig& r) {
                  r.openRadio();
                  CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, kSplitHz, 1)), FOXAPI_OK);
                  r.pass(6);
              },
              nothing});
    spySweep({"keyed by the local LATCH", false, false,
              [](Rig& r) {
                  r.openRadio();
                  CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 1)), FOXAPI_OK);
                  r.pass(6);
                  CHECK(r.keyed() && Access::tx(r.eng).transmitting());
              },
              [](Rig& r) { CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 0)), FOXAPI_OK); }});
    spySweep({"keyed by the local PTT", false, false,
              [](Rig& r) {
                  r.openRadio();
                  r.alsoEachPass = [&r](int n) {
                      if (n % 5 == 0) { holdPtt(*r.s); }
                  };
                  r.pass(20);
                  CHECK(r.keyed() && Access::tx(r.eng).transmitting());
              },
              [](Rig& r) {
                  r.alsoEachPass = {};
                  (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
              }});
    {
        std::unique_ptr<testing::Session> remote;
        spySweep({"keyed by a remote session's PTT", false, false,
                  [&remote](Rig& r) {
                      remote = std::make_unique<testing::Session>(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
                      CHECK(remote->ok());
                      r.openRadio();
                      CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
                      testing::Session* who = remote.get();
                      r.alsoEachPass = [who](int n) {
                          who->beat();
                          if (n % 5 == 0) { holdPtt(*who); }
                      };
                      r.pass(20);
                      CHECK(r.keyed() && Access::tx(r.eng).remoteKeyed());
                  },
                  [&remote](Rig& r) {
                      r.alsoEachPass = {};
                      (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0), remote.get());
                      remote.reset();   // (closed before the engine that owns it goes)
                  }});
    }
    spySweep({"keyed by the web remote's PTT", true, false,
              [](Rig& r) {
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
              },
              [](Rig& r) {
                  r.alsoEachPass = [&r](int) { r.routes->web().beat(); };
                  cascade::net::ControlRequest release;
                  release.transmitPtt = false;
                  (void)r.routes->web().pushPolled(release);
                  (void)r.routes->web().take();
                  for (int i = 0; i < 900 && r.keyed(); ++i) { r.pass(); }
                  r.alsoEachPass = {};
              }});
}

void testServerMoveControls() {
    {
        std::printf("  I: the server comes back to the held frequency: nothing is left to hold\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        useSpyServer(r, peer);
        r.openRadio();
        serverMoves(r, peer, kServerHz);
        expectHeld(r, "gone", kDialHz, kServerHz);
        serverMoves(r, peer, kDialHz);
        expectFollowing(r, kDialHz);
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: the person at the window is as before, on a SpyServer with transmit open\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        useSpyServer(r, peer);
        r.openRadio();
        personTunes(r, kHandHz);
        const double centre = r.s->state().centreHz + 2.0e6;
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_CENTRE, centre)), FOXAPI_OK);
        CHECK(waitDial(r, centre + r.s->state().vfoOffsetHz));
        expectFollowing(r, centre + r.s->state().vfoOffsetHz);
        const double offset = r.s->state().vfoOffsetHz + 12500.0;
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_VFO_OFFSET, offset)), FOXAPI_OK);
        expectFollowing(r, r.s->state().centreHz + offset);
        // held, then the receiver is TUNED somewhere by the person: that centre was asked for
        serverMoves(r, peer, kServerHz);
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_CENTRE, 144.0e6)), FOXAPI_OK);
        CHECK(waitDial(r, 144.0e6 + r.s->state().vfoOffsetHz));
        expectFollowing(r, 144.0e6 + r.s->state().vfoOffsetHz);
    }
    {
        std::printf("  I: a consented remote operator's tune brings the transmitter across, as the person's does\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        useSpyServer(r, peer);
        r.openRadio();
        testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
        CHECK(remote.ok());
        r.alsoEachPass = [&remote](int) { remote.beat(); };
        CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
        serverMoves(r, peer, kServerHz);
        expectHeld(r, "consented", kDialHz, kServerHz);
        const testing::Outcome o = r.run(cmd(FOXAPI_OP_SET_FREQUENCY, kHandHz), &remote);
        CHECK(o.landed && o.result.status == FOXAPI_OK);
        CHECK(waitDial(r, kHandHz));
        expectFollowing(r, kHandHz);
        r.alsoEachPass = {};
    }
    {
        std::printf("  I: moved while transmit was closed: it opens there, as after any outside tune, and the page is told who\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        useSpyServer(r, peer);
        serverMoves(r, peer, kServerHz);
        CHECK(r.fact("tx.outside.hz").empty() && r.fact("tx.dial.held").empty());
        r.openRadio();
        r.pass(8);
        CHECK(sameHz(g_radio->centerFrequencyHz(), kServerHz));
        CHECK_EQ(r.fact("tx.outside.hz"), wholeHz(kServerHz));
        CHECK_EQ(r.fact("tx.outside.by"), std::string("radio-server"));
        CHECK(r.fact("tx.dial.held").empty());
    }
}

// ANY SOURCE, not the SpyServer alone: the fake radio's own driver changes its centre behind the engine's back. No pass runs between the move and what follows it,
// so these do not depend on timing.
void testMoveBetweenAnyTwoReads() {
    std::printf("  I: the radio moves between any two of the engine's reads of it, one read after another across several passes\n");
    Rig r(false);
    r.openRadio();
    int jumped = 0, followed = 0;
    for (int n = 0; n < 80; ++n) {
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kDialHz)), FOXAPI_OK);   // the person's: whatever was held is released
        CHECK(waitDial(r, kDialHz));
        r.pass(4);
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
        g_radio->wentToServer.store(false);
        g_jumpToHz.store(kServerHz - r.s->state().vfoOffsetHz);
        g_jumpAfterReads.store(n);
        for (int i = 0; i < 40 && g_jumpAfterReads.load() >= 0; ++i) { r.pass(); }
        const bool did = g_jumpAfterReads.load() < 0;
        g_jumpAfterReads.store(-1);
        r.pass(6);
        if (!did) { continue; }
        ++jumped;
        if (g_radio->wentToServer.load() || !sameHz(g_radio->centerFrequencyHz(), kDialHz)) {
            if (followed++ < 6) { std::printf("    FAIL moved on read %d: the transmitter went there (now %.1f Hz)\n", n, g_radio->centerFrequencyHz()); }
        }
    }
    CHECK(jumped >= 60);   // the premise: the moves really happened, at that many different reads
    CHECK_EQ(followed, 0);
}

// A RADIO THAT ANSWERS LATE (a stream server that shows the new centre in a later packet, a driver whose call comes back first): the person's tune of it is still
// theirs when it arrives, however many looks the engine takes in between - and what arrives instead, if it is not what was asked, is still a move.
void testRadioThatAnswersLate() {
    std::printf("  I: a radio that answers a tune late\n");
    Rig r(false);
    r.openRadio();
    JumpyRadio* radio = dynamic_cast<JumpyRadio*>(Access::device(r.eng));
    CHECK(radio != nullptr);
    if (radio == nullptr) { return; }
    const auto tuneLate = [&r](double hz) {
        g_latePendingHz.store(0.0);
        g_late.store(true);
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, hz)), FOXAPI_OK);
        for (int i = 0; i < 300 && g_latePendingHz.load() == 0.0; ++i) { r.pass(); }
        CHECK(g_latePendingHz.load() != 0.0);   // (the premise: the radio has the tune and has not moved)
        r.pass(20);                             // many looks while it is still where it was
        g_late.store(false);
    };
    tuneLate(kHandHz);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
    CHECK(r.fact("tx.dial.held").empty());
    radio->land(g_latePendingHz.load());
    CHECK(waitDial(r, kHandHz));
    expectFollowing(r, kHandHz);
    tuneLate(kHandHz + 0.2e6);   // ...and it lands on its own tuning step
    radio->land(g_latePendingHz.load() + 250.0);
    CHECK(waitDial(r, kHandHz + 0.2e6 + 250.0));
    expectFollowing(r, kHandHz + 0.2e6 + 250.0);
    radio->land(radio->centerFrequencyHz() + 3000.0);   // a second move, nothing asked: the answer to the tune has been had
    r.pass(20);
    expectHeld(r, "a second move after a late answer", kHandHz + 0.2e6 + 250.0, r.dial());
    personTunes(r, kHandHz);
    tuneLate(kHandHz + 0.4e6);   // what arrives is nowhere near what was asked
    radio->land(kServerHz - r.s->state().vfoOffsetHz);
    CHECK(waitDial(r, kServerHz));
    r.pass(20);
    expectHeld(r, "a late radio that arrived somewhere else", kHandHz, kServerHz);
    tuneLate(kHandHz + 0.6e6);   // THE PERSON TUNES IT WHILE HELD: nothing is followed until it answers, and then their frequency is
    expectHeld(r, "a late radio not yet answered", kHandHz, r.dial());
    radio->land(g_latePendingHz.load());
    CHECK(waitDial(r, kHandHz + 0.6e6));
    expectFollowing(r, kHandHz + 0.6e6);
    personTunes(r, kHandHz);
}

// OPENING A RADIO CLOSES THE ONE THAT IS OPEN FIRST, and the built-in generator stands in until the new one answers. The person chose the new radio, not the
// generator: the transmitter goes to neither the stand-in nor, if the open fails, anywhere at all.
void testSwitchingRadios() {
    {
        std::printf("  I: the person changes radio with transmit open: theirs is followed, the generator standing in meanwhile is not\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        r.openRadio();
        g_radio->wentToGenerator.store(false);
        const std::string id = peer.sourceId();
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, id.c_str())), FOXAPI_OK);
        for (int i = 0; i < 900 && Access::sourceKind(r.eng) != "spyserver"; ++i) { r.pass(); }
        CHECK_EQ(Access::sourceKind(r.eng), std::string("spyserver"));
        r.pass(30);
        CHECK(!g_radio->wentToGenerator.load());
        expectFollowing(r, r.dial());
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: the person chooses a radio that does not open: the transmitter stays where it was\n");
        Rig r(false);
        r.openRadio();
        g_radio->wentToGenerator.store(false);
        (void)r.run(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, "open-spyserver:spyserver=127.0.0.1:9,timeout=500"));   // nothing listens on port 9 here
        for (int i = 0; i < 900 && (Access::opening(r.eng) || Access::sourceKind(r.eng) != "siggen"); ++i) { r.pass(); }
        r.pass(60);
        CHECK_EQ(Access::sourceKind(r.eng), std::string("siggen"));
        CHECK(!sameHz(r.dial(), kDialHz));   // (the premise: the generator is what is left receiving)
        CHECK(!g_radio->wentToGenerator.load());
        expectHeld(r, "a radio that did not open", kDialHz, r.dial());
        // ...and the choice ended with the open: a source swapped in afterwards with no command is nobody's choice
        Access::dropToGenerator(r.eng);
        r.pass(10);
        expectHeld(r, "swapped after a radio that did not open", kDialHz, r.dial());
        CHECK(!g_radio->wentToGenerator.load());
        personTunes(r, kHandHz);
    }
}

// LANE E42: WHAT THE RADIO THE PERSON CHOSE SHOWS AT ITS FIRST LOOK. When the open is over the engine carries the old dial across to the new radio (a tune), and the
// transmitter follows the new radio once it is in place. The first look can find the radio anywhere: on a stale message of its server's (the centre it had before the
// tune), or still on its start-up figure because it has not answered the tune yet. Neither is the dial the person asked for, and neither may take the transmitter: it
// stays where it was, and says so, until the radio is on what was asked. Found in the integration lane's suite run (section I failed once under load: the transmitter
// went to the SpyServer's start-up figure 100.0 MHz + the 300 kHz offset and stayed there). The radio here is the stand-in of g_spyAsFake, so that each figure is
// given on purpose, at the points the interleavings of lane E42's report (REPORT-E42.md) name, not left to the thread that reads a socket.
// THE WAITS ARE RANDOM: how many passes run between the choice and the look, and how long the open is held, differ from run to run (the seed is printed, and
// FOXSDR_E42_SEED sets it), because every figure the test asserts is true whatever the timing - that is what is being tested.
void testNewRadioFirstLook() {
    unsigned seed = static_cast<unsigned>(std::chrono::steady_clock::now().time_since_epoch().count());
    if (const char* given = std::getenv("FOXSDR_E42_SEED")) { seed = static_cast<unsigned>(std::strtoul(given, nullptr, 10)); }
    std::printf("    (seed %u)\n", seed);
    std::mt19937 rng(seed);
    const auto some = [&rng](int lo, int hi) { return lo + static_cast<int>(rng() % static_cast<unsigned>(hi - lo + 1)); };
    struct Reset {
        ~Reset() {
            g_spyAsFake.store(false);
            g_staleOnTune.store(false);
            g_late.store(false);
            engine_api_test::fakeRadioOpenDelayMs().store(0);
        }
    } reset;
    g_spyAsFake.store(true);
    const std::string id = "open-spyserver:spyserver=127.0.0.1:9";   // (nothing is dialled: the radio is the stand-in)
    const auto choose = [&id](Rig& r) {
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, id.c_str())), FOXAPI_OK);
        for (int i = 0; i < 900 && Access::sourceKind(r.eng) != "spyserver"; ++i) { r.pass(); }
        CHECK_EQ(Access::sourceKind(r.eng), std::string("spyserver"));
    };
    {
        std::printf("  I: the radio the person chose shows a stale figure at its first look: the transmitter is not taken there, and follows once the radio is on what was asked\n");
        Rig r(false);
        r.openRadio();
        g_staleHz.store(100.0e6);   // (a SpyServer's start-up centre)
        g_staleOnTune.store(true);
        choose(r);
        g_staleOnTune.store(false);
        JumpyRadio* radio = dynamic_cast<JumpyRadio*>(Access::device(r.eng));
        CHECK(radio != nullptr);
        r.pass(some(1, 80));
        CHECK(!sameHz(r.dial(), kDialHz));   // (the premise: the receiver does show the stale figure)
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));   // THE POINT: the transmitter is where it was, not on the stale figure
        expectHeld(r, "a stale first reading", kDialHz, r.dial());
        if (radio == nullptr) { return; }
        radio->land(kDialHz - r.s->state().vfoOffsetHz);   // the server's answer to the carried-across tune
        CHECK(waitDial(r, kDialHz));
        expectFollowing(r, kDialHz);
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: ...and the radio is replaced before it settled: nobody chose the next one, the transmitter is not taken to it\n");
        Rig r(false);
        r.openRadio();
        g_radio->wentToGenerator.store(false);
        g_staleHz.store(100.0e6);
        g_staleOnTune.store(true);
        choose(r);
        g_staleOnTune.store(false);
        r.pass(some(1, 40));
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
        Access::dropToGenerator(r.eng);   // a source swapped in with no command
        r.pass(some(1, 40));
        CHECK(!sameHz(r.dial(), kDialHz));
        CHECK(!g_radio->wentToGenerator.load());
        expectHeld(r, "replaced before it settled", kDialHz, r.dial());
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: the radio the person chose has not answered the tune it was given: the transmitter is not taken to its start-up figure\n");
        Rig r(false);
        r.openRadio();
        g_late.store(true);
        g_latePendingHz.store(0.0);
        choose(r);
        JumpyRadio* radio = dynamic_cast<JumpyRadio*>(Access::device(r.eng));
        CHECK(radio != nullptr);
        r.pass(some(1, 80));
        CHECK(g_latePendingHz.load() != 0.0);   // (the premise: the radio has the carried-across tune and has not moved)
        CHECK(!sameHz(r.dial(), kDialHz));
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
        expectHeld(r, "a radio that has not answered", kDialHz, r.dial());
        if (radio == nullptr) { return; }
        g_late.store(false);
        radio->land(g_latePendingHz.load());
        CHECK(waitDial(r, kDialHz));
        expectFollowing(r, kDialHz);
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: the open is held a while, the generator stands in: no pass in that time takes the transmitter to it, and the radio's own figure is followed after\n");
        Rig r(false);
        r.openRadio();
        g_radio->wentToGenerator.store(false);
        engine_api_test::fakeRadioOpenDelayMs().store(some(150, 700));   // (the open takes this long on its worker)
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, id.c_str())), FOXAPI_OK);
        int opening = 0;
        for (int i = 0; i < 900 && Access::sourceKind(r.eng) != "spyserver"; ++i) {
            r.pass();
            if (Access::opening(r.eng)) { ++opening; }
        }
        CHECK(opening > 10);   // (the premise: many passes with the open still on its way and the generator in place)
        CHECK(!g_radio->wentToGenerator.load());
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
        engine_api_test::fakeRadioOpenDelayMs().store(0);
        r.pass(30);
        CHECK(!g_radio->wentToGenerator.load());
        expectFollowing(r, kDialHz);   // (carried across, answered at once)
        personTunes(r, kHandHz);
    }
}

void testAnyDriverMove() {
    {
        std::printf("  I: a driver that moves its own centre, and a nudge in the very same pass\n");
        Rig r(false);
        r.openRadio();
        CHECK(Access::device(r.eng)->setCenterFrequencyHz(kServerHz - r.s->state().vfoOffsetHz));
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_VFO_OFFSET, r.s->state().vfoOffsetHz + 1000.0)), FOXAPI_OK);
        r.pass(10);
        CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));
        CHECK_EQ(r.fact("tx.dial.held"), wholeHz(kDialHz));
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: the person's own frequency in the very pass of a move is theirs at once\n");
        Rig r(false);
        r.openRadio();
        CHECK(Access::device(r.eng)->setCenterFrequencyHz(kServerHz - r.s->state().vfoOffsetHz));
        personTunes(r, kHandHz);   // no pass has seen the move yet
    }
    {
        std::printf("  I: one of the engine's own jobs writing back the centre it read does not make it asked for\n");
        Rig r(false);
        r.openRadio();
        CHECK(Access::device(r.eng)->setCenterFrequencyHz(kServerHz - r.s->state().vfoOffsetHz));
        Access::rewriteCentre(r.eng);   // before any pass has seen the move
        r.pass(10);
        expectHeld(r, "written back before a pass", kDialHz, kServerHz);
        Access::rewriteCentre(r.eng);   // and after
        r.pass(10);
        expectHeld(r, "written back after a pass", kDialHz, kServerHz);
        personTunes(r, kHandHz);
    }
    {
        std::printf("  I: a receive source swapped with no command is a move too; the person choosing one is not\n");
        spy_peer::Peer peer;
        CHECK(peer.start());
        Rig r(false);
        r.openRadio();
        Access::dropToGenerator(r.eng);
        r.pass(10);
        CHECK(!sameHz(r.dial(), kDialHz));   // (the premise: the generator is somewhere else)
        expectHeld(r, "swapped", kDialHz, r.dial());
        // the person chooses the SpyServer while transmit is open: its frequency is theirs, and followed
        const std::string id = peer.sourceId();
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, id.c_str())), FOXAPI_OK);
        for (int i = 0; i < 900 && Access::sourceKind(r.eng) != "spyserver"; ++i) { r.pass(); }
        CHECK_EQ(Access::sourceKind(r.eng), std::string("spyserver"));
        r.pass(20);
        expectFollowing(r, r.dial());
    }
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
    {"engine/engine.cpp", 5, "OUTSIDE: a plugin's queued control (held in applyPluginApi). OWN: the window's local queue; the function itself and its all-radios loop; FOXAPP_OP_UNATTENDED_SELECT's own SELECT_SOURCE (vehicle mode's receive watchdog: an app op that is LOCAL only, in no outside profile and not on the allow-list, so no outside program reaches it - test_engine_api_receive_only, onlyThisMachineSetsIt)"},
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

// THE TRANSMIT FREQUENCY is worked out from the receive dial in these places alone, each by the dial the transmitter may follow (Engine::TxDial, section I). A
// receive source that moves its own centre needs no entry to be held, whatever it is.
const Pinned kTransmitFrequency[] = {
    {"core/tx_frequency.hpp", 1, "the function itself"},
    {"engine/engine.cpp", 3, "the follow, the figure the pages letter and the naming"},
};
// Route 14, THE RECEIVER'S OWN SERVER: where a driver takes a centre the other end sent, with no tune of ours. Read from the drivers on 2026-12-01.
struct OwnMove {
    const char* file;
    const char* needle;
    int count;
};
const OwnMove kOwnMoves[] = {
    {"source/spyserver_source.cpp", "syncIqCenter.store(", 2},   // the synchronisation message, and our own tune
    {"source/aaronia_source.cpp", "center.store(", 1},          // every stream packet that carries a frequency
    {"source/sdrconnect_source.cpp", "props[e.property] =", 1},   // every property SDRconnect pushes, the centre among them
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
    pinCalls("a transmit frequency worked out from the receive dial", kTransmitFrequency, {"txFrequencyHz("}, true);
    for (const OwnMove& m : kOwnMoves) {
        const std::string text = codeOf(fs::path(CASCADE_SOURCE_ROOT) / "src" / m.file);
        int n = 0;
        for (std::size_t at = text.find(m.needle); at != std::string::npos; at = text.find(m.needle, at + 1)) { ++n; }
        if (n != m.count) { std::printf("    FAIL a driver's own move: src/%s has %d of '%s', the list says %d\n", m.file, n, m.needle, m.count); }
        CHECK_EQ(n, m.count);
    }
    // Every tune of the receiver goes through the view that remembers what was asked: none goes round it
    {
        const std::string engine = codeOf(fs::path(CASCADE_SOURCE_ROOT) / "src" / "engine" / "engine.cpp");
        CHECK(engine.find("rawSource().setCenterFrequencyHz") == std::string::npos);
        CHECK(engine.find("txFrequencyHz(transmitSplit_, transmitSplitHz_, std::max(0.0, currentAbsoluteHz()))") == std::string::npos);
    }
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

// With no argument every section runs (what ctest does). An argument names sections by their letters, "A" to "I", for a run of those alone (e.g. "DF"). "W": section I's radio changes alone; "N": its new radio's first look alone; "L": its late radio alone.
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
    if (only == "W") { testSwitchingRadios(); }
    if (only == "N") { testNewRadioFirstLook(); }
    if (only == "L") { testRadioThatAnswersLate(); }
    if (only == "Q") { testTwoQuickTunesOnTheLane(); testVfoKeysEndTheHold(); testWhatCountsAsAsked(); }
    if (wanted('I')) {
        testServerMovesInEveryState();
        testServerMoveControls();
        testAnyDriverMove();
        testMoveBetweenAnyTwoReads();
        testSwitchingRadios();
        testNewRadioFirstLook();
        testRadioThatAnswersLate();
        testTwoQuickTunesOnTheLane();
        testVfoKeysEndTheHold();
        testWhatCountsAsAsked();
    }
    return check::finish("test_engine_api_remote_tx");
}
