// test_engine_api_retune_undo.cpp - "RETUNED FOR X, GO BACK" (lane E18; testers on 0.99.117: an automatic retune moved their frequency, mode and passband with no
// way back), held against the real engine through the C table and its own passes, with the three PAGE PROBE modules fitted (tests/fixtures/page_probe_plugin.cpp).
//
//   G1  a preset key: fact.retune.what names the plugin; FOXAPP_OP_RETUNE_UNDO puts the frequency, the mode and the passband back, once; a second is NO_CHANGE
//   G2  a hand on the tune clears it (a typed frequency, a centre, a VFO move, a step, a click on the spectrum, a passband set, picked or dragged), even one
//       that ends where the retune ended; volume, squelch and a hand on ANOTHER radio do not
//   G3  START is an automatic retune too; a START or a preset that moves nothing offers nothing, and does not throw away what is offered
//   G4  one step: two presets in a row go back to where the radio was before the SECOND
//   G5  a mode key that moves the mode or the passband offers the way back
//   G6  the band plan's mode following a retune into another band offers the way back to before that retune
//   G7  a locked radio refuses GO BACK and keeps the offer
//   G8  a move that is no command (the scanner's step, a plugin's own tune request) clears it
//   G9  an open recording's lock holds GO BACK as it holds a typed retune, and keeps the offer
//   G10 on a radio (not the generator) a retune the pacing HOLDS BACK is waited for: the offer survives it, and GO BACK restores
//   G11 a retune the radio answers LATE (its lane, 700 ms) keeps its way back, and GO BACK restores
//   G12 a preset with a SAMPLE RATE of its own: GO BACK puts the rate back too, and the station is where it was (PI1: it lay outside the preset's 0.25 MS/s)
//   G13 another rate chosen by hand since stays, and the station still lies inside the sampled span
//   G14 a radio that refuses the old rate: the tune still comes back, inside the span it has
//   G15 an open recording's lock is asked for the rate as well, before anything moves
//   G16 two radios: only the offer's radio is touched
//   G17 a preset without a rate is as before: the rate is not written
//   G18 a radio that takes its time over a rate: the way back waits for it, and a hand on the tune meanwhile wins
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/wire_a_ops.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void retune(Engine& e, std::size_t slot, double centreHz) {
        Engine::RadioWork scope(e, slot);
        e.retuneSourceHz(centreHz);
    }
    // The fake radio (engine_api_fake_radio.hpp): a REAL radio to the engine, so its retunes are paced, which the generator's are not.
    static void installFakeRadio() {
        Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    // R1 (review of 0.99.118, engine finding 8): the fake radio's settings leave the control thread as an RTL-SDR's and an SDRplay's do.
    static void fakeRadioOffControlThread(bool on) { Engine::testHooks_.alsoOffControlThread = on ? engine_api_test::kFakeRadioDriver : nullptr; }
    static bool retuneHeld(Engine& e) { return e.receivers_[0]->retuneCoalescer_.hasPending(); }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

struct Rig {
    cascade::engine::Engine eng;
    std::unique_ptr<testing::Session> local;
    Rig() {
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        local = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(local->ok());
        pass(3);
    }
    testing::Outcome send(const FoxCommand& c) {
        testing::Outcome o;
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(local->raw(), &c, 1, &sr);
        o.submitStatus = n < 0 ? n : sr.status;
        if (o.submitStatus != FOXAPI_OK) { return o; }
        for (int i = 0; i < 40 && !o.landed; ++i) {
            eng.controlPass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(local->raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    o.landed = true;
                    o.result = r[k];
                }
            }
        }
        pass(3);   // the offer is settled, and the facts rebuilt, on the passes after the command's own
        return o;
    }
    std::int32_t status(std::uint32_t op, double n0 = 0.0, long long i0 = 0, const char* text = "", std::uint32_t target = 0) {
        FoxCommand c = testing::cmd(op, n0, i0, text);
        c.target = target;
        return send(c).status();
    }
    std::string fact(const std::string& key) {
        char buf[256];
        const int32_t n = api()->get_setting(local->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string("<absent>");
    }
    std::string offered() { return fact("retune.what"); }
    FoxReceiverState state(std::uint32_t radio = 1) {
        FoxReceiverState st{};
        st.structSize = sizeof(st);
        api()->read_radio_state(local->raw(), radio, &st);
        return st;
    }
    void pass(int n) {
        for (int i = 0; i < n; ++i) { eng.controlPass(); }
    }
    // The tester's own tune: NFM at 100.3 MHz with an 82.65 kHz passband.
    void tune() {
        CHECK_EQ(status(FOXAPI_OP_SET_BAND_FOLLOW, 0.0, 0), FOXAPI_OK);
        CHECK_EQ(status(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_NFM), FOXAPI_OK);
        CHECK_EQ(status(FOXAPI_OP_SET_FREQUENCY, 100.3e6), FOXAPI_OK);
        CHECK_EQ(status(FOXAPI_OP_SET_BANDWIDTH, 82650.0), FOXAPI_OK);
    }
    bool atTheTunedState() {
        const FoxReceiverState s = state();
        const bool ok = std::fabs(s.tunedHz - 100.3e6) < 1.0 && s.demodMode == FOXAPI_DEMOD_NFM && std::fabs(s.bandwidthHz - 82650.0) < 1.0;
        if (!ok) { std::printf("    radio is at %.0f Hz, mode %u, %.0f Hz wide\n", s.tunedHz, static_cast<unsigned>(s.demodMode), s.bandwidthHz); }
        return ok;
    }
    std::int32_t pressPreset(const char* plugin) { return status(FOXAPI_OP_PLUGIN_PRESET, 0.0, 0, plugin); }
    std::int32_t goBack() { return status(FOXAPP_OP_RETUNE_UNDO); }
};

bool atProbeC(const FoxReceiverState& s) { return std::fabs(s.tunedHz - 225.648e6) < 1.0 && s.demodMode == FOXAPI_DEMOD_RAW; }

void testPresetKey() {
    std::printf("G1: a preset key offers the way back, and the way back restores all three\n");
    Rig r;
    r.tune();
    CHECK(r.atTheTunedState());
    CHECK_EQ(r.offered(), std::string(""));
    CHECK_EQ(r.pressPreset("Page Probe C"), FOXAPI_OK);
    CHECK(atProbeC(r.state()));
    CHECK_EQ(r.offered(), std::string("Page Probe C"));
    CHECK_EQ(r.fact("retune.radio"), std::string("1"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
    CHECK_EQ(r.offered(), std::string(""));
    CHECK_EQ(r.goBack(), FOXAPI_NO_CHANGE);   // one step
    CHECK(r.atTheTunedState());
}

void testAHandClears() {
    std::printf("G2: a hand on the tune clears the offer; volume, squelch and another radio do not\n");
    Rig r;
    r.tune();
    struct Hand {
        const char* name;
        std::uint32_t op;
        double n0;
        long long i0;
    };
    const Hand hands[] = {
        {"a typed frequency", FOXAPI_OP_SET_FREQUENCY, 446.1e6, 0},
        {"the same frequency typed again", FOXAPI_OP_SET_FREQUENCY, 446.0e6, 0},
        {"a centre", FOXAPI_OP_SET_CENTRE, 446.2e6, 0},
        {"a VFO move", FOXAPI_OP_SET_VFO_OFFSET, 15000.0, 0},
        {"a tuning step", FOXAPI_OP_STEP_TUNE, 12500.0, 1},
        {"a click on the spectrum", FOXAPP_OP_VFO_TO_ABSOLUTE, 446.05e6, 0},
        {"a passband set", FOXAPI_OP_SET_BANDWIDTH, 9000.0, 0},
        {"a passband picked from the list", FOXAPP_OP_SET_BANDWIDTH_STEP, 0.0, 3},
        {"a passband dragged", FOXAPP_OP_SET_BANDWIDTH_DRAG, 15000.0, 0},
    };
    for (const Hand& h : hands) {
        CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 100.3e6), FOXAPI_OK);
        CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
        CHECK_EQ(r.offered(), std::string("Page Probe B"));
        (void)r.status(h.op, h.n0, h.i0);
        if (!r.offered().empty()) { std::printf("    still offered after %s\n", h.name); }
        CHECK_EQ(r.offered(), std::string(""));
        CHECK_EQ(r.goBack(), FOXAPI_NO_CHANGE);
    }
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 100.3e6), FOXAPI_OK);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.2), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_SET_SQUELCH, -60.0), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK_EQ(r.status(FOXAPI_OP_RADIO_ADD, 0.0, 2, ""), FOXAPI_OK);
    r.pass(10);
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 101.0e6, 0, "", 2), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));   // a hand on radio 2 leaves radio 1's way back
}

