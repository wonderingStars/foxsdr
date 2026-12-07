// test_file_work_off_pass.cpp - NO FILE WORK OF THE RADIO REPORTS' QUEUE OR OF THE CONSENT FILE ON THE ENGINE'S CONTROL THREAD (lane E27).
//
// Two freeze reports from 0.99.117 show the control thread stopped in file work: Reporter::Impl::appendJournal (28.3 s, under journalStreamMinute) and consent::Watch::read (about 17 s, under
// Engine::consentPoll, not recovered). Both files are given a slow disk here through their test seams (every file call sleeps, with the real files and the real code behind it):
//
//   A  the reporter's calls the engine and the drivers make: each returns within 50 ms with every file call taking two seconds, and what was admitted is on disk afterwards, in the order admitted
//   B  a real EngineService with its own control thread: with both slow disks no pass is longer than the pass budget, through a report event, the consent polls and the Usage switch's two edges;
//      the same for a second copy (the one without the settings lock) and its click
//   D  (0.99.118 fix lane B, cause 4: freeze report DiagLog::write, a once-a-minute log line that waited 6.4 s for the disk) the log file is written by a thread of its own:
//      D1 with every file write taking two seconds, each log call returns within the call budget, and after the disk lets go the file holds every line, once, in order;
//      D2 with the disk stuck and thousands of lines logged, no call waits, the lines that did not fit are counted and ONE line in the file says how many, and the newest
//         lines are the ones kept; D3 nothing is lost to a crash or a freeze report: the ring has every line at once, the no-wait writer returns at once, and the fault path's
//         bounded wait (waitForFileWrites) ends when the writer has caught up (or at its bound) and the file then holds what the report held
//   E  (0.99.118 fix lane B, cause 5: 13 "settings could not be saved" reports at uptime 0-25 s) a settings save refused ONCE files no issue - the keeper's own retry
//      cured most of them; refused twice in a row it does, once a session; a success in between starts the count again; and the log line names the system's code
//   C  FAIL CLOSED: while the disk is slow or does not answer, a switch another copy turned OFF still refuses every send within the send's bound, nothing is allowed on an old look, and a look
//      that read the file before this copy's own click never turns that click back
//
// FOXSDR_TEST_SLOW_MS changes the two seconds (break-it runs).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/config_lock.hpp"
#include "core/consent_file.hpp"
#include "core/config_writer.hpp"
#include "core/crash_upload.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/radio_report.hpp"
#include "core/radio_reporter.hpp"
#include "core/telemetry.hpp"
#include "engine/engine_service.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_main_proc.hpp"
#include "test_check.hpp"

namespace cascade::engine {
// The keeper's writer, driven by hand (the few calls tests/service_keeper_access.hpp makes for the window tests, without the window's host).
struct EngineServiceTestAccess {
    static void bindWriter(EngineService& s, cascade::gui::ConfigWriter::Writer w) { s.writer_.bind(std::move(w)); }
    static unsigned completed(EngineService& s) { return s.writer_.completed(); }
    static void pollWriter(EngineService& s) { s.pollWriter(); }
    static void requestSave(EngineService& s, const cascade::core::AppConfig& cfg) { s.requestSave(cfg); }
};
}  // namespace cascade::engine

namespace emt = engine_main_test;
namespace fs = std::filesystem;
namespace cmd = cascade::core::cmd;
namespace consent = cascade::core::consent;
namespace rr = cascade::core::radioreport;
using json = nlohmann::json;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using cascade::engine::EngineService;
using cascade::engine::ServiceLock;
using cascade::engine::ServiceOptions;
using Clock = std::chrono::steady_clock;

