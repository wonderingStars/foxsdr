// test_run_exit_cases.cpp - WHAT THE NEXT START COUNTS, one case at a time (lane E26: a normal quit is never counted as an unexplained exit,
// and an unexplained exit says why).
//
// THE SYMPTOM (the reliability page, 0.99.117): runs the person had ended in the ordinary way - the radio closed with cause "quit" - counted as
// unexplained exits by the next start. Each case here runs a REAL EngineService over a scratch settings file, ends it the way the case says, and
// asserts what a SECOND real service, started on what the first left, counts - the four classes (core/exit_cause.hpp) and, for `unknown`, which
// reason.
//
// HOW A RUN IS ENDED.
//   quit()  EngineService::stop(), then destroyed: the product's quit.
//   die()   destroyed without stop(): nothing more reaches the disk, as for a process that ended.
//   and three cases that need a process of their own run the real foxsdr-engine (a program with no window) and end it, or let its own quit
//   bound end it.
//
// THE SLOW DISK is a fake inside the real write: ConfigStore's save-step hook (between the temporary file and the rename) sleeps, and then takes
// the temporary file away, so the write never lands - the disk did not answer before the process was gone.
//
// HOW THIS IS KEPT SILENT AND TO ITSELF. Every in-process settings file says volume 0, the generator, and no update check; no window is built.
// The first-ever-run case has no settings file by design and never starts the receiver, so nothing produces a sample. Usage reporting is ON in
// most in-process seeds - it is what counts - with every per-user folder a scratch tree and the report address a closed local port. The
// PROGRAM runs have Usage reporting and the update check OFF, volume 0 and the generator; Usage is switched on in the file only afterwards,
// for the in-process service that reads what the program left.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/plugin_marker.hpp"
#include "core/sentinel.hpp"
#include "core/session_end_watch.hpp"
#include "engine/engine.hpp"
#include "engine/engine_service.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_main_proc.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace emt = engine_main_test;
namespace fs = std::filesystem;
namespace cmd = cascade::core::cmd;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using cascade::engine::EngineService;
using cascade::engine::ServiceLock;
using cascade::engine::ServiceOptions;