void testStartAndNothingMoved() {
    std::printf("G3: START offers the way back; a retune that moves nothing offers nothing and throws nothing away\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.status(FOXAPI_OP_DECODER_STOP, 0.0, 0, "page_probe_a.dll"), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string(""));
    CHECK_EQ(r.status(FOXAPI_OP_DECODER_START, 0.0, 0, "page_probe_a.dll"), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("Page Probe A"));
    CHECK(std::fabs(r.state().tunedHz - 144.8e6) < 1.0);
    // the same preset pressed again moves nothing: the way back is still to before the START
    CHECK_EQ(r.pressPreset("Page Probe A"), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("Page Probe A"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
    // START on a radio already on the plugin's preset retunes nothing and offers nothing
    CHECK_EQ(r.status(FOXAPI_OP_DECODER_STOP, 0.0, 0, "page_probe_a.dll"), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 144.8e6), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_DECODER_START, 0.0, 0, "page_probe_a.dll"), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string(""));
}

void testOneStep() {
    std::printf("G4: one step: two presets go back to where the radio was before the second\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.pressPreset("Page Probe A"), FOXAPI_OK);
    CHECK_EQ(r.pressPreset("Page Probe C"), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("Page Probe C"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    const FoxReceiverState s = r.state();
    CHECK(std::fabs(s.tunedHz - 144.8e6) < 1.0);
    CHECK_EQ(s.demodMode, static_cast<std::uint32_t>(FOXAPI_DEMOD_NFM));
    CHECK(std::fabs(s.bandwidthHz - 12000.0) < 1.0);
    CHECK_EQ(r.goBack(), FOXAPI_NO_CHANGE);
}

void testModeKey() {
    std::printf("G5: a mode key that moves the mode or the passband offers the way back\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.status(FOXAPI_OP_SET_MODE, 0.0, FOXAPI_DEMOD_USB), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string("USB"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
}

void testBandFollow() {
    std::printf("G6: the band plan's mode following a retune offers the way back to before the retune\n");
    Rig r;
    // The shipped plans sit beside the program, which a test executable is not: point the engine at the source tree's.
    const std::string plans = std::string("test.bandPlanDir=") + CASCADE_SOURCE_DIR + "/resources/bandplans";
    CHECK_EQ(r.status(FOXAPI_OP_SETTING_SET, 0.0, 0, plans.c_str()), FOXAPI_OK);
    r.tune();
    CHECK_EQ(r.status(FOXAPI_OP_SET_BAND_FOLLOW, 0.0, 1), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 14.2e6), FOXAPI_OK);
    CHECK_EQ(r.state().demodMode, static_cast<std::uint32_t>(FOXAPI_DEMOD_USB));   // the follow happened
    CHECK_EQ(r.offered(), std::string("20 m Amateur"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
    // a retune inside one band moves no mode and offers nothing
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 100.4e6), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string(""));
}

void testLocked() {
    std::printf("G7: a locked radio refuses GO BACK and keeps the offer\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPP_OP_RADIO_LOCK, 0.0, 1), FOXAPI_OK);
    CHECK_EQ(r.goBack(), FOXAPI_DENIED);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK(std::fabs(r.state().tunedHz - 446.0e6) < 1.0);
    CHECK_EQ(r.status(FOXAPP_OP_RADIO_LOCK, 0.0, 0), FOXAPI_OK);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
}

void testARecordingsLock() {
    std::printf("G9: an open recording's lock holds GO BACK as it holds a typed retune\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.status(FOXAPP_OP_RECORD_LOCK, 0.0, 1), FOXAPI_OK);   // "lock while recording", the user's switch
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_RUN, 0.0, 1), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_RECORD_IQ, 0.0, 1), FOXAPI_OK);
    for (int i = 0; i < 200 && (r.state().flags & FOXAPI_RX_RECORDING_IQ) == 0u; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK((r.state().flags & FOXAPI_RX_RECORDING_IQ) != 0u);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK_EQ(r.status(FOXAPI_OP_SET_CENTRE, 95.0e6), FOXAPI_DENIED);   // the lock itself, for comparison
    CHECK_EQ(r.goBack(), FOXAPI_DENIED);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK(std::fabs(r.state().tunedHz - 446.0e6) < 1.0);
    CHECK_EQ(r.status(FOXAPI_OP_RECORD_IQ, 0.0, 0), FOXAPI_OK);
    r.pass(10);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    CHECK(r.atTheTunedState());
}

void testAHeldRetune() {
    std::printf("G10: a retune a radio's pacing holds back is waited for\n");
    Access::installFakeRadio();
    Rig r;
    CHECK_EQ(r.status(FOXAPI_OP_SCAN_DEVICES), FOXAPI_OK);
    bool selected = false;
    for (int i = 0; i < 500 && !selected; ++i) {
        selected = r.status(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, engine_api_test::kFakeRadioId) == FOXAPI_OK;
        if (!selected) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    }
    CHECK(selected);
    for (int i = 0; i < 500 && (r.state().flags & FOXAPI_RX_DEVICE_OPEN) == 0u; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK((r.state().flags & FOXAPI_RX_DEVICE_OPEN) != 0u);
    r.tune();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    // A typed retune and a preset in ONE pass: the first goes to the radio at once, the second is inside the pacing interval and is held.
    FoxCommand both[2] = {testing::cmd(FOXAPI_OP_SET_FREQUENCY, 100.3e6), testing::cmd(FOXAPI_OP_PLUGIN_PRESET, 0.0, 0, "Page Probe B")};
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    CHECK(api()->submit(r.local->raw(), both, 2, &sr) >= 0);
    CHECK_EQ(sr.status, FOXAPI_OK);
    r.eng.controlPass();
    CHECK(Access::retuneHeld(r.eng));   // or this case proves nothing
    for (int i = 0; i < 30; ++i) {      // passes before the held tune lands and long after it
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!Access::retuneHeld(r.eng));
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.2), FOXAPI_OK);
    CHECK(std::fabs(r.state().tunedHz - 446.0e6) < 1.0);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    for (int i = 0; i < 15; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.3), FOXAPI_OK);
    CHECK(r.atTheTunedState());
}

// R1 (review of 0.99.118, engine finding 8): the radio answers the preset's tune LATE. On an RTL-SDR or an SDRplay the tune runs on the radio's lane and the
// control thread waits at most 250 ms for it, so the radio's readback is the OLD centre for a while. The offer read the readback: "after" was taken at the old
// centre and the offer was forgotten when the radio arrived, so "Go back" showed for a moment and went, or never showed. Here every tune takes 700 ms.
void testALateAnsweredRetune() {
    std::printf("G11: a retune the radio answers late keeps its way back\n");
    Access::installFakeRadio();
    Access::fakeRadioOffControlThread(true);
    {
        Rig r;
        CHECK_EQ(r.status(FOXAPI_OP_SCAN_DEVICES), FOXAPI_OK);
        bool selected = false;
        for (int i = 0; i < 500 && !selected; ++i) {
            selected = r.status(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, engine_api_test::kFakeRadioId) == FOXAPI_OK;
            if (!selected) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(selected);
        for (int i = 0; i < 500 && (r.state().flags & FOXAPI_RX_DEVICE_OPEN) == 0u; ++i) {
            r.pass(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK((r.state().flags & FOXAPI_RX_DEVICE_OPEN) != 0u);
        r.tune();
        for (int i = 0; i < 20; ++i) {
            r.pass(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(r.atTheTunedState());
        engine_api_test::fakeRadioGainDelayMs().store(700);
        CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
        // Passes before the radio answers, at it and long after it.
        std::string seen;
        for (int i = 0; i < 150; ++i) {
            r.pass(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (i % 30 == 0) { seen += "[" + r.offered() + "]"; }
        }
        std::printf("    the offer over 1.5 s: %s; radio at %.0f Hz\n", seen.c_str(), r.state().tunedHz);
        CHECK(std::fabs(r.state().tunedHz - 446.0e6) < 1.0);   // the radio did answer
        CHECK_EQ(r.offered(), std::string("Page Probe B"));
        engine_api_test::fakeRadioGainDelayMs().store(0);
        CHECK_EQ(r.goBack(), FOXAPI_OK);
        for (int i = 0; i < 60; ++i) {
            r.pass(1);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(r.atTheTunedState());
    }
    Access::fakeRadioOffControlThread(false);
}

// A real (fake) radio, open: only one has sample rates to change.
void openFakeRadio(Rig& r) {
    CHECK_EQ(r.status(FOXAPI_OP_SCAN_DEVICES), FOXAPI_OK);
    bool selected = false;
    for (int i = 0; i < 500 && !selected; ++i) {
        selected = r.status(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, engine_api_test::kFakeRadioId) == FOXAPI_OK;
        if (!selected) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
    }
    CHECK(selected);
    for (int i = 0; i < 500 && (r.state().flags & FOXAPI_RX_DEVICE_OPEN) == 0u; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK((r.state().flags & FOXAPI_RX_DEVICE_OPEN) != 0u);
}

void settle(Rig& r, int n = 30) {
    for (int i = 0; i < n; ++i) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

double rateNow(Rig& r) { return r.state().sampleRateHz; }

// The tester's station with the radio's centre beside it: 2.4 MS/s, centre 100.0 MHz, VFO +300 kHz (so 100.3 MHz, outside what 0.25 MS/s samples).
void tuneOffCentre(Rig& r, double offsetHz = 300000.0) {
    r.tune();
    CHECK_EQ(r.status(FOXAPI_OP_SET_SAMPLE_RATE, 2400000.0), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.status(FOXAPI_OP_SET_CENTRE, 100.3e6 - offsetHz), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VFO_OFFSET, offsetHz), FOXAPI_OK);
    settle(r);
    CHECK(r.atTheTunedState());
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
}

// Whether the station's whole passband is inside what the radio samples.
bool heard(Rig& r) {
    const FoxReceiverState s = r.state();
    const double off = std::fabs(s.tunedHz - s.centreHz);
    const bool in = off + 0.5 * s.bandwidthHz <= 0.5 * s.sampleRateHz;
    if (!in) { std::printf("    %.0f Hz off a centre sampled at %.0f: outside\n", off, s.sampleRateHz); }
    return in;
}

struct ProbeRate {
    explicit ProbeRate(const char* hz) {
        Access::installFakeRadio();
        engine_api_test::setEnv("FOXSDR_TEST_PROBE_RATE", hz);
    }
    ~ProbeRate() {
        engine_api_test::setEnv("FOXSDR_TEST_PROBE_RATE", "");
        engine_api_test::fakeRadioRefusesRate().store(false);
        engine_api_test::fakeRadioRateDelayMs().store(0);
        Access::fakeRadioOffControlThread(false);
    }
};

void testThePresetsRateGoesBack() {
    std::printf("G12: a preset with its own rate: Go back puts the rate back too\n");
    const ProbeRate probe("250000");
    Rig r;
    openFakeRadio(r);
    tuneOffCentre(r);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 250000.0) < 1.0);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
    CHECK(r.atTheTunedState());
    CHECK(std::fabs(r.state().centreHz - 100.0e6) < 1.0);
    CHECK(heard(r));
    CHECK_EQ(r.offered(), std::string(""));
}

void testAHandsRateStays() {
    std::printf("G13: a rate chosen by hand since the preset stays, and the station is still sampled\n");
    const ProbeRate probe("250000");
    for (const double offset : {300000.0, 600000.0}) {   // fits the hand's 1.024 MS/s as it was; does not, so the centre moves
        Rig r;
        openFakeRadio(r);
        tuneOffCentre(r, offset);
        CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
        settle(r);
        CHECK_EQ(r.status(FOXAPI_OP_SET_SAMPLE_RATE, 1024000.0), FOXAPI_OK);
        settle(r);
        CHECK_EQ(r.offered(), std::string("Page Probe B"));
        CHECK_EQ(r.goBack(), FOXAPI_OK);
        settle(r);
        CHECK(std::fabs(rateNow(r) - 1024000.0) < 1.0);
        CHECK(r.atTheTunedState());
        CHECK(heard(r));
        if (offset < 400000.0) { CHECK(std::fabs(r.state().centreHz - 100.0e6) < 1.0); }
    }
}

void testARefusedRate() {
    std::printf("G14: a radio that refuses the old rate: the tune still comes back, inside the span\n");
    const ProbeRate probe("250000");
    Rig r;
    openFakeRadio(r);
    tuneOffCentre(r);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    settle(r);
    engine_api_test::fakeRadioRefusesRate().store(true);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 250000.0) < 1.0);
    CHECK(r.atTheTunedState());
    CHECK(heard(r));
    CHECK_EQ(r.offered(), std::string(""));
}

void testARecordingHoldsTheRate() {
    std::printf("G15: an open recording's lock is asked for the rate as well\n");
    const ProbeRate probe("250000");
    Rig r;
    openFakeRadio(r);
    // Already on the preset's frequency, so only mode, passband and rate move: the rate is what an I/Q recording cannot survive.
    r.tune();
    CHECK_EQ(r.status(FOXAPI_OP_SET_SAMPLE_RATE, 2400000.0), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.status(FOXAPI_OP_SET_CENTRE, 446.0e6), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VFO_OFFSET, 0.0), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.status(FOXAPP_OP_RECORD_LOCK, 0.0, 1), FOXAPI_OK);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 250000.0) < 1.0);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK_EQ(r.status(FOXAPI_OP_RUN, 0.0, 1), FOXAPI_OK);
    CHECK_EQ(r.status(FOXAPI_OP_RECORD_IQ, 0.0, 1), FOXAPI_OK);
    for (int i = 0; i < 200 && (r.state().flags & FOXAPI_RX_RECORDING_IQ) == 0u; ++i) { settle(r, 1); }
    CHECK((r.state().flags & FOXAPI_RX_RECORDING_IQ) != 0u);
    const double width = r.state().bandwidthHz;
    CHECK_EQ(r.goBack(), FOXAPI_DENIED);
    CHECK_EQ(r.offered(), std::string("Page Probe B"));
    CHECK(std::fabs(rateNow(r) - 250000.0) < 1.0);
    CHECK(std::fabs(r.state().bandwidthHz - width) < 1.0);   // refused as a whole
    CHECK((r.state().flags & FOXAPI_RX_RECORDING_IQ) != 0u);
    CHECK_EQ(r.status(FOXAPI_OP_RECORD_IQ, 0.0, 0), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
}

void testOnlyTheOffersRadio() {
    std::printf("G16: two radios: Go back touches the radio of the offer only\n");
    const ProbeRate probe("250000");
    Rig r;
    openFakeRadio(r);
    tuneOffCentre(r);
    CHECK_EQ(r.status(FOXAPI_OP_RADIO_ADD, 0.0, 2, ""), FOXAPI_OK);
    settle(r);
    CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 101.0e6, 0, "", 2), FOXAPI_OK);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    settle(r);
    const FoxReceiverState two = r.state(2);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r);
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
    CHECK(r.atTheTunedState());
    CHECK(std::fabs(r.state(2).tunedHz - two.tunedHz) < 1.0);
    CHECK(std::fabs(r.state(2).sampleRateHz - two.sampleRateHz) < 1.0);
}

void testAPresetWithoutARate() {
    std::printf("G17: a preset without a rate: the rate is not written\n");
    Access::installFakeRadio();
    Rig r;
    openFakeRadio(r);
    tuneOffCentre(r);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    settle(r);
    auto& calls = engine_api_test::fakeRadioCalls();
    calls.on.store(true);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r);
    calls.on.store(false);
    int rateWrites = 0;
    {
        std::lock_guard<std::mutex> lk(calls.mutex);
        for (const auto& c : calls.calls) {
            if (c.first == "setSampleRateHz") { ++rateWrites; }
        }
        calls.calls.clear();
    }
    CHECK_EQ(rateWrites, 0);
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
    CHECK(r.atTheTunedState());
    CHECK(std::fabs(r.state().centreHz - 100.0e6) < 1.0);
}

