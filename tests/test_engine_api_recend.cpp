// test_engine_api_recend.cpp - "A RECORDING ENDED WITHOUT YOUR PRESSING STOP", in the real engine through the C table and its own passes (0.99.114, design NL-10, core/recording_end.hpp).
//
// Each cause is made to happen the way it happens in the program - a real take of a real (fake) radio, ended by the engine's own code - and the engine's ledger is read as a client reads it,
// fact.recorder.ended ("<seq> <cause> <iq|audio|iqaudio> <radio> <a|->"):
//
//   A  A SOURCE THE PERSON CHOSE: cause `source` (a line in the Recorder section only; the window posts no notice for it).
//   B  A SAMPLE-RATE CHANGE (it was SILENT): cause `rate`, and the Recorder section's line now says so.
//   C  A PATCH TOOK THE RADIO: the real chain (a Radio part of the patch names the receiver's radio, PATCH_RUN) ends the I/Q take with cause `patch`; an AUDIO take, running too, is NOT ended and
//      the event says it goes on.
//   D  A RADIO FAULT: the source throws, the pipeline latches, the pass ends both takes: cause `fault`, kinds iqaudio.
//   E  THE 4 GB CEILING (lowered to a few bytes, as tests/test_recorder.cpp does): cause `size`, once, on its edge. THE DISK REFUSING A WRITE (a take whose file is read-only): cause `disk`,
//      once, the take still open.
//   F  A RADIO REMOVED while it records (it was silent, and its notice would have lived in the Receiver that dies): cause `removed`, radio 2, kept after the radio is gone.
//   G  ANOTHER SESSION'S STOP of a take the person started: cause `remote`; the person's own Stop (a LOCAL session) makes no event at all.
//   H  NOTHING CLAIMED FOR WHAT IS NOT AN ENDING: a Record that is stopped by the person, a start, a second look.
//
// NOT HERE (and said so in the report): a plugin's take ended by its plugin going - the plugin-take path needs a loaded plugin; its words and its cause are tests/test_recording_end.cpp's.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/diag_log.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_graph.hpp"
#include "core/pipeline.hpp"
#include "core/recorder.hpp"
#include "core/recording_end.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_fake_radio.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "source/iq_source.hpp"

