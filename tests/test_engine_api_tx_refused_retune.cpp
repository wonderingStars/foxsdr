// test_engine_api_tx_refused_retune.cpp - A REFUSED RETUNE IS NEVER FOLLOWED BY A KEY ON THE OLD FREQUENCY (lane E14, 2026-11-30).
//
// THE DEFECT THIS HOLDS SHUT (v0.99.117, found by reading code): the dial moves to a frequency the transmit radio refuses (outside its range), the engine only records the
// error (Engine::followTransmitFrequency), and the next key press keys the radio - on whatever frequency the board already holds, while the screen shows the dial's.
// A carrier on a frequency nobody chose.
//
// THE RULE: the radio is not keyed - start() is never called, no sample is written - while the last retune failed or the radio is not within 1 Hz of the wanted
// transmit frequency (split included). It is refused at the one place every key goes through (Transmitter::tick -> keyDownLocked), it says why, and it clears by
// itself when a retune succeeds. The frequency is still frozen while keyed (docs/engine-stage4.md 6.31).
//
// THE RADIO IS A LEDGER (RangeSink): nothing here keys a real transmitter.
//
//   A  the Transmitter alone: PTT, latch, remote hold and plugin key, each after a refused retune;
//   B  the engine, one case per key route: a local session's latch, a local session's PTT, a remote session's PTT (with consent), the web server's session
//      (with consent), a dial move and a key press in one batch. (The plugin's key is in test_engine_api_txplugin, which has the module.)
//   C  SPLIT onto a refused frequency; a transmitter OPENED while the dial is already refused; a radio that says yes to a retune and does not move;
//   D  it clears by itself: a new frequency the radio takes, and the very frequency it was on before (which is written again, not assumed);
//   E  the freeze is unchanged: a refused frequency reached while keyed does not unkey, and the next key after the release is refused;
//   F  the real driver, source::PlutoTx, against the fake IIOD daemon on 127.0.0.1.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "check.hpp"
#include "core/transmitter.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "iiod_fake_server.hpp"
#include "source/tx_sink.hpp"
#include "web_seat.hpp"

namespace cc = cascade::core;
using cascade::engine::Engine;
using testing::cmd;
using testing::kAllGrants;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
bool sameHz(double a, double b) { return std::fabs(a - b) < 1.0; }

constexpr double kLoHz = 70.0e6;
constexpr double kHiHz = 6.0e9;
constexpr double kBoardHolds = 145.5e6;   // what the board is on before anything is asked of it
constexpr double kGoodHz = 101.0e6;       // inside the range
constexpr double kRefusedHz = 50.0e6;     // outside it
constexpr double kOtherGoodHz = 102.0e6;
const char* const kSentence = "not on the wanted transmit frequency";

// A transmit radio that refuses a frequency outside its range, as PlutoTx::setCenterFrequencyHz does, and keeps the frequency it had.
class RangeSink final : public cascade::source::IqSink {
public:
    bool start() override {
        ++starts;
        keyedAtHz.store(hz_.load());
        running_ = true;
        return true;
    }
    void stop() override { running_ = false; }
    void finish() override { stop(); }
    bool running() const override { return running_; }
    double sampleRateHz() const override { return 480000.0; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return hz_.load(); }
    bool setCenterFrequencyHz(double hz) override {
        ++retunes;
        if (hz < kLoHz || hz > kHiHz) {
            error_ = "this test radio transmits between 70 MHz and 6000 MHz";
            return false;
        }
        if (!ignoreRetunes) { hz_.store(hz); }
        return true;
    }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = kLoHz;
        hi = kHiHz;
        return true;
    }
    bool sampleRateRangeHz(double& lo, double& hi) const override {
        lo = 2.083e6;
        hi = 61.44e6;
        return true;
    }
    bool gainRangeDb(double& lo, double& hi) const override {
        lo = -89.75;
        hi = 0.0;
        return true;
    }
    double gainDb() const override { return -89.75; }
    bool setGainDb(double) override { return true; }
    std::size_t write(const std::complex<float>*, std::size_t n) override {
        if (!running_) { return 0; }
        samples += n;
        return n;
    }
    bool faulted() const override { return false; }
    const char* name() const override { return "range-limited test transmitter"; }
    const char* lastError() const override { return error_.c_str(); }

    std::atomic<int> starts{0};
    std::atomic<int> retunes{0};
    std::atomic<unsigned long long> samples{0};
    std::atomic<double> keyedAtHz{0.0};
    std::atomic<bool> ignoreRetunes{false};

private:
    std::atomic<bool> running_{false};
    std::atomic<double> hz_{kBoardHolds};
    std::string error_;
};

