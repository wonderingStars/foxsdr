// test_engine_api_radio_pass_budget.cpp - ONE ENGINE PASS WAITS FOR A RADIO ONCE, however many settings arrive in it (lane RB1, 0.99.120).
//
// THE FIELD (a freeze on 0.99.118, an RTL-SDR): the dongle refused control writes while the person dragged, and the engine's control thread was held for
// seconds in Engine::radioCall -> RadioOpLane::submit. CF3 let the thread wait 250 ms for one setting; each refusal answered inside that, so each was waited
// for in full and the next command of the same pass waited again.
//
// This is the engine through its C table and its own passes, with a stand-in radio of the RTL-SDR kind whose setters take 150 ms:
//   P1  40 tunes and 40 gains queued into one pass, refused, then more while it goes on: no pass is held past one budget; what was refused is put back and said
//   P2  the same with a radio that takes them: the radio ends on the last of each
//   P3  the same with a radio that, like the RTL-SDR driver, keeps a readback waiting (50 ms) while a write is inside it: the pass does not pay that per command either
//   P4  a healthy radio's single setting, taken or refused, is answered in its own pass
//   P5  changes queued when the receiver is stopped are still sent; a radio closed with changes queued is left cleanly
//   P6  with a write stuck in the radio, a pass of commands pays no readback wait per command
//   P7  Cancel of a gain or antenna change asked while the radio was busy still puts back what the radio had
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

using Ms = std::chrono::milliseconds;