namespace fs = std::filesystem;
namespace pc = cascade::core::patch;
namespace re = cascade::core::recend;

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
    static std::uint32_t addRadioPart(Engine& e, const std::string& device) {
        const pc::NodeId id = e.patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
        pc::Node* n = e.patchGraph_.mutableNode(id);
        n->device = device;
        n->on = true;
        return id;
    }
    static void setRecordDir(Engine& e, const std::string& dir) { e.recordDir_ = dir; }
    static cascade::core::Recorder& iqRecorder(Engine& e) { return e.rx().iqRecorder_; }
    static cascade::core::Pipeline& pipeline(Engine& e) { return e.pipeline_; }
    static std::uint64_t endingSeq(Engine& e) { return e.recEnd_.seq(); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
constexpr std::uint64_t kGrants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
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
    g_scratch = fs::temp_directory_path() / ("foxsdr_engine_api_recend_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

std::string fact(testing::Session& s, const std::string& key) {
    char buf[1024];
    const int32_t n = api()->get_setting(s.raw(), ("fact." + key).c_str(), buf, sizeof(buf));
    return n >= 0 ? std::string(buf) : std::string("<no fact>");
}

template <class F>
bool passUntil(Engine& eng, F done, int timeoutMs = 10000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < end) {
        eng.controlPass();
        if (done()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

void passes(Engine& eng, int n) { for (int i = 0; i < n; ++i) { eng.controlPass(); } }

testing::Outcome pumped(Engine& eng, testing::Session& s, FoxCommand c) {
    testing::Outcome o;
    FoxSubmitResult sr{};
    sr.structSize = sizeof(sr);
    const int32_t n = api()->submit(s.raw(), &c, 1, &sr);
    o.submitStatus = n < 0 ? n : sr.status;
    if (o.submitStatus != FOXAPI_OK) { return o; }
    for (int pass = 0; pass < 40 && !o.landed; ++pass) {
        eng.controlPass();
        FoxCommandResult r[16];
        for (auto& x : r) { x.structSize = sizeof(x); }
        const int32_t got = api()->poll_results(s.raw(), r, 16);
        for (int32_t i = 0; i < got; ++i) {
            if (r[i].ticket == sr.ticket) { o.landed = true; o.result = r[i]; }
        }
        if (!o.landed) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    }
    return o;
}

FoxCommand toRadio(FoxCommand c, std::uint32_t radio) {
    c.target = radio;
    return c;
}

int logCount(const std::string& needle) {
    int n = 0;
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) { n += line.find(needle) != std::string::npos ? 1 : 0; }
    return n;
}

// Self-paced, grants what the test gives (or everything), and can be made to die.
class FeedSource final : public cascade::source::IqSource {
public:
    bool start() override { return true; }
    void stop() override {}
    bool running() const override { return true; }
    bool selfPaced() const override { return true; }
    double sampleRateHz() const override { return 2000000.0; }
    bool setSampleRateHz(double) override { return false; }
    double centerFrequencyHz() const override { return 100.0e6; }
    bool setCenterFrequencyHz(double) override { return true; }
    const char* name() const override { return "Feed test source"; }
    const char* lastError() const override { return ""; }
    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (dies.load()) { throw std::runtime_error("the test radio died"); }
        n = std::min<std::size_t>(n, 4096);
        for (std::size_t i = 0; i < n; ++i) { dst[i] = std::complex<float>(0.25f, -0.25f); }
        return n;
    }
    std::atomic<bool> dies{false};
};

struct Direct {
    Engine eng;
    std::unique_ptr<testing::Session> local;
    explicit Direct(const std::string& recordDir = std::string()) {
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        local = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kGrants);
        Access::setRecordDir(eng, recordDir.empty() ? (g_scratch / "takes").string() : recordDir);
    }
    std::string ended() { passes(eng, 3); return fact(*local, "recorder.ended"); }
    std::string notice() { passes(eng, 3); return fact(*local, "status.recordNotice"); }
    bool flag(std::uint32_t f) { return (local->state().flags & f) != 0u; }
};

bool openFakeRadioRunning(Direct& d) {
    Access::installFakeRadio();
    if (pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_SCAN_DEVICES)).status() != FOXAPI_OK) { return false; }
    const bool listed = passUntil(d.eng, [&] {
        FoxListItem it{};
        it.structSize = sizeof(it);
        const int32_t n = api()->read_list(d.local->raw(), FOXAPI_LIST_DEVICES, 0, nullptr);
        for (int32_t i = 0; i < n; ++i) {
            api()->read_list(d.local->raw(), FOXAPI_LIST_DEVICES, static_cast<std::uint32_t>(i), &it);
            if (std::string(it.detail) == engine_api_test::kFakeRadioId) { return true; }
        }
        return false;
    });
    if (!listed) { return false; }
    if (pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, engine_api_test::kFakeRadioId)).status() != FOXAPI_OK) { return false; }
    if (!passUntil(d.eng, [&] { return d.flag(FOXAPI_RX_DEVICE_OPEN) && !d.flag(FOXAPI_RX_DEVICE_OPENING); })) { return false; }
    if (pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_RUN, 0, 1)).status() != FOXAPI_OK) { return false; }
    return passUntil(d.eng, [&] { return d.flag(FOXAPI_RX_RUNNING); });
}

bool startTake(Direct& d, bool iq, std::uint32_t radio = 1, bool waitForIt = true) {
    const std::uint32_t op = iq ? FOXAPI_OP_RECORD_IQ : FOXAPI_OP_RECORD_AUDIO;
    const std::uint32_t flag = iq ? FOXAPI_RX_RECORDING_IQ : FOXAPI_RX_RECORDING_AUDIO;
    if (pumped(d.eng, *d.local, toRadio(testing::cmd(op, 0, 1), radio)).status() != FOXAPI_OK) { return false; }
    return radio != 1 || !waitForIt || passUntil(d.eng, [&] { return d.flag(flag); });
}

// The fixture of D, E: the engine's own pipeline on a source of the test's, running, no radio.
struct Fed {
    Direct d;
    FeedSource* src = nullptr;
    Fed() {
        auto owned = std::make_unique<FeedSource>();
        src = owned.get();
        Access::pipeline(d.eng).setSource(std::move(owned));
        Access::pipeline(d.eng).start();
        passes(d.eng, 3);
    }
    ~Fed() { Access::pipeline(d.eng).stop(); }
};

void testASourceTheUserChose() {
    std::printf("A: a source the person chose\n");
    Direct d;
    CHECK(openFakeRadioRunning(d));
    CHECK(startTake(d, true));
    CHECK_EQ(d.ended(), std::string(""));                                       // a start and a running take are not an ending
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0, 0, "siggen")).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return !d.flag(FOXAPI_RX_RECORDING_IQ); }));
    CHECK_EQ(d.ended(), std::string("1 source iq 1 -"));
    CHECK(d.notice().find("ended because the source changed") != std::string::npos);   // the Recorder section's line, as before
    CHECK(!re::tellsTheUser(re::parseFact(d.ended()).event.cause));              // and no notice for it
    Access::removeFakeRadio();
}