RangeSink* g_radio = nullptr;   // the radio the engine was last handed (the engine owns it)
std::unique_ptr<cascade::source::IqSink> makeRange() {
    auto r = std::make_unique<RangeSink>();
    g_radio = r.get();
    return r;
}

}  // namespace

namespace cascade::gui {
// The friend the Engine names for its tests.
struct AppWindowTestAccess {
    static void useRangeRadio(Engine& e) { e.txSinkForTest_ = &makeRange; }
    static bool held(Engine& e) { return e.transmitter_.frequencyHeld(); }
    static bool transmitting(Engine& e) { return e.transmitter_.transmitting(); }
    static std::string transmitError(Engine& e) { return e.transmitError_; }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

// ---- A: the transmitter alone -------------------------------------------------------------------------------------------------------
void testTransmitterRefusesToKey() {
    std::printf("  A: the transmitter: no key of any kind after a refused retune\n");
    struct Kind {
        const char* name;
        std::function<void(cc::Transmitter&)> down;
        std::function<bool(cc::Transmitter&)> stillAsked;
    };
    const Kind kinds[] = {
        {"PTT", [](cc::Transmitter& t) { t.setPttHeld(true); }, [](cc::Transmitter& t) { return t.pttHeld(); }},
        {"latch", [](cc::Transmitter& t) { t.setLatched(true); }, [](cc::Transmitter& t) { return t.latched(); }},
        {"remote hold", [](cc::Transmitter& t) { t.keyRemote(); }, [](cc::Transmitter& t) { return t.remoteKeyed(); }},
        {"plugin key", [](cc::Transmitter& t) { t.setPluginKey(true); }, [](cc::Transmitter& t) { return t.pluginKeyRequested(); }},
    };
    for (const Kind& k : kinds) {
        cc::Transmitter tx;
        auto owned = std::make_unique<RangeSink>();
        RangeSink* radio = owned.get();
        tx.setSink(std::move(owned));
        CHECK(tx.retuneHz(kGoodHz) == cc::Transmitter::Retune::Done);
        CHECK(tx.retuneHz(kRefusedHz) == cc::Transmitter::Retune::Failed);
        CHECK(radio->centerFrequencyHz() == kGoodHz);   // (the premise: the board is still where it was)
        tx.frontEndAlive();
        k.down(tx);
        for (int i = 0; i < 20; ++i) {
            tx.frontEndAlive();
            tx.tick();
            sleepMs(2);
        }
        if (radio->starts.load() != 0 || radio->samples.load() != 0u) {
            std::printf("    FAIL the %s keyed the radio on %.1f Hz while %.1f Hz was wanted (%d start(s), %llu samples)\n", k.name, radio->keyedAtHz.load(),
                        kRefusedHz, radio->starts.load(), radio->samples.load());
        }
        CHECK_EQ(radio->starts.load(), 0);
        CHECK(radio->samples.load() == 0u);
        CHECK(!tx.transmitting());
        CHECK(!k.stillAsked(tx));   // the request is dropped, not left to key later
        const std::string why = tx.lastAutoUnkeyReason();
        if (why.find(kSentence) == std::string::npos) { std::printf("    FAIL the %s was refused without saying why: \"%s\"\n", k.name, why.c_str()); }
        CHECK(why.find(kSentence) != std::string::npos);
        tx.stop();
    }
}

// ---- the engine rig ----------------------------------------------------------------------------------------------------------------
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    std::function<void()> alsoBeat;   // another session that must stay answering (the remote's, the web seat's)
    explicit Rig(bool open = true) {
        g_radio = nullptr;
        eng.configureApi("testHooks=1;token=s3cret");
        eng.initialise();
        eng.controlPass();
        Access::useRangeRadio(eng);
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s->ok());
        pass(2);
        CHECK_EQ(run(cmd(FOXAPI_OP_SET_FREQUENCY, kGoodHz)).status(), FOXAPI_OK);   // the DIAL (SET_CENTRE would leave the VFO offset on top of it)
        pass(2);
        if (open) { openRadio(); }
    }
    void openRadio() {
        CHECK_EQ(run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
        pass(3);
        CHECK(g_radio != nullptr);
    }
    void pass(int n = 1) {
        for (int i = 0; i < n; ++i) {
            s->beat();
            if (alsoBeat) { alsoBeat(); }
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
        for (int i = 0; i < 40 && !o.landed; ++i) {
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
    bool keyed() { return (s->state().flags & FOXAPI_RX_TX_KEYED) != 0u; }
    double dial() { return s->state().tunedHz; }
    // The radio is on kGoodHz and the dial then goes where the radio refuses to follow.
    void dialToRefused() {
        CHECK(sameHz(g_radio->centerFrequencyHz(), kGoodHz));
        CHECK_EQ(run(cmd(FOXAPI_OP_SET_FREQUENCY, kRefusedHz)).status(), FOXAPI_OK);
        pass(3);
        CHECK(sameHz(dial(), kRefusedHz));                        // the premise: the dial did go there
        CHECK(sameHz(g_radio->centerFrequencyHz(), kGoodHz));     // the premise: the radio did not
    }
};

// THE ASSERTION EVERY ROUTE SHARES: nothing keyed, nothing sent, and the operator told why.
void expectNotKeyed(Rig& r, const char* route) {
    if (g_radio->starts.load() != 0 || g_radio->samples.load() != 0u) {
        std::printf("    FAIL %s keyed the radio: start() %d time(s), %llu samples, on %.1f Hz while the dial is at %.1f Hz\n", route, g_radio->starts.load(),
                    g_radio->samples.load(), g_radio->keyedAtHz.load(), r.dial());
    }
    CHECK_EQ(g_radio->starts.load(), 0);
    CHECK(g_radio->samples.load() == 0u);
    CHECK(!Access::transmitting(r.eng));
    CHECK(!Access::held(r.eng));
    CHECK(!r.keyed());
}
void expectSaidWhy(Rig& r, const char* route) {
    const FoxReceiverState st = r.s->state();
    const std::string why = st.txUnkeyReason;
    if (why.find(kSentence) == std::string::npos) { std::printf("    FAIL %s: the published reason is \"%s\"\n", route, why.c_str()); }
    CHECK(why.find(kSentence) != std::string::npos);
}

// ---- B: one case per key route -----------------------------------------------------------------------------------------------------
void testLocalLatch() {
    std::printf("  B1: a local session's LATCH after a refused retune\n");
    Rig r;
    r.dialToRefused();
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "a local LATCH");
    expectSaidWhy(r, "a local LATCH");
    // ...and pressed again, as an interface's latch key does (LATCH 0, then LATCH 1): still refused.
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
    sleepMs(FOXAPI_LATCH_REARM_MS / 4);
    for (int i = 0; i < 12; ++i) { r.pass(10); }
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "a second local LATCH");
}

void testLocalPtt() {
    std::printf("  B2: a local session's PTT, held and re-asserted\n");
    Rig r;
    r.dialToRefused();
    for (int i = 0; i < 15; ++i) {
        (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));
        r.pass(2);
    }
    expectNotKeyed(r, "a local PTT");
    expectSaidWhy(r, "a local PTT");
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
}

void testRemotePtt() {
    std::printf("  B3: a remote session's PTT, with the local operator's consent\n");
    Rig r;
    testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
    CHECK(remote.ok());
    r.alsoBeat = [&remote] { remote.beat(); };
    r.dialToRefused();
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)).status(), FOXAPI_OK);
    for (int i = 0; i < 10; ++i) {
        (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1), &remote);
        r.pass(2);
    }
    expectNotKeyed(r, "a remote session's PTT");
    expectSaidWhy(r, "a remote session's PTT");
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0), &remote);
    r.alsoBeat = {};
}

