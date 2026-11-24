// test_radio_reports_patch.cpp - EVERY RADIO OPEN TELLS ITS WHOLE STORY, PART 1 (design 55 rows 1.1 and 1.2, 0.99.115): a patch Radio part reports like a receiver, and every
// open that began ends with a result. Through the REAL engine and its own passes, on the engine-API fake radio (no USB, no driver), with the reporter writing to a scratch folder:
// the journal is read back from the queue files, in the order the events were written.
//
//   1.1  a patch part that opens: radio_open start, radio_open ok, radio_settings (why open), a radio_stream window, radio_close - all trigger `patch-radio`
//        a patch part that fails: radio_open start, then radio_fail; no ok, no close
//        stop the patch twice, quit with a patch radio open, hand the radio from a patch part to a receiver: ONE close per open, no stream after a close
//        Usage reporting OFF: none of the journal events is queued; the failure still is
//   1.2  `radio_close` carrying `ended`: `node-changed` (a part changed, switched off, or its patch stopped while the worker opened), and the receiver's `superseded` (set aside by a
//        newer open), `quit` (in flight at quit, staged or not) and `slot-removed` (its slot removed); `cancelled` (rtl_tcp) is in tests/test_radio_reports_engine.cpp, which has the
//        stand-in server. A patch part whose radio another holder has is told by its `radio_fail` (class busy) ALONE, after ten seconds, only with Usage reporting ON, and never
//        for the radio LIMIT. Each: exactly ONE result for the start.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/patch_devices.hpp"
#include "core/patch_graph.hpp"
#include "core/radio_report.hpp"
#include "core/radio_reporter.hpp"
#include "engine/engine.hpp"
#include "engine_api_fake_radio.hpp"
#include "test_check.hpp"

#ifndef CASCADE_SOURCE_ROOT
#error "CASCADE_SOURCE_ROOT is defined by tests/CMakeLists.txt"
#endif
#ifndef CASCADE_NODE_PATH
#define CASCADE_NODE_PATH ""
#endif

namespace fs = std::filesystem;
namespace pc = cascade::core::patch;
namespace rr = cascade::core::radioreport;
using nlohmann::json;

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
    static std::uint32_t addPart(Engine& e, const std::string& device, bool on) {
        const pc::NodeId id = e.patchGraph_.addNode(pc::NodeKind::Radio, "Radio");
        pc::Node* n = e.patchGraph_.mutableNode(id);
        n->device = device;
        n->on = on;
        return id;
    }
    static void setPartOn(Engine& e, std::uint32_t id, bool on) {
        if (pc::Node* n = e.patchGraph_.mutableNode(id)) { n->on = on; }
    }
    static void setPartDevice(Engine& e, std::uint32_t id, const std::string& device) {
        if (pc::Node* n = e.patchGraph_.mutableNode(id)) { n->device = device; }
    }
    static void setPatchRunning(Engine& e, bool on) { e.patchRunning_ = on; }
    static std::size_t patchRadiosOpen(const Engine& e) { return e.patchRadios_.size(); }
    static std::size_t patchOpensPending(const Engine& e) { return e.patchRadioPending_.size(); }
    static void stopAll(Engine& e, bool restoreMain) { e.patchStopAll(restoreMain); }
    static bool receiverHasDevice(const Engine& e, std::size_t slot) { return e.receivers_[slot] != nullptr && e.receivers_[slot]->device_ != nullptr; }
    static void launchOpen(Engine& e, const std::string& kind, const std::string& args) {
        cascade::engine::DeviceOpenResult r;
        r.kind = kind;
        r.args = args;
        e.launchDeviceOpen(std::move(r), "test radio");
    }
    static void selectGenerator(Engine& e) { e.selectSource(0); }
    // The engine's clock moved on, as if the session were this many seconds older (a stream window is a minute long).
    static void ageClock(Engine& e, int seconds) { e.clockOrigin_ -= std::chrono::seconds(seconds); }
    static void quit(Engine& e) { e.radioReportsQuit(); }
    static void setPageOpen(Engine& e, bool open) { e.patchPageOpen_ = open; }
    // What the ledger refused for the parts: all of them, and the ones another holder has (a refusal for the radio LIMIT is the difference).
    static std::size_t ledgerRefusals(const Engine& e) { return e.patchLedgerRefusal_.size(); }
    static std::size_t ledgerHeld(const Engine& e) {
        std::size_t n = 0;
        for (const auto& r : e.patchLedgerRefusal_) { if (r.second.rfind("in use by", 0) == 0) { ++n; } }   // (the limit's sentence does not begin so)
        return n;
    }
    static std::uint64_t openFailures(const Engine& e) { return e.radioOpenFailures_; }
    // A second receiver slot (a test radio on the generator), an open launched on it, and its removal (RADIO_REMOVE's own call).
    static bool addSecondRadio(Engine& e, int number = 2) { return e.applyCommand(cascade::core::cmd::makeInt(FOXAPI_OP_RADIO_ADD, number, 0)).status == FOXAPI_OK; }
    static void launchOpenOnSlot(Engine& e, std::size_t slot, const std::string& kind, const std::string& args) {
        Engine::RadioWork work(e, slot);
        cascade::engine::DeviceOpenResult r;
        r.kind = kind;
        r.args = args;
        e.launchDeviceOpen(std::move(r), "test radio");
    }
    static void removeSlot(Engine& e, std::size_t slot) { e.removeReceiverSlot(slot); }
    static bool slotOpenPending(const Engine& e, std::size_t slot) { return e.receivers_[slot] != nullptr && e.receivers_[slot]->deviceOpenPending_; }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;

