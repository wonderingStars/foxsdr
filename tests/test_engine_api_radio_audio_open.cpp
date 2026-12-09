// test_engine_api_radio_audio_open.cpp - A RADIO THAT IS ADDED OPENS ITS SOUND OUTPUT ON A WORKER, NEVER ON THE ENGINE'S PASS (0.99.119).
//
// THE FIELD: a freeze report (0.99.112) whose stalled thread is the engine's control thread inside Pa_OpenStream, reached from RADIO_ADD building the
// new radio's pipeline, which opened the system default output where it stood. On an overloaded machine that open takes seconds, and every command,
// publish and screen update waits behind it.
//
// The engine is the real one, with no window; each controlPass() is timed. Radio 1's sink is the null output (silent_audio.hpp). Every sink made after
// the seam is set (AudioOut::setStreamCallsForNewSinksForTest) - the added radios' - uses the stand-in's stream calls behind a gate: an open or a close
// waits there until the test lets it go, or for kSlowMs. No sound device is opened.
//
// THE BOUND: with an open that takes kSlowMs (10 s), no pass may take kPassBoundMs (2 s).
//
//   A  the add of a generator radio: the pass is quick, the radio runs at once, the sink says OPENING and nothing else; then it lands and plays
//   B  the add of a scanned device's radio: the same
//   C  an output that refuses: said after it has refused, not before
//   D  an open that never returns: passes go on, and the radio can be removed
//   E  a second radio added while the first one's output is opening: neither waits, and the two opens run one at a time
//   F  radio 1's output changed while radio 2's is opening
//   G  quit while two opens are out: the engine goes, and the streams are closed when the opens return
//   H  the added radio plays on the output the first radio chose
//   I  ...and on the system default when that one refuses it
//   J  its output dies: the watchdog brings it back, and the Sinks row stays radio 1's
//   K  the saved radios of a start-up are added the same way
//   L  on a machine where radio 1 never had an output, an added radio's refusal says nothing new
//   M  removing a radio does not wait for its stream's close
//   N  a patch speaker (made on the pass too) waits for neither its open nor its close, and says "Playing on" only once it is
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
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
#include "core/config.hpp"
#include "core/patch_audio.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/receiver.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "sink/audio_out.hpp"
#include "audio_stream_stand_in.hpp"