namespace {

const char* const kId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
constexpr int kSlowSaveMs = 3500;   // past ConfigWriter::kSaveBound (1500)

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void writeBytes(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

AppConfig loadCfg(const fs::path& p) {
    AppConfig c;
    std::string err;
    CHECK(ConfigStore::load(p.string(), c, err));
    return c;
}

// -1: no file, or no field.
int markerOnDisk(const fs::path& p) {
    const std::string s = readFile(p);
    if (s.find("\"telemetryCleanExit\": true") != std::string::npos) { return 1; }
    if (s.find("\"telemetryCleanExit\": false") != std::string::npos) { return 0; }
    return -1;
}

bool waitFor(const std::function<bool()>& what, int ms) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    for (;;) {
        if (what()) { return true; }
        if (std::chrono::steady_clock::now() >= end) { return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

fs::path newCase(const fs::path& work, const char* name) {
    const fs::path dir = work / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir / "config.json";
}

// A settings file whose predecessor ended cleanly: volume 0, the generator, no update check.
AppConfig seed(bool usageOn = true, bool diagOn = true) {
    AppConfig c;
    c.volume = 0.0f;
    c.sourceKind = "siggen";
    c.centerHz = 145500000.0;
    c.updateCheckEnabled = false;
    c.diagnosticsEnabled = diagOn;
    c.telemetryEnabled = usageOn;
    c.telemetryInstallId = usageOn ? kId : "";
    c.telemetryCleanExit = true;
    return c;
}

// A settings file whose predecessor began `agoSec` ago and never said it ended.
AppConfig seedUnclean(bool usageOn, bool diagOn, int agoSec) {
    AppConfig c = seed(usageOn, diagOn);
    c.telemetryCleanExit = false;
    c.telemetrySessionStarted = agoSec > 0 ? static_cast<std::uint64_t>(std::time(nullptr)) - static_cast<std::uint64_t>(agoSec) : 0u;
    return c;
}

void put(const fs::path& cfg, const AppConfig& c) { writeBytes(cfg, ConfigStore::serialize(c)); }

// The crash folder is emptied between cases: a report one case wrote must not explain another's exit.
void clearReports() {
    std::error_code ec;
    const fs::path d = cascade::core::diagCrashDir();
    fs::remove_all(d, ec);
    fs::create_directories(d, ec);
}

// ---- the slow disk -------------------------------------------------------------------------------------------------------------------------
std::atomic<int> g_slowMs{0};
std::string g_slowPath;

void slowDisk(const std::string& live) {
    const int ms = g_slowMs.load();
    if (ms <= 0 || live != g_slowPath) { return; }
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    // THE PROCESS THAT ASKED FOR THIS WRITE HAS ENDED BY NOW: it never lands.
    std::error_code ec;
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    fs::remove(fs::path(live + "." + std::to_string(pid) + ".tmp"), ec);
}

// From here every write of `cfg` takes longer than the quit will wait.
void diskGoesSlow(const fs::path& cfg) {
    g_slowPath = cfg.string();
    g_slowMs.store(kSlowSaveMs);
}

// The abandoned writer is let finish (and fail), then the disk is well again.
void diskRecovers() {
    std::this_thread::sleep_for(std::chrono::milliseconds(kSlowSaveMs + 700));
    g_slowMs.store(0);
}

// ---- a run ---------------------------------------------------------------------------------------------------------------------------------
struct Run {
    std::unique_ptr<EngineService> svc;
    EngineService::Restored restored;
    bool open(const fs::path& cfg, const std::function<void(ServiceOptions&)>& tweak = {}) {
        ServiceOptions o;
        o.configPath = cfg.string();
        o.lock = ServiceLock::BestEffort;   // the window application's way
        o.receive = false;
        if (tweak) { tweak(o); }
        svc = std::make_unique<EngineService>(o);
        std::string sentence;
        (void)svc->acquireConfig(sentence);
        restored = svc->restore();
        std::string why;
        const bool ok = svc->start(why);
        CHECK(ok);
        return ok;
    }
    bool markerLanded(const fs::path& cfg) { return waitFor([&] { return markerOnDisk(cfg) == 0; }, 10000); }
    void quit() {
        svc->stop();
        svc.reset();
    }
    void die() { svc.reset(); }
};

// ---- what the next start counts ------------------------------------------------------------------------------------------------------------
struct Counted {
    long long crashes = 0, died = 0, killed = 0, ended = 0, unknown = 0;
    std::string why;    // the one reason counter that rose, "a+b" for two, "" for none
    std::string line;   // the log line that says how the previous session ended, "" for none
};

std::string lineAfter(const std::string& mark) {
    bool past = false;
    for (const std::string& l : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (l.find(mark) != std::string::npos) { past = true; continue; }
        if (past && l.find("previous session ended: ") != std::string::npos) { return l; }
    }
    return std::string();
}

Counted nextStart(const fs::path& cfg, const char* tag, const std::function<void()>& during = {}) {
    const AppConfig before = loadCfg(cfg);
    static int serial = 0;
    const std::string mark = "test-mark " + std::string(tag) + " " + std::to_string(++serial);
    cascade::core::diagLogf("%s", mark.c_str());
    Run r;
    r.open(cfg);
    if (during) { during(); }
    // The evidence is read off the thread that runs the pass, and may be read a second time a few seconds later: wait for the one line when an
    // exit was found, and a moment otherwise.
    (void)waitFor([&] { return !lineAfter(mark).empty(); }, r.restored.lastRunUnclean ? 20000 : 1500);
    (void)r.svc->engine().runPassNow(std::chrono::milliseconds(5000));
    const AppConfig now = r.svc->engine().configSnapshot();
    Counted c;
    c.crashes = static_cast<long long>(now.telemetryCrashes - before.telemetryCrashes);
    c.died = static_cast<long long>(now.telemetryExitsDied - before.telemetryExitsDied);
    c.killed = static_cast<long long>(now.telemetryExitsKilled - before.telemetryExitsKilled);
    c.ended = static_cast<long long>(now.telemetryExitsEnded - before.telemetryExitsEnded);
    c.unknown = static_cast<long long>(now.telemetryExitsUnknown - before.telemetryExitsUnknown);
    c.line = lineAfter(mark);
    const nlohmann::json rec = nlohmann::json::parse(now.telemetryPending, nullptr, false);
    if (rec.is_object()) {
        for (const char* w : {"unread", "diag_off", "old_build", "no_evidence", "unreadable", "unclear_report", "quit_unfinished", "quit_bound"}) {
            if (rec.value(std::string("exits_why_") + w, 0ull) > 0) { c.why += (c.why.empty() ? "" : "+") + std::string(w); }
        }
    }
    r.quit();
    std::printf("  %-34s next start: crashes +%lld, died/killed/ended/unknown +%lld/%lld/%lld/%lld, reason [%s]%s%s\n", tag, c.crashes, c.died,
                c.killed, c.ended, c.unknown, c.why.c_str(), c.line.empty() ? "" : "\n      ", c.line.c_str());
    return c;
}

void expectClean(const Counted& c) {
    CHECK(c.crashes == 0);
    CHECK(c.died == 0 && c.killed == 0 && c.ended == 0 && c.unknown == 0);
}

void expectUnknown(const Counted& c, const char* why) {
    CHECK(c.crashes == 1);
    CHECK(c.unknown == 1 && c.died == 0 && c.killed == 0 && c.ended == 0);
    CHECK(c.why == why);
}

// ---- (a) THE FINAL SAVE TAKES LONGER THAN ITS BOUND ----------------------------------------------------------------------------------------
void caseSlowFinalSave(const fs::path& work) {
    std::printf("(a) quit, and the disk holds the settings file past the 1500 ms the quit waits\n");
    clearReports();
    const fs::path cfg = newCase(work, "a");
    put(cfg, seed());
    Run r;
    r.open(cfg);
    CHECK(r.markerLanded(cfg));
    diskGoesSlow(cfg);
    r.quit();
    diskRecovers();
    CHECK(markerOnDisk(cfg) == 0);   // the settings file still says the run never ended: this is the case under test
    expectClean(nextStart(cfg, "a: slow final save"));
}

// ---- (b) A RADIO WHOSE CLOSE BLOCKS ----------------------------------------------------------------------------------------------------------
void caseSlowRadioClose(const fs::path& work) {
    std::printf("(b) quit while the radio's close takes 2.5 s (inside its bounds), then the same with the slow disk\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "b1");
        put(cfg, seed());
        Run r;
        r.open(cfg, [](ServiceOptions& o) { o.shutdownStallMs = 2500; });
        CHECK(r.markerLanded(cfg));
        r.quit();
        expectClean(nextStart(cfg, "b1: slow radio close"));
    }
    {
        const fs::path cfg = newCase(work, "b2");
        put(cfg, seed());
        Run r;
        r.open(cfg, [](ServiceOptions& o) { o.shutdownStallMs = 2500; });
        CHECK(r.markerLanded(cfg));
        diskGoesSlow(cfg);
        r.quit();
        diskRecovers();
        expectClean(nextStart(cfg, "b2: slow close and slow disk"));
    }
}

// ---- (c) QUIT RIGHT AFTER CLOSING THE RADIO BY HAND ------------------------------------------------------------------------------------------
void caseCloseByHandThenQuit(const fs::path& work) {
    std::printf("(c) the radio is stopped by hand and the program quit at once\n");
    clearReports();
    for (const bool slow : {false, true}) {
        const fs::path cfg = newCase(work, slow ? "c2" : "c1");
        put(cfg, seed());
        Run r;
        r.open(cfg, [](ServiceOptions& o) {
            o.receive = true;       // volume 0, the generator
            o.finalPass = true;     // what the interface submitted last is applied by the stop, as in the window
        });
        CHECK(r.markerLanded(cfg));
        if (slow) { diskGoesSlow(cfg); }
        const FoxEngineApi* api = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
        FoxSessionParams p{};
        p.structSize = sizeof(p);
        p.flags = FOXAPI_SESSION_LOCAL;
        p.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE;
        p.clientName = "test_run_exit_cases";
        p.clientVersion = "0";
        FoxSession* session = nullptr;
        CHECK(api->open_session(r.svc->engine().apiHandle(), &p, &session) == FOXAPI_OK);
        const FoxCommand stopRadio = cmd::makeInt(FOXAPI_OP_RUN, 0);
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        CHECK(api->submit(session, &stopRadio, 1, &sr) >= 0);
        r.svc->stop();
        api->close_session(session);
        r.svc.reset();
        if (slow) { diskRecovers(); }
        expectClean(nextStart(cfg, slow ? "c2: closed by hand, slow disk" : "c1: closed by hand"));
    }
}

// ---- (d) A RESTART WITHIN ONE SECOND OF THE QUIT ---------------------------------------------------------------------------------------------
void caseFastRestart(const fs::path& work) {
    std::printf("(d1) a second copy starts while the first is still quitting, and changes a setting after the first has gone\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "d1");
        put(cfg, seed());
        Run a;
        a.open(cfg, [](ServiceOptions& o) { o.shutdownStallMs = 1500; });
        CHECK(a.markerLanded(cfg));
        std::thread quitting([&] { a.quit(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        Run b;   // the lock is still A's: B is a second copy
        b.open(cfg, [](ServiceOptions& o) { o.keeperThread = true; });
        quitting.join();
        CHECK(markerOnDisk(cfg) == 1);   // A's own mark is the last word on A
        // B saves something after A has gone (its keeper, 2 s after a change).
        const FoxEngineApi* api = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
        FoxSessionParams p{};
        p.structSize = sizeof(p);
        p.flags = FOXAPI_SESSION_LOCAL;
        p.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE;
        p.clientName = "test_run_exit_cases";
        p.clientVersion = "0";
        FoxSession* session = nullptr;
        CHECK(api->open_session(b.svc->engine().apiHandle(), &p, &session) == FOXAPI_OK);
        const FoxCommand tune = cmd::makeNum(FOXAPI_OP_SET_CENTRE, 146000000.0);
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        CHECK(api->submit(session, &tune, 1, &sr) >= 0);
        CHECK(waitFor([&] { return readFile(cfg).find("146000000") != std::string::npos; }, 15000));
        CHECK(markerOnDisk(cfg) == 1);   // a second copy writes nothing about how the holder's run ended
        // ...and a third start, while B is still running, counts nothing.
        expectClean(nextStart(cfg, "d1: restart during the quit"));
        api->close_session(session);
        b.quit();
    }
    std::printf("(d2) killed, and restarted at once: the watcher's report lands 1.5 s after the restart\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "d2");
        put(cfg, seedUnclean(true, true, 60));
        std::thread late;
        const Counted c = nextStart(cfg, "d2: restart beat the report", [&] {
            late = std::thread([] {
                std::this_thread::sleep_for(std::chrono::milliseconds(1500));
                const std::string text = std::string("kind: crash\nreason: ") + cascade::core::kSentinelReasonOutside +
                                         " - exit code 1 (as taskkill /F leaves it, or the application ended itself); phase running\n"
                                         "code: 0x00000001\nsignature: 0123456789ABCDEF\n--- context ---\nversion: 0.0.0\n";
                writeBytes(fs::path(cascade::core::diagCrashDir()) /
                               cascade::core::sentinelReportFileName(4242, std::chrono::system_clock::now()),
                           text);
            });
        });
        if (late.joinable()) { late.join(); }
        CHECK(c.crashes == 1);
        CHECK(c.killed == 1 && c.unknown == 0 && c.died == 0 && c.ended == 0);
        CHECK(c.why.empty());
    }
}

// ---- (e) WINDOWS ENDS THE SESSION WHILE A RADIO IS STREAMING ---------------------------------------------------------------------------------
#if defined(_WIN32)
void sendEndSession(bool reallyEnding) {
    HWND w = ::CreateWindowExW(0, L"STATIC", L"test_run_exit_cases", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    CHECK(w != nullptr);
    (void)::SendMessageW(w, WM_ENDSESSION, reallyEnding ? TRUE : FALSE, 0);
    ::DestroyWindow(w);
}

void caseSessionEnding(const fs::path& work) {
    std::printf("(e) Windows ends the session under a streaming run, and the watcher writes nothing (Windows ended it too)\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "e1");
        put(cfg, seed());
        Run r;
        r.open(cfg, [](ServiceOptions& o) { o.receive = true; });
        CHECK(r.markerLanded(cfg));
        cascade::core::SessionEndWatch watch;
        CHECK(watch.install());
        sendEndSession(true);
        watch.remove();
        r.die();   // Windows ends the process: no quit, nothing more written
        const Counted c = nextStart(cfg, "e1: session ending, no report");
        CHECK(c.crashes == 1);
        CHECK(c.ended == 1 && c.unknown == 0 && c.died == 0 && c.killed == 0);
        CHECK(c.why.empty());
    }
    clearReports();
    {
        // THE OTHER DIRECTION: a session end that was called off (wParam FALSE) explains nothing.
        const fs::path cfg = newCase(work, "e2");
        put(cfg, seed());
        Run r;
        r.open(cfg);
        CHECK(r.markerLanded(cfg));
        cascade::core::SessionEndWatch watch;
        CHECK(watch.install());
        sendEndSession(false);
        watch.remove();
        r.die();
        expectUnknown(nextStart(cfg, "e2: shutdown called off, then died"), "no_evidence");
    }
    clearReports();
    {
        // WITH DIAGNOSTICS OFF the class stays unknown: the four classes are read from Diagnostics alone (PRIVACY.md).
        const fs::path cfg = newCase(work, "e3");
        put(cfg, seed(true, false));
        Run r;
        r.open(cfg);
        CHECK(r.markerLanded(cfg));
        cascade::core::noteWindowsSessionEnding();
        r.die();
        expectUnknown(nextStart(cfg, "e3: session ending, diag off"), "diag_off");
    }
}
#endif

// ---- (f) THE FIRST EVER RUN, CLOSED AT ONCE ------------------------------------------------------------------------------------------------
void caseFirstRun(const fs::path& work) {
    std::printf("(f) the first ever run (no settings file) closed at once, then the same with the disk slow at the quit\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "f1");
        Run r;
        r.open(cfg);
        r.quit();
        expectClean(nextStart(cfg, "f1: first run, closed at once"));
    }
    clearReports();
    {
        const fs::path cfg = newCase(work, "f2");
        Run r;
        r.open(cfg);
        CHECK(r.markerLanded(cfg));
        diskGoesSlow(cfg);
        r.quit();
        diskRecovers();
        expectClean(nextStart(cfg, "f2: first run, slow disk"));
    }
}

// ---- (g) AN OLDER BUILD'S RUN, THEN THIS BUILD -----------------------------------------------------------------------------------------------
void caseOlderBuild(const fs::path& work) {
    std::printf("(g) the run before was an older build's (no session start recorded)\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "g1");
        put(cfg, seedUnclean(true, true, 0));
        expectUnknown(nextStart(cfg, "g1: older build died"), "old_build");
    }
    {
        // A record a NEWER run left behind says nothing about the older build's run that followed it.
        const fs::path cfg = newCase(work, "g2");
        put(cfg, seedUnclean(true, true, 0));
        writeBytes(fs::path(cfg.string() + ".run"), "foxsdr-run 1\n1764500000 quit-asked\n1764500000 clean\n");
        expectUnknown(nextStart(cfg, "g2: a newer run's stale record"), "old_build");
    }
    {
        const fs::path cfg = newCase(work, "g3");
        AppConfig c = seed();
        c.telemetrySessionStarted = 0;
        put(cfg, c);
        expectClean(nextStart(cfg, "g3: older build quit cleanly"));
    }
}

// ---- THE OTHER DIRECTION: AN EXIT THAT WAS NOT CLEAN IS STILL COUNTED, AND SAYS WHY ----------------------------------------------------------
void caseStillCounted(const fs::path& work) {
    std::printf("(k) a run that ends with no quit is still counted; a record of an EARLIER clean run does not hide it\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "k1");
        put(cfg, seed());
        Run first;
        first.open(cfg);
        CHECK(first.markerLanded(cfg));
        first.quit();                       // a clean run, which leaves its record behind
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        Run second;
        second.open(cfg);
        CHECK(second.markerLanded(cfg));
        second.die();                       // ...and one that simply ends
        expectUnknown(nextStart(cfg, "k1: died after a clean run"), "no_evidence");
    }
    clearReports();
    {
        const fs::path cfg = newCase(work, "k2");
        put(cfg, seedUnclean(true, false, 60));
        expectUnknown(nextStart(cfg, "k2: diagnostics off"), "diag_off");
    }
    clearReports();
    {
        const fs::path cfg = newCase(work, "k3");
        put(cfg, seedUnclean(true, true, 60));
        writeBytes(fs::path(cascade::core::diagCrashDir()) / cascade::core::sentinelReportFileName(4243, std::chrono::system_clock::now() - std::chrono::seconds(30)),
                   "kind: crash\nreason: sentinel: a class a later build might add\ncode: 0x00000007\nsignature: 0123456789ABCDEF\n--- context ---\nversion: 0.0.0\n");
        std::error_code ec;
        for (const auto& e : fs::directory_iterator(cascade::core::diagCrashDir(), ec)) {
            fs::last_write_time(e.path(), fs::file_time_type::clock::now() - std::chrono::seconds(30), ec);
        }
        expectUnknown(nextStart(cfg, "k3: a report not understood"), "unclear_report");
    }
}

// ---- USAGE REPORTING OFF: NOTHING IS COUNTED AND NOTHING IS KEPT TO SEND ---------------------------------------------------------------------
void caseUsageOff(const fs::path& work) {
    std::printf("(u) usage reporting off: an unclean exit moves no counter and there is no record\n");
    clearReports();
    const fs::path cfg = newCase(work, "u");
    put(cfg, seedUnclean(false, true, 60));
    Run r;
    r.open(cfg);
    (void)waitFor([] { return false; }, 6500);
    (void)r.svc->engine().runPassNow(std::chrono::milliseconds(5000));
    const AppConfig now = r.svc->engine().configSnapshot();
    CHECK(now.telemetryPending.empty());
    CHECK(now.telemetryCrashes == 0 && now.telemetryExitsUnknown == 0);
    r.quit();
    const std::string disk = readFile(cfg);
    const nlohmann::json j = nlohmann::json::parse(disk, nullptr, false);
    CHECK(j.is_object());
    CHECK(j.value("telemetryPending", std::string("x")).empty());
    if (j.contains("telemetryExitsWhy")) {
        for (const auto& kv : j["telemetryExitsWhy"].items()) { CHECK(kv.value().get<std::uint64_t>() == 0); }
    }
    const std::string record = readFile(fs::path(cfg.string() + ".run"));
    CHECK(record.find(kId) == std::string::npos);   // the run's own record names no one
}

// ---- THE REAL PROGRAM (headless): ITS OWN QUIT BOUND, AND A REAL KILL ------------------------------------------------------------------------
// The program's settings: volume 0, the generator, Usage reporting and the update check OFF.
void programSeed(const fs::path& cfg) {
    AppConfig c = seed(false, false);
    put(cfg, c);
}

// Usage reporting switched on in the file the program left, for the in-process service that reads it.
void switchUsageOn(const fs::path& cfg) {
    AppConfig c = loadCfg(cfg);
    c.telemetryEnabled = true;
    c.telemetryInstallId = kId;
    put(cfg, c);
}

void caseProgram(const fs::path& work, const fs::path& root) {
    const fs::path exe = emt::appExe("foxsdr-engine");
    CHECK(fs::exists(exe));
    if (!fs::exists(exe)) { return; }
    const fs::path outDir = root / "out";
    fs::create_directories(outDir);
    std::printf("(p1) the quit never returns: the program's own bound ends it, and the next start says so\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "p1");
        programSeed(cfg);
        emt::setEnv("FOXSDR_ENGINE_UNLOAD_STALL_MS", "60000");
        emt::setEnv("FOXSDR_ENGINE_SHUTDOWN_BUDGET_MS", "1500");
        emt::Child run;
        const bool started = run.start(exe, {"--config", cfg.string(), "--seconds", "1"}, cfg.parent_path(), outDir / "p1.out", outDir / "p1.err");
        emt::unsetEnv("FOXSDR_ENGINE_UNLOAD_STALL_MS");
        emt::unsetEnv("FOXSDR_ENGINE_SHUTDOWN_BUDGET_MS");
        CHECK(started);
        CHECK(run.waitExit(60000));
        CHECK(run.code() == 3);   // ended by the stop's budget (engine/shutdown_guard.hpp)
        CHECK(markerOnDisk(cfg) == 0);
        switchUsageOn(cfg);
        expectUnknown(nextStart(cfg, "p1: the quit bound fired"), "quit_bound");
    }
    std::printf("(p2) killed in the middle of the quit\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "p2");
        programSeed(cfg);
        emt::setEnv("FOXSDR_ENGINE_UNLOAD_STALL_MS", "60000");
        emt::Child run;
        const bool started = run.start(exe, {"--config", cfg.string(), "--seconds", "1"}, cfg.parent_path(), outDir / "p2.out", outDir / "p2.err");
        emt::unsetEnv("FOXSDR_ENGINE_UNLOAD_STALL_MS");
        CHECK(started);
        CHECK(waitFor([&] { return emt::contains(emt::readText(outDir / "p2.err"), "--diag-unload-stall wedging the plugin unload"); }, 60000));
        run.kill();
        switchUsageOn(cfg);
        expectUnknown(nextStart(cfg, "p2: killed during the quit"), "quit_unfinished");
    }
    std::printf("(p3) killed while running\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "p3");
        programSeed(cfg);
        emt::Child run;
        CHECK(run.start(exe, {"--config", cfg.string(), "--seconds", "60"}, cfg.parent_path(), outDir / "p3.out", outDir / "p3.err"));
        CHECK(waitFor([&] { return markerOnDisk(cfg) == 0; }, 30000));
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        run.kill();
        switchUsageOn(cfg);
        expectUnknown(nextStart(cfg, "p3: killed while running"), "diag_off");
    }
    std::printf("(p4) the program quits normally\n");
    clearReports();
    {
        const fs::path cfg = newCase(work, "p4");
        programSeed(cfg);
        emt::Child run;
        CHECK(run.start(exe, {"--config", cfg.string(), "--seconds", "2"}, cfg.parent_path(), outDir / "p4.out", outDir / "p4.err"));
        CHECK(run.waitExit(60000));
        CHECK(run.code() == 0);
        switchUsageOn(cfg);
        expectClean(nextStart(cfg, "p4: normal quit of the program"));
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_run_exit_cases\n");
    const fs::path root = emt::scratch("run-exit-cases");
    const fs::path home = root / "home";
    fs::create_directories(home / "tmp");
    emt::isolate(home);
    CHECK(ConfigStore::defaultPath().rfind(home.string(), 0) == 0);
    CHECK(cascade::core::diagCrashDir().rfind(home.string(), 0) == 0);
    ConfigStore::setSaveStepHookForTest(&slowDisk);
    const fs::path work = root / "work";
    fs::create_directories(work);

    // One case group by name, for a break-it check; none: all of them.
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&only](const char* n) { return only.empty() || only == n; };
    if (want("a")) { caseSlowFinalSave(work); }
    if (want("b")) { caseSlowRadioClose(work); }
    if (want("c")) { caseCloseByHandThenQuit(work); }
    if (want("d")) { caseFastRestart(work); }
#if defined(_WIN32)
    if (want("e")) { caseSessionEnding(work); }
#endif
    if (want("f")) { caseFirstRun(work); }
    if (want("g")) { caseOlderBuild(work); }
    if (want("k")) { caseStillCounted(work); }
    if (want("u")) { caseUsageOff(work); }
    if (want("p")) { caseProgram(work, root); }

    ConfigStore::setSaveStepHookForTest(nullptr);
    return testSummary("test_run_exit_cases");
}