namespace {

const char* const kInstallId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

fs::path g_scratch;

void isolate() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    g_scratch = fs::temp_directory_path() / ("foxsdr_radio_reports_patch_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    const std::string s = g_scratch.string();
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, s); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
}

// The reporter, pointed at a scratch folder: nothing is sent anywhere; the queue is what the tests read.
struct Rig {
    fs::path dir;
    explicit Rig(const char* tag) {
        dir = fs::temp_directory_path() / (std::string("rrp-") + tag + "-" + rr::randomHex(8));
        fs::create_directories(dir);
    }
    ~Rig() {
        rr::global().configure(rr::Reporter::Options{});   // the process-wide reporter must not outlive the folder
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    void start(bool usageOn = true) {
        rr::Reporter::Options o;
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = false;   // the queue is what is read; nothing is posted
        if (usageOn) { o.identity.installId = kInstallId; }
        o.identity.version = "0.99.115";
        o.identity.os = "Windows 10.0.22631";
        o.identity.arch = "x64";
        o.identity.channel = "installer";
        o.identity.updateChannel = "stable";
        o.identity.launches = 4;
        rr::global().configure(o);
    }
    std::string qdir() const { return (dir / "radio-reports").string(); }
};

// Every message in the queue: the failures (their own files), then the journal in the order it was written.
std::vector<json> queued(const std::string& dir) {
    std::vector<json> out;
    std::error_code ec;
    std::vector<fs::path> files;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) { files.push_back(it->path()); }
    std::sort(files.begin(), files.end());
    for (const fs::path& f : files) {
        const std::string name = f.filename().string();
        std::ifstream in(f, std::ios::binary);
        if (name.rfind("fail-", 0) == 0 && f.extension() == ".json") {
            const json w = json::parse(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), nullptr, false);
            if (w.is_object() && w.contains("msg")) { out.push_back(w["msg"]); }
        } else if (name.rfind("journal-", 0) == 0 && f.extension() == ".jsonl") {
            std::string line;
            bool first = true;
            while (std::getline(in, line)) {
                if (first) { first = false; continue; }
                const json m = json::parse(line, nullptr, false);
                if (m.is_object()) { out.push_back(m); }
            }
        }
    }
    return out;
}

std::vector<json> ofKind(const std::vector<json>& all, const char* kind) {
    std::vector<json> out;
    for (const json& m : all) {
        if (m.value("kind", std::string()) == kind) { out.push_back(m); }
    }
    return out;
}

bool keyEndsWith(const json& m, const std::string& serial) {
    const std::string k = m.value("radioKey", std::string());
    return k.size() >= serial.size() && k.compare(k.size() - serial.size(), serial.size(), serial) == 0;
}

// THE STORY OF ONE RADIO (its serial's last digits), as words in the order written: "open:start", "open:ok", "settings", "stream", "close:<cause>" or "close:<cause>/<ended>".
std::vector<std::string> story(const std::vector<json>& q, const std::string& serial) {
    std::vector<std::string> out;
    for (const json& m : q) {
        if (!keyEndsWith(m, serial)) { continue; }
        const std::string kind = m.value("kind", std::string());
        const json& b = m["body"];
        if (kind == "radio_open") {
            out.push_back("open:" + b.value("phase", std::string()));
        } else if (kind == "radio_settings") {
            // (a setting the driver refused while the radio opened - the fake coerces a rate - is a held refusal released at registration: row 1.3's business, not the open's story)
            if (!b.contains("refused")) { out.push_back("settings"); }
        } else if (kind == "radio_stream") {
            out.push_back("stream");
        } else if (kind == "radio_close") {
            std::string w = "close:" + b.value("cause", std::string());
            if (b.contains("ended")) { w += "/" + b["ended"].get<std::string>(); }
            out.push_back(w);
        }
    }
    return out;
}

std::size_t countOf(const std::vector<std::string>& s, const std::string& word) { return static_cast<std::size_t>(std::count(s.begin(), s.end(), word)); }

std::string join(const std::vector<std::string>& s) {
    std::string out;
    for (const std::string& w : s) { out += (out.empty() ? "" : " ") + w; }
    return out;
}