namespace fs = std::filesystem;

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installFakeRadio() {
        Engine::testHooks_.makeDevice = &engine_api_test::makeFakeRadio;
        Engine::testHooks_.nativeScan = &engine_api_test::fakeNativeScan;
        Engine::testHooks_.soapyScan = &engine_api_test::noSoapyRadios;
    }
    static void removeFakeRadio() {
        Engine::testHooks_.makeDevice = nullptr;
        Engine::testHooks_.nativeScan = nullptr;
        Engine::testHooks_.soapyScan = nullptr;
    }
    static cascade::sink::AudioOut& audio(Engine& e, std::size_t slot) { return e.receivers_[slot]->pipeline_.audio(); }
    static bool opening(Engine& e, std::size_t slot) { return e.receivers_[slot]->audioOpen_.inFlight(); }
    static std::string note(Engine& e, std::size_t slot) { return e.receivers_[slot]->audioHealthNote_; }
    static int recoveries(Engine& e, std::size_t slot) { return e.receivers_[slot]->audioRecoveries_; }
    static int publishedChannels(Engine& e, std::size_t slot) { return e.receivers_[slot]->pipeline_.publishedAudioChannels(); }
    static bool running(Engine& e, std::size_t slot) { return e.receivers_[slot] && e.receivers_[slot]->pipeline_.running(); }
    static void probeNow(Engine& e, std::size_t slot) { e.receivers_[slot]->lastAudioProbeSec_ = -1.0e9; }
    static std::vector<cascade::sink::AudioDevice> devices(Engine& e) { return e.devices_; }
    static int row(Engine& e) { return e.deviceIndex_; }
    static void restoreRadios(Engine& e, const cascade::core::AppConfig& cfg) { e.restoreSavedRadios(cfg); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

constexpr int kSlowMs = 10000;       // how long a held open or close takes when nobody lets it go
constexpr int kPassBoundMs = 2000;   // what no pass may take while one is held
constexpr const char* kHooks = "testHooks=1;token=s3cret";
constexpr std::uint64_t kGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_AUDIO;
const char* const kBusyNote = "audio device busy - still opening";
const char* const kStoppedNote =
    "The sound stopped and FoxSDR could not start it again. Check that your speakers or headphones are connected, then choose them again under Sinks.";
const char* const kRefusedNote = "That sound output would not start, so FoxSDR is still playing through the one you had before.";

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
    g_scratch = fs::temp_directory_path() / ("foxsdr_radio_audio_open_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, s);
    }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

// --- the gated stand-in ---------------------------------------------------------------------------------------------------------------------------
// The stand-in's tables are plain vectors, so every call goes in under one mutex; the gate is waited at OUTSIDE it.
struct Gate {
    std::mutex m;
    std::condition_variable cv;
    bool holdOpens = false;
    bool holdCloses = false;
    bool letNewOpensPass = false;   // opens that arrive from now on are not held; the ones held stay held
    int openDelayMs = 0;     // an open that is merely slow (nobody holds it)
    int opensInside = 0;     // opens that have arrived and not returned
    int mostInside = 0;
    int opensDone = 0;
};
Gate g_gate;
std::mutex g_standin;

int gatedOpen(void** out, const void* params, double rate) {
    {
        std::unique_lock<std::mutex> lk(g_gate.m);
        ++g_gate.opensInside;
        g_gate.mostInside = std::max(g_gate.mostInside, g_gate.opensInside);
        if (!g_gate.letNewOpensPass) {
            g_gate.cv.wait_for(lk, std::chrono::milliseconds(2 * kSlowMs), [] { return !g_gate.holdOpens; });
        }
        const int delay = g_gate.openDelayMs;
        lk.unlock();
        if (delay > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(delay)); }
    }
    int answer = 0;
    {
        std::lock_guard<std::mutex> s(g_standin);
        answer = standin::open(out, params, rate);
    }
    std::lock_guard<std::mutex> lk(g_gate.m);
    --g_gate.opensInside;
    ++g_gate.opensDone;
    return answer;
}
int gatedStart(void* p) {
    std::lock_guard<std::mutex> s(g_standin);
    return standin::start(p);
}
int gatedAbort(void* p) {
    std::lock_guard<std::mutex> s(g_standin);
    return standin::abort(p);
}
int gatedClose(void* p) {
    {
        std::unique_lock<std::mutex> lk(g_gate.m);
        g_gate.cv.wait_for(lk, std::chrono::milliseconds(kSlowMs), [] { return !g_gate.holdCloses; });
    }
    std::lock_guard<std::mutex> s(g_standin);
    return standin::close(p);
}
int gatedIsActive(void* p) {
    std::lock_guard<std::mutex> s(g_standin);
    return standin::isActive(p);
}
const cascade::sink::AudioStreamCalls kGated{&gatedOpen, &gatedStart, &gatedAbort, &gatedClose, &gatedIsActive};

void hold(bool opens, bool closes = false) {
    std::lock_guard<std::mutex> lk(g_gate.m);
    g_gate.holdOpens = opens;
    g_gate.holdCloses = closes;
    g_gate.cv.notify_all();
}
void letGo() { hold(false, false); }

std::size_t streamsMade() {
    std::lock_guard<std::mutex> s(g_standin);
    return standin::streams.size();
}
bool streamClosed(std::size_t i) {
    std::lock_guard<std::mutex> s(g_standin);
    return i < standin::streams.size() && standin::streams[i]->closed;
}
int streamsOpenNow() {
    std::lock_guard<std::mutex> s(g_standin);
    int n = 0;
    for (const standin::Stream* st : standin::streams) { n += st->closed ? 0 : 1; }
    return n;
}
int opensInside() {
    std::lock_guard<std::mutex> lk(g_gate.m);
    return g_gate.opensInside;
}

// --- the engine -----------------------------------------------------------------------------------------------------------------------------------
double msSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