void testBTheRateChanged() {
    std::printf("B: a sample-rate change\n");
    Direct d;
    CHECK(openFakeRadioRunning(d));
    CHECK(startTake(d, true));
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_SET_SAMPLE_RATE, 1024000.0)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return !d.flag(FOXAPI_RX_RECORDING_IQ); }));
    CHECK_EQ(d.ended(), std::string("1 rate iq 1 -"));
    CHECK(d.notice().find("ended because the sample rate changed") != std::string::npos);   // it used to say nothing at all
    CHECK(re::tellsTheUser(re::parseFact(d.ended()).event.cause));
    // nothing more is said by a second look, and a rate change with no take running says nothing
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_SET_SAMPLE_RATE, 2400000.0)).status(), FOXAPI_OK);
    CHECK_EQ(d.ended(), std::string("1 rate iq 1 -"));
    CHECK_EQ(Access::endingSeq(d.eng), std::uint64_t{1});
    Access::removeFakeRadio();
}

void testCAPatchTookTheRadio() {
    std::printf("C: a patch took the radio\n");
    Direct d;
    CHECK(openFakeRadioRunning(d));
    CHECK(startTake(d, true));
    CHECK(startTake(d, false));
    CHECK(d.flag(FOXAPI_RX_RECORDING_IQ) && d.flag(FOXAPI_RX_RECORDING_AUDIO));
    const std::string key = pc::makeDeviceKey(engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    Access::addRadioPart(d.eng, key);
    passes(d.eng, 3);
    // the owner's case: the patch starts while the receiver sits on the radio; the pass's loan hands the radio to the patch and puts the receiver on the generator
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_PATCH_RUN, 0, 1)).status(), FOXAPI_OK);
    CHECK(passUntil(d.eng, [&] { return !d.flag(FOXAPI_RX_RECORDING_IQ); }, 15000));
    const std::string e = d.ended();
    std::printf("   ledger after the patch start: '%s'\n", e.c_str());
    CHECK_EQ(e, std::string("1 patch iq 1 a"));                                // the I/Q take ended, and the audio take is said to go on
    CHECK(d.flag(FOXAPI_RX_RECORDING_AUDIO));                                  // ...and it did (the rule engine.hpp keeps: an audio take is not ended by a source change)
    CHECK(re::tellsTheUser(re::parseFact(e).event.cause));
    CHECK(re::sentence(re::parseFact(e).event).find("still running") != std::string::npos);
    Access::removeFakeRadio();
}

void testDARadioFault() {
    std::printf("D: a radio fault\n");
    Fed f;
    CHECK(startTake(f.d, true));
    CHECK(startTake(f.d, false));
    CHECK(f.d.flag(FOXAPI_RX_RECORDING_IQ) && f.d.flag(FOXAPI_RX_RECORDING_AUDIO));
    f.src->dies.store(true);
    CHECK(passUntil(f.d.eng, [&] { return !f.d.flag(FOXAPI_RX_RECORDING_IQ) && !f.d.flag(FOXAPI_RX_RECORDING_AUDIO); }));
    CHECK_EQ(f.d.ended(), std::string("1 fault iqaudio 1 -"));
    passes(f.d.eng, 3);
    CHECK(fact(*f.d.local, "status.recordError").find("ended because the receiver stopped on a fault") != std::string::npos);   // the red line (the FAIL lamp) as it always was
    CHECK(re::tellsTheUser(re::parseFact(f.d.ended()).event.cause));
    // the same fault is not said a second time by the pass that sees the latch again
    passes(f.d.eng, 20);
    CHECK_EQ(Access::endingSeq(f.d.eng), std::uint64_t{1});
}