// A radio's start has ONE result: an ok, a failure, or a close that says `ended`. (A close of a radio that was open is that radio's own ending, not a result of the start.)
std::size_t resultsOfStarts(const std::vector<json>& q, const std::string& serial) {
    std::size_t n = 0;
    for (const json& m : q) {
        if (!keyEndsWith(m, serial)) { continue; }
        const std::string kind = m.value("kind", std::string());
        if (kind == "radio_open" && m["body"].value("phase", std::string()) == "ok") { ++n; }
        if (kind == "radio_fail") { ++n; }
        if (kind == "radio_close" && m["body"].contains("ended")) { ++n; }
    }
    return n;
}

std::size_t startsOf(const std::vector<json>& q, const std::string& serial) {
    std::size_t n = 0;
    for (const json& m : q) {
        if (keyEndsWith(m, serial) && m.value("kind", std::string()) == "radio_open" && m["body"].value("phase", std::string()) == "start") { ++n; }
    }
    return n;
}

const std::string kKey1 = pc::makeDeviceKey(engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);   // serial 00000001
const std::string kKey3 = pc::makeDeviceKey(engine_api_test::kFakeRadioDriver, "serial=00000003");
const std::string kKeyFail = pc::makeDeviceKey(engine_api_test::kFakeRadioDriver, "serial=00000009,ERRTEXT");

// A fresh engine on the fake radio, the reporter pointed at the rig AFTER the engine started (the engine configures it too).
struct World {
    Rig rig;
    std::unique_ptr<Engine> eng;
    explicit World(const char* tag, bool usageOn = true) : rig(tag) {
        engine_api_test::resetFakeRadioCounters();
        engine_api_test::fakeRadioOpenError() = "the radio is held by another program (the device is busy)";
        Access::installFakeRadio();
        eng = std::make_unique<Engine>();
        eng->initialise();
        eng->controlPass();
        rig.start(usageOn);
    }
    ~World() { eng.reset(); }
    void passes(int n) { for (int i = 0; i < n; ++i) { eng->controlPass(); } }
    template <class F>
    bool passUntil(F done, int timeoutMs = 8000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < end) {
            eng->controlPass();
            if (done()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return false;
    }
    bool openPart(const std::string& key, std::uint32_t& id) {
        id = Access::addPart(*eng, key, true);
        Access::setPatchRunning(*eng, true);
        return passUntil([&] { return Access::patchRadiosOpen(*eng) >= 1u; });
    }
    std::vector<json> q() { return queued(rig.qdir()); }
};

void expectStory(const std::vector<std::string>& got, const std::string& want, int line) {
    ++g_checksRun;
    if (join(got) != want) {
        ++g_checksFailed;
        std::printf("FAIL %s:%d  the story is\n    [%s]\n  wanted\n    [%s]\n", __FILE__, line, join(got).c_str(), want.c_str());
    }
}
#define EXPECT_STORY(got, want) expectStory((got), (want), __LINE__)

std::vector<json> g_everything;   // every message any test made, for the Worker's own validator at the end
void keep(const std::vector<json>& m) { g_everything.insert(g_everything.end(), m.begin(), m.end()); }

// ---- 1.1 ------------------------------------------------------------------------------------------------------------------------------------------

void testAPatchPartThatOpensTellsItsStory() {
    std::printf("  a patch Radio part that opens: start, ok, settings, a stream window, close - trigger patch-radio\n");
    World w("opens");
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));   // the reader has taken samples
    w.passes(3);
    Access::ageClock(*w.eng, 70);   // a minute and a bit: the stream window is due
    w.passes(2);
    Access::setPatchRunning(*w.eng, false);
    w.passes(4);
    const std::vector<json> q = w.q();
    const std::vector<std::string> st = story(q, "00000001");
    EXPECT_STORY(st, "open:start open:ok settings stream close:user");
    for (const json& m : q) {
        const std::string kind = m.value("kind", std::string());
        if (kind == "radio_open") { CHECK(m["body"]["trigger"] == "patch-radio"); }
        if (kind == "radio_open" && m["body"]["phase"] == "ok") {
            CHECK(m["body"].contains("openMs") && m["body"]["openMs"].get<long long>() >= 0);
            CHECK(m["body"].contains("sampleRateSps"));
        }
        if (kind == "radio_settings" && !m["body"].contains("refused")) { CHECK(m["body"]["why"] == "open" && m["body"].contains("sampleRateSps")); }
        if (kind == "radio_stream") {
            CHECK(m["body"]["samplesPerSec"].get<long long>() > 0);
            CHECK(m["body"]["windowSec"].get<long long>() >= 60);
            CHECK(m["body"]["drops"] == 0);
        }
    }
    CHECK(ofKind(q, "radio_fail").empty());
    keep(q);
}

void testAPatchPartThatFails() {
    std::printf("  a patch Radio part that fails to open: start, then radio_fail; no ok, no close\n");
    World w("fails");
    const std::uint32_t part = Access::addPart(*w.eng, kKeyFail, true);
    (void)part;
    Access::setPatchRunning(*w.eng, true);
    CHECK(w.passUntil([&] { return !ofKind(w.q(), "radio_fail").empty(); }));
    w.passes(3);
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000009"), "open:start");
    const std::vector<json> fails = ofKind(q, "radio_fail");
    CHECK(fails.size() == 1);
    if (!fails.empty()) {
        CHECK(fails[0]["body"]["trigger"] == "patch-radio");
        CHECK(fails[0]["body"]["reasonClass"] == "busy");
    }
    CHECK(resultsOfStarts(q, "00000009") == startsOf(q, "00000009"));
    keep(q);
}