// One command through the engine's passes; `worstMs` is the longest pass of them.
struct Sent {
    testing::Outcome o;
    double worstMs = 0.0;
};
Sent send(Engine& eng, testing::Session& s, const FoxCommand& c) {
    Sent r;
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    r.o.submitStatus = n < 0 ? n : sr.status;
    if (r.o.submitStatus != FOXAPI_OK) { return r; }
    for (int pass = 0; pass < 30 && !r.o.landed; ++pass) {
        const auto t = std::chrono::steady_clock::now();
        eng.controlPass();
        r.worstMs = std::max(r.worstMs, msSince(t));
        FoxCommandResult res[16];
        for (auto& x : res) { x.structSize = sizeof(x); }
        const int32_t got = api()->poll_results(s.raw(), res, 16);
        for (int32_t i = 0; i < got; ++i) {
            if (res[i].ticket == sr.ticket) {
                r.o.landed = true;
                r.o.result = res[i];
            }
        }
    }
    return r;
}

FoxCommand addCmd(long long radio, bool start = true, const char* device = nullptr) {
    FoxCommand c = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, radio, device);
    c.ival[1] = start ? 1 : 0;
    return c;
}

// The worst of some passes.
double passes(Engine& eng, int n) {
    double worst = 0.0;
    for (int i = 0; i < n; ++i) {
        const auto t = std::chrono::steady_clock::now();
        eng.controlPass();
        worst = std::max(worst, msSince(t));
    }
    return worst;
}