namespace {

std::atomic<bool> g_readbacksWait{false};   // the next radio made is the one whose readbacks wait behind a write
std::atomic<int> g_gainWrites{0};
std::atomic<int> g_tuneWrites{0};
// A write held inside the radio (a transfer that is not coming back yet), and whether one is in there.
std::atomic<bool> g_holdGain{false};
std::atomic<bool> g_holdTune{false};
std::atomic<int> g_inside{0};

void holdWhile(const std::atomic<bool>& hold) {
    if (!hold.load()) { return; }
    ++g_inside;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (hold.load() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(Ms(1)); }
    --g_inside;
}

class CountingRadio : public engine_api_test::FakeRadio {
public:
    explicit CountingRadio(const std::string& kind, bool readbacksWait) : FakeRadio(kind), readbacksWait_(readbacksWait) {}
    bool setGainDb(const std::string& name, double db) override {
        std::lock_guard<std::timed_mutex> lk(device_);
        ++g_gainWrites;
        holdWhile(g_holdGain);
        return FakeRadio::setGainDb(name, db);
    }
    bool setCenterFrequencyHz(double hz) override {
        std::lock_guard<std::timed_mutex> lk(device_);
        ++g_tuneWrites;
        holdWhile(g_holdTune);
        return FakeRadio::setCenterFrequencyHz(hz);
    }
    // (source/rtlsdr_source.cpp, readbackLock: a readback waits up to 50 ms for the device before it answers from what the driver last knew)
    double gainDb(const std::string& name) const override {
        std::unique_lock<std::timed_mutex> lk(device_, std::defer_lock);
        if (readbacksWait_) { (void)lk.try_lock_for(Ms(50)); }
        return FakeRadio::gainDb(name);
    }
    bool frequencyRangeHz(double& lo, double& hi) const override {
        std::unique_lock<std::timed_mutex> lk(device_, std::defer_lock);
        if (readbacksWait_) { (void)lk.try_lock_for(Ms(50)); }
        return FakeRadio::frequencyRangeHz(lo, hi);
    }
    // Two inputs, so that "put back" can be told from "left alone". (An antenna write counts, and is held, with the gain's.)
    std::vector<std::string> antennas() const override { return {"RX", "AUX"}; }
    bool setAntenna(const std::string& name) override {
        std::lock_guard<std::timed_mutex> lk(device_);
        ++g_gainWrites;
        holdWhile(g_holdGain);
        std::lock_guard<std::mutex> alk(antennaMutex_);
        antenna_ = name;
        return true;
    }
    std::string antenna() const override {
        std::unique_lock<std::timed_mutex> lk(device_, std::defer_lock);
        if (readbacksWait_) { (void)lk.try_lock_for(Ms(50)); }
        std::lock_guard<std::mutex> alk(antennaMutex_);
        return antenna_;
    }
    const char* lastError() const override { return engine_api_test::fakeRadioRefuses().load() ? "the stand-in radio refused it" : FakeRadio::lastError(); }

private:
    const bool readbacksWait_;
    mutable std::timed_mutex device_;
    mutable std::mutex antennaMutex_;
    std::string antenna_ = "RX";
};

std::unique_ptr<cascade::source::DeviceSource> makeCountingRadio(const std::string& kind) {
    return std::make_unique<CountingRadio>(kind, g_readbacksWait.load());
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installRadio() {
        Engine::testHooks_.makeDevice = &makeCountingRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static bool settled(Engine& e) {
        auto& r = *e.receivers_[0];
        return !r.radioOps_.busy() && r.radioOps_.queued() == 0 && !r.retuneCoalescer_.hasPending();
    }
    static double radioGain(Engine& e) { return e.receivers_[0]->device_->gainDb("TUNER"); }
    static double radioCentre(Engine& e) { return e.receivers_[0]->device_->centerFrequencyHz(); }
    static double shownGain(Engine& e) { return e.receivers_[0]->deviceGainsDb_.empty() ? -1.0 : e.receivers_[0]->deviceGainsDb_[0]; }
    static std::string sourceError(Engine& e) { return e.receivers_[0]->sourceError_; }
    static bool deviceOpen(Engine& e) { return e.receivers_[0]->device_ != nullptr; }
    static std::string radioAntenna(Engine& e) { return e.receivers_[0]->device_->antenna(); }
    static std::string shownAntenna(Engine& e) { return e.receivers_[0]->deviceAntenna_; }
    static void cancelChanges(Engine& e) { e.receivers_[0]->radioOps_.cancel(); }  // the slow-radio banner's Cancel, without waiting its 5 s for the banner
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

// Waited for one after another, the settings of one pass take their number times 150 ms (or 50 ms for the readbacks): seconds. One budget is 250 ms.
constexpr long long kPassBoundMs = 1000;
// A healthy radio's write, long enough that only a pass which WAITS for it has its answer (a pass that did not wait ends first), short enough to fit the budget.
constexpr int kHealthyMs = 60;
// A pass that took this long without the answer waited for it as long as it may (the budget is 250 ms).
constexpr long long kBudgetSpentMs = 230;

struct Rig {
    cascade::engine::Engine eng;
    std::unique_ptr<testing::Session> local;
    std::vector<FoxCommandResult> results;
    explicit Rig(bool readbacksWait) {
        g_readbacksWait = readbacksWait;
        Access::installRadio();
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        local = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(local->ok());
        pass(3);
        CHECK(queue({testing::cmd(FOXAPI_OP_SCAN_DEVICES)}));
        pass(3);
        bool selected = false;
        for (int i = 0; i < 500 && !selected; ++i) {
            results.clear();
            CHECK(queue({testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, engine_api_test::kFakeRadioId)}));
            pass(1);
            selected = !results.empty() && results.back().status == FOXAPI_OK;
            if (!selected) { std::this_thread::sleep_for(Ms(10)); }
        }
        CHECK(selected);
        for (int i = 0; i < 500 && !Access::deviceOpen(eng); ++i) {
            pass(1);
            std::this_thread::sleep_for(Ms(10));
        }
        CHECK(Access::deviceOpen(eng));
        CHECK(queue({testing::cmd(FOXAPI_OP_SET_FREQUENCY, 100.0e6), testing::cmd(FOXAPI_OP_SET_GAIN, 10.0, 0, "TUNER")}));
        CHECK(settle());
    }
    ~Rig() {
        g_holdGain = false;
        g_holdTune = false;
        engine_api_test::fakeRadioRefuses() = false;
        engine_api_test::fakeRadioGainDelayMs() = 0;
        // (nothing may still be inside the radio when the engine goes: these rigs are destroyed without shutdown(), which is what hands a busy radio on -
        // a failed check above must stay a failed check, not become a crash)
        if (local) { (void)settle(); }
    }
    bool queue(const std::vector<FoxCommand>& c) {
        return api()->submit(local->raw(), c.data(), static_cast<std::uint32_t>(c.size()), nullptr) == static_cast<std::int32_t>(c.size());
    }
    void collect() {
        for (;;) {
            FoxCommandResult r[64];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(local->raw(), r, 64);
            if (got <= 0) { return; }
            results.insert(results.end(), r, r + got);
        }
    }
    void pass(int n) {
        for (int i = 0; i < n; ++i) { eng.controlPass(); }
        collect();
    }
    long long timedPass() {
        const auto t0 = std::chrono::steady_clock::now();
        eng.controlPass();
        const long long ms = std::chrono::duration_cast<Ms>(std::chrono::steady_clock::now() - t0).count();
        collect();
        return ms;
    }
    bool settle() {
        const auto t0 = std::chrono::steady_clock::now();
        pass(2);
        while (!Access::settled(eng)) {
            if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(40)) { return false; }
            std::this_thread::sleep_for(Ms(5));
            pass(1);
        }
        pass(2);
        return true;
    }
    double tunedHz() {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        api()->read_radio_state(local->raw(), 1, &st);
        return st.tunedHz;
    }
    // A drag: `n` tunes and `n` gains, one after the other, as a hand moving two controls queues them.
    static std::vector<FoxCommand> drag(int from, int n) {
        std::vector<FoxCommand> c;
        for (int i = from; i < from + n; ++i) {
            c.push_back(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 100.0e6 + 25.0e3 * (i + 1)));
            c.push_back(testing::cmd(FOXAPI_OP_SET_GAIN, 1.0 + 0.5 * (i % 90), 0, "TUNER"));
        }
        return c;
    }
};