void testStopTheJournalTwiceAndAgain() {
    std::printf("  stop the patch twice: one close; run it again: a second open and a second close\n");
    World w("twice");
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    w.passes(2);
    Access::setPatchRunning(*w.eng, false);
    Access::stopAll(*w.eng, true);
    Access::stopAll(*w.eng, true);
    w.passes(3);
    EXPECT_STORY(story(w.q(), "00000001"), "open:start open:ok settings close:user");
    Access::setPatchRunning(*w.eng, true);
    CHECK(w.passUntil([&] { return Access::patchRadiosOpen(*w.eng) == 1u; }));
    w.passes(2);
    Access::setPatchRunning(*w.eng, false);
    w.passes(3);
    Access::stopAll(*w.eng, true);
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start open:ok settings close:user open:start open:ok settings close:user");
    keep(q);
}

void testQuitWithAPatchRadioOpen() {
    std::printf("  quit with a patch radio open: one close, for quit; the teardown adds none\n");
    World w("quit");
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    w.passes(2);
    Access::quit(*w.eng);
    EXPECT_STORY(story(w.q(), "00000001"), "open:start open:ok settings close:quit");
    w.eng.reset();   // the teardown stops the patch (patchStopAll(false))
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start open:ok settings close:quit");
    keep(q);
}

void testTheRadioHandedFromAPatchPartToAReceiver() {
    std::printf("  the same radio from a patch part to a receiver: one close per open, no stream after a close\n");
    World w("handoff");
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    w.passes(2);
    Access::setPatchRunning(*w.eng, false);
    w.passes(4);
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    CHECK(w.passUntil([&] { return Access::receiverHasDevice(*w.eng, 0); }));
    w.passes(2);
    Access::selectGenerator(*w.eng);
    w.passes(3);
    Access::ageClock(*w.eng, 200);
    w.passes(3);
    const std::vector<json> q = w.q();
    const std::vector<std::string> st = story(q, "00000001");
    EXPECT_STORY(st, "open:start open:ok settings close:user open:start open:ok settings close:user");
    keep(q);
}

void testUsageOffQueuesNoJournalButTheFailureStays() {
    std::printf("  Usage reporting OFF: nothing this lane added is queued or counted (no journal event, no ledger report); the open's own failure still is\n");
    World w("off", /*usageOn=*/false);
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    w.passes(2);
    const std::uint32_t twin = Access::addPart(*w.eng, kKey1, true);   // the ledger refuses the second part for the same radio
    (void)twin;
    const std::uint32_t bad = Access::addPart(*w.eng, kKeyFail, true);
    (void)bad;
    CHECK(w.passUntil([&] { return !ofKind(w.q(), "radio_fail").empty(); }));
    w.passes(3);
    CHECK(Access::ledgerHeld(*w.eng) == 1u);   // the refusal is there...
    const std::uint64_t failuresBefore = Access::openFailures(*w.eng);
    Access::ageClock(*w.eng, 20);   // ...and has stood far longer than the time it takes to be told
    w.passes(8);
    CHECK(Access::openFailures(*w.eng) == failuresBefore);   // ...and raised no failure count
    Access::setPatchRunning(*w.eng, false);
    w.passes(4);
    const std::vector<json> q = w.q();
    for (const char* kind : {"radio_open", "radio_settings", "radio_stream", "radio_close"}) { CHECK(ofKind(q, kind).empty()); }
    const std::vector<json> fails = ofKind(q, "radio_fail");
    CHECK(fails.size() == 1);   // the part that would not open: the failure that is sent with Usage OFF; the ledger's refusal is NOT sent
    for (const json& f : fails) {
        CHECK(f["body"]["trigger"] == "patch-radio");
        CHECK(keyEndsWith(f, "00000009"));
    }
    CHECK(Access::openFailures(*w.eng) == 1u);
}

// ---- 1.2 ------------------------------------------------------------------------------------------------------------------------------------------

