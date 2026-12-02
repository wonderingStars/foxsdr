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
#include <vector>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/sys_resume_watch.hpp"
#include "core/transmitter.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/wire_c.hpp"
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
        if (refuseGain) { return false; }   // refused: the board keeps the power it had, and does not fault (a driver that faults is D5's easy case)
        gain_.store(db);
        return true;
    }
    std::atomic<bool> refuseGain{false};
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
    // The sleep watcher is not registered with Windows here: the events are injected on the path the OS callback takes. No power state is touched.
    static void noOsPowerNotices(Engine& e) { e.wireC().powerSeams.registerResumeWithOs = false; }
    static void power(Engine& e, cascade::core::sys::PowerEvent ev) { e.wireC().power().injectPowerEvent(ev); }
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
        Access::noOsPowerNotices(eng);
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

// ---- D5: a power change the radio refuses while keyed ------------------------------------------------------------------------------
void testRefusedPowerWhileKeyed() {
    std::printf("  D5: keyed, and the radio refuses a power change: unkeyed, and told why\n");
    struct Key {
        const char* name;
        std::uint32_t op;
    };
    const Key keys[] = {{"a LATCH", FOXAPI_OP_TX_LATCH}, {"a PTT", FOXAPI_OP_TX_PTT}};
    for (const Key& k : keys) {
        Rig r;
        // the control: a power change the radio TAKES leaves the carrier up
        CHECK_EQ(r.run(cmd(k.op, 0, 1)).status(), FOXAPI_OK);
        r.pass(3);
        CHECK(r.keyed());
        CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_SET_POWER, -40.0)).status(), FOXAPI_OK);
        (void)r.run(cmd(k.op, 0, 1));   // (the PTT's re-assertion; a latch answers NO_CHANGE)
        r.pass(3);
        CHECK(r.keyed());
        CHECK(g_radio->running());
        g_radio->refuseGain = true;
        (void)r.run(cmd(FOXAPI_OP_TX_SET_POWER, -10.0));
        r.pass(8);
        if (r.keyed() || g_radio->running()) { std::printf("    FAIL %s stayed up after the radio refused the power change\n", k.name); }
        CHECK(!r.keyed());
        CHECK(!g_radio->running());
        CHECK(!Access::tx(r.eng).transmitting());
        const std::string why = r.unkeyReason();
        if (why.find("power") == std::string::npos) { std::printf("    FAIL %s: the published reason is \"%s\"\n", k.name, why.c_str()); }
        CHECK(why.find("the radio refused the power setting") != std::string::npos);
        const unsigned long long sent = g_radio->samples.load();
        r.pass(10);
        CHECK(g_radio->samples.load() == sent);   // nothing more went out
        // ...and the power it shows is what the radio is on, not what was asked for
        CHECK(r.s->state().txPowerDb == -40.0);
        // A HELD PTT DOES NOT KEY AGAIN (lane E44, review core-2 finding 3): the window sends TX_PTT 1 every frame while the key is down, and the carrier the transmitter
        // ended itself must stay ended until the hand has let go - not come back a frame later at the old power.
        if (k.op == FOXAPI_OP_TX_PTT) {
            const int startsBefore = g_radio->starts.load();
            g_radio->refuseGain = false;
            for (int i = 0; i < 10; ++i) {
                (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));
                r.pass(2);
            }
            if (r.keyed() || g_radio->starts.load() != startsBefore) { std::printf("    FAIL a held PTT keyed again after the radio refused the power change\n"); }
            CHECK(!r.keyed());
            CHECK_EQ(g_radio->starts.load(), startsBefore);
            // let go and press again: keyed
            (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
            r.pass(2);
            CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
            r.pass(3);
            CHECK(r.keyed());
            (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
            continue;
        }
    }
    // NOT KEYED, a refused power change is no transmission to end: nothing to unkey, and the next key works
    Rig r;
    g_radio->refuseGain = true;
    (void)r.run(cmd(FOXAPI_OP_TX_SET_POWER, -10.0));
    r.pass(3);
    CHECK(r.unkeyReason().empty());
    g_radio->refuseGain = false;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
}