struct Passes {
    long long first = 0;
    long long later = 0;
};

// 40 tunes and 40 gains into one pass, then four more passes with the hand still moving. `last` is the index of the last step queued.
Passes dragThroughASlowRadio(Rig& r, int& last) {
    Passes p;
    CHECK(r.queue(Rig::drag(0, 40)));
    p.first = r.timedPass();
    int next = 40;
    for (int i = 0; i < 4; ++i) {
        std::this_thread::sleep_for(Ms(16));
        CHECK(r.queue(Rig::drag(next, 10)));
        next += 10;
        const long long ms = r.timedPass();
        if (ms > p.later) { p.later = ms; }
    }
    last = next - 1;
    return p;
}

// ONE SETTING TO A HEALTHY RADIO: true when the pass that sent it has its answer. On a PC too busy to get the write done inside the budget the pass is seen to have
// WAITED the budget out, and that try says nothing either way (false, and the radio is let finish). A pass that did not wait and has no answer is the fault.
bool oneSettingAnsweredByItsPass(Rig& r, double db, std::int32_t wantStatus) {
    r.results.clear();
    CHECK(r.queue({testing::cmd(FOXAPI_OP_SET_GAIN, db, 0, "TUNER")}));
    const long long ms = r.timedPass();
    if (r.results.size() == 1 && Access::settled(r.eng)) {
        CHECK(r.results[0].status == wantStatus);
        return true;
    }
    std::printf("    not answered by its pass, which took %lld ms\n", ms);
    CHECK(ms >= kBudgetSpentMs);
    CHECK(r.settle());
    std::this_thread::sleep_for(Ms(200));  // (the tries are spread out: a busy spell lasts longer than one pass)
    return false;
}

// After a slow stretch the radio answers again: its next setting is answered in its own pass, as ever (the allowance is a pass's, not the radio's for good).
void answeredInItsPassAgain(Rig& r) {
    engine_api_test::fakeRadioRefuses() = false;
    engine_api_test::fakeRadioGainDelayMs() = kHealthyMs;
    bool answered = false;
    for (int i = 0; i < 20 && !answered; ++i) { answered =oneSettingAnsweredByItsPass(r, 47.0, FOXAPI_OK); }
    CHECK(answered);
    CHECK(std::fabs(Access::radioGain(r.eng) - 47.0) < 0.05);
}

void testRefused(bool readbacksWait) {
    std::printf("%s: refused, 150 ms each%s\n", readbacksWait ? "P3" : "P1", readbacksWait ? ", and a readback waits behind a write" : "");
    Rig r(readbacksWait);
    const double gainBefore = Access::radioGain(r.eng);
    const double centreBefore = Access::radioCentre(r.eng);
    engine_api_test::fakeRadioGainDelayMs() = 150;
    engine_api_test::fakeRadioRefuses() = true;
    g_gainWrites = 0;
    g_tuneWrites = 0;
    int last = 0;
    const Passes p = dragThroughASlowRadio(r, last);
    std::printf("    longest pass: first %lld ms, later %lld ms\n", p.first, p.later);
    CHECK(p.first < kPassBoundMs);
    CHECK(p.later < kPassBoundMs);
    CHECK(r.settle());
    std::printf("    the radio was written %d gains and %d tunes\n", g_gainWrites.load(), g_tuneWrites.load());
    // Refused and put back: the radio has what it had, the control shows it, and the refusal is said.
    CHECK(g_gainWrites.load() >= 1);
    CHECK(g_tuneWrites.load() >= 1);
    CHECK(std::fabs(Access::radioGain(r.eng) - gainBefore) < 0.05);
    CHECK(std::fabs(Access::shownGain(r.eng) - gainBefore) < 0.05);
    CHECK(std::fabs(Access::radioCentre(r.eng) - centreBefore) < 1.0);
    CHECK(!Access::sourceError(r.eng).empty());
    answeredInItsPassAgain(r);
}