void testNodeChangedWhileTheWorkerOpened() {
    std::printf("  ended=node-changed: the part is changed to another radio while the worker opens (one result per start)\n");
    {
        World w("nc1");
        engine_api_test::fakeRadioOpenDelayMs() = 700;
        const std::uint32_t part = Access::addPart(*w.eng, kKey1, true);
        Access::setPatchRunning(*w.eng, true);
        CHECK(w.passUntil([&] { return Access::patchOpensPending(*w.eng) == 1u; }, 3000));
        Access::setPartDevice(*w.eng, part, kKey3);
        CHECK(w.passUntil([&] { return countOf(story(w.q(), "00000001"), "close:switch-radio/node-changed") == 1u; }));
        CHECK(w.passUntil([&] { return Access::patchRadiosOpen(*w.eng) == 1u; }));   // the part's new radio opens in the end
        w.passes(3);
        engine_api_test::fakeRadioOpenDelayMs() = 0;
        const std::vector<json> q = w.q();
        EXPECT_STORY(story(q, "00000001"), "open:start close:switch-radio/node-changed");
        EXPECT_STORY(story(q, "00000003"), "open:start open:ok settings");
        CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
        CHECK(resultsOfStarts(q, "00000003") == startsOf(q, "00000003"));
        keep(q);
    }
    {
        std::printf("  ended=node-changed: the part is switched off while the worker opens\n");
        World w("nc2");
        engine_api_test::fakeRadioOpenDelayMs() = 700;
        const std::uint32_t part = Access::addPart(*w.eng, kKey1, true);
        Access::setPatchRunning(*w.eng, true);
        CHECK(w.passUntil([&] { return Access::patchOpensPending(*w.eng) == 1u; }, 3000));
        Access::setPartOn(*w.eng, part, false);
        CHECK(w.passUntil([&] { return countOf(story(w.q(), "00000001"), "close:user/node-changed") == 1u; }));
        w.passes(3);
        engine_api_test::fakeRadioOpenDelayMs() = 0;
        const std::vector<json> q = w.q();
        EXPECT_STORY(story(q, "00000001"), "open:start close:user/node-changed");
        CHECK(Access::patchRadiosOpen(*w.eng) == 0u);
        CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
        keep(q);
    }
    {
        std::printf("  ended=node-changed: the patch is stopped while the worker opens\n");
        World w("nc3");
        engine_api_test::fakeRadioOpenDelayMs() = 700;
        (void)Access::addPart(*w.eng, kKey1, true);
        Access::setPatchRunning(*w.eng, true);
        CHECK(w.passUntil([&] { return Access::patchOpensPending(*w.eng) == 1u; }, 3000));
        Access::setPatchRunning(*w.eng, false);
        w.passes(4);
        // the detached open returns and drops what it opened: no second result for the start
        CHECK(w.passUntil([&] { return engine_api_test::fakeRadioOpens().load() == 1 && engine_api_test::fakeRadioLive().load() == 0; }, 6000));
        w.passes(3);
        engine_api_test::fakeRadioOpenDelayMs() = 0;
        const std::vector<json> q = w.q();
        EXPECT_STORY(story(q, "00000001"), "open:start close:user/node-changed");
        CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
        keep(q);
    }
}

void testLedgerRefused() {
    std::printf("  a second part for a radio another part holds: a start and ONE result, the radio_fail of class busy; once\n");
    World w("ledger");
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));   // the first part opens the radio
    const std::uint32_t twin = Access::addPart(*w.eng, kKey1, true);   // the second names the same radio: refused
    (void)twin;
    w.passes(4);
    CHECK(ofKind(w.q(), "radio_fail").empty());   // refused for a moment: not told yet (a part that only waits is no failure)
    Access::ageClock(*w.eng, 20);   // the refusal has stood
    CHECK(w.passUntil([&] { return !ofKind(w.q(), "radio_fail").empty(); }));
    w.passes(8);   // the refusal stands for many passes and is told once
    const std::vector<json> q = w.q();
    const std::vector<std::string> st = story(q, "00000001");
    // two starts (one for each part); the open part's ok and settings; the refused part's start has the radio_fail as its one result and no close of its own
    CHECK(countOf(st, "open:start") == 2);
    CHECK(countOf(st, "open:ok") == 1);
    for (const std::string& word : st) { CHECK(word.find("ledger-refused") == std::string::npos); }
    CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
    const std::vector<json> fails = ofKind(q, "radio_fail");
    CHECK(fails.size() == 1);
    if (!fails.empty()) {
        CHECK(fails[0]["body"]["reasonClass"] == "busy");
        CHECK(fails[0]["body"]["trigger"] == "patch-radio");
    }
    keep(q);
}

// THE LIMIT IS NOT A FAILURE OF THE RADIO: a part that names a FREE radio and is refused only because the limit of open radios is reached writes no radio event, however long it stands.
void testLedgerLimitRefusalIsNoFailure() {
    std::printf("  the radio limit refuses a part naming a free radio: no radio_fail and no failure count, however long it stands\n");
    World w("limit");
    // eight radios open in total is the limit: the first radio and seven test radios on the generator fill it, and a patch part naming a FREE radio is then refused for the limit alone
    for (int number = 2; number <= 8; ++number) { CHECK(Access::addSecondRadio(*w.eng, number)); }
    (void)Access::addPart(*w.eng, kKey1, true);
    Access::setPatchRunning(*w.eng, true);
    CHECK(w.passUntil([&] { return Access::ledgerRefusals(*w.eng) >= 1u; }, 15000));
    w.passes(4);
    CHECK(Access::ledgerRefusals(*w.eng) >= 1u);   // a part is refused...
    CHECK(Access::ledgerHeld(*w.eng) == 0u);       // ...for the limit: no other holder has its radio
    CHECK(Access::patchRadiosOpen(*w.eng) == 0u);
    Access::ageClock(*w.eng, 30);
    w.passes(10);
    const std::vector<json> q = w.q();
    CHECK(ofKind(q, "radio_fail").empty());
    CHECK(Access::openFailures(*w.eng) == 0u);
    // every start of the story belongs to a radio that opened: no start without an ok
    std::size_t starts = 0, oks = 0;
    for (const json& m : ofKind(q, "radio_open")) { (m["body"]["phase"] == "start" ? starts : oks) += 1; }
    CHECK(starts == oks);
    keep(q);
}