namespace {

// ONE TEMP BASE FOR THE WHOLE RUN, taken before any case: an engine case points TEMP inside its own scratch profile and removes it, and temp_directory_path() throws on a folder that is gone.
const fs::path& tempBase() {
    static const fs::path base = fs::temp_directory_path();
    return base;
}

// What one call of the reporter may cost its caller: the pass's own budget. The one brief wait is 25 ms (Options::settleMs); Windows' 15.6 ms timer can make it about 47, and a PC building
// on every core has made such a call take 99 ms. The disk here takes 2000 ms a call, so one file call on the caller is eight budgets.
constexpr int kCallBudgetMs = 250;
constexpr int kPassBudgetMs = 250;    // what one pass of the control thread may take (the disk is two seconds a call: one file call on the pass is eight budgets)
constexpr int kSendBoundMs = 3500;    // what a SENDER may wait before it is refused (its own thread, never the control thread)
const char* const kIdA = "a1b2c3d4e5f60718293a4b5c6d7e8f90";

int slowMs() {
    const char* e = std::getenv("FOXSDR_TEST_SLOW_MS");
    return e != nullptr && *e != '\0' ? std::max(100, std::atoi(e)) : 2000;
}

// THE SLOW DISK: a call that sleeps slowMs(), cut short by release() so that a test never waits for what it has already measured.
struct SlowDisk {
    std::shared_ptr<std::atomic<bool>> off = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<int>> calls = std::make_shared<std::atomic<int>>(0);
    std::function<void()> hook(int ms = slowMs()) {
        auto o = off;
        auto n = calls;
        return [o, n, ms] {
            ++*n;
            // (against the clock: a 5 ms sleep is about 15 ms on Windows, so a count of sleeps would be a disk three times as slow as it says)
            const auto until = Clock::now() + std::chrono::milliseconds(ms);
            while (Clock::now() < until && !o->load()) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        };
    }
    void release() { off->store(true); }
};

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

template <class F>
bool waitFor(F cond, int ms) {
    const auto end = Clock::now() + std::chrono::milliseconds(ms);
    while (Clock::now() < end) {
        if (cond()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return cond();
}

// ------------------------------------------------------------------------------------------------ A. THE REPORTER'S CALLERS
void reporterCallers() {
    std::printf("A: the reporter's calls return within %d ms while every file call takes %d ms; what was admitted is written afterwards, in order\n", kCallBudgetMs, slowMs());
    const fs::path tmp = tempBase() / ("fwop-rep-" + rr::randomHex(8));
    fs::create_directories(tmp);
    rr::Reporter rep;
    rr::Reporter::Options o;
    o.dir = (tmp / "radio-reports").string();
    o.endpoint = "http://127.0.0.1:9/";
    o.liveSend = false;
    o.identity.installId = kIdA;
    o.identity.version = "0.99.117";
    o.identity.os = "Windows 10.0.19045";
    o.identity.arch = "x64";
    o.identity.launches = 1;
    rep.configure(o);

    const rr::RadioIdentity radio = rr::identify("rtlsdr", "serial=00000001", "Generic RTL2832U");
    auto openEvent = [&](const char* phase) {
        rr::Event ev;
        ev.kind = "radio_open";
        ev.radio = radio;
        ev.word = phase;
        ev.set("phase", phase).set("trigger", "user-pick");
        return ev;
    };
    auto streamEvent = [&] {
        rr::Event ev;
        ev.kind = "radio_stream";
        ev.radio = radio;
        ev.set("windowSec", 60).set("samplesPerSec", 2400000).set("drops", 0).set("openSec", 60);
        return ev;
    };
    rep.event(openEvent("start"));   // warm-up before the slow disk: the one-time set-up (the key regex, the threads) is not what is timed
    CHECK(rep.waitDiskIdleForTest(5000));

    SlowDisk disk;
    rr::Reporter::setFileCallHookForTest(disk.hook());
    double worst = 0.0;
    const char* worstName = "";
    auto timed = [&](const char* name, const std::function<void()>& call) {
        const auto t = Clock::now();
        call();
        const double ms = msSince(t);
        std::printf("   %-28s %9.1f ms\n", name, ms);
        if (ms > worst) { worst = ms; worstName = name; }
        CHECK(ms < kCallBudgetMs);
    };
    timed("event(radio_open ok)", [&] { rep.event(openEvent("ok")); });
    timed("event(radio_stream)", [&] { rep.event(streamEvent()); });
    timed("streamWindowSec", [&] { (void)rep.streamWindowSec(radio.key); });
    timed("acceptsFailures", [&] { (void)rep.acceptsFailures(); });
    timed("identity", [&] { (void)rep.identity(); });
    timed("active", [&] { (void)rep.active(); });
    timed("setOpenRadios", [&] { rep.setOpenRadios({radio.key}); });
    timed("setDiagOn", [&] { rep.setDiagOn(true); });
    timed("countDropped", [&] { rep.countDropped(radio.key, 1); });
    timed("noteRadioSeen", [&] { rep.noteRadioSeen(radio.key); });
    timed("fileFailure", [&] {
        rr::FailureInput f;
        f.driverKind = "rtlsdr";
        f.args = "serial=00000001";
        f.reason = "the radio stopped answering";
        f.reasonClass = "control";
        rep.fileFailure(f, {});
    });
    timed("firstSession", [&] { rep.firstSession("{\"launches\":1,\"v\":\"0.99.117\"}", "after-minute"); });
    timed("event(radio_close)", [&] {
        rr::Event ev;
        ev.kind = "radio_close";
        ev.radio = radio;
        ev.word = "user";
        ev.set("cause", "user").set("openSec", 61);
        rep.event(ev);
    });
    timed("poll", [&] { rep.poll(); });
    std::printf("   longest: %s %.1f ms\n", worstName, worst);
    disk.release();
    CHECK(rep.waitDiskIdleForTest(30000));
    rr::Reporter::setFileCallHookForTest(nullptr);
    // WHAT WAS ADMITTED IS ON DISK, in the order admitted: the journal's lines carry rising `seq` numbers and the kinds in the order of the calls
    std::vector<std::string> kinds;
    long long last = -1;
    bool rising = true;
    int fails = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(tmp / "radio-reports")) {
        const std::string name = e.path().filename().string();
        if (name.rfind("fail-", 0) == 0 && e.path().extension() == ".json") { ++fails; }
        if (name.rfind("journal-", 0) != 0 || e.path().extension() != ".jsonl") { continue; }
        std::ifstream in(e.path(), std::ios::binary);
        std::string line;
        bool header = true;
        while (std::getline(in, line)) {
            if (header) { header = false; continue; }
            const json m = json::parse(line, nullptr, false);
            if (!m.is_object()) { continue; }
            const long long seq = m.value("seq", -1LL);
            if (seq <= last) { rising = false; }
            last = seq;
            kinds.push_back(m.value("kind", std::string()));
        }
    }
    CHECK(rising);
    CHECK(fails == 1);
    CHECK(kinds == (std::vector<std::string>{"radio_open", "radio_open", "radio_stream", "first_session", "radio_close"}));

    // THE SWITCH'S OFF EDGE on a slow disk: the call returns at once, nothing of the old period can be posted, and the files go when the disk answers
    {
        SlowDisk slow;
        rr::Reporter::setFileCallHookForTest(slow.hook());
        rr::Identity off = o.identity;
        off.installId.clear();
        timed("setIdentity(off)", [&] { rep.setIdentity(off); });
        timed("event after off", [&] { rep.event(streamEvent()); });
        CHECK(!rep.acceptsFailures());
        slow.release();
        CHECK(rep.waitDiskIdleForTest(30000));
        rr::Reporter::setFileCallHookForTest(nullptr);
        int queuedFiles = 0;
        for (const fs::directory_entry& e : fs::directory_iterator(tmp / "radio-reports")) {
            const std::string name = e.path().filename().string();
            if (name.rfind("fail-", 0) == 0 || name.rfind("journal-", 0) == 0) { ++queuedFiles; }
        }
        CHECK(queuedFiles == 0);
    }
    rep.shutdown();
    std::error_code ec;
    fs::remove_all(tmp, ec);
}

// ------------------------------------------------------------------------------------------------ A2 to A4: THE WRITER'S BOUNDS
struct RepRig {
    fs::path dir;
    rr::Reporter rep;
    rr::Reporter::Options o;
    std::atomic<int> posts{0};
    explicit RepRig(const char* tag) {
        dir = tempBase() / (std::string("fwop-") + tag + "-" + rr::randomHex(8));
        fs::create_directories(dir);
        o.dir = (dir / "radio-reports").string();
        o.endpoint = "http://127.0.0.1:9/";
        o.liveSend = true;
        o.transport = [this](const std::string&, const std::string&) { ++posts; return rr::PostResult{true, 204, 0, ""}; };
        o.identity.installId = kIdA;
        o.identity.version = "0.99.117";
        o.identity.os = "Windows 10.0.19045";
        o.identity.arch = "x64";
        o.identity.launches = 7;
    }
    ~RepRig() {
        rr::Reporter::setFileCallHookForTest(nullptr);
        rep.shutdown();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    // the journal's rows on disk, in the file's order
    std::vector<json> rows() const {
        std::vector<json> out;
        std::error_code ec;
        for (fs::directory_iterator it(dir / "radio-reports", ec), end; !ec && it != end; it.increment(ec)) {
            if (it->path().extension() != ".jsonl") { continue; }
            std::ifstream in(it->path(), std::ios::binary);
            std::string line;
            bool header = true;
            while (std::getline(in, line)) {
                if (header) { header = false; continue; }
                const json m = json::parse(line, nullptr, false);
                if (m.is_object()) { out.push_back(m); }
            }
        }
        return out;
    }
};

rr::Event settingsEvent(int n) {
    rr::Event ev;
    ev.kind = "radio_settings";
    ev.radio = rr::identify("rtlsdr", "serial=00000001", "Generic RTL2832U");
    ev.word = "w" + std::to_string(n);
    ev.set("why", "user");
    return ev;
}

void memoryBound() {
    std::printf("A2: a disk that does not keep up costs bounded memory: past the bound the NEWEST rows are dropped, counted, and said on the next row that is taken; nobody waits\n");
    RepRig r("bound");
    r.o.maxPendingRows = 4;
    r.rep.configure(r.o);
    SlowDisk stuck;
    rr::Reporter::setFileCallHookForTest(stuck.hook(120000));
    double worst = 0.0;
    for (int i = 0; i < 12; ++i) {
        const auto t = Clock::now();
        r.rep.event(settingsEvent(i));
        worst = std::max(worst, msSince(t));
    }
    std::printf("   longest of 12 calls %.1f ms\n", worst);
    CHECK(worst < kCallBudgetMs);
    stuck.release();
    CHECK(r.rep.waitDiskIdleForTest(30000));
    CHECK(r.rows().size() == 4);
    CHECK(r.rep.stats().backlogDropped == 8u);
    CHECK(r.rep.stats().journalQueued == 4u);
    r.rep.event(settingsEvent(100));
    CHECK(r.rep.waitDiskIdleForTest(30000));
    const std::vector<json> rows = r.rows();
    CHECK(rows.size() == 5);
    if (rows.size() == 5) {
        long long last = -1;
        for (const json& m : rows) { CHECK(m.value("seq", -1LL) > last); last = m.value("seq", -1LL); }   // the order admitted
        CHECK(rows[4]["body"].value("dropped", 0LL) == 8);
        CHECK(!rows[3]["body"].contains("dropped"));
    }
}

void briefWait() {
    std::printf("A3: the brief wait: on a healthy disk the row is written when the call returns; a slow disk costs ONE short wait; a driver's thread (Settle::Never) never waits\n");
    RepRig r("settle");
    r.o.settleMs = 10000;   // (long: this half is about WAITING FOR the row, whatever else the PC's disk is doing)
    r.rep.configure(r.o);
    for (int i = 0; i < 5; ++i) {
        r.rep.event(settingsEvent(i));
        CHECK(r.rows().size() == static_cast<std::size_t>(i) + 1);   // in the operating system's hands at the return (contract 3.9, C2)
    }
    CHECK(r.rep.waitDiskIdleForTest(30000));
    r.o.settleMs = 200;     // (a long one, so that waiting and not waiting are told apart on a busy PC)
    r.rep.configure(r.o);
    SlowDisk slow;
    rr::Reporter::setFileCallHookForTest(slow.hook(2000));
    auto timeOf = [&](int n, rr::Settle s) {
        const auto t = Clock::now();
        r.rep.event(settingsEvent(n), s);
        return msSince(t);
    };
    const double never = timeOf(10, rr::Settle::Never);
    slow.release();
    CHECK(r.rep.waitDiskIdleForTest(30000));
    SlowDisk slow2;
    rr::Reporter::setFileCallHookForTest(slow2.hook(2000));
    const double first = timeOf(11, rr::Settle::Briefly);
    const double second = timeOf(12, rr::Settle::Briefly);
    std::printf("   Never %.1f ms; first brief wait %.1f ms; the next call %.1f ms (the wait is 200 ms here)\n", never, first, second);
    CHECK(never < 100.0);
    CHECK(first >= 150.0 && first < 1000.0);
    CHECK(second < 100.0);
    slow2.release();
    CHECK(r.rep.waitDiskIdleForTest(30000));
    CHECK(r.rows().size() == 8);
}

void boundedQuit() {
    std::printf("A4: quit is bounded with a disk that does not answer: the flush returns in its bound, the shutdown after it too, and what was not written is counted\n");
    RepRig r("quit");
    r.rep.configure(r.o);
    SlowDisk stuck;
    rr::Reporter::setFileCallHookForTest(stuck.hook(120000));
    for (int i = 0; i < 3; ++i) { r.rep.event(settingsEvent(i)); }
    auto t = Clock::now();
    r.rep.flushAtQuit(600);
    const double flush = msSince(t);
    t = Clock::now();
    r.rep.shutdown();
    const double down = msSince(t);
    std::printf("   flushAtQuit(600) %.0f ms, shutdown %.0f ms\n", flush, down);
    CHECK(flush < 1500.0);     // 600, and the cancelled send's short grace
    CHECK(down < 2000.0);      // each of the three threads within its own bound
    stuck.release();
    rr::Reporter::setFileCallHookForTest(nullptr);
    CHECK(r.rep.stats().quitUnwritten == 3u);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));   // (the abandoned writer ends its one call by itself)
}

// ------------------------------------------------------------------------------------------------ C0: THE LOOKS THEMSELVES
void watchContract() {
    std::printf("C0: asking for a look never waits; an answer is only that of a look begun after the asking; the destructor and abandoned waits are bounded\n");
    const fs::path dir = tempBase() / ("fwop-watch-" + rr::randomHex(8));
    fs::create_directories(dir);
    const std::string path = (dir / "config.json").string();
    AppConfig on;
    on.telemetryEnabled = true;
    on.telemetryInstallId = kIdA;
    std::string err;
    CHECK(ConfigStore::save(path, on, err));
    SlowDisk slow;
    consent::Watch::setLookHookForTest(slow.hook(700));
    {
        consent::Watch w(path);
        auto t = Clock::now();
        const std::uint64_t first = w.request();
        consent::Watch::Look look;
        CHECK(!w.answer(first, look));
        CHECK(msSince(t) < kCallBudgetMs);
        CHECK(waitFor([&] { return slow.calls->load() == 1; }, 3000));   // the first look is under way ...
        const std::uint64_t second = w.request();                          // ... when a second question is asked
        CHECK(w.wait(first, look, std::chrono::milliseconds(3000)));
        CHECK(look.fields.ok && look.fields.usageEnabled);
        CHECK(!w.answer(second, look));                                    // the look that was already under way does not answer it
        t = Clock::now();
        CHECK(!w.wait(second, look, std::chrono::milliseconds(100)));
        CHECK(msSince(t) < 600.0);
        CHECK(w.wait(second, look, std::chrono::milliseconds(3000)));
    }
    {
        SlowDisk stuck;
        consent::Watch::setLookHookForTest(stuck.hook(120000));
        auto w = std::make_unique<consent::Watch>(path);
        const std::uint64_t ticket = w->request();
        CHECK(waitFor([&] { return stuck.calls->load() == 1; }, 3000));
        std::atomic<bool> back{false};
        std::thread sender([&] {
            consent::Watch::Look l;
            CHECK(!w->wait(ticket, l, std::chrono::milliseconds(60000)));
            back = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        w->abandonWaits();
        CHECK(waitFor([&] { return back.load(); }, 1000));
        sender.join();
        const auto t = Clock::now();
        w.reset();
        std::printf("   the watch with a look stuck in the file system went away in %.0f ms\n", msSince(t));
        CHECK(msSince(t) < 1500.0);
        stuck.release();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    consent::Watch::setLookHookForTest(nullptr);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// ------------------------------------------------------------------------------------------------ the engine's profile (as tests/test_two_copies.cpp has it)
struct Profile {
    fs::path root, cfg;
    explicit Profile(const char* tag, bool usageOn = true) {
        root = tempBase() / (std::string("foxsdr-") + tag + "-" + rr::randomHex(8));
        const fs::path home = root / "home";
        fs::create_directories(home / "tmp");
        emt::isolate(home);
        cfg = home / "k" / "config.json";
        fs::create_directories(cfg.parent_path());
        AppConfig seed;
        seed.volume = 0.0f;
        seed.updateCheckEnabled = false;
        seed.telemetryEnabled = usageOn;
        seed.telemetryInstallId = usageOn ? kIdA : "";
        seed.telemetryFirstRun = usageOn ? "2026-01-02" : "";
        seed.telemetryFirstVersion = usageOn ? "0.99.80" : "";
        seed.telemetryLaunches = usageOn ? 3 : 0;
        seed.telemetryCleanExit = true;
        std::ofstream out(cfg, std::ios::binary);
        out << ConfigStore::serialize(seed);
    }
    ~Profile() {
        std::error_code ec;
        if (g_checksFailed == 0) { fs::remove_all(root, ec); }
    }
};

struct Copy {
    std::unique_ptr<EngineService> svc;
    explicit Copy(const fs::path& cfg) {
        ServiceOptions o;
        o.configPath = cfg.string();
        o.lock = ServiceLock::BestEffort;
        svc = std::make_unique<EngineService>(o);
        std::string sentence;
        CHECK(svc->acquireConfig(sentence));
        const EngineService::Restored restored = svc->restore();
        CHECK(restored.loaded && !restored.damaged);
        std::string why;
        CHECK(svc->start(why));
    }
    cascade::engine::Engine& e() { return svc->engine(); }
    AppConfig snap() { return svc->engine().configSnapshot(); }
    template <class F>
    bool tickUntil(int ms, F cond) {
        const auto end = Clock::now() + std::chrono::milliseconds(ms);
        while (Clock::now() < end) {
            svc->keep();
            if (cond()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return cond();
    }
    void tick(int ms) { tickUntil(ms, [] { return false; }); }
    // the longest pass since markPassStats(), in milliseconds, as the control thread itself timed it (a bucket's upper edge: "at most")
    double longestPassMs() {
        const json j = json::parse(e().passStatsJson(), nullptr, false);
        CHECK(j.is_object() && j.value("passes", 0LL) > 0);
        return j.is_object() ? j.value("maxUsAtMost", 0.0) / 1000.0 : 1e9;
    }
    // A PASS THAT IS STILL RUNNING has no duration yet: a whole pass that starts now must end inside the budget too, or the thread is held right now
    double passNowMs() {
        const auto t = Clock::now();
        (void)e().runPassNow(std::chrono::milliseconds(60000));
        return msSince(t);
    }
};

void sayLog() {
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find("settings") != std::string::npos) { std::printf("   log: %s\n", line.c_str()); }
    }
}

json readConfig(const fs::path& p) {
    std::error_code ec;
    if (!fs::is_regular_file(p, ec)) { return json(); }
    const json j = json::parse(emt::readFile(p), nullptr, false);
    return j.is_object() ? j : json();
}
bool enabledOnDisk(const fs::path& p) { const json j = readConfig(p); return j.is_object() && j.value("telemetryEnabled", false); }

void otherCopyUsageOff(const fs::path& cfg) {
    std::lock_guard<std::mutex> lk(consent::ioMutex());
    AppConfig c;
    std::string err;
    CHECK(ConfigStore::load(cfg.string(), c, err));
    c.telemetryEnabled = false;
    c.telemetryInstallId.clear();
    c.telemetryPending.clear();
    CHECK(ConfigStore::save(cfg.string(), c, err));
}

// ------------------------------------------------------------------------------------------------ B. THE CONTROL THREAD
void holderPasses() {
    std::printf("B1: the holder's passes stay under %d ms while every file call of the reports and every look at the settings file takes %d ms\n", kPassBudgetMs, slowMs());
    Profile p("fwop-holder");
    Copy copy(p.cfg);
    copy.tick(1000);                       // warm-up on a healthy disk: the start-up's own work is not what is measured
    CHECK(rr::global().active());          // the reports' queue is open beside this profile's config.json
    SlowDisk reports, looks;
    rr::Reporter::setFileCallHookForTest(reports.hook());
    consent::Watch::setLookHookForTest(looks.hook());
    copy.e().markPassStats();
    double worstNow = 0.0;
    auto run = [&](int ms) {
        const auto end = Clock::now() + std::chrono::milliseconds(ms);
        while (Clock::now() < end) {
            copy.svc->keep();
            worstNow = std::max(worstNow, copy.passNowMs());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };
    run(3500);                             // past the third second: the machine's own report event (session_env) is made on a pass; the consent look is due every half second
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 0));   // the OFF edge: the reporter deletes its queue
    run(1500);
    CHECK(!copy.snap().telemetryEnabled);
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 1));   // the ON edge: it clears again and starts anew
    run(1500);
    CHECK(copy.snap().telemetryEnabled);   // the click stands: nothing read from an old look turned it back
    const double longest = copy.longestPassMs();
    std::printf("   longest pass (timed by the control thread) at most %.1f ms; longest wait for a whole pass %.1f ms; slow file calls: reports %d, looks %d\n", longest, worstNow,
                reports.calls->load(), looks.calls->load());
    CHECK(longest < kPassBudgetMs);
    CHECK(worstNow < kPassBudgetMs);
    CHECK(reports.calls->load() > 0);      // the slow disk was really in the path
    CHECK(looks.calls->load() > 0);
    reports.release();
    looks.release();
    const bool settled = copy.tickUntil(20000, [&] { return copy.snap().telemetryEnabled && enabledOnDisk(p.cfg) && readConfig(p.cfg).value("telemetryInstallId", std::string()) == copy.snap().telemetryInstallId; });
    CHECK(settled);                        // the last click stands, in memory and in the file, under one identifier
    if (!settled) {
        const json j = readConfig(p.cfg);
        std::printf("   memory: enabled %d id %.6s; file: enabled %d id %.6s\n", copy.snap().telemetryEnabled ? 1 : 0, copy.snap().telemetryInstallId.c_str(),
                    j.value("telemetryEnabled", false) ? 1 : 0, j.value("telemetryInstallId", std::string()).c_str());
        sayLog();
    }
    rr::Reporter::setFileCallHookForTest(nullptr);
    consent::Watch::setLookHookForTest(nullptr);
    copy.svc->stop();
}

void diagnosticsSwitchFromAnotherCopy() {
    std::printf("B3: the Diagnostics switch another copy turned OFF costs no pass a file call while the stall ledger's disk takes %d ms\n", slowMs());
    Profile p("fwop-diag");
    Copy copy(p.cfg);
    copy.tick(1000);
    SlowDisk disk;
    cascade::core::StallLedger::setFileHookForTest(disk.hook());
    copy.e().markPassStats();
    double worstNow = 0.0;
    auto diagIs = [&](const char* want) {
        std::string v;
        return copy.e().consentFact("diagnostics", v) && v == want;
    };
    {
        std::lock_guard<std::mutex> lk(consent::ioMutex());
        AppConfig c;
        std::string err;
        CHECK(ConfigStore::load(p.cfg.string(), c, err));
        c.diagnosticsEnabled = false;
        CHECK(ConfigStore::save(p.cfg.string(), c, err));
    }
    const auto end = Clock::now() + std::chrono::milliseconds(3000);
    while (Clock::now() < end) {
        copy.svc->keep();
        worstNow = std::max(worstNow, copy.passNowMs());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(diagIs("0"));
    const double longest = copy.longestPassMs();
    std::printf("   longest pass at most %.1f ms; longest wait for a whole pass %.1f ms; slow ledger calls %d\n", longest, worstNow, disk.calls->load());
    CHECK(longest < kPassBudgetMs);
    CHECK(worstNow < kPassBudgetMs);
    CHECK(waitFor([&] { return disk.calls->load() > 0; }, 3000));   // the edge really went to the ledger's file
    disk.release();
    copy.svc->stop();
    cascade::core::StallLedger::setFileHookForTest(nullptr);
}

void secondCopyPasses() {
    std::printf("B2: a second copy's click is written to the file and its passes stay under %d ms while every look takes %d ms\n", kPassBudgetMs, slowMs());
    Profile p("fwop-second");
    cascade::core::ConfigLock holder;
    CHECK(holder.acquire(p.cfg.string(), "other-copy") == cascade::core::ConfigLock::State::Held);
    Copy copy(p.cfg);
    CHECK(copy.e().consentSecondCopy());
    copy.tick(500);
    SlowDisk looks;
    consent::Watch::setLookHookForTest(looks.hook());
    copy.e().markPassStats();
    double worstNow = 0.0;
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 0));
    const auto end = Clock::now() + std::chrono::milliseconds(5000);   // past both re-checks of the click (1.5 s apart)
    while (Clock::now() < end) {
        copy.svc->keep();
        worstNow = std::max(worstNow, copy.passNowMs());
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const double longest = copy.longestPassMs();
    std::printf("   longest pass at most %.1f ms; longest wait for a whole pass %.1f ms; slow looks %d\n", longest, worstNow, looks.calls->load());
    CHECK(longest < kPassBudgetMs);
    CHECK(worstNow < kPassBudgetMs);
    CHECK(copy.tickUntil(30000, [&] { return !enabledOnDisk(p.cfg); }));   // the click reached the file (the write is a real one: a busy disk makes it late)
    if (enabledOnDisk(p.cfg)) {
        const json j = readConfig(p.cfg);
        std::printf("   the file: telemetryEnabled %d, id %.6s\n", j.value("telemetryEnabled", false) ? 1 : 0, j.value("telemetryInstallId", std::string()).c_str());
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) { std::printf("   log: %s\n", line.c_str()); }
    }
    looks.release();
    consent::Watch::setLookHookForTest(nullptr);
    copy.svc->stop();
}

// ------------------------------------------------------------------------------------------------ C. FAIL CLOSED
void slowDiskOffRefusesSends() {
    std::printf("C1: another copy's OFF refuses the next send within %d ms while every look takes %d ms, the passes stay in budget, and the copy follows\n", kSendBoundMs, slowMs());
    Profile p("fwop-off-slow");
    Copy copy(p.cfg);
    copy.tick(800);
    const std::string usageUrl = cascade::core::telemetryEndpoint();
    CHECK(!consent::sendVetoed(usageUrl));             // ON on the disk and in memory, healthy disk: allowed
    SlowDisk looks;
    consent::Watch::setLookHookForTest(looks.hook());
    otherCopyUsageOff(p.cfg);
    copy.e().markPassStats();
    const auto t = Clock::now();
    const bool vetoed = consent::sendVetoed(usageUrl);   // (a sender's thread: this one stands in for it)
    const double took = msSince(t);
    std::printf("   the send was %s after %.0f ms\n", vetoed ? "refused" : "ALLOWED", took);
    CHECK(vetoed);
    CHECK(took < kSendBoundMs);
    const bool followed = copy.tickUntil(20000, [&] { return !copy.snap().telemetryEnabled; });   // the copy follows once a look has answered
    CHECK(followed);
    if (!followed) { sayLog(); }
    const double longest = copy.longestPassMs();
    std::printf("   longest pass at most %.1f ms\n", longest);
    CHECK(longest < kPassBudgetMs);
    CHECK(consent::sendVetoed(usageUrl));
    looks.release();
    consent::Watch::setLookHookForTest(nullptr);
    copy.svc->stop();
    CHECK(!enabledOnDisk(p.cfg));
}

void stuckDiskNeverAllows() {
    std::printf("C2: a disk that does not answer: every send is refused within its bound - whatever the last look said - and the passes go on\n");
    Profile p("fwop-off-stuck");
    Copy copy(p.cfg);
    copy.tick(800);
    const std::string usageUrl = cascade::core::telemetryEndpoint();
    CHECK(!consent::sendVetoed(usageUrl));             // the last look that answered says ON
    SlowDisk stuck;
    consent::Watch::setLookHookForTest(stuck.hook(120000));
    otherCopyUsageOff(p.cfg);
    copy.e().markPassStats();
    for (int i = 0; i < 2; ++i) {
        const auto t = Clock::now();
        const bool vetoed = consent::sendVetoed(usageUrl);
        const double took = msSince(t);
        std::printf("   send %d: %s after %.0f ms\n", i + 1, vetoed ? "refused" : "ALLOWED", took);
        CHECK(vetoed);                                 // an old ON is never a reason to send
        CHECK(took < kSendBoundMs);
    }
    CHECK(consent::sendVetoed(cascade::core::crashUploadEndpoint()));
    copy.tick(1000);
    const double longest = copy.longestPassMs();
    const double now = copy.passNowMs();
    std::printf("   longest pass at most %.1f ms; a whole pass now %.1f ms\n", longest, now);
    CHECK(longest < kPassBudgetMs);
    CHECK(now < kPassBudgetMs);
    stuck.release();
    consent::Watch::setLookHookForTest(nullptr);
    const bool followed = copy.tickUntil(20000, [&] { return !copy.snap().telemetryEnabled; });
    CHECK(followed);
    if (!followed) { sayLog(); }
    copy.svc->stop();
    CHECK(!enabledOnDisk(p.cfg));
}

void oldLookNeverUndoesAClick() {
    std::printf("C4: a look that read the file BEFORE this copy's own click, and is answered after it, does not turn the click back ON\n");
    Profile p("fwop-stale");
    Copy copy(p.cfg);
    copy.tick(1500);
    std::atomic<bool> armed{false}, held{false}, release{false};
    consent::Watch::setLookDoneHookForTest([&] {
        if (!armed.exchange(false)) { return; }
        held = true;
        while (!release.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    });
    // another copy saves an ordinary change: the file moves, so the next look reads it afresh - and it still says ON
    {
        std::lock_guard<std::mutex> lk(consent::ioMutex());
        AppConfig c;
        std::string err;
        CHECK(ConfigStore::load(p.cfg.string(), c, err));
        c.squelchDb = -12.0;
        CHECK(ConfigStore::save(p.cfg.string(), c, err));
    }
    armed = true;
    CHECK(copy.tickUntil(5000, [&] { return held.load(); }));   // that look has READ the file (ON) and is not yet answered
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 0));
    CHECK(copy.tickUntil(5000, [&] { return !enabledOnDisk(p.cfg) && !copy.snap().telemetryEnabled; }));
    copy.tick(200);                                              // the click's write is done
    release = true;
    bool cameBack = false;
    const auto end = Clock::now() + std::chrono::milliseconds(1500);
    while (Clock::now() < end) {
        copy.svc->keep();
        cameBack = cameBack || copy.snap().telemetryEnabled;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(!cameBack);
    CHECK(!copy.snap().telemetryEnabled && copy.snap().telemetryInstallId.empty());
    CHECK(!enabledOnDisk(p.cfg));
    consent::Watch::setLookDoneHookForTest(nullptr);
    copy.svc->stop();
    CHECK(!enabledOnDisk(p.cfg));
}

void clickWriteMeetsAReader() {
    std::printf("C5: a click's write that meets a reader of the settings file (the look is on a thread of its own now) is written once the reader lets go\n");
    const fs::path dir = tempBase() / ("fwop-merge-" + rr::randomHex(8));
    fs::create_directories(dir);
    const std::string path = (dir / "config.json").string();
    AppConfig on;
    on.volume = 0.0f;
    on.telemetryEnabled = true;
    on.telemetryInstallId = kIdA;
    std::string err;
    CHECK(ConfigStore::save(path, on, err));
    AppConfig off = on;
    off.telemetryEnabled = false;
    off.telemetryInstallId.clear();
    auto reader = std::make_unique<std::ifstream>(path, std::ios::binary);   // as a look has it open while it reads
    CHECK(reader->good());
    std::thread closer([&reader] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        reader.reset();
    });
    const bool ok = consent::mergeKeys(path, ConfigStore::serialize(off), consent::usageKeys(), err);
    closer.join();
    if (!ok) { std::printf("   %s\n", err.c_str()); }
    CHECK(ok);
    CHECK(!enabledOnDisk(path));
    std::error_code ec;
    fs::remove_all(dir, ec);
}