// ---- D6: the PC going to sleep -----------------------------------------------------------------------------------------------------
using cascade::core::sys::PowerEvent;

// LATCH 0, the re-arm time, LATCH 1: an interface's latch key.
std::int32_t latchAgain(Rig& r) {
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
    const std::int64_t until = nowMs() + FOXAPI_LATCH_REARM_MS + 100;
    while (nowMs() < until) { r.pass(); }
    const std::int32_t st = r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status();
    r.pass(3);
    return st;
}

void testSleepUnkeys() {
    std::printf("  D6a: keyed when the PC goes to sleep: quiet before the notice is answered, and nothing keys again by itself\n");
    Rig r;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    CHECK(g_radio->running());
    Access::power(r.eng, PowerEvent::Suspend);
    // NO PASS HERE: when the notice's handler returns, the PC may stop. The radio must be quiet already.
    if (g_radio->running()) { std::printf("    FAIL the radio is still keyed when the suspend notice has been answered\n"); }
    CHECK(!g_radio->running());
    const unsigned long long sent = g_radio->samples.load();
    r.pass(8);
    CHECK(g_radio->samples.load() == sent);
    CHECK(!r.keyed());
    CHECK(!Access::tx(r.eng).transmitting());
    const std::string why = r.unkeyReason();
    if (why.find("sleep") == std::string::npos) { std::printf("    FAIL the published reason is \"%s\"\n", why.c_str()); }
    CHECK(why.find("the PC went to sleep") != std::string::npos);
    // asleep (the machine has not said it is awake): a key press keys nothing
    const int starts = g_radio->starts.load();
    (void)latchAgain(r);
    CHECK(!r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts);
    // awake again: nothing comes back by itself...
    Access::power(r.eng, PowerEvent::ResumeSuspend);
    r.pass(20);
    CHECK(!r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts);
    // ...and a person's new press keys
    CHECK_EQ(latchAgain(r), FOXAPI_OK);
    CHECK(r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts + 1);
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
}

void testSleepWithAHeldPtt() {
    std::printf("  D6a: a PTT still held across the sleep must be let go before it keys again\n");
    Rig r;
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    Access::power(r.eng, PowerEvent::Suspend);
    CHECK(!g_radio->running());
    const int starts = g_radio->starts.load();
    for (int i = 0; i < 4; ++i) {
        (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1));
        r.pass(3);
    }
    CHECK(!r.keyed());
    CHECK_EQ(g_radio->starts.load(), starts);
    Access::power(r.eng, PowerEvent::ResumeAutomatic);
    std::int32_t held = FOXAPI_OK;
    for (int i = 0; i < 6; ++i) {
        held = r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status();
        r.pass(5);
    }
    if (r.keyed()) { std::printf("    FAIL a PTT held across the sleep keyed again after the wake\n"); }
    CHECK(!r.keyed());
    CHECK_EQ(held, FOXAPI_DENIED);
    CHECK_EQ(g_radio->starts.load(), starts);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0)).status(), FOXAPI_OK);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_PTT, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
}

void testSleepWithNothingKeyed() {
    std::printf("  D6a: a sleep with nothing keyed takes nothing away\n");
    Rig r;
    Access::power(r.eng, PowerEvent::Suspend);
    r.pass(3);
    Access::power(r.eng, PowerEvent::ResumeSuspend);
    r.pass(3);
    CHECK_EQ(r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 1)).status(), FOXAPI_OK);
    r.pass(3);
    CHECK(r.keyed());
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
}