// THE TEN SECONDS: a refusal that clears at 9 s writes nothing; one that stands 11 s is one report; leaving the patch view starts the count afresh.
void testLedgerRefusalEdges() {
    {
        std::printf("  a refusal that clears at 9 s writes nothing; the same refusal again is judged afresh\n");
        World w("edge9");
        std::uint32_t part = 0;
        CHECK(w.openPart(kKey1, part));
        const std::uint32_t twin = Access::addPart(*w.eng, kKey1, true);
        w.passes(3);
        Access::ageClock(*w.eng, 9);
        w.passes(3);
        Access::setPartOn(*w.eng, twin, false);   // the refusal clears
        w.passes(3);
        Access::ageClock(*w.eng, 30);
        w.passes(3);
        Access::setPartOn(*w.eng, twin, true);    // ...and comes back: a new refusal, its own ten seconds
        w.passes(4);
        const std::vector<json> q = w.q();
        CHECK(ofKind(q, "radio_fail").empty());
        CHECK(countOf(story(q, "00000001"), "open:start") == 1 && countOf(story(q, "00000001"), "open:ok") == 1);   // only the first part's open: the refused part wrote nothing
        CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
        keep(q);
    }
    {
        std::printf("  a refusal that stands 11 s is one report (start, radio_fail class busy), and not another\n");
        World w("edge11");
        std::uint32_t part = 0;
        CHECK(w.openPart(kKey1, part));
        (void)Access::addPart(*w.eng, kKey1, true);
        w.passes(3);
        Access::ageClock(*w.eng, 11);
        CHECK(w.passUntil([&] { return !ofKind(w.q(), "radio_fail").empty(); }));
        w.passes(10);
        const std::vector<json> q = w.q();
        CHECK(ofKind(q, "radio_fail").size() == 1);
        CHECK(countOf(story(q, "00000001"), "open:start") == 2);
        CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
        keep(q);
    }
    {
        std::printf("  the patch view left at 3 s and come back to: no instant report, and a standing refusal is told again\n");
        World w("edgeview");
        std::uint32_t part = 0;
        CHECK(w.openPart(kKey1, part));
        (void)Access::addPart(*w.eng, kKey1, true);
        w.passes(3);
        Access::ageClock(*w.eng, 3);
        w.passes(2);
        Access::setPageOpen(*w.eng, false);   // the view is left: the patch stops
        w.passes(4);
        Access::ageClock(*w.eng, 30);
        Access::setPageOpen(*w.eng, true);    // back, and started in the same step
        Access::setPatchRunning(*w.eng, true);
        CHECK(w.passUntil([&] { return Access::patchRadiosOpen(*w.eng) >= 1u; }));
        w.passes(4);
        CHECK(ofKind(w.q(), "radio_fail").empty());   // the old timer did not carry over: this refusal has stood for no time at all
        Access::ageClock(*w.eng, 20);
        CHECK(w.passUntil([&] { return ofKind(w.q(), "radio_fail").size() == 1u; }));
        // a second session of the patch: a refusal that stands is told once more (the old "already told" mark did not carry over)
        Access::setPageOpen(*w.eng, false);
        w.passes(4);
        Access::setPageOpen(*w.eng, true);
        Access::setPatchRunning(*w.eng, true);
        CHECK(w.passUntil([&] { return Access::patchRadiosOpen(*w.eng) >= 1u; }));
        w.passes(3);
        Access::ageClock(*w.eng, 20);
        CHECK(w.passUntil([&] { return ofKind(w.q(), "radio_fail").size() == 2u; }));
        keep(w.q());
    }
}

// A PART THAT WAITS FOR THE RECEIVER'S OWN OPEN of its radio is not failing, however long that open takes: the ten seconds start when the open has landed.
void testLedgerWaitsForTheHoldersOpen() {
    std::printf("  a part refused because a receiver is still OPENING its radio: nothing is reported while that open is on its worker\n");
    World w("holderopen");
    engine_api_test::fakeRadioOpenDelayMs() = 1500;
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    w.passes(2);
    (void)Access::addPart(*w.eng, kKey1, true);
    Access::setPatchRunning(*w.eng, true);
    w.passes(4);
    CHECK(Access::slotOpenPending(*w.eng, 0));
    CHECK(Access::ledgerHeld(*w.eng) == 1u);   // refused: the receiver holds the radio while its open runs
    Access::ageClock(*w.eng, 30);              // far more than ten seconds on the engine's clock
    w.passes(6);
    CHECK(Access::slotOpenPending(*w.eng, 0));
    CHECK(ofKind(w.q(), "radio_fail").empty());
    CHECK(w.passUntil([&] { return !Access::slotOpenPending(*w.eng, 0); }, 8000));
    engine_api_test::fakeRadioOpenDelayMs() = 0;
    w.passes(3);
    CHECK(ofKind(w.q(), "radio_fail").empty());   // landed: the time starts now, not thirty seconds ago
    keep(w.q());
}