template <class F>
bool passUntil(Engine& eng, F done, int timeoutMs = 8000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        eng.controlPass();
        if (done()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

std::uint32_t audioFlags(testing::Session& s, std::uint32_t radio) {
    FoxReceiverState st{};
    st.structSize = sizeof(st);
    return api()->read_radio_state(s.raw(), radio, &st) == FOXAPI_OK ? st.audioFlags : 0xFFFFFFFFu;
}

// An engine whose radio 1 plays into the null output, and whose later sinks are the gated stand-in's.
struct Rig {
    std::unique_ptr<Engine> eng;
    std::unique_ptr<testing::Session> s;
    explicit Rig(bool gatedFirstRadio = false) {
        {
            std::lock_guard<std::mutex> lk(g_gate.m);
            g_gate.holdOpens = false;
            g_gate.holdCloses = false;
            g_gate.letNewOpensPass = false;
            g_gate.openDelayMs = 0;
            g_gate.mostInside = 0;
        }
        {
            std::lock_guard<std::mutex> st(g_standin);
            standin::reset();
            // reset() keeps the streams of the case before; each case counts its own. (The objects stay: a sink
            // that is still letting go may hold one.)
            standin::streams.clear();
        }
        cascade::sink::AudioOut::setStreamCallsForNewSinksForTest(gatedFirstRadio ? &kGated : nullptr);
        eng = std::make_unique<Engine>();
        eng->configureApi(kHooks);
        eng->initialise();
        eng->controlPass();
        s = std::make_unique<testing::Session>(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL, kGrants);
        CHECK(s->ok());
        cascade::sink::AudioOut::setStreamCallsForNewSinksForTest(&kGated);
    }
    ~Rig() {
        letGo();
        s.reset();
        eng.reset();
        cascade::sink::AudioOut::setStreamCallsForNewSinksForTest(nullptr);
        // Whatever was let go of finishes before the next case counts its streams.
        check::waitFor([] { return opensInside() == 0 && streamsOpenNow() == 0; }, kSlowMs + 2000);
    }
    Engine& e() { return *eng; }
};

// The radio's output has landed and been collected.
bool landed(Rig& r, std::size_t slot) {
    return passUntil(r.e(), [&] { return !Access::opening(r.e(), slot) && opensInside() == 0; }, kSlowMs + 4000);
}

void checkSlowAddIsQuick(Rig& r, const Sent& add, std::uint32_t radio) {
    const std::size_t slot = radio - 1u;
    std::printf("  the pass that added radio %u took %.0f ms with the sound open held %d ms\n", radio, add.worstMs, kSlowMs);
    CHECK_EQ(add.o.status(), FOXAPI_OK);
    CHECK(add.worstMs < kPassBoundMs);
    const double later = passes(r.e(), 5);
    CHECK(later < kPassBoundMs);
    // It runs at once, and the screens are told the truth: a worker is inside the open, nothing else.
    CHECK(Access::running(r.e(), slot));
    const std::uint32_t during = audioFlags(*r.s, radio);
    CHECK((during & FOXAPI_AUDIO_OPENING) != 0u);
    CHECK((during & (FOXAPI_AUDIO_EVER_OPENED | FOXAPI_AUDIO_STREAM_ALIVE)) == 0u);
    CHECK_EQ(Access::note(r.e(), slot), std::string(kBusyNote));
    // The DSP feeds the layout the open asks for first: mono written into a stereo stream before the result is collected can swap its channels.
    CHECK_EQ(Access::publishedChannels(r.e(), slot), 2);
}

void checkItPlays(Rig& r, std::uint32_t radio) {
    const std::size_t slot = radio - 1u;
    CHECK(landed(r, slot));
    passes(r.e(), 3);
    const std::uint32_t after = audioFlags(*r.s, radio);
    CHECK((after & FOXAPI_AUDIO_OPENING) == 0u);
    CHECK((after & FOXAPI_AUDIO_EVER_OPENED) != 0u);
    CHECK((after & FOXAPI_AUDIO_STREAM_ALIVE) != 0u);
    CHECK_EQ(Access::note(r.e(), slot), std::string());
    CHECK_EQ(Access::publishedChannels(r.e(), slot), 2);
}

// ---- A -------------------------------------------------------------------------------------------------------------------------------------------
void testSlowOpenGenerator() {
    std::printf("A: a generator radio, its output slow\n");
    Rig r;
    const int row = Access::row(r.e());
    const std::uint64_t firstOpens = Access::audio(r.e(), 0).opens();
    hold(true);
    const Sent add = send(r.e(), *r.s, addCmd(2));
    checkSlowAddIsQuick(r, add, 2);
    letGo();
    checkItPlays(r, 2);
    CHECK_EQ(Access::audio(r.e(), 1).openedDeviceRequested(), -1);
    CHECK_EQ(Access::audio(r.e(), 0).opens(), firstOpens);   // radio 1's output is not touched
    CHECK_EQ(Access::row(r.e()), row);
}

// ---- B -------------------------------------------------------------------------------------------------------------------------------------------
void testSlowOpenScannedDevice() {
    std::printf("B: a scanned device's radio, its output slow\n");
    Access::installFakeRadio();
    {
        Rig r;
        CHECK_EQ(send(r.e(), *r.s, testing::cmd(FOXAPI_OP_SCAN_DEVICES)).o.status(), FOXAPI_OK);
        CHECK(passUntil(r.e(), [&] {
            const int32_t n = api()->read_list(r.s->raw(), FOXAPI_LIST_DEVICES, 0, nullptr);
            for (int32_t i = 0; i < n; ++i) {
                FoxListItem it{};
                it.structSize = sizeof(it);
                api()->read_list(r.s->raw(), FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it);
                if (std::string(it.detail) == engine_api_test::kFakeRadioId) { return true; }
            }
            return false;
        }));
        hold(true);
        const Sent add = send(r.e(), *r.s, addCmd(2, true, engine_api_test::kFakeRadioId));
        checkSlowAddIsQuick(r, add, 2);
        letGo();
        checkItPlays(r, 2);
    }
    Access::removeFakeRadio();
}

// ---- C -------------------------------------------------------------------------------------------------------------------------------------------
void testRefusedOpen() {
    std::printf("C: an output that refuses\n");
    Rig r;
    {
        std::lock_guard<std::mutex> st(g_standin);
        standin::refuseOpens = 100;
    }
    hold(true);
    const Sent add = send(r.e(), *r.s, addCmd(2));
    CHECK_EQ(add.o.status(), FOXAPI_OK);
    CHECK(add.worstMs < kPassBoundMs);
    // Not said to have failed before it has.
    CHECK_EQ(Access::note(r.e(), 1), std::string(kBusyNote));
    letGo();
    CHECK(landed(r, 1));
    passes(r.e(), 3);
    CHECK_EQ(Access::note(r.e(), 1), std::string(kStoppedNote));
    CHECK((audioFlags(*r.s, 2) & (FOXAPI_AUDIO_OPENING | FOXAPI_AUDIO_EVER_OPENED | FOXAPI_AUDIO_STREAM_ALIVE)) == 0u);
    CHECK_EQ(Access::publishedChannels(r.e(), 1), 1);
    CHECK_EQ(Access::note(r.e(), 0), std::string());   // radio 1 hears nothing of it
    CHECK(Access::running(r.e(), 1));
}

// ---- D -------------------------------------------------------------------------------------------------------------------------------------------
void testRemovedWhileOpening() {
    std::printf("D: an open that does not return, and the radio removed under it\n");
    Rig r;
    hold(true);
    CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
    CHECK(passes(r.e(), 20) < kPassBoundMs);
    CHECK(check::waitFor([] { return opensInside() == 1; }, 4000));
    const Sent gone = send(r.e(), *r.s, testing::cmd(FOXAPI_OP_RADIO_REMOVE, 0.0, 2));
    std::printf("  the pass that removed it took %.0f ms\n", gone.worstMs);
    CHECK_EQ(gone.o.status(), FOXAPI_OK);
    CHECK(gone.worstMs < kPassBoundMs);
    CHECK(opensInside() == 1);   // still inside: nothing waited for it
    // The number is free again at once.
    CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
    letGo();
    CHECK(landed(r, 1));
    // The removed radio's stream is closed when its open returns; the new radio's stays.
    CHECK(check::waitFor([] { return streamsMade() == 2 && streamsOpenNow() == 1; }, kSlowMs));
    checkItPlays(r, 2);
}

// An open that NEVER returns does not take a later radio's sound with it.
void testALaterRadioIsNotSilencedByAStuckOpen() {
    std::printf("O: an open that never returns, and a radio added after it\n");
    Rig r;
    hold(true);
    CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
    CHECK(check::waitFor([] { return opensInside() == 1; }, 4000));
    {
        std::lock_guard<std::mutex> lk(g_gate.m);
        g_gate.letNewOpensPass = true;
    }
    CHECK(send(r.e(), *r.s, addCmd(3)).worstMs < kPassBoundMs);
    CHECK(passUntil(r.e(), [&] { return !Access::opening(r.e(), 2) && Access::audio(r.e(), 2).everOpened(); }, kSlowMs - 1000));
    passes(r.e(), 3);
    CHECK((audioFlags(*r.s, 3) & FOXAPI_AUDIO_STREAM_ALIVE) != 0u);
    CHECK(opensInside() == 1);       // the first is still inside
    CHECK(Access::opening(r.e(), 1));   // and its radio still says so
}

// ---- E -------------------------------------------------------------------------------------------------------------------------------------------
void testSecondAddWhileOpening() {
    std::printf("E: a second radio while the first one's output is opening\n");
    {
        Rig r;
        hold(true);
        CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
        const Sent third = send(r.e(), *r.s, addCmd(3));
        CHECK_EQ(third.o.status(), FOXAPI_OK);
        CHECK(third.worstMs < kPassBoundMs);
        CHECK(Access::opening(r.e(), 1));
        CHECK(Access::opening(r.e(), 2));
        letGo();
        CHECK(landed(r, 1));
        CHECK(landed(r, 2));
        checkItPlays(r, 2);
        checkItPlays(r, 3);
    }
    // PortAudio's own lists are not made for two opens at once: the added radios take turns.
    {
        Rig r;
        {
            std::lock_guard<std::mutex> lk(g_gate.m);
            g_gate.openDelayMs = 150;
        }
        for (long long n = 2; n <= 5; ++n) { CHECK(send(r.e(), *r.s, addCmd(n)).worstMs < kPassBoundMs); }
        for (std::size_t slot = 1; slot <= 4; ++slot) { CHECK(landed(r, slot)); }
        std::lock_guard<std::mutex> lk(g_gate.m);
        CHECK_EQ(g_gate.mostInside, 1);
    }
}

// ---- F -------------------------------------------------------------------------------------------------------------------------------------------
void testDeviceChangeWhileOpening() {
    std::printf("F: radio 1's output changed while radio 2's is opening\n");
    Rig r;
    const std::vector<cascade::sink::AudioDevice> devices = Access::devices(r.e());
    hold(true);
    CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
    const int picked = devices.front().index;
    const Sent pick = send(r.e(), *r.s, testing::cmd(FOXAPI_OP_AUDIO_DEVICE, 0.0, picked));
    CHECK_EQ(pick.o.status(), FOXAPI_OK);
    CHECK(pick.worstMs < kPassBoundMs);
    CHECK_EQ(Access::audio(r.e(), 0).openedDeviceRequested(), picked);
    CHECK(Access::opening(r.e(), 1));
    letGo();
    // Radio 2 lands on what radio 1 had when it was added, as it does when the change comes afterwards.
    checkItPlays(r, 2);
    CHECK_EQ(Access::audio(r.e(), 1).openedDeviceRequested(), -1);
    CHECK_EQ(Access::audio(r.e(), 0).openedDeviceRequested(), picked);
}

// ---- G -------------------------------------------------------------------------------------------------------------------------------------------
void testQuitWhileOpening() {
    std::printf("G: quit while two opens are out\n");
    Rig r;
    hold(true);
    CHECK(send(r.e(), *r.s, addCmd(2)).worstMs < kPassBoundMs);
    CHECK(send(r.e(), *r.s, addCmd(3)).worstMs < kPassBoundMs);
    r.s.reset();
    const auto t = std::chrono::steady_clock::now();
    r.eng.reset();
    const double ms = msSince(t);
    std::printf("  the engine was gone after %.0f ms\n", ms);
    CHECK(ms < kPassBoundMs + 2000);   // the teardown's own work, and a short grace for each open; never the open's 10 s
    letGo();
    // The abandoned workers finish, and the last holder of each sink closes its stream.
    CHECK(check::waitFor([] { return streamsMade() == 2 && streamsOpenNow() == 0 && opensInside() == 0; }, kSlowMs));
}

// ---- H, I, J -------------------------------------------------------------------------------------------------------------------------------------
int pickForRadio1(Rig& r) {
    const std::vector<cascade::sink::AudioDevice> devices = Access::devices(r.e());
    int picked = devices.front().index;
    for (const cascade::sink::AudioDevice& d : devices) {
        if (!d.isDefault) {
            picked = d.index;
            break;
        }
    }
    CHECK_EQ(send(r.e(), *r.s, testing::cmd(FOXAPI_OP_AUDIO_DEVICE, 0.0, picked)).o.status(), FOXAPI_OK);
    passes(r.e(), 3);
    CHECK_EQ(Access::audio(r.e(), 0).openedDeviceRequested(), picked);
    return picked;
}

void testTheFirstRadiosChoiceIsFollowed() {
    std::printf("H: the output the first radio chose\n");
    Rig r;
    const int picked = pickForRadio1(r);
    const int row = Access::row(r.e());
    CHECK_EQ(send(r.e(), *r.s, addCmd(2)).o.status(), FOXAPI_OK);
    checkItPlays(r, 2);
    CHECK_EQ(Access::audio(r.e(), 1).openedDeviceRequested(), picked);
    CHECK_EQ(Access::row(r.e()), row);
    CHECK_EQ(streamsMade(), std::size_t{1});   // opened once, on the chosen one: not the default first
}

void testTheChosenOutputRefusesTheNewRadio() {
    std::printf("I: the chosen output refuses the new radio\n");
    Rig r;
    const int picked = pickForRadio1(r);
    const int row = Access::row(r.e());
    {
        std::lock_guard<std::mutex> st(g_standin);
        standin::refuseOpens = 2;   // the chosen device, as stereo and as mono
    }
    CHECK_EQ(send(r.e(), *r.s, addCmd(2)).o.status(), FOXAPI_OK);
    CHECK(passUntil(r.e(), [&] { return !Access::opening(r.e(), 1) && Access::audio(r.e(), 1).everOpened(); }));
    passes(r.e(), 3);
    CHECK_EQ(Access::audio(r.e(), 1).openedDeviceRequested(), -1);
    CHECK((audioFlags(*r.s, 2) & FOXAPI_AUDIO_STREAM_ALIVE) != 0u);
    CHECK_EQ(Access::note(r.e(), 1), std::string(kRefusedNote));
    CHECK_EQ(Access::row(r.e()), row);   // the Sinks row is radio 1's
    CHECK_EQ(Access::audio(r.e(), 0).openedDeviceRequested(), picked);
}

void testTheWatchdogRecoversAnAddedRadio() {
    std::printf("J: an added radio's output dies\n");
    Rig r;
    (void)pickForRadio1(r);
    const int row = Access::row(r.e());
    {
        std::lock_guard<std::mutex> st(g_standin);
        standin::refuseOpens = 2;   // so radio 2 starts on the default, not on radio 1's row
    }
    CHECK_EQ(send(r.e(), *r.s, addCmd(2)).o.status(), FOXAPI_OK);
    CHECK(passUntil(r.e(), [&] { return !Access::opening(r.e(), 1) && Access::audio(r.e(), 1).everOpened(); }));
    {
        std::lock_guard<std::mutex> st(g_standin);
        CHECK(!standin::streams.empty());
        if (!standin::streams.empty()) { standin::streams.back()->dead = true; }
    }
    Access::probeNow(r.e(), 1);
    CHECK(passUntil(r.e(), [&] { return Access::recoveries(r.e(), 1) == 1; }));
    passes(r.e(), 3);   // the published state is a pass behind the step that collects an added radio's open
    CHECK((audioFlags(*r.s, 2) & FOXAPI_AUDIO_STREAM_ALIVE) != 0u);
    CHECK_EQ(Access::row(r.e()), row);
}

// ---- K -------------------------------------------------------------------------------------------------------------------------------------------
void testSavedRadiosAtStartUp() {
    std::printf("K: the saved radios of a start-up\n");
    Rig r;
    cascade::core::AppConfig cfg;
    for (int n = 2; n <= 4; ++n) {
        cascade::core::SavedRadio saved;
        saved.number = n;
        saved.sourceKind = "siggen";
        saved.toneHz = 1000.0 * n;
        cfg.radios.push_back(saved);
    }
    hold(true);
    const auto t = std::chrono::steady_clock::now();
    Access::restoreRadios(r.e(), cfg);
    const double ms = msSince(t);
    std::printf("  three saved radios were restored in %.0f ms\n", ms);
    CHECK(ms < kPassBoundMs);
    for (std::size_t slot = 1; slot <= 3; ++slot) { CHECK(Access::opening(r.e(), slot)); }
    letGo();
    for (std::uint32_t n = 2; n <= 4; ++n) { checkItPlays(r, n); }
}

// ---- L -------------------------------------------------------------------------------------------------------------------------------------------
void testNoOutputAtAll() {
    std::printf("L: a machine where radio 1 never had an output\n");
    {
        std::lock_guard<std::mutex> st(g_standin);
        standin::refuseOpens = 1000;
    }
    // (Rig resets the stand-in, so the refusal is set from the gate: the first radio's sink is the stand-in's too.)
    {
        std::lock_guard<std::mutex> lk(g_gate.m);
        g_gate.holdOpens = false;
        g_gate.holdCloses = false;
        g_gate.openDelayMs = 0;
    }
    cascade::sink::AudioOut::setStreamCallsForNewSinksForTest(&kGated);
    {
        auto eng = std::make_unique<Engine>();
        eng->configureApi(kHooks);
        eng->initialise();
        eng->controlPass();
        testing::Session s(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL, kGrants);
        CHECK(!Access::audio(*eng, 0).everOpened());
        CHECK_EQ(send(*eng, s, addCmd(2)).o.status(), FOXAPI_OK);
        CHECK(passUntil(*eng, [&] { return !Access::opening(*eng, 1) && opensInside() == 0; }));
        passes(*eng, 3);
        CHECK(!Access::audio(*eng, 1).everOpened());
        CHECK_EQ(Access::note(*eng, 1), std::string());
        CHECK((audioFlags(s, 2) & (FOXAPI_AUDIO_OPENING | FOXAPI_AUDIO_STREAM_ALIVE)) == 0u);
    }
    cascade::sink::AudioOut::setStreamCallsForNewSinksForTest(nullptr);
}

// ---- M -------------------------------------------------------------------------------------------------------------------------------------------
void testRemoveDoesNotWaitForTheClose() {
    std::printf("M: removing a radio whose stream is slow to close\n");
    Rig r;
    CHECK_EQ(send(r.e(), *r.s, addCmd(2)).o.status(), FOXAPI_OK);
    CHECK(landed(r, 1));
    CHECK_EQ(streamsMade(), std::size_t{1});
    hold(false, true);
    const Sent gone = send(r.e(), *r.s, testing::cmd(FOXAPI_OP_RADIO_REMOVE, 0.0, 2));
    std::printf("  the pass that removed it took %.0f ms with the close held %d ms\n", gone.worstMs, kSlowMs);
    CHECK_EQ(gone.o.status(), FOXAPI_OK);
    CHECK(gone.worstMs < kPassBoundMs);
    letGo();
    CHECK(check::waitFor([] { return streamClosed(0); }, kSlowMs));
}

// ---- N -------------------------------------------------------------------------------------------------------------------------------------------
void testPatchSpeaker() {
    std::printf("N: a patch speaker, its output slow\n");
    namespace pc = cascade::core::patch;
    Rig r;   // (for the gate and the stand-in; the speaker is the patch page's own sink)
    const auto playing = [](const std::shared_ptr<pc::AudioDest>& d) { return d->describe().rfind("Playing on ", 0) == 0; };
    hold(true, true);
    std::string err;
    auto t = std::chrono::steady_clock::now();
    std::shared_ptr<pc::AudioDest> d = pc::makeDeviceDest(std::string(), err);
    double ms = msSince(t);
    std::printf("  made in %.0f ms with the open held %d ms\n", ms, kSlowMs);
    CHECK(ms < kPassBoundMs);
    CHECK(d != nullptr);
    if (d == nullptr) { return; }
    CHECK(err.empty());
    CHECK(!playing(d));            // not said to be playing before it is
    CHECK(d->error().empty());     // ...nor to have failed
    const float silence[480] = {};
    d->write(silence, 480);
    hold(false, true);
    CHECK(check::waitFor([&] { return playing(d); }, kSlowMs));
    CHECK(d->error().empty());
    t = std::chrono::steady_clock::now();
    d.reset();
    ms = msSince(t);
    std::printf("  retired in %.0f ms with the close held %d ms\n", ms, kSlowMs);
    CHECK(ms < kPassBoundMs);
    letGo();
    CHECK(check::waitFor([] { return streamsMade() == 1 && streamsOpenNow() == 0; }, kSlowMs));

    // Retired while its open is still out.
    hold(true);
    d = pc::makeDeviceDest(std::string(), err);
    CHECK(d != nullptr);
    CHECK(check::waitFor([] { return opensInside() == 1; }, 4000));
    t = std::chrono::steady_clock::now();
    d.reset();
    CHECK(msSince(t) < kPassBoundMs);
    letGo();
    CHECK(check::waitFor([] { return streamsMade() == 2 && streamsOpenNow() == 0 && opensInside() == 0; }, kSlowMs));

    // Refused: said once it has refused, in the words the face has always had.
    {
        std::lock_guard<std::mutex> st(g_standin);
        standin::refuseOpens = 1;
    }
    d = pc::makeDeviceDest(std::string(), err);
    CHECK(d != nullptr);
    if (d == nullptr) { return; }
    CHECK(check::waitFor([&] { return d->error().find("would not open") != std::string::npos; }, kSlowMs));
    CHECK(!playing(d));
}

}  // namespace

int main(int argc, char** argv) {
    isolate();
    {
        cascade::sink::AudioOut probe;
        if (probe.listOutputDevices().empty() || Pa_GetDefaultOutputDevice() == paNoDevice) {
            std::printf("SKIP: no output device is listed on this machine\n");
            return check::finish("test_engine_api_radio_audio_open");
        }
    }
    const struct {
        char name;
        void (*run)();
    } cases[] = {{'A', &testSlowOpenGenerator},      {'B', &testSlowOpenScannedDevice}, {'C', &testRefusedOpen},
                 {'D', &testRemovedWhileOpening},    {'O', &testALaterRadioIsNotSilencedByAStuckOpen}, {'E', &testSecondAddWhileOpening}, {'F', &testDeviceChangeWhileOpening},
                 {'G', &testQuitWhileOpening},       {'H', &testTheFirstRadiosChoiceIsFollowed},
                 {'I', &testTheChosenOutputRefusesTheNewRadio},                          {'J', &testTheWatchdogRecoversAnAddedRadio},
                 {'K', &testSavedRadiosAtStartUp},   {'L', &testNoOutputAtAll},         {'M', &testRemoveDoesNotWaitForTheClose},
                 {'N', &testPatchSpeaker}};
    // An argument names the cases to run ("ADG"); none runs them all.
    const std::string only = argc > 1 ? argv[1] : "";
    for (const auto& c : cases) {
        if (only.empty() || only.find(c.name) != std::string::npos) {
            c.run();
            std::fflush(stdout);
        }
    }
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_radio_audio_open");
}