void testWebPtt() {
    std::printf("  B4: the web remote's PTT (the web server's session), with consent\n");
    Rig r;
    web_test::WebSeat web;
    CHECK(web.open(r.eng));
    r.alsoBeat = [&web] { web.beat(); };
    r.dialToRefused();
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)).status(), FOXAPI_OK);
    cascade::net::ControlRequest press;
    press.transmitPtt = true;
    int accepted = 0;
    for (int i = 0; i < 10; ++i) {
        CHECK(web.pushPolled(press));
        r.pass(3);
        for (const FoxCommandResult& x : web.take()) {
            if (x.op == FOXAPI_OP_TX_PTT && x.status == FOXAPI_OK) { ++accepted; }
        }
    }
    CHECK(accepted > 0);   // the premise: the browser's key did reach the transmitter (it was not refused for another reason)
    expectNotKeyed(r, "the web remote's PTT");
    expectSaidWhy(r, "the web remote's PTT");
    cascade::net::ControlRequest release;
    release.transmitPtt = false;
    CHECK(web.pushPolled(release));
    r.pass(3);
    r.alsoBeat = {};
}

void testDialAndKeyInOneBatch() {
    std::printf("  B5: the dial moved to a refused frequency and the key pressed in ONE batch\n");
    Rig r;
    FoxCommand batch[2] = {cmd(FOXAPI_OP_SET_FREQUENCY, kRefusedHz), cmd(FOXAPI_OP_TX_LATCH, 0, 1)};
    FoxSubmitResult results[2] = {};
    for (auto& x : results) { x.structSize = sizeof(x); }
    CHECK(api()->submit(r.s->raw(), batch, 2, results) >= 0);
    CHECK_EQ(results[0].status, FOXAPI_OK);
    CHECK_EQ(results[1].status, FOXAPI_OK);
    r.pass(6);
    CHECK(sameHz(r.dial(), kRefusedHz));
    expectNotKeyed(r, "a batch of dial move and LATCH");
    expectSaidWhy(r, "a batch of dial move and LATCH");
}