void clicksAreWrittenInOrder() {
    std::printf("C6: two clicks are written in the order made, also when the first one's write has to be tried again: the last click is what the file says\n");
    Profile p("fwop-order");
    Copy copy(p.cfg);
    copy.tick(1500);
    auto reader = std::make_unique<std::ifstream>(p.cfg, std::ios::binary);   // the file cannot be replaced while this is open
    CHECK(reader->good());
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 0));
    CHECK(copy.tickUntil(2000, [&] { return !copy.snap().telemetryEnabled; }));
    copy.tick(450);                       // the OFF write is between two of its tries now, and its pauses have grown
    reader.reset();
    copy.e().submitCommand(cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 1));
    CHECK(copy.tickUntil(2000, [&] { return copy.snap().telemetryEnabled; }));
    const std::string last = copy.snap().telemetryInstallId;
    copy.tick(700);                       // past every pause the first write could still be in
    copy.e().consentFlush(30000);         // BOTH writes are over (however busy the disk is): what the file says now is what the order made it say
    copy.tick(1500);                      // and the copy has looked at it
    const json j = readConfig(p.cfg);
    CHECK(copy.snap().telemetryEnabled && copy.snap().telemetryInstallId == last);
    CHECK(j.is_object() && j.value("telemetryEnabled", false) && j.value("telemetryInstallId", std::string()) == last);
    if (!(j.is_object() && j.value("telemetryEnabled", false) && j.value("telemetryInstallId", std::string()) == last)) {
        std::printf("   memory: id %.6s; file: enabled %d id %.6s\n", last.c_str(), j.is_object() && j.value("telemetryEnabled", false) ? 1 : 0,
                    j.is_object() ? j.value("telemetryInstallId", std::string()).c_str() : "?");
        sayLog();
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find("config") != std::string::npos) { std::printf("   log: %s\n", line.c_str()); }
        }
    }
    copy.svc->stop();
}