// ---- D6: a microphone that stops ---------------------------------------------------------------------------------------------------
// The transmitter alone, with its own microphone object and no sound device anywhere: sink::AudioIn::pushBlock is the code the audio callback runs.
struct MicRig {
    cc::Transmitter tx;
    LedgerSink* radio = nullptr;
    explicit MicRig(cascade::dsp::TxMode mode, cc::TxInput input = cc::TxInput::Microphone) {
        auto s = std::make_unique<LedgerSink>();
        radio = s.get();
        tx.setSink(std::move(s));
        tx.setMode(mode);
        tx.setInput(input);
    }
    // Holds a PTT for `ms`, ticking as the control pass does; with `micAlive`, 10 ms of audio arrives every 10 ms. Returns how long it stayed keyed (-1: still keyed).
    std::int64_t hold(int ms, bool micAlive) {
        const std::int64_t t0 = nowMs();
        const std::vector<float> block(480, 0.1f);
        std::int64_t fed = t0;
        while (nowMs() - t0 < ms) {
            tx.frontEndAlive();
            if (micAlive) {
                while (fed <= nowMs()) {
                    (void)cascade::sink::AudioIn::pushBlock(&tx.audioIn(), block.data(), block.size());
                    fed += 10;
                }
            }
            tx.tick();
            sleepMs(2);
            if (!tx.pttHeld() && !tx.transmitting()) { return nowMs() - t0; }
        }
        return -1;
    }
    void press() {
        tx.frontEndAlive();
        tx.setPttHeld(true);
        tx.tick();
    }
};

void testLostMicrophone() {
    std::printf("  D6c: a microphone that stops ends a voice transmission\n");
    using cascade::dsp::TxMode;
    for (const TxMode mode : {TxMode::NFM, TxMode::AM, TxMode::USB, TxMode::LSB}) {
        MicRig r(mode);
        r.press();
        CHECK(r.tx.transmitting());
        CHECK(r.hold(1500, true) == -1);   // the control: a microphone that delivers is never cut
        const std::int64_t ended = r.hold(2500, false);   // ...and now it is unplugged
        if (ended < 0) { std::printf("    FAIL %s: still keyed 2.5 s after the microphone stopped\n", cascade::dsp::txModeName(mode)); }
        CHECK(ended >= 350);   // (500 ms from the last sample: a late callback is not a lost one)
        CHECK(ended >= 0 && ended <= 1500);
        CHECK(!r.radio->running());
        CHECK(!r.tx.transmitting());
        const std::string why = r.tx.lastAutoUnkeyReason();
        if (why.find("microphone") == std::string::npos) { std::printf("    FAIL %s: the reason is \"%s\"\n", cascade::dsp::txModeName(mode), why.c_str()); }
        CHECK(why.find("the microphone stopped") != std::string::npos);
        CHECK_EQ(why, std::string(cascade::core::Transmitter::micStoppedReason()));   // (the engine ends this one with the hand-must-let-go rule by this sentence)
        const unsigned long long sent = r.radio->samples.load();
        sleepMs(100);
        CHECK(r.radio->samples.load() == sent);
        r.tx.stop();
    }
    // a microphone that never delivers at all (not opened, or opened and silent)
    {
        MicRig r(TxMode::NFM);
        r.press();
        const std::int64_t ended = r.hold(2500, false);
        CHECK(ended >= 0 && ended <= 1500);
        r.tx.stop();
    }
    // NOT A VOICE TRANSMISSION: CW sends no audio, and the tone is not a microphone
    {
        MicRig cw(TxMode::CW);
        cw.press();
        CHECK(cw.hold(1500, false) == -1);
        cw.tx.stop();
        MicRig tone(TxMode::NFM, cc::TxInput::Tone);
        tone.press();
        CHECK(tone.hold(1500, false) == -1);
        // changed to the microphone while keyed: its own 500 ms start now, not at key-down
        tone.tx.setInput(cc::TxInput::Microphone);
        const std::int64_t ended = tone.hold(2500, false);
        CHECK(ended >= 350 && ended <= 1500);
        tone.tx.stop();
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    engine_api_test::hermetic("tx_limits");
    std::printf("test_engine_api_tx_limits\n");
    testPttTimeoutSetting();
    testHeldPttTimesOut();
    testRefusedPowerWhileKeyed();
    testSleepUnkeys();
    testSleepWithAHeldPtt();
    testSleepWithNothingKeyed();
    testLostMicrophone();
    return check::finish("test_engine_api_tx_limits");
}
