// test_engine_api_tx_limits.cpp - WHAT ENDS A TRANSMISSION THAT NOTHING USED TO END, against the real engine through the C table (lane E14, 2026-11-30; findings
// D2, D5 and D6 of the transmit scope page, all found by reading shipped 0.99.117). The radio is a ledger: nothing here keys a real transmitter.
//
//   D2  a HELD PTT has a time-out (180 s; the setting "tx.ptt_timeout_s", 10 to 600, which cannot be switched off). The rules are held with a turned clock in
//       test_tx_key_rules (R9); here the setting goes in by the engine's own op and a real hold of the shortest time it allows is ended by the engine.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/transmitter.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "source/tx_sink.hpp"

namespace cc = cascade::core;
using cascade::engine::Engine;
using testing::cmd;
using testing::kAllGrants;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

class LedgerSink final : public cascade::source::IqSink {
public:
    bool start() override {
        ++starts;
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
        hz_.store(hz);
        return true;
    }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        lo = 70.0e6;
        hi = 6.0e9;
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
    double gainDb() const override { return gain_.load(); }
    bool setGainDb(double db) override {
        gain_.store(db);
        return true;
    }
    std::size_t write(const std::complex<float>*, std::size_t n) override {
        if (!running_) { return 0; }
        samples += n;
        return n;
    }
    bool faulted() const override { return false; }
    const char* name() const override { return "ledger transmit radio"; }
    const char* lastError() const override { return ""; }

    std::atomic<int> starts{0};
    std::atomic<unsigned long long> samples{0};

private:
    std::atomic<bool> running_{false};
    std::atomic<double> hz_{145.5e6};
    std::atomic<double> gain_{-89.75};
};

LedgerSink* g_radio = nullptr;
std::unique_ptr<cascade::source::IqSink> makeLedger() {
    auto r = std::make_unique<LedgerSink>();
    g_radio = r.get();
    return r;
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void useLedger(Engine& e) { e.txSinkForTest_ = &makeLedger; }
    static cc::Transmitter& tx(Engine& e) { return e.transmitter_; }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    Rig() {
        g_radio = nullptr;
        eng.configureApi("testHooks=1");
        eng.initialise();
        eng.controlPass();
        Access::useLedger(eng);
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s->ok());
        pass(2);
        CHECK_EQ(run(cmd(FOXAPI_OP_SET_FREQUENCY, 145.5e6)).status(), FOXAPI_OK);
        CHECK_EQ(run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")).status(), FOXAPI_OK);
        pass(3);
        CHECK(g_radio != nullptr);
    }
    void pass(int n = 1) {
        for (int i = 0; i < n; ++i) {
            s->beat();
            eng.controlPass();
            sleepMs(3);
        }
    }
    testing::Outcome run(const FoxCommand& c) {
        testing::Outcome o;
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(s->raw(), &c, 1, &sr);
        o.submitStatus = n < 0 ? n : sr.status;
        if (o.submitStatus != FOXAPI_OK) { return o; }
        for (int i = 0; i < 40 && !o.landed; ++i) {
            pass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(s->raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    o.landed = true;
                    o.result = r[k];
                }
            }
        }
        return o;
    }
    std::int32_t setting(const std::string& key, const std::string& value) {
        const std::string text = key + "\x1F" + value;
        return run(cmd(FOXAPP_OP_WIREC_SETTING, 0, 0, text.c_str())).status();
    }
    bool keyed() { return (s->state().flags & FOXAPI_RX_TX_KEYED) != 0u; }
    std::string unkeyReason() { return s->state().txUnkeyReason; }
};

// ---- D2: the held PTT's time-out -------------------------------------------------------------------------------------------------
void testPttTimeoutSetting() {
    std::printf("  D2: the setting: 10 to 600 seconds, and no value that switches it off\n");
    Rig r;
    for (const char* bad : {"0", "-1", "9", "601", "100000"}) {
        const std::int32_t st = r.setting("tx.ptt_timeout_s", bad);
        if (st != FOXAPI_OUT_OF_RANGE) { std::printf("    FAIL tx.ptt_timeout_s=%s answered %d\n", bad, st); }
        CHECK_EQ(st, FOXAPI_OUT_OF_RANGE);
    }
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "off"), FOXAPI_BAD_ARGUMENT);
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "600"), FOXAPI_OK);
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "10"), FOXAPI_OK);
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "180"), FOXAPI_OK);
}

void testHeldPttTimesOut() {
    std::printf("  D2: a PTT held and re-asserted for ever is ended by the engine at the set time (10 s here, in real time)\n");
    Rig r;
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "10"), FOXAPI_OK);
    r.pass(3);
    const std::int64_t t0 = nowMs();
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    std::int64_t endedAt = -1;
    while (nowMs() - t0 < 13000) {
        (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));   // the hand never lets go
        r.pass(10);
        if (!r.keyed()) {
            endedAt = nowMs() - t0;
            break;
        }
    }
    if (endedAt < 0) { std::printf("    FAIL still keyed after 13 s of a held PTT with the time-out at 10 s\n"); }
    CHECK(endedAt >= 9800);
    CHECK(endedAt >= 0 && endedAt <= 11500);
    const std::string why = r.unkeyReason();
    if (why.find("time-out") == std::string::npos) { std::printf("    FAIL the published reason is \"%s\"\n", why.c_str()); }
    CHECK(why.find("time-out") != std::string::npos);
    CHECK(why.find("10 seconds") != std::string::npos);
    // still held: refused, and the radio is not keyed again
    const int starts = g_radio->starts.load();
    std::int32_t held = FOXAPI_OK;
    for (int i = 0; i < 8; ++i) {
        held = r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status();
        r.pass(10);
    }
    CHECK_EQ(held, FOXAPI_DENIED);
    CHECK(!r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts);
    // let go and press again: keyed
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0)).status(), FOXAPI_OK);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts + 1);
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
    CHECK_EQ(r.setting("tx.ptt_timeout_s", "180"), FOXAPI_OK);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    engine_api_test::hermetic("tx_limits");
    std::printf("test_engine_api_tx_limits\n");
    testPttTimeoutSetting();
    testHeldPttTimesOut();
    return check::finish("test_engine_api_tx_limits");
}