void lookThatFailsRefuses() {
    std::printf("C7: a look that fails (it throws) refuses the send: a look that read nothing is no leave to send\n");
    Profile p("fwop-throw");
    Copy copy(p.cfg);
    copy.tick(800);
    const std::string usageUrl = cascade::core::telemetryEndpoint();
    CHECK(!consent::sendVetoed(usageUrl));
    consent::Watch::setLookHookForTest([] { throw std::runtime_error("the look failed (a test)"); });
    otherCopyUsageOff(p.cfg);
    CHECK(consent::sendVetoed(usageUrl));
    CHECK(consent::sendVetoed(cascade::core::crashUploadEndpoint()));
    copy.tick(700);
    consent::Watch::setLookHookForTest(nullptr);
    CHECK(copy.tickUntil(20000, [&] { return !copy.snap().telemetryEnabled; }));
    CHECK(consent::sendVetoed(usageUrl));
    CHECK(!consent::sendVetoed(cascade::core::crashUploadEndpoint()));   // the other family reads ON again, and is allowed
    copy.svc->stop();
    CHECK(!enabledOnDisk(p.cfg));
}

void heartbeatAsksTheDisk() {
    std::printf("C3: the heartbeat's own sender asks the same question as every other send (postObserverVetoes, which asks the disk)\n");
    std::mutex mu;
    std::vector<std::string> asked;
    std::thread::id askedOn{};
    cascade::core::setPostObserverForTest([&](const std::string& url) {
        std::lock_guard<std::mutex> lk(mu);
        asked.push_back(url);
        askedOn = std::this_thread::get_id();
        return true;   // refused: nothing is sent from a test
    });
    {
        cascade::core::HeartbeatSender hb;
        hb.configure("http://127.0.0.1:9", kIdA, "0.99.117", 300);
        hb.poll(1.0);
        CHECK(waitFor([&] { std::lock_guard<std::mutex> lk(mu); return !asked.empty(); }, 8000));
    }
    cascade::core::setPostObserverForTest(nullptr);
    std::lock_guard<std::mutex> lk(mu);
    CHECK(asked.size() == 1 && asked[0] == "http://127.0.0.1:9");
    CHECK(askedOn != std::this_thread::get_id());
}

// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
// D. THE LOG FILE'S WRITER. The disk is slow through DiagLog's own seam (setFileHookForTest: called from inside the append, where a slow disk holds a write).
// ---------------------------------------------------------------------------------------------------------------------------------------------------------------
std::atomic<int> g_logSlowMs{0};          // each file append sleeps this long (0: not at all)
std::atomic<bool> g_logStuck{false};      // each file append waits here until released
std::atomic<int> g_logAppends{0};
void slowLogDisk(const char*, std::size_t) {
    g_logAppends.fetch_add(1);
    const int ms = g_logSlowMs.load();
    if (ms > 0) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
    while (g_logStuck.load()) { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
}

struct LogCase {
    fs::path dir;
    explicit LogCase(const char* tag) {
        dir = tempBase() / (std::string("fwop_log_") + tag + "_" + std::to_string(Clock::now().time_since_epoch().count()));
        fs::create_directories(dir);
        cascade::core::DiagLog& log = cascade::core::DiagLog::instance();
        log.resetForTest();
        log.configure(dir.string(), true);
        CHECK(log.fileEnabled());
        g_logSlowMs = 0;
        g_logStuck = false;
        g_logAppends = 0;
        cascade::core::DiagLog::setFileHookForTest(&slowLogDisk);
    }
    ~LogCase() {
        g_logStuck = false;
        g_logSlowMs = 0;
        cascade::core::DiagLog& log = cascade::core::DiagLog::instance();
        (void)log.flushFile(30000);
        cascade::core::DiagLog::setFileHookForTest(nullptr);
        log.resetForTest();
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
    std::string text() const {
        std::ifstream in(cascade::core::DiagLog::instance().filePath(), std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
};

// The numbers N of the lines "<stamp> info <tag> N" in `text`, in file order.
std::vector<int> logNumbers(const std::string& text, const char* tag) {
    std::vector<int> out;
    const std::string key = std::string(" info ") + tag + " ";
    std::size_t at = 0;
    while ((at = text.find(key, at)) != std::string::npos) {
        out.push_back(std::atoi(text.c_str() + at + key.size()));
        at += key.size();
    }
    return out;
}

void logWriterSlowDisk() {
    std::printf("  D1: every file append takes %d ms: no log call waits for it, and the file ends up whole and in order\n", slowMs());
    LogCase c("d1");
    g_logSlowMs = slowMs();
    constexpr int kLines = 20;
    long long worst = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < kLines; ++i) {
        const auto a = Clock::now();
        cascade::core::diagLogf("D1 %d", i);
        worst = std::max<long long>(worst, std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - a).count());
    }
    const long long total = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    std::printf("      %d calls: slowest %lld ms, all %lld ms (the disk alone would take %d ms)\n", kLines, worst, total, kLines * slowMs());
    CHECK(worst < kCallBudgetMs);   // RED before the fix: every call waited for the disk, about two seconds each
    CHECK(total < kLines * kCallBudgetMs);
    g_logSlowMs = 0;   // the disk recovers
    CHECK(cascade::core::DiagLog::instance().flushFile(60000));
    const std::vector<int> got = logNumbers(c.text(), "D1");
    CHECK(static_cast<int>(got.size()) == kLines);
    bool inOrder = static_cast<int>(got.size()) == kLines;
    for (int i = 0; inOrder && i < kLines; ++i) { inOrder = got[static_cast<std::size_t>(i)] == i; }
    CHECK(inOrder);
    CHECK(cascade::core::DiagLog::instance().droppedFileLines() == 0u);
}

void logWriterQueueFull() {
    std::printf("  D2: the disk is stuck and thousands of lines are logged: no call waits, the overflow is counted, one line says how many\n");
    LogCase c("d2");
    cascade::core::DiagLog& log = cascade::core::DiagLog::instance();
    const std::uint64_t droppedBefore = log.droppedFileLines();
    g_logStuck = true;
    constexpr int kLines = 3000;
    const auto t0 = Clock::now();
    for (int i = 0; i < kLines; ++i) { cascade::core::diagLogf("D2 %d", i); }
    const long long total = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    std::printf("      %d calls with the disk stuck: %lld ms in all\n", kLines, total);
    CHECK(total < 3000);   // (a caller that waited would still be on the first line)
    const std::uint64_t dropped = log.droppedFileLines() - droppedBefore;
    CHECK(dropped >= static_cast<std::uint64_t>(kLines - cascade::core::DiagLog::kFileQueueLines - 2));
    CHECK(dropped <= static_cast<std::uint64_t>(kLines - cascade::core::DiagLog::kFileQueueLines + 2));
    // the ring is never short: the last lines are in it whatever the file did
    const std::vector<std::string> ring = log.ringSnapshot();
    CHECK(!ring.empty() && ring.back().find("D2 2999") != std::string::npos);
    g_logStuck = false;   // the disk lets go
    CHECK(log.flushFile(60000));
    const std::string text = c.text();
    const std::vector<int> got = logNumbers(text, "D2");
    CHECK(static_cast<int>(got.size()) + static_cast<int>(dropped) == kLines);
    bool ascending = true;
    for (std::size_t i = 1; i < got.size(); ++i) { ascending = ascending && got[i] > got[i - 1]; }
    CHECK(ascending);
    CHECK(!got.empty() && got.back() == kLines - 1);   // the NEWEST lines are the ones kept
    CHECK(!got.empty() && got.front() == 0);           // (the one the writer already held when the disk stuck)
    // ONE line says how many
    const std::string note = " log lines were not written to the file";
    std::size_t notes = 0;
    std::size_t at = 0;
    while ((at = text.find(note, at)) != std::string::npos) { ++notes; at += note.size(); }
    CHECK(notes == 1u);
    const std::size_t n = text.find(note);
    if (n != std::string::npos) {
        std::size_t b = n;
        while (b > 0 && text[b - 1] != ' ') { --b; }
        CHECK(static_cast<std::uint64_t>(std::strtoull(text.c_str() + b, nullptr, 10)) == dropped);
    }
}

void logWriterFaultPath() {
    std::printf("  D3: a crash or a freeze report loses no line: the ring has it at once, the no-wait writer does not wait, the fault path's wait is bounded and ends when the file has caught up\n");
    LogCase c("d3");
    cascade::core::DiagLog& log = cascade::core::DiagLog::instance();
    g_logStuck = true;
    cascade::core::diagLogf("D3 first");
    for (int i = 0; i < 50; ++i) { cascade::core::diagLogf("D3 %d", i); }
    // the watchdog's own line, while the file's writer is stuck inside a write: returns at once
    const auto a = Clock::now();
    log.writeWithoutWaitingForFile("warn", "D3 watchdog line");
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - a).count() < kCallBudgetMs);
    // the crash path's reader (no lock, no allocation) has every line, though none of them is in the file yet
    char raw[16 * 1024];
    const std::size_t used = log.copyRingRaw(raw, sizeof raw);
    CHECK(used > 0u);
    CHECK(std::strstr(raw, "D3 first") != nullptr);
    CHECK(std::strstr(raw, "D3 49") != nullptr);
    CHECK(std::strstr(raw, "D3 watchdog line") != nullptr);
    // the fault path's wait is BOUNDED: with the disk stuck it gives up at its bound, it does not hang
    const auto w = Clock::now();
    log.waitForFileWrites(300);
    const long long waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - w).count();
    CHECK(waited >= 250);
    CHECK(waited < 3000);
    // the disk lets go: the same wait now ends as soon as the writer has caught up, and the file holds what the report held
    std::thread release([] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); g_logStuck = false; });
    const auto w2 = Clock::now();
    log.waitForFileWrites(20000);
    const long long caught = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - w2).count();
    release.join();
    CHECK(caught < 10000);
    const std::string text = c.text();   // (no flushFile: the fault path's wait alone made the file complete)
    CHECK(text.find("D3 first") != std::string::npos);
    CHECK(text.find("D3 49") != std::string::npos);
    CHECK(text.find("D3 watchdog line") != std::string::npos);
}