void testEThe4GBCeilingAndTheDisk() {
    std::printf("E: the 4 GB ceiling, and the disk refusing a write\n");
    {   // the ceiling, lowered to a few bytes: the take ends itself on the DSP thread; the pass notices on the edge
        Fed f;
        Access::iqRecorder(f.d.eng).setMaxDataBytesForTest(2048);
        CHECK(startTake(f.d, true, 1, false));   // (the take ends itself within a few blocks: its flag may be up for less than a pass)
        CHECK(passUntil(f.d.eng, [&] { return Access::iqRecorder(f.d.eng).sizeLimitReached(); }));
        CHECK_EQ(f.d.ended(), std::string("1 size iq 1 -"));
        passes(f.d.eng, 30);
        CHECK_EQ(Access::endingSeq(f.d.eng), std::uint64_t{1});                // once, on its edge: not a refused write, not again
        CHECK(re::sentence(re::parseFact(f.d.ended()).event).find("4 GB limit") != std::string::npos);
    }
    {   // a take whose file the disk refuses: the file opens, then is read-only, so the first block's write is short
        Fed f;
        cascade::core::Recorder& rec = Access::iqRecorder(f.d.eng);
        const cascade::core::Recorder::Opener real = [](const cascade::core::Recorder::OpenRequest& req, cascade::core::Recorder::OpenedFile& out, std::string& err) {
            if (!cascade::core::Recorder::openFile(req, out, err)) { return false; }
            out.file.reset();                                                 // close what the production opener made...
            out.file = cascade::core::Recorder::FilePtr(std::fopen(out.path.c_str(), "rb"), &cascade::core::Recorder::closeFile);   // ...and hold the same file read-only: every write is refused
            return out.file != nullptr;
        };
        rec.bindOpener(real);
        CHECK(startTake(f.d, true));
        CHECK(passUntil(f.d.eng, [&] { return rec.writeFailed(); }));
        CHECK(f.d.flag(FOXAPI_RX_RECORDING_IQ));                              // a stall, not an end: the take is still open
        CHECK_EQ(f.d.ended(), std::string("1 disk iq 1 -"));
        passes(f.d.eng, 30);
        CHECK_EQ(Access::endingSeq(f.d.eng), std::uint64_t{1});                // once
        CHECK(re::sentence(re::parseFact(f.d.ended()).event).find("nothing more is being kept") != std::string::npos);
        // the person stops it: no new event (their Stop is not an ending the program imposes)
        CHECK_EQ(pumped(f.d.eng, *f.d.local, testing::cmd(FOXAPI_OP_RECORD_IQ, 0, 0)).status(), FOXAPI_OK);
        passes(f.d.eng, 20);
        CHECK_EQ(Access::endingSeq(f.d.eng), std::uint64_t{1});
    }
}

void testFARadioRemoved() {
    std::printf("F: a radio removed while it records\n");
    Direct d;
    CHECK(openFakeRadioRunning(d));
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_RADIO_ADD, 0, 2, "generator")).status(), FOXAPI_OK);   // radio 2: a test radio on the generator
    CHECK(passUntil(d.eng, [&] { return fact(*d.local, "radio.count") == "2"; }));
    CHECK_EQ(pumped(d.eng, *d.local, toRadio(testing::cmd(FOXAPI_OP_RUN, 0, 1), 2)).status(), FOXAPI_OK);
    passes(d.eng, 20);
    CHECK_EQ(pumped(d.eng, *d.local, toRadio(testing::cmd(FOXAPI_OP_RECORD_IQ, 0, 1), 2)).status(), FOXAPI_OK);
    (void)passUntil(d.eng, [] { return false; }, 1500);   // the take's file opens on a worker: give it its moment (the removal's event below is the proof a take was running)
    CHECK_EQ(pumped(d.eng, *d.local, testing::cmd(FOXAPI_OP_RADIO_REMOVE, 0, 2)).status(), FOXAPI_OK);
    passes(d.eng, 10);
    const std::string e = d.ended();
    std::printf("   ledger after the removal: '%s'\n", e.c_str());
    CHECK_EQ(e, std::string("1 removed iq 2 -"));                              // radio 2, kept after the radio (and its Receiver) is gone
    CHECK(!re::tellsTheUser(re::parseFact(e).event.cause));                    // the person's own command: the Recorder section's line only
    Access::removeFakeRadio();
}

void testGAnotherSessionsStop() {
    std::printf("G: another session's Stop of a take the person started\n");
    Fed f;
    testing::Session remote(api(), f.d.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kGrants, "s3cret");
    CHECK(remote.ok());
    CHECK(startTake(f.d, true));
    // the person's own Stop (a LOCAL session): nothing is said
    CHECK_EQ(pumped(f.d.eng, *f.d.local, testing::cmd(FOXAPI_OP_RECORD_IQ, 0, 0)).status(), FOXAPI_OK);
    CHECK(passUntil(f.d.eng, [&] { return !f.d.flag(FOXAPI_RX_RECORDING_IQ); }));
    passes(f.d.eng, 5);
    CHECK_EQ(f.d.ended(), std::string(""));
    CHECK_EQ(Access::endingSeq(f.d.eng), std::uint64_t{0});
    // a REMOTE session's Stop of a take the person started: said
    CHECK(startTake(f.d, true));
    CHECK_EQ(pumped(f.d.eng, remote, testing::cmd(FOXAPI_OP_RECORD_IQ, 0, 0)).status(), FOXAPI_OK);
    CHECK(passUntil(f.d.eng, [&] { return !f.d.flag(FOXAPI_RX_RECORDING_IQ); }));
    CHECK_EQ(f.d.ended(), std::string("1 remote iq 1 -"));
    CHECK(re::tellsTheUser(re::parseFact(f.d.ended()).event.cause));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    isolate();
    testASourceTheUserChose();
    testBTheRateChanged();
    testCAPatchTookTheRadio();
    testDARadioFault();
    testEThe4GBCeilingAndTheDisk();
    testFARadioRemoved();
    testGAnotherSessionsStop();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_recend");
}