void testTaken(bool readbacksWait) {
    std::printf("P2: taken, 150 ms each%s\n", readbacksWait ? ", and a readback waits behind a write" : "");
    Rig r(readbacksWait);
    engine_api_test::fakeRadioGainDelayMs() = 150;
    int last = 0;
    const Passes p = dragThroughASlowRadio(r, last);
    std::printf("    longest pass: first %lld ms, later %lld ms\n", p.first, p.later);
    CHECK(p.first < kPassBoundMs);
    CHECK(p.later < kPassBoundMs);
    CHECK(r.settle());
    // The last value a person set is the last one the radio has.
    const double wantGain = 1.0 + 0.5 * (last % 90);
    const double wantHz = 100.0e6 + 25.0e3 * (last + 1);
    std::printf("    last asked %.1f dB and %.0f Hz; the radio has %.1f dB, tuned %.0f Hz\n", wantGain, wantHz, Access::radioGain(r.eng), r.tunedHz());
    CHECK(std::fabs(Access::radioGain(r.eng) - wantGain) < 0.05);
    CHECK(std::fabs(Access::shownGain(r.eng) - wantGain) < 0.05);
    CHECK(std::fabs(r.tunedHz() - wantHz) < 1.0);
    answeredInItsPassAgain(r);
}

// A WRITE STUCK IN THE RADIO, and the hand still moving. The engine reads the radio before a change (what Cancel puts back); on the RTL-SDR that read waits 50 ms
// behind the write. Paid by every command of a pass, that is the same freeze by another door.
void testAStuckWriteAndAPassOfCommands() {
    std::printf("P6: a write stuck in the radio, then a pass of 40 tunes, 40 gains and the other controls\n");
    Rig r(true);
    g_holdGain = true;
    CHECK(r.queue({testing::cmd(FOXAPI_OP_SET_GAIN, 12.0, 0, "TUNER")}));
    r.pass(1);
    for (int i = 0; i < 2000 && g_inside.load() != 1; ++i) { std::this_thread::sleep_for(Ms(5)); }
    CHECK(g_inside.load() == 1);
    std::vector<FoxCommand> c = Rig::drag(0, 40);
    // (thirty of each, so that any one of the reads left on this thread breaks the bound by itself)
    for (int i = 0; i < 30; ++i) { c.push_back(testing::cmd(FOXAPI_OP_SET_ANTENNA, 0.0, 0, "AUX")); }
    for (int i = 0; i < 30; ++i) { c.push_back(testing::cmd(FOXAPP_OP_SET_GAIN_NO_READBACK, 25.0, 0, "TUNER")); }
    CHECK(r.queue(c));
    const long long ms = r.timedPass();
    std::printf("    that pass took %lld ms\n", ms);
    CHECK(ms < kPassBoundMs);
    g_holdGain = false;
    CHECK(r.settle());
    CHECK(std::fabs(Access::radioGain(r.eng) - 25.0) < 0.05);  // the last gain asked
    CHECK(std::fabs(r.tunedHz() - (100.0e6 + 25.0e3 * 40)) < 1.0);
}