void testASlowRate() {
    std::printf("G18: a radio slow over a rate: the way back waits for it; a hand on the tune meanwhile wins\n");
    const ProbeRate probe("250000");
    for (const bool hand : {false, true}) {
        Access::fakeRadioOffControlThread(true);
        Rig r;
        openFakeRadio(r);
        tuneOffCentre(r);
        engine_api_test::fakeRadioRateDelayMs().store(700);
        CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
        settle(r, 150);
        CHECK(std::fabs(rateNow(r) - 250000.0) < 1.0);
        CHECK_EQ(r.offered(), std::string("Page Probe B"));
        CHECK_EQ(r.goBack(), FOXAPI_OK);
        CHECK_EQ(r.offered(), std::string(""));
        if (hand) { CHECK_EQ(r.status(FOXAPI_OP_SET_FREQUENCY, 101.5e6), FOXAPI_OK); }
        settle(r, 150);
        engine_api_test::fakeRadioRateDelayMs().store(0);
        CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
        if (hand) {
            CHECK(std::fabs(r.state().tunedHz - 101.5e6) < 1.0);
        } else {
            CHECK(r.atTheTunedState());
            CHECK(heard(r));
            CHECK(std::fabs(r.state().centreHz - 100.0e6) < 1.0);   // tuned AFTER the rate landed, so to where it was
        }
        CHECK_EQ(r.goBack(), FOXAPI_NO_CHANGE);
    }
    // Pressed while the preset's own rate is still on its way: that change is the retune's, so it is undone too.
    Access::fakeRadioOffControlThread(true);
    Rig r;
    openFakeRadio(r);
    tuneOffCentre(r);
    engine_api_test::fakeRadioRateDelayMs().store(700);
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    CHECK_EQ(r.goBack(), FOXAPI_OK);
    settle(r, 250);
    engine_api_test::fakeRadioRateDelayMs().store(0);
    CHECK(std::fabs(rateNow(r) - 2400000.0) < 1.0);
    CHECK(r.atTheTunedState());
    CHECK(std::fabs(r.state().centreHz - 100.0e6) < 1.0);
}