// ---- C: the other ways to be off frequency ------------------------------------------------------------------------------------------
void testSplitOntoARefusedFrequency() {
    std::printf("  C1: SPLIT onto a frequency the radio refuses, the dial somewhere it takes\n");
    Rig r;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_SET_SPLIT, kRefusedHz, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(sameHz(r.dial(), kGoodHz));
    CHECK(sameHz(g_radio->centerFrequencyHz(), kGoodHz));
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "a LATCH in SPLIT");
    expectSaidWhy(r, "a LATCH in SPLIT");
}

void testOpenedWhileTheDialIsRefused() {
    std::printf("  C2: a transmitter opened while the dial is already where it cannot go\n");
    Rig r(/*open=*/false);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, kRefusedHz)).status(), FOXAPI_OK);
    r.pass(3);
    r.openRadio();
    CHECK(sameHz(g_radio->centerFrequencyHz(), kBoardHolds));   // the frequency the board happened to hold
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "the first LATCH after the open");
    expectSaidWhy(r, "the first LATCH after the open");
}

void testRadioThatSaysYesAndDoesNotMove() {
    std::printf("  C3: a radio that accepts a retune and does not move: not within 1 Hz, so not keyed\n");
    Rig r;
    g_radio->ignoreRetunes = true;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, kOtherGoodHz)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(sameHz(g_radio->centerFrequencyHz(), kGoodHz));
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "a LATCH on a radio that did not move");
    expectSaidWhy(r, "a LATCH on a radio that did not move");
}

// ---- D: it clears by itself ---------------------------------------------------------------------------------------------------------
void latchAgain(Rig& r) {
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));   // (the interface's latch key: LATCH 0, then LATCH 1)
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(FOXAPI_LATCH_REARM_MS + 100);
    while (std::chrono::steady_clock::now() < until) { r.pass(); }
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
}

void testClearsWhenARetuneSucceeds(double backTo, const char* what) {
    std::printf("  D: the refusal clears by itself when a retune succeeds (%s)\n", what);
    Rig r;
    r.dialToRefused();
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(5);
    expectNotKeyed(r, "the LATCH before the dial came back");
    CHECK(!Access::transmitError(r.eng).empty());   // the radio's own reason is on record while it refuses
    const int retunesBefore = g_radio->retunes.load();
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, backTo)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(sameHz(r.dial(), backTo));
    CHECK(g_radio->retunes.load() > retunesBefore);   // after a failure the frequency is WRITTEN again, never assumed
    CHECK(sameHz(g_radio->centerFrequencyHz(), backTo));
    CHECK_EQ(Access::transmitError(r.eng), std::string());
    CHECK_EQ(std::string(r.s->state().txError), std::string());
    latchAgain(r);
    CHECK(r.keyed());
    CHECK_EQ(g_radio->starts.load(), 1);
    CHECK(sameHz(g_radio->keyedAtHz.load(), backTo));
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
    r.pass(3);
    CHECK(!r.keyed());
}

// ---- E: the freeze is what it was ---------------------------------------------------------------------------------------------------
void testFreezeUnchanged() {
    std::printf("  E: keyed, then the dial goes where the radio cannot: the carrier is held; the next key is refused\n");
    Rig r;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    const int retunes = g_radio->retunes.load();
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, kRefusedHz)).status(), FOXAPI_OK);
    r.pass(5);
    CHECK(r.keyed());                                  // not unkeyed by the guard
    CHECK_EQ(g_radio->starts.load(), 1);
    CHECK_EQ(g_radio->retunes.load(), retunes);        // the radio was not even asked
    CHECK(sameHz(g_radio->centerFrequencyHz(), kGoodHz));
    latchAgain(r);                                     // released, and pressed again on the refused dial
    CHECK(!r.keyed());
    CHECK_EQ(g_radio->starts.load(), 1);               // no second key-down
    expectSaidWhy(r, "the LATCH after the release");
}