void testSupersededByANewerOpen() {
    std::printf("  ended=superseded: an open set aside by a newer open (the receiver's): one result for each start\n");
    World w("superseded");
    engine_api_test::fakeRadioOpenDelayMs() = 800;
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    w.passes(2);
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, "serial=00000003");   // the first is cancelled and set aside, never waited for
    w.passes(2);
    CHECK(w.passUntil([&] { return Access::receiverHasDevice(*w.eng, 0); }));
    CHECK(w.passUntil([&] { return engine_api_test::fakeRadioOpens().load() == 2; }, 6000));
    w.passes(3);
    engine_api_test::fakeRadioOpenDelayMs() = 0;
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start close:switch-radio/superseded");
    CHECK(countOf(story(q, "00000003"), "open:start") == 1 && countOf(story(q, "00000003"), "open:ok") == 1);
    CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
    CHECK(resultsOfStarts(q, "00000003") == startsOf(q, "00000003"));
    keep(q);
}

// An open still on its worker when the engine goes is dropped by a detached reaper when it lands: wait for it, or it lands in the NEXT test and moves that test's counters.
void settleDetachedOpens() {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < end && !(engine_api_test::fakeRadioOpens().load() >= 1 && engine_api_test::fakeRadioLive().load() == 0)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

void testInFlightAtQuit() {
    std::printf("  ended=quit: an open still in flight when the program quits: one result, and the teardown adds none\n");
    World w("quitopen");
    engine_api_test::fakeRadioOpenDelayMs() = 800;
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    w.passes(2);
    Access::quit(*w.eng);
    EXPECT_STORY(story(w.q(), "00000001"), "open:start close:quit/quit");
    w.eng.reset();
    settleDetachedOpens();
    engine_api_test::fakeRadioOpenDelayMs() = 0;
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start close:quit/quit");
    CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
    keep(q);
}

void testInFlightAtTeardownWithoutTheStagedShutdown() {
    std::printf("  ended=quit: a teardown that skips the staged shutdown still gives an open in flight its result, once\n");
    World w("teardown");
    engine_api_test::fakeRadioOpenDelayMs() = 800;
    Access::launchOpen(*w.eng, engine_api_test::kFakeRadioDriver, engine_api_test::kFakeRadioArgs);
    w.passes(2);
    EXPECT_STORY(story(w.q(), "00000001"), "open:start");
    w.eng.reset();   // the destructor's teardown: no radioReportsQuit ran
    settleDetachedOpens();
    engine_api_test::fakeRadioOpenDelayMs() = 0;
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start close:quit/quit");
    CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
    keep(q);
}

void testSlotRemovedWhileItsOpenIsInFlight() {
    std::printf("  ended=slot-removed: a receiver slot removed while its open is on the worker: one result, and nothing after\n");
    World w("slotremoved");
    CHECK(Access::addSecondRadio(*w.eng));
    w.passes(2);
    engine_api_test::fakeRadioOpenDelayMs() = 800;
    Access::launchOpenOnSlot(*w.eng, 1, engine_api_test::kFakeRadioDriver, "serial=00000001");
    w.passes(2);
    CHECK(Access::slotOpenPending(*w.eng, 1));
    EXPECT_STORY(story(w.q(), "00000001"), "open:start");
    Access::removeSlot(*w.eng, 1);
    w.passes(3);
    EXPECT_STORY(story(w.q(), "00000001"), "open:start close:user/slot-removed");
    // the detached open lands later and drops what it opened: no second result
    CHECK(w.passUntil([&] { return engine_api_test::fakeRadioOpens().load() == 1 && engine_api_test::fakeRadioLive().load() == 0; }, 6000));
    w.passes(3);
    engine_api_test::fakeRadioOpenDelayMs() = 0;
    const std::vector<json> q = w.q();
    EXPECT_STORY(story(q, "00000001"), "open:start close:user/slot-removed");
    CHECK(resultsOfStarts(q, "00000001") == startsOf(q, "00000001"));
    keep(q);
}

// ---- what the first review found untested ---------------------------------------------------------------------------------------------------------

void testASecondStreamWindowCountsFromTheFirst() {
    std::printf("  a second stream window counts its own samples (not the open's total), and two patch radios at quit close once each\n");
    World w("windows");
    // the reporter coarsens a radio's stream events by ITS clock (one a minute): that clock moves with the engine's in this test
    static std::int64_t reporterShift = 0;
    reporterShift = 0;
    rr::global().setNowSource([]() { return static_cast<std::int64_t>(std::time(nullptr)) + reporterShift; });
    std::uint32_t part = 0;
    CHECK(w.openPart(kKey1, part));
    (void)Access::addPart(*w.eng, kKey3, true);
    CHECK(w.passUntil([&] { return Access::patchRadiosOpen(*w.eng) >= 2u; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    w.passes(3);
    Access::ageClock(*w.eng, 70);
    reporterShift += 70;
    w.passes(2);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    Access::ageClock(*w.eng, 70);
    reporterShift += 70;
    w.passes(2);
    const std::vector<json> q = w.q();
    std::vector<long long> rates;
    for (const json& m : q) {
        if (m.value("kind", std::string()) == "radio_stream" && keyEndsWith(m, "00000001")) { rates.push_back(m["body"]["samplesPerSec"].get<long long>()); }
    }
    CHECK(rates.size() == 2u);
    if (rates.size() == 2u) {
        CHECK(rates[0] > 0 && rates[1] > 0);
        // each window's rate is its OWN samples over its OWN seconds: a second window counted from the open would read near twice the first
        CHECK(rates[1] <= rates[0] * 3 / 2 + 1);
        CHECK(rates[1] * 3 >= rates[0]);
    }
    Access::quit(*w.eng);
    w.eng.reset();
    const std::vector<json> q2 = w.q();
    EXPECT_STORY(story(q2, "00000001"), "open:start open:ok settings stream stream close:quit");
    EXPECT_STORY(story(q2, "00000003"), "open:start open:ok settings stream stream close:quit");
    keep(q2);
}

void testAPartOnTheGeneratorWritesNothing() {
    std::printf("  a patch part on the signal generator is no radio: it writes no radio event\n");
    World w("generator");
    std::uint32_t part = 0;
    CHECK(w.openPart(pc::kGeneratorKey, part));
    w.passes(3);
    Access::ageClock(*w.eng, 70);
    w.passes(3);
    Access::setPatchRunning(*w.eng, false);
    w.passes(4);
    const std::vector<json> q = w.q();
    for (const char* kind : {"radio_open", "radio_settings", "radio_stream", "radio_close", "radio_fail"}) { CHECK(ofKind(q, kind).empty()); }
}

// What the application made is what the Worker's own validator takes (node, where it is found).
int validateWithWorker(const std::vector<json>& msgs) {
    const std::string node = CASCADE_NODE_PATH;
    if (node.empty()) { return -1; }
    Rig t("validate");
    const fs::path in = t.dir / "in.jsonl";
    const fs::path out = t.dir / "out.txt";
    {
        std::ofstream f(in, std::ios::binary);
        for (const json& m : msgs) { f << m.dump(-1, ' ', false, json::error_handler_t::replace) << "\n"; }
    }
    const std::string script = std::string(CASCADE_SOURCE_ROOT) + "/tests/radio_reports_validate.mjs";
    std::string cmd = "\"" + node + "\" \"" + script + "\" \"" + in.string() + "\" > \"" + out.string() + "\"";
#if defined(_WIN32)
    cmd = "\"" + cmd + "\"";   // cmd.exe strips one outer pair of quotes from a line that starts with a quote
#endif
    const int rc = std::system(cmd.c_str());
    std::ifstream r(out);
    std::string line;
    int refused = 0;
    std::size_t n = 0;
    while (std::getline(r, line)) {
        ++n;
        if (line.rfind("OK ", 0) != 0) {
            ++refused;
            std::printf("WORKER VERDICT: %s\n", line.c_str());
        }
    }
    if (rc != 0 || n != msgs.size()) {
        std::printf("validator run failed: rc=%d lines=%zu messages=%zu\n", rc, n, msgs.size());
        return 1000;
    }
    return refused;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // a crash must not lose the lines before it
    std::printf("test_radio_reports_patch\n");
    setEnv("CASCADE_CONFIG_TEST", "1");
    isolate();
    testAPatchPartThatOpensTellsItsStory();
    testAPatchPartThatFails();
    testStopTheJournalTwiceAndAgain();
    testQuitWithAPatchRadioOpen();
    testTheRadioHandedFromAPatchPartToAReceiver();
    testUsageOffQueuesNoJournalButTheFailureStays();
    testNodeChangedWhileTheWorkerOpened();
    testLedgerRefused();
    testLedgerRefusalEdges();
    testLedgerWaitsForTheHoldersOpen();
    testSupersededByANewerOpen();
    testInFlightAtQuit();
    testInFlightAtTeardownWithoutTheStagedShutdown();
    testSlotRemovedWhileItsOpenIsInFlight();
    testASecondStreamWindowCountsFromTheFirst();
    testAPartOnTheGeneratorWritesNothing();
    testLedgerLimitRefusalIsNoFailure();   // (last: a crash in it must not hide the others)
    Access::removeFakeRadio();
    const int refused = validateWithWorker(g_everything);
    if (refused < 0) {
        std::printf("  (the Worker's validator was not run: no node)\n");
    } else {
        std::printf("  the Worker's validator took %zu messages, refused %d\n", g_everything.size(), refused);
        CHECK(refused == 0);
    }
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return testSummary("test_radio_reports_patch");
}