void testAMoveThatIsNoCommand() {
    std::printf("G8: a move that is no command clears the offer\n");
    Rig r;
    r.tune();
    CHECK_EQ(r.pressPreset("Page Probe B"), FOXAPI_OK);
    Access::retune(r.eng, 0, 95.0e6);
    CHECK_EQ(r.status(FOXAPI_OP_SET_VOLUME, 0.3), FOXAPI_OK);
    CHECK_EQ(r.offered(), std::string(""));
    CHECK_EQ(r.goBack(), FOXAPI_NO_CHANGE);
}

}  // namespace

int main() {
    engine_api_test::hermetic("retune_undo");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // The three page probes, fitted from a scratch folder of this process.
    namespace fs = std::filesystem;
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path dir = fs::temp_directory_path() / ("foxsdr_retune_undo_plugins_" + std::to_string(pid));
    std::error_code ec;
    fs::create_directories(dir, ec);
    int copied = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(FIXTURE_PAGE_PROBES_DIR), ec)) {
        const std::string ext = e.path().extension().string();
        if (ext != ".dll" && ext != ".so" && ext != ".dylib") { continue; }
        fs::copy_file(e.path(), dir / e.path().filename(), fs::copy_options::overwrite_existing, ec);
        ++copied;
    }
    CHECK_EQ(copied, 3);
    engine_api_test::setEnv("CASCADE_PLUGIN_DIR_TEST", dir.string());
    testPresetKey();
    testAHandClears();
    testStartAndNothingMoved();
    testOneStep();
    testModeKey();
    testBandFollow();
    testLocked();
    testAMoveThatIsNoCommand();
    testARecordingsLock();
    testAHeldRetune();
    testALateAnsweredRetune();
    testThePresetsRateGoesBack();
    testAHandsRateStays();
    testARefusedRate();
    testARecordingHoldsTheRate();
    testOnlyTheOffersRadio();
    testAPresetWithoutARate();
    testASlowRate();
    return check::finish("test_engine_api_retune_undo");
}