// WHAT CANCEL PUTS BACK for a change asked while the radio was busy with something else: what the radio had when the change reached it.
void testCancelOfAChangeAskedWhileBusy(const FoxCommand& change, int times) {
    std::printf("P7: Cancel of a change asked %d time(s) while a tune was stuck (op 0x%04X)\n", times, static_cast<unsigned>(change.op));
    Rig r(true);
    CHECK(std::fabs(Access::radioGain(r.eng) - 10.0) < 0.05);
    CHECK(Access::radioAntenna(r.eng) == "RX");
    g_holdTune = true;
    CHECK(r.queue({testing::cmd(FOXAPI_OP_SET_FREQUENCY, 101.0e6)}));
    for (int i = 0; i < 2000 && g_inside.load() != 1; ++i) {  // (tunes are paced: it may go in a pass or two later)
        r.pass(1);
        std::this_thread::sleep_for(Ms(5));
    }
    CHECK(g_inside.load() == 1);
    const int writes = g_gainWrites.load();
    for (int i = 0; i < times; ++i) {  // (a second one takes the first's place while both wait)
        CHECK(r.queue({change}));
        r.pass(1);
    }
    g_holdGain = true;
    g_holdTune = false;
    for (int i = 0; i < 2000 && !(g_gainWrites.load() > writes && g_inside.load() == 1); ++i) {
        r.pass(1);
        std::this_thread::sleep_for(Ms(5));
    }
    CHECK(g_gainWrites.load() == writes + 1 && g_inside.load() == 1);  // the change is now the write inside the radio
    Access::cancelChanges(r.eng);
    g_holdGain = false;
    CHECK(r.settle());
    std::printf("    after Cancel: gain %.1f (shown %.1f), antenna %s (shown %s)\n", Access::radioGain(r.eng), Access::shownGain(r.eng),
                Access::radioAntenna(r.eng).c_str(), Access::shownAntenna(r.eng).c_str());
    CHECK(std::fabs(Access::radioGain(r.eng) - 10.0) < 0.05);
    CHECK(std::fabs(Access::shownGain(r.eng) - 10.0) < 0.05);
    CHECK(Access::radioAntenna(r.eng) == "RX");
    CHECK(Access::shownAntenna(r.eng) == "RX");
}

void testAHealthySettingIsAnsweredInItsPass() {
    std::printf("P4: a healthy radio's single setting is answered in its own pass\n");
    Rig r(false);
    engine_api_test::fakeRadioGainDelayMs() = kHealthyMs;
    // (eight answered passes: more waiting in all than one budget, so each pass has to have had its own)
    int answered = 0;
    for (int i = 0; i < 40 && answered < 8; ++i) {
        const double db = 20.0 + answered;
        if (!oneSettingAnsweredByItsPass(r, db, FOXAPI_OK)) { continue; }
        CHECK(std::fabs(Access::radioGain(r.eng) - db) < 0.05);
        ++answered;
    }
    CHECK(answered == 8);
    // ...and a refusal is the command's own answer.
    engine_api_test::fakeRadioRefuses() = true;
    bool refused = false;
    for (int i = 0; i < 20 && !refused; ++i) { refused =oneSettingAnsweredByItsPass(r, 33.0, FOXAPI_FAILED); }
    CHECK(refused);
}

void testStopAndCloseWithChangesQueued() {
    std::printf("P5: stop the receiver, then close the radio, with changes queued\n");
    Rig r(false);
    CHECK(r.queue({testing::cmd(FOXAPI_OP_RUN, 0.0, 1)}));
    r.pass(3);
    engine_api_test::fakeRadioGainDelayMs() = 150;
    std::vector<FoxCommand> c = Rig::drag(0, 20);
    c.push_back(testing::cmd(FOXAPI_OP_RUN, 0.0, 0));
    CHECK(r.queue(c));
    r.pass(1);
    CHECK(r.settle());
    CHECK(std::fabs(Access::radioGain(r.eng) - (1.0 + 0.5 * 19)) < 0.05);
    CHECK(std::fabs(r.tunedHz() - (100.0e6 + 25.0e3 * 20)) < 1.0);
    // Closed with a write inside it and more queued: nothing of them is sent to anything else, and the engine goes on.
    c = Rig::drag(20, 20);
    c.push_back(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, "siggen"));
    CHECK(r.queue(c));
    r.pass(1);
    for (int i = 0; i < 60; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(Ms(10));
    }
    CHECK(!Access::deviceOpen(r.eng));
    CHECK(Access::settled(r.eng));
}

}  // namespace

int main() {
    engine_api_test::hermetic("radio_pass_budget");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testRefused(false);
    testTaken(false);
    testRefused(true);
    testTaken(true);
    testAHealthySettingIsAnsweredInItsPass();
    testStopAndCloseWithChangesQueued();
    testAStuckWriteAndAPassOfCommands();
    for (int times = 1; times <= 2; ++times) {
        testCancelOfAChangeAskedWhileBusy(testing::cmd(FOXAPI_OP_SET_GAIN, 30.0, 0, "TUNER"), times);
        testCancelOfAChangeAskedWhileBusy(testing::cmd(FOXAPP_OP_SET_GAIN_NO_READBACK, 30.0, 0, "TUNER"), times);
        testCancelOfAChangeAskedWhileBusy(testing::cmd(FOXAPI_OP_SET_ANTENNA, 0.0, 0, "AUX"), times);
    }
    return check::finish("test_engine_api_radio_pass_budget");
}