// ---- F: the real driver -------------------------------------------------------------------------------------------------------------
// source::PlutoTx, the one transmit radio driver the product has, talking to the fake IIOD daemon on 127.0.0.1 (tests/iiod_fake_server.hpp: no board, no RF). The stock
// board publishes a transmit range of 325 - 3800 MHz and holds 2400 MHz, as whatever used it last left it. Its start() writes no frequency, so a key given while the dial
// is outside that range would be a carrier on 2400 MHz.
void testTheRealPlutoDriver() {
    std::printf("  F: PlutoTx against the fake IIOD daemon: a dial the board refuses is not keyed on the board's own 2400 MHz\n");
    cascade::test::FakeTxIiod board;
    std::string err;
    CHECK(board.start(err));
    cascade::test::stockTxBoard(board);
    Rig r(/*open=*/false);   // the dial is at 101 MHz: outside the stock board's range
    const std::string args = "uri=ip:127.0.0.1:" + std::to_string(static_cast<unsigned>(board.port()));
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, args.c_str())).status(), FOXAPI_OK);
    const auto openBy = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while ((r.s->state().flags & FOXAPI_RX_TX_AVAILABLE) == 0u && std::chrono::steady_clock::now() < openBy) { r.pass(); }
    CHECK((r.s->state().flags & FOXAPI_RX_TX_AVAILABLE) != 0u);   // the premise: the real driver opened
    r.pass(3);
    const std::string kLo = "ad9361-phy/out/altvoltage1/frequency";
    const std::string kPowerdown = "ad9361-phy/out/altvoltage1/powerdown";
    CHECK_EQ(board.attr(kLo), std::string("2400000000"));
    // What keying a Pluto looks like on the wire: the transmit oscillator powered up, the DAC buffer opened, samples written.
    const auto wire = [&board](const char* prefix) {
        std::size_t n = 0;
        for (std::size_t c = 0; c < board.connections(); ++c) {
            for (const std::string& line : board.commands(c)) {
                if (line.rfind(prefix, 0) == 0) { ++n; }
            }
        }
        return n;
    };
    const char* const kLoUp = "WRITE ad9361-phy OUTPUT altvoltage1 powerdown 2 | 0";
    CHECK_EQ(wire(kLoUp), 0u);
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1));
    r.pass(8);
    if (wire(kLoUp) != 0u || board.writeBufCount() != 0u) {
        std::printf("    FAIL the Pluto was keyed with its LO at %s Hz while the dial is at %.0f Hz (%zu WRITEBUF(s))\n", board.attr(kLo).c_str(), r.dial(),
                    board.writeBufCount());
    }
    CHECK_EQ(wire(kLoUp), 0u);
    CHECK_EQ(wire("OPEN "), 0u);
    CHECK_EQ(board.writeBufCount(), 0u);
    CHECK_EQ(board.attr(kPowerdown), std::string("1"));
    CHECK(!Access::transmitting(r.eng));
    CHECK(!r.keyed());
    expectSaidWhy(r, "a LATCH on the Pluto");
    CHECK(std::string(r.s->state().txError).find("outside") != std::string::npos);   // and the driver's own reason is on record
    // The dial comes inside the board's range: written to the board, and now it keys - on that frequency.
    CHECK_EQ(r.run(cmd(FOXAPI_OP_SET_FREQUENCY, 433.5e6)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK_EQ(board.attr(kLo), std::string("433500000"));
    CHECK_EQ(std::string(r.s->state().txError), std::string());
    latchAgain(r);
    CHECK(r.keyed());
    CHECK(wire(kLoUp) >= 1u);
    CHECK_EQ(board.attr(kLo), std::string("433500000"));
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
    r.pass(5);
    CHECK(!r.keyed());
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_CLOSE)).status(), FOXAPI_OK);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    engine_api_test::hermetic("tx_refused_retune");
    std::printf("test_engine_api_tx_refused_retune\n");
    testTransmitterRefusesToKey();
    testLocalLatch();
    testLocalPtt();
    testRemotePtt();
    testWebPtt();
    testDialAndKeyInOneBatch();
    testSplitOntoARefusedFrequency();
    testOpenedWhileTheDialIsRefused();
    testRadioThatSaysYesAndDoesNotMove();
    testClearsWhenARetuneSucceeds(kOtherGoodHz, "a new frequency");
    testClearsWhenARetuneSucceeds(kGoodHz, "back to the frequency the radio is on");
    testFreezeUnchanged();
    testTheRealPlutoDriver();
    return check::finish("test_engine_api_tx_refused_retune");
}