// E. ONE REFUSED SAVE IS NOT AN ISSUE; TWO IN A ROW ARE.
void cfgSaveFiling() {
    std::printf("  E: a settings save refused once files no issue, refused twice does, and the log names the system's code\n");
    using KA = cascade::engine::EngineServiceTestAccess;
    namespace health = cascade::core::health;
    const fs::path dir = tempBase() / ("fwop_e_" + std::to_string(Clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    ServiceOptions o;
    o.configPath = (dir / "config.json").string();
    EngineService svc(o);
    auto count = [] {
        for (const auto& kv : health::globalLedger()->counts()) {
            if (kv.first == "recovered.cfgsave") { return kv.second; }
        }
        return 0u;
    };
    auto logHas = [](const char* needle) {
        for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
            if (line.find(needle) != std::string::npos) { return true; }
        }
        return false;
    };
    // One save, through the real service's writer, made to be refused (as the operating system refuses a replace: a sharing violation) or to succeed.
    auto save = [&](bool accepted) {
        KA::bindWriter(svc, [accepted](const std::string&, const std::string&, std::string& error) {
            if (!accepted) { error = "config: atomic replace of \"x\" failed (code 32): the process cannot access the file because it is being used by another process"; }
            return accepted;
        });
        const unsigned before = KA::completed(svc);
        KA::requestSave(svc, AppConfig{});
        const auto t0 = Clock::now();
        while (KA::completed(svc) == before) {
            KA::pollWriter(svc);
            if (Clock::now() - t0 > std::chrono::seconds(20)) { return false; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    };
    health::globalLedger()->reset();
    health::globalLedger()->arm("", cascade::core::newInstallId(), false);
    CHECK(save(false));
    CHECK(count() == 0u);   // RED before the fix: the first refusal was filed at once
    CHECK(logHas("config: the settings could not be saved (the settings file is held by another program or could not be replaced, code 32)"));
    CHECK(save(true));      // the next try went through: nothing was ever filed, and the run of failures starts again
    CHECK(save(false));
    CHECK(count() == 0u);
    CHECK(save(false));     // refused twice in a row: the hold is not letting go
    CHECK(count() == 1u);
    CHECK(save(false));
    CHECK(count() == 1u);   // once a session, however long it lasts
    health::globalLedger()->reset();
    std::error_code ec;
    fs::remove_all(dir, ec);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // (a case that dies keeps what it had said)
    std::printf("test_file_work_off_pass\n");
    (void)tempBase();
    // One case alone, for a closer look or a loop: FOXSDR_FWOP_ONLY=<its letter and number, as printed>.
    const char* only = std::getenv("FOXSDR_FWOP_ONLY");
    const std::string pick = only != nullptr ? only : "";
    auto run = [&pick](const char* name, void (*fn)()) {
        if (pick.empty() || ("," + pick + ",").find("," + std::string(name) + ",") != std::string::npos) { fn(); }
    };
    run("A", &reporterCallers);
    run("A2", &memoryBound);
    run("A3", &briefWait);
    run("A4", &boundedQuit);
    run("B1", &holderPasses);
    run("B2", &secondCopyPasses);
    run("B3", &diagnosticsSwitchFromAnotherCopy);
    run("C0", &watchContract);
    run("C1", &slowDiskOffRefusesSends);
    run("C2", &stuckDiskNeverAllows);
    run("C4", &oldLookNeverUndoesAClick);
    run("C5", &clickWriteMeetsAReader);
    run("C6", &clicksAreWrittenInOrder);
    run("C7", &lookThatFailsRefuses);
    run("C3", &heartbeatAsksTheDisk);
    run("E", &cfgSaveFiling);
    run("D1", &logWriterSlowDisk);
    run("D2", &logWriterQueueFull);
    run("D3", &logWriterFaultPath);
    return testSummary("test_file_work_off_pass");
}
