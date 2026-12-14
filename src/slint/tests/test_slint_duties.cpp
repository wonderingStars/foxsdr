// The Slint host's housekeeping (src/slint/host_duties.*): the program's name, the bounded run's arithmetic, the settings lock's words,
// the About text, the update check's decisions and the card the update result becomes, the start and the poll and the ORDER OF THE EXIT
// as sequences of calls on a recording world, and the real world's own pieces that need no network and no profile (the sweep over an
// empty folder, the update check over a canned manifest, the download that refuses before it connects, the lock file read back).
//
// No Slint and no window: host_duties.cpp is linked into this test with cascade_engine and nothing else. Every file the test makes is
// in a folder under %TEMP% with the process id in its name, and every environment variable it sets is put back. Nothing here touches
// the network (the canned manifest is a file, the sweep folder is empty, the download is refused before it connects) or the user's
// profile.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "host_duties.hpp"
#include "desk_logic.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "core/breadcrumb.hpp"
#include "core/config_halves.hpp"
#include "core/diag_log.hpp"
#include "core/health_events.hpp"
#include "core/i18n.hpp"
#include "core/sentinel.hpp"
#include "core/telemetry.hpp"
#include "core/config_lock.hpp"
#include "engine/engine_service.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/window_service_options.hpp"

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace foxsdr::slinthost;
namespace core = cascade::core;
namespace fs = std::filesystem;

namespace {

using Lines = std::vector<std::string>;

unsigned long ownPid() {
#if defined(_WIN32)
    return static_cast<unsigned long>(::GetCurrentProcessId());
#else
    return static_cast<unsigned long>(::getpid());
#endif
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::_putenv_s(name, value.c_str());   // an empty value removes the variable
#else
    if (value.empty()) { ::unsetenv(name); } else { ::setenv(name, value.c_str(), 1); }
#endif
}

fs::path scratchDir() {
    static const fs::path dir = fs::temp_directory_path() / ("foxsdr-slint-duties-" + std::to_string(ownPid()));
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

void writeFile(const fs::path& path, const std::string& text) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

bool anyContains(const Lines& v, const std::string& needle) {
    return std::any_of(v.begin(), v.end(), [&](const std::string& s) { return s.find(needle) != std::string::npos; });
}

int countOf(const Lines& v, const std::string& exact) { return static_cast<int>(std::count(v.begin(), v.end(), exact)); }

// The calls with the noisy ones left out: a call is dropped when what precedes its first ':' is in `noise`.
Lines without(const Lines& v, std::initializer_list<const char*> noise) {
    std::set<std::string> drop(noise.begin(), noise.end());
    Lines out;
    for (const std::string& s : v) {
        if (drop.count(s.substr(0, s.find(':'))) == 0) { out.push_back(s); }
    }
    return out;
}

const std::string& at(const Lines& v, std::size_t i) {
    static const std::string none = "<missing>";
    return i < v.size() ? v[i] : none;
}

std::string phaseName(core::breadcrumb::Phase p) {
    using P = core::breadcrumb::Phase;
    switch (p) {
        case P::CreatingWindow: return "creating-window";
        case P::AwaitingFirstFrame: return "awaiting-first-frame";
        case P::Running: return "running";
        case P::ShutdownBegun: return "shutdown-begun";
        case P::ShutdownClosingWindow: return "shutdown-closing-window";
        case P::Finished: return "finished";
        default: return "other";
    }
}

// ---- the recording world ----
struct FakeWorld final : DutyWorld {
    Lines calls, said, diagged, submitted;
    std::map<std::string, std::string> facts;
    bool submitOk = true;
    std::uint64_t now = 1'800'000'000ull;
    std::string endpoint = "https://crash.example.test/api/crash";
    bool packaged = false, seam = false, consoleClose = false;
    bool checkReady = false;
    core::UpdateCheckOutcome checkOutcome;
    bool downloadReady = false;
    DownloadOutcome downloadOutcome;
    float progress = 0.f;
    bool installerReady = false, installerStarted = true;
    core::SweepOutcome sweepOutcome;
    core::SweepParams lastSweep;
    bool storeSeamOn = false, storeCheckReady = false, storeInstallReady = false;
    core::StoreUpdateCheck storeCheckOutcome;
    core::StoreInstallOutcome storeInstallOutcome;

    bool fact(const char* key, std::string& value) override {
        calls.push_back(std::string("fact:") + key);
        const auto it = facts.find(key);
        if (it == facts.end()) { value.clear(); return false; }
        value = it->second;
        return true;
    }
    bool submitInterfaceHalf(const std::string& document) override {
        calls.push_back("submitInterfaceHalf");
        submitted.push_back(document);
        return submitOk;
    }
    std::uint64_t nowEpoch() override { return now; }
    std::string crashEndpoint() override { return endpoint; }
    void sweepStart(const core::SweepParams& p) override { calls.push_back("sweepStart"); lastSweep = p; }
    core::SweepOutcome sweepStop() override { calls.push_back("sweepStop"); return sweepOutcome; }
    bool inPackage() override { return packaged; }
    bool manifestSeam() override { return seam; }
    void updateCheckStart(const std::string& version, const std::string& channel) override {
        calls.push_back("updateCheckStart:" + version + ":" + channel);
    }
    bool updateCheckPoll(core::UpdateCheckOutcome& out) override {
        if (!checkReady) { return false; }
        checkReady = false;
        out = checkOutcome;
        return true;
    }
    void updateCheckReap() override { calls.push_back("updateCheckReap"); }
    void downloadStart(const core::UpdateInfo& info) override { calls.push_back("downloadStart:" + info.version); }
    bool downloadPoll(DownloadOutcome& out) override {
        if (!downloadReady) { return false; }
        downloadReady = false;
        out = downloadOutcome;
        return true;
    }
    // The system's browser: recorded, never started.
    bool openAddressOk = true;
    bool openAddress(const std::string& url) override {
        calls.push_back("openAddress:" + url);
        return openAddressOk;
    }
    bool storeSeam() override { return storeSeamOn; }
    void storeCheckStart() override { calls.push_back("storeCheckStart"); }
    bool storeCheckPoll(core::StoreUpdateCheck& out) override {
        if (!storeCheckReady) { return false; }
        storeCheckReady = false;
        out = storeCheckOutcome;
        return true;
    }
    void storeInstallStart() override { calls.push_back("storeInstallStart"); }
    bool storeInstallPoll(core::StoreInstallOutcome& out) override {
        if (!storeInstallReady) { return false; }
        storeInstallReady = false;
        out = storeInstallOutcome;
        return true;
    }
    // A FoxSDR setup still running: none unless the test says so.
    std::vector<unsigned long> setupPids;
    bool setupShowOk = true;
    std::vector<unsigned long> updateSetupRunning() override {
        calls.push_back("setupLook");
        return setupPids;
    }
    bool updateSetupShow(const std::vector<unsigned long>& pids) override {
        calls.push_back(pids == setupPids ? "setupShow" : "setupShow:the wrong processes");
        return setupShowOk;
    }
    float downloadProgress() override { return progress; }
    void downloadCancel() override { calls.push_back("downloadCancel"); }
    void installerStart(const std::string& path) override { calls.push_back("installerStart:" + path); }
    bool keyed = false;   // the radio is on the air
    bool transmitting() override { return keyed; }
    bool installerPoll(bool& started) override {
        if (!installerReady) { return false; }
        installerReady = false;
        started = installerStarted;
        return true;
    }
    void sendersPoll(std::uint64_t) override { calls.push_back("sendersPoll"); }
    void sendersCancel() override { calls.push_back("sendersCancel"); }
    void phase(core::breadcrumb::Phase p) override { calls.push_back("phase:" + phaseName(p)); }
    void beat() override { calls.push_back("beat"); }
    void radioOpening(bool on) override { calls.push_back(std::string("radioOpening:") + (on ? "1" : "0")); }
    void sentinelPoll() override { calls.push_back("sentinelPoll"); }
    bool consoleCloseRequested() override { return consoleClose; }
    void applyDiagnosticsSwitches(bool enabled, bool minidump) override {
        calls.push_back(std::string("applyDiagnosticsSwitches:") + (enabled ? "1" : "0") + ":" + (minidump ? "1" : "0"));
    }
    void say(const std::string& line) override { said.push_back(line); }
    void diag(const std::string& line) override { diagged.push_back(line); }
};

// The interface's half as the engine would serve it.
std::string interfaceDoc(bool diagnostics, bool updates, const std::string& channel = "stable", const core::UploadPolicyState* memory = nullptr) {
    core::AppConfig c;
    c.diagnosticsEnabled = diagnostics;
    c.updateCheckEnabled = updates;
    c.updateChannel = channel;
    if (memory != nullptr) {
        c.crashUploadRecent = core::encodePolicyRecent(*memory);
        c.crashUploadWindowStart = memory->windowStart;
        c.crashUploadWindowCount = memory->windowCount;
        c.crashUploadBlockedUntil = memory->blockedUntil;
    }
    return core::serializeInterfaceHalf(c);
}

core::UploadPolicyState someMemory() {
    core::UploadPolicyState s;
    core::noteSent(s, "AAAAAAAAAAAAAAAA", 1'799'990'000ull);
    return s;
}

core::UpdateInfo newerInfo() {
    core::UpdateInfo info;
    info.newer = true;
    info.version = "9.9.9";
    info.url = "https://foxsdr.com/download/foxsdr-setup-9.9.9.exe";
    info.sha256 = std::string(64, 'a');
    info.sizeBytes = 30'000'000;
    core::ReleaseNote a;
    a.version = "9.9.9";
    a.notes = {"one", "two"};
    core::ReleaseNote b;
    b.version = "9.9.8";
    b.critical = true;
    b.notes = {"three"};
    info.notes = {a, b};
    info.critical = true;
    return info;
}

DutyStart interactive() {
    DutyStart s;
    s.configPath = "C:\\profile\\foxsdr\\config.json";
    s.configLoaded = true;
    s.diagnosticsDir = "C:\\profile\\foxsdr\\crashes";
    s.version = "0.99.104";
    s.frames = -1;
    s.lock.state = LockState::Held;
    s.installerHere = true;   // the card's words are the Windows ones whatever this test is built on
    return s;
}

DutyStart bounded(int frames) {
    DutyStart s = interactive();
    s.frames = frames;
    s.diagnosticsDir.clear();     // a bounded run may not write diagnostics
    s.lock.state = LockState::NotTaken;
    return s;
}

void tellFacts(FakeWorld& w) {
    w.facts["fact.telemetry.enabled"] = "1";
    w.facts["fact.telemetry.installId"] = "0123456789abcdef0123456789abcdef";
}

}  // namespace

int main() {
    // ---- who this program is ----
    {
        CHECK(programLine("0.99.104") == "program: slint (foxsdr-slint 0.99.104)");
        CHECK(std::string(kProgramId) == "slint");
        CHECK(std::string(kProgramExe) == "foxsdr-slint");
        CHECK(programLine("x").find('\\') == std::string::npos);   // a line of the diagnostics ring carries no path
    }

    // ---- the bounded run: N ticks, then exit 0 ----
    {
        BoundedRun live(-1);
        CHECK(!live.bounded());
        bool ever = false;
        for (int i = 0; i < 1000; ++i) { ever = ever || live.noteTick(); }
        CHECK(!ever);                       // a real session never ends itself
        CHECK(!live.skipsLoop());

        BoundedRun three(3);
        CHECK(three.bounded());
        CHECK(!three.skipsLoop());
        CHECK(!three.noteTick());
        CHECK(!three.noteTick());
        CHECK(three.noteTick());            // the third tick is the last
        CHECK(three.ticks() == 3);
        CHECK(three.exitLine(0) == "foxsdr-slint: bounded run: 3 of 3 ticks, exit 0");

        BoundedRun zero(0);
        CHECK(zero.bounded());
        CHECK(zero.skipsLoop());            // --frames 0 produces none
        CHECK(zero.exitLine(0) == "foxsdr-slint: bounded run: 0 of 0 ticks, exit 0");

        BoundedRun one(1);
        CHECK(one.noteTick());

        BoundedRun cut(5);                  // the installer ended the run early
        cut.noteTick();
        CHECK(cut.exitLine(0) == "foxsdr-slint: bounded run: 1 of 5 ticks, exit 0");
        CHECK(cut.exitLine(1) == "foxsdr-slint: bounded run: 1 of 5 ticks, exit 1");
    }

    // ---- the settings lock's words ----
    {
        CHECK(holderPid("role=cascade pid=1234\n") == 1234ul);
        CHECK(holderPid("role=foxsdr-engine pid=7") == 7ul);
        CHECK(holderPid("") == 0ul);
        CHECK(holderPid("garbage") == 0ul);
        CHECK(holderPid("role=cascade pid=abc") == 0ul);
        CHECK(holderPid("role=Cascade! pid=5") == 0ul);          // a role is a short run of [a-z-]; anything else is somebody's edit
        CHECK(holderPid("pid=5 role=cascade") == 0ul);
        CHECK(currentProcessId() == ownPid());
        CHECK(currentProcessId() != 0ul);

        CHECK(lockReportFor(false, true, "", "", 1).state == LockState::NotTaken);
        CHECK(lockReportFor(true, true, "", "role=cascade pid=77\n", 77).state == LockState::Held);
        CHECK(lockReportFor(true, true, "", "role=cascade pid=77\n", 78).state == LockState::Elsewhere);
        CHECK(lockReportFor(true, true, "", "", 77).state == LockState::Unknown);
        const LockReport refused = lockReportFor(true, false, "foxsdr-engine holds the settings file", "", 77);
        CHECK(refused.state == LockState::Refused);
        CHECK(refused.sentence == "foxsdr-engine holds the settings file");

        CHECK(lockLine({LockState::NotTaken, ""}) == "not taken (a bounded run, or a run with no settings file)");
        CHECK(lockLine({LockState::Held, ""}) == "held by this window");
        CHECK(lockLine({LockState::Elsewhere, ""}) == "held by another FoxSDR program; this window carries on without it");
        CHECK(lockLine({LockState::Unknown, ""}) == "asked for; who holds it could not be read");
        CHECK(lockLine({LockState::Refused, "the sentence"}) == "refused: the sentence");

        // THE REAL REFUSAL SENTENCE, from the engine's own function, and the real lock file read back by this process.
        const fs::path lockDir = scratchDir() / "lock";
        const std::string cfgPath = (lockDir / "config.json").string();
        core::ConfigLock holder;
        CHECK(holder.acquire(cfgPath, "foxsdr-engine") == core::ConfigLock::State::Held);
        core::ConfigLock second;
        CHECK(second.acquire(cfgPath, "cascade") == core::ConfigLock::State::Contended);
        const std::string sentence = cascade::engine::EngineService::refusal(second, cfgPath);
        CHECK(!sentence.empty());
        CHECK(lockLine({LockState::Refused, sentence}) == "refused: " + sentence);
        const std::string holderText = readLockHolder(cfgPath);
        CHECK(holderPid(holderText) == ownPid());
        CHECK(lockReportFor(true, true, "", holderText, ownPid()).state == LockState::Held);
        CHECK(lockReportFor(true, true, "", holderText, ownPid() + 1).state == LockState::Elsewhere);
        CHECK(readLockHolder((lockDir / "no-such-folder" / "config.json").string()).empty());
        holder.release();
    }

    // ---- the About text ----
    {
        AboutFacts f;
        f.version = "0.99.104";
        f.configPath = "C:\\profile\\foxsdr\\config.json";
        f.diagnosticsDir = "C:\\profile\\foxsdr\\crashes";
        f.lock.state = LockState::Held;
        const std::string t = aboutText(f);
        CHECK(t.find("FoxSDR") != std::string::npos);
        CHECK(t.find("Version: 0.99.104") != std::string::npos);
        CHECK(t.find("Program: slint (foxsdr-slint)") != std::string::npos);
        CHECK(t.find("Settings file: C:\\profile\\foxsdr\\config.json") != std::string::npos);
        CHECK(t.find("Diagnostics folder: C:\\profile\\foxsdr\\crashes") != std::string::npos);
        CHECK(t.find("Settings lock: held by this window") != std::string::npos);

        AboutFacts none;
        none.version = "0.99.104";
        const std::string u = aboutText(none);
        CHECK(u.find("Settings file: none") != std::string::npos);
        CHECK(u.find("Diagnostics folder: none") != std::string::npos);
        CHECK(u.find("Settings lock: not taken") != std::string::npos);

        AboutFacts refusedFacts = f;
        refusedFacts.lock = {LockState::Refused, "another program holds it"};
        CHECK(aboutText(refusedFacts).find("Settings lock: refused: another program holds it") != std::string::npos);
    }

    // ---- the update check's decisions ----
    {
        // a bounded run reaches no network unless the canned answer (a file) is set
        CHECK(updatePlanFor(true, false, false, true) == UpdatePlan::Hermetic);
        CHECK(updatePlanFor(true, false, true, true) == UpdatePlan::Hermetic);
        CHECK(updatePlanFor(true, false, false, false) == UpdatePlan::Hermetic);
        CHECK(updatePlanFor(true, true, false, true) == UpdatePlan::Run);
        CHECK(updatePlanFor(true, true, false, false) == UpdatePlan::OffByChoice);
        CHECK(updatePlanFor(true, true, true, true) == UpdatePlan::StoreDeferred);   // a bounded Store copy with no canned Store answer asks nobody
        CHECK(updatePlanFor(true, false, true, true, true) == UpdatePlan::StoreAsk);   // ...with FOXSDR_FAKE_STORE_UPDATE it asks the Store (canned)
        CHECK(updatePlanFor(true, false, false, true, true) == UpdatePlan::Hermetic);   // the seam on a copy that is not a Store copy changes nothing
        // an interactive run: the user's tick first, then the kind of copy
        CHECK(updatePlanFor(false, false, false, true) == UpdatePlan::Run);
        CHECK(updatePlanFor(false, false, false, false) == UpdatePlan::OffByChoice);
        CHECK(updatePlanFor(false, false, true, false) == UpdatePlan::OffByChoice);   // unticked asks nobody, the Store included
        CHECK(updatePlanFor(false, false, true, true) == UpdatePlan::StoreAsk);  // a Store copy asks the Store and never runs foxsdr-setup
        const std::set<std::string> lines = {updatePlanLine(UpdatePlan::Run), updatePlanLine(UpdatePlan::OffByChoice),
                                             updatePlanLine(UpdatePlan::StoreDeferred), updatePlanLine(UpdatePlan::Hermetic), updatePlanLine(UpdatePlan::StoreAsk)};
        CHECK(lines.size() == 5);
        CHECK(lines.count("") == 0);

        // OFF MEANS OFF for uploading too
        CHECK(sweepPlanFor(true, "C:\\crashes") == SweepPlan::Armed);
        CHECK(sweepPlanFor(false, "C:\\crashes") == SweepPlan::OffBySwitch);
        CHECK(sweepPlanFor(true, "") == SweepPlan::NoFolder);
        CHECK(sweepPlanFor(false, "") == SweepPlan::OffBySwitch);
        const std::set<std::string> sweepLines = {sweepPlanLine(SweepPlan::Armed), sweepPlanLine(SweepPlan::OffBySwitch), sweepPlanLine(SweepPlan::NoFolder)};
        CHECK(sweepLines.size() == 3);
    }

    // ---- the update result as the card ----
    {
        UpdateView v;
        v.enabled = true;
        v.installerHere = true;
        v.info = newerInfo();
        const UpdateCardModel c = updateCardFor(v);
        CHECK(c.shown);
        CHECK(c.headline == "Important update: FoxSDR 9.9.9");   // newerInfo is critical
        CHECK(c.critical);
        CHECK((c.notes == Lines{"9.9.9", "one", "two", "9.9.8  (important)", "three"}));
        CHECK(c.primary == "Download update");
        CHECK(c.progress < 0.f);
        CHECK(c.note == "30.0 MB, verified against its published checksum before anything runs");
        CHECK(c.error.empty());

        UpdateView plain = v;
        plain.info.critical = false;
        const UpdateCardModel p = updateCardFor(plain);
        CHECK(p.headline == "FoxSDR 9.9.9 is available");
        CHECK(!p.critical);
        plain.info.sizeBytes = 0;
        CHECK(updateCardFor(plain).note.empty());                // no size, no promise about it

        UpdateView hidden = v;
        hidden.enabled = false;
        CHECK(!updateCardFor(hidden).shown);
        hidden = v;
        hidden.dismissed = true;
        CHECK(!updateCardFor(hidden).shown);                      // "Not now"
        hidden = v;
        hidden.packaged = true;
        CHECK(!updateCardFor(hidden).shown);                      // a Store copy has its own banner
        hidden = v;
        hidden.info.newer = false;
        CHECK(!updateCardFor(hidden).shown);                      // nothing newer is offered

        UpdateView dl = v;
        dl.stage = UpdateStage::Downloading;
        dl.progress = 0.4f;
        const UpdateCardModel d = updateCardFor(dl);
        CHECK(d.primary == "Downloading...");
        CHECK_NEAR(d.progress, 0.4, 1e-6);
        CHECK(d.note.empty());
        dl.progress = 1.7f;
        CHECK_NEAR(updateCardFor(dl).progress, 1.0, 1e-6);
        dl.progress = -0.2f;
        CHECK_NEAR(updateCardFor(dl).progress, 0.0, 1e-6);        // downloading is 0..1, never the "no bar" -1

        UpdateView ready = v;
        ready.stage = UpdateStage::Ready;
        const UpdateCardModel r = updateCardFor(ready);
        CHECK(r.primary == "Install now and restart");
        CHECK(r.note == "Downloaded and verified.");
        CHECK(r.progress < 0.f);

        UpdateView inst = v;
        inst.stage = UpdateStage::Installing;
        CHECK(updateCardFor(inst).primary == "Starting the installer...");

        UpdateView failed = v;
        failed.error = "could not start the installer at C:\\x.exe";
        CHECK(updateCardFor(failed).error == "could not start the installer at C:\\x.exe");

        UpdateView linuxView = v;
        linuxView.installerHere = false;
        const UpdateCardModel l = updateCardFor(linuxView);
        CHECK(l.primary == "Open foxsdr.com");
        CHECK(l.note == "Download the update from foxsdr.com.");   // must-fix lane A: BEFORE "There is no in-app updater for Linux yet - download it from foxsdr.com." (said what is not there)

        CHECK(updateCardFor(v) == updateCardFor(v));
        CHECK(!(updateCardFor(v) == updateCardFor(plain)));
    }

    // ---- THE KILL SWITCH on the card (docs 6.63): a withdrawn copy is told so; a withdrawn release is never offered ----
    {
        // running version withdrawn, a good build offered: the amber card names both, and the key is still Download
        UpdateView v;
        v.enabled = true;
        v.installerHere = true;
        v.runningVersion = "0.99.105";
        v.info = newerInfo();
        v.info.runningWithdrawn = true;
        UpdateCardModel c = updateCardFor(v);
        CHECK(c.shown && c.withdrawn);
        CHECK(c.headline == "FoxSDR 0.99.105 has been withdrawn: the FoxSDR team found a problem with it.");
        CHECK(c.note == "We recommend updating to FoxSDR 9.9.9.\n30.0 MB, verified against its published checksum before anything runs");
        CHECK(c.primary == "Download update");
        CHECK(!c.notes.empty() && c.notes.front() == "9.9.9");   // the release notes still ride along

        // running version withdrawn, nothing good yet: the sentence, no key but the card's own Not now (the row carries Open foxsdr.com)
        UpdateView none;
        none.enabled = true;
        none.installerHere = true;
        none.runningVersion = "0.99.105";
        none.info.newer = false;
        none.info.version = "0.99.104";
        none.info.runningWithdrawn = true;
        c = updateCardFor(none);
        CHECK(c.shown && c.withdrawn && !c.critical);
        CHECK(c.headline == "FoxSDR 0.99.105 has been withdrawn: the FoxSDR team found a problem with it.");
        CHECK(c.note == "A fixed version is not ready. foxsdr.com has it when it is.");
        CHECK(c.primary.empty() && c.progress < 0.f && c.notes.empty());

        // ...and the person can put it away, as the classic's Not now does; a Store copy and a switched-off check never see it
        UpdateView away = none;
        away.dismissed = true;
        CHECK(!updateCardFor(away).shown);
        UpdateView store = none;
        store.packaged = true;
        CHECK(!updateCardFor(store).shown);
        UpdateView off = none;
        off.enabled = false;
        CHECK(!updateCardFor(off).shown);

        // the withdrawn RELEASE is never offered, even when a hand-built answer still says newer
        UpdateView bad;
        bad.enabled = true;
        bad.installerHere = true;
        bad.info = newerInfo();
        bad.info.offerWithdrawn = true;
        CHECK(!updateCardFor(bad).shown);
        bad.info.runningWithdrawn = true;
        bad.runningVersion = "0.99.105";
        c = updateCardFor(bad);
        CHECK(c.shown && c.primary.empty() && c.note == "A fixed version is not ready. foxsdr.com has it when it is.");

        // the ordinary card is unchanged
        UpdateView plain;
        plain.enabled = true;
        plain.installerHere = true;
        plain.info = newerInfo();
        c = updateCardFor(plain);
        CHECK(c.shown && !c.withdrawn && c.headline == "Important update: FoxSDR 9.9.9");
    }

    // ---- A PLATFORM WITH NO INSTALLER (Linux): the card's key OPENS the site, as the classic window's does (0.99.118) ----
    // Until then the key said "Open foxsdr.com" and the press only wrote a log line: "this window opens no browser yet".
    {
        const std::string opened = "openAddress:https://foxsdr.com";
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        DutyStart s = interactive();
        s.installerHere = false;
        d.start(s);
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        w.checkReady = true;
        d.poll({});
        CHECK(d.card().shown && d.card().primary == "Open foxsdr.com");
        CHECK(countOf(w.calls, opened) == 0);   // nothing opens until the person asks
        d.updatePrimaryClicked();
        CHECK(countOf(w.calls, opened) == 1);
        CHECK(countOf(w.calls, "downloadStart:9.9.9") == 0);   // the answer's installer is a Windows one: never fetched here
        CHECK(!anyContains(w.said, "opens no browser yet"));
        CHECK(d.card().shown && d.card().primary == "Open foxsdr.com");   // the card stays, and the key works again
        d.updatePrimaryClicked();
        CHECK(countOf(w.calls, opened) == 2);
        d.updateDismissed();
        d.updatePrimaryClicked();   // a card that has been put away has no key
        CHECK(countOf(w.calls, opened) == 2);

        // a desktop with nothing to open it with: said in the log, with the address, so it can still be typed
        FakeWorld bare;
        bare.openAddressOk = false;
        HostDuties e(bare, [] {});
        bare.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(s);
        bare.checkOutcome = w.checkOutcome;
        bare.checkReady = true;
        e.poll({});
        e.updatePrimaryClicked();
        CHECK(countOf(bare.calls, opened) == 1);
        CHECK(anyContains(bare.said, "could not be opened") && anyContains(bare.said, "https://foxsdr.com"));

        // a bounded run opens nothing (the rule SystemPublisher::openUrl follows)
        FakeWorld run;
        run.seam = true;   // the canned answer: the one way a bounded run asks
        HostDuties f(run, [] {});
        run.facts["fact.config.interface"] = interfaceDoc(true, true);
        DutyStart b = bounded(50);
        b.installerHere = false;
        f.start(b);
        run.checkOutcome = w.checkOutcome;
        run.checkReady = true;
        f.poll({});
        CHECK(f.card().shown);
        f.updatePrimaryClicked();
        CHECK(countOf(run.calls, opened) == 0);
        // not just "bounded run": the settings lock's own line at the start already says those words
        CHECK(anyContains(run.said, "not opening https://foxsdr.com"));

        // a withdrawn copy with nothing good to offer has no key, so a stray press opens nothing
        FakeWorld recall;
        HostDuties g(recall, [] {});
        recall.facts["fact.config.interface"] = interfaceDoc(true, true);
        g.start(s);
        recall.checkOutcome.ok = true;
        recall.checkOutcome.info = newerInfo();
        recall.checkOutcome.info.newer = false;
        recall.checkOutcome.info.runningWithdrawn = true;
        recall.checkReady = true;
        g.poll({});
        CHECK(g.card().shown && g.card().primary.empty());
        g.updatePrimaryClicked();
        CHECK(countOf(recall.calls, opened) == 0);

        // Windows is unchanged: there the key downloads, and no browser is asked for
        FakeWorld win;
        HostDuties h(win, [] {});
        win.facts["fact.config.interface"] = interfaceDoc(true, true);
        h.start(interactive());
        win.checkOutcome = w.checkOutcome;
        win.checkReady = true;
        h.poll({});
        h.updatePrimaryClicked();
        CHECK(countOf(win.calls, "downloadStart:9.9.9") == 1);
        CHECK(countOf(win.calls, opened) == 0);
    }

    // ---- WHICH STEPS OF AN UPDATE HAPPENED (0.99.118): counted by the new window's own duties into the real ledger, behind both switches ----
    {
        namespace health = cascade::core::health;
        auto ledger = health::globalLedger();
        const std::string id = core::newInstallId();
        // The three switch states a person can be in, and the one that never had reporting on.
        enum class Gate { BothOn, UsageOff, DiagnosticsOff };
        const auto arm = [&](Gate gate) {
            ledger->reset();
            if (gate == Gate::UsageOff) {
                ledger->disarm();
                return;
            }
            ledger->arm("", id, false);   // memory only: no file
            ledger->setAllowed(gate == Gate::BothOn);
        };
        const auto offer = [](FakeWorld& w, HostDuties& d, const DutyStart& s, bool updatesTick = true) {
            w.facts["fact.config.interface"] = interfaceDoc(true, updatesTick);
            d.start(s);
            w.checkOutcome.ok = true;
            w.checkOutcome.info = newerInfo();
            w.checkReady = updatesTick;
            d.poll({});
        };
        // download, then install: the two presses, on a Windows copy
        const auto walk = [&](core::health::Counts& afterOffer, core::health::Counts& afterDownload, core::health::Counts& afterInstall) {
            FakeWorld w;
            HostDuties d(w, [] {});
            offer(w, d, interactive());
            afterOffer = ledger->counts();
            d.updatePrimaryClicked();   // Download
            afterDownload = ledger->counts();
            w.downloadReady = true;
            w.downloadOutcome.ok = true;
            w.downloadOutcome.path = "C:\\t\\foxsdr-setup-9.9.9.exe";
            d.poll({});
            d.updatePrimaryClicked();   // Install now and restart
            afterInstall = ledger->counts();
            CHECK(countOf(w.calls, "installerStart:C:\\t\\foxsdr-setup-9.9.9.exe") == 1);   // the flow itself is the same whatever the switches say
        };
        core::health::Counts a, b, c;
        arm(Gate::BothOn);
        walk(a, b, c);
        CHECK((a == core::health::Counts{{"upd_step.shown", 1}}));
        CHECK((b == core::health::Counts{{"upd_step.shown", 1}, {"upd_step.download", 1}}));
        CHECK((c == core::health::Counts{{"upd_step.shown", 1}, {"upd_step.download", 1}, {"upd_step.install", 1}}));   // "verified" is core::downloadUpdate's

        // USAGE REPORTING OFF: nothing at all, and nothing a record could carry
        arm(Gate::UsageOff);
        walk(a, b, c);
        CHECK(a.empty() && b.empty() && c.empty());
        CHECK(ledger->encoded().empty() && ledger->priorCounts().empty());
        // DIAGNOSTICS OFF: the same
        arm(Gate::DiagnosticsOff);
        walk(a, b, c);
        CHECK(a.empty() && b.empty() && c.empty());
        CHECK(ledger->encoded().empty());

        // NOT NOW on an offer
        for (const Gate gate : {Gate::BothOn, Gate::UsageOff, Gate::DiagnosticsOff}) {
            arm(gate);
            FakeWorld w;
            HostDuties d(w, [] {});
            offer(w, d, interactive());
            d.updateDismissed();
            CHECK((ledger->counts() == (gate == Gate::BothOn ? core::health::Counts{{"upd_step.shown", 1}, {"upd_step.notnow", 1}} : core::health::Counts{})));
        }

        // NO OFFER, NO STEP: a copy that is up to date, and a withdrawn copy with nothing to offer - its "Not now" puts a notice away, not an update
        arm(Gate::BothOn);
        {
            FakeWorld w;
            HostDuties d(w, [] {});
            w.facts["fact.config.interface"] = interfaceDoc(true, true);
            d.start(interactive());
            w.checkOutcome.ok = true;
            w.checkOutcome.info = newerInfo();
            w.checkOutcome.info.newer = false;
            w.checkOutcome.info.runningWithdrawn = true;
            w.checkReady = true;
            d.poll({});
            CHECK(d.card().shown);
            d.updatePrimaryClicked();
            d.updateDismissed();
        }
        CHECK(ledger->counts().empty());

        // THE UPDATES TICK IS OFF: said at the start, and when it is switched off during a session; never while it is on
        for (const Gate gate : {Gate::BothOn, Gate::UsageOff, Gate::DiagnosticsOff}) {
            arm(gate);
            FakeWorld w;
            HostDuties d(w, [] {});
            offer(w, d, interactive(), false);
            CHECK((ledger->counts() == (gate == Gate::BothOn ? core::health::Counts{{"upd_step.off", 1}} : core::health::Counts{})));
        }
        arm(Gate::BothOn);
        {
            FakeWorld w;
            HostDuties d(w, [] {});
            offer(w, d, interactive());
            CHECK(ledger->counts().count("upd_step.off") == 0);
            core::AppConfig half = d.interfaceHalf();
            half.updateCheckEnabled = false;
            (void)d.saveInterfaceHalf(half);
            d.updateSettingChanged();
            CHECK((ledger->counts() == core::health::Counts{{"upd_step.shown", 1}, {"upd_step.off", 1}}));
        }

        // LINUX: the key that opens the download page is that copy's Download press
        arm(Gate::BothOn);
        {
            FakeWorld w;
            HostDuties d(w, [] {});
            DutyStart s = interactive();
            s.installerHere = false;
            offer(w, d, s);
            d.updatePrimaryClicked();
            CHECK((ledger->counts() == core::health::Counts{{"upd_step.shown", 1}, {"upd_step.download", 1}}));
        }

        // A STORE COPY: its banner, its Install key, its Not now
        arm(Gate::BothOn);
        {
            FakeWorld w;
            w.packaged = true;
            HostDuties d(w, [] {});
            w.facts["fact.config.interface"] = interfaceDoc(true, true);
            d.start(interactive());
            w.storeCheckReady = true;
            w.storeCheckOutcome.ok = true;
            w.storeCheckOutcome.updates = 1;
            d.poll({});
            CHECK((ledger->counts() == core::health::Counts{{"upd_step.shown", 1}}));
            d.updatePrimaryClicked();
            CHECK(countOf(w.calls, "storeInstallStart") == 1);
            d.updateDismissed();
            CHECK((ledger->counts() == core::health::Counts{{"upd_step.shown", 1}, {"upd_step.install", 1}, {"upd_step.notnow", 1}}));
        }
        ledger->reset();
    }

    // ---- the real world's opener: https only, through the seam (no test starts a browser) ----
    {
        LiveWorld live(nullptr, nullptr);
        Lines handed;
        live.setAddressOpener([&](const std::string& url) {
            handed.push_back(url);
            return true;
        });
        CHECK(live.openAddress("https://foxsdr.com"));
        CHECK(!live.openAddress("http://foxsdr.com"));
        CHECK(!live.openAddress("file:///etc/passwd"));
        CHECK(!live.openAddress("https://foxsdr.com/a b"));
        CHECK(!live.openAddress(""));
        CHECK((handed == Lines{"https://foxsdr.com"}));
        live.setAddressOpener([](const std::string&) { return false; });
        CHECK(!live.openAddress("https://foxsdr.com"));   // the opener's refusal is passed on
    }
#if !defined(_WIN32)
    // ---- THE DEFAULT OFF WINDOWS is the desktop's own opener, started with an argument array (a stand-in runner: nothing is run) ----
    {
        const fs::path bin = scratchDir() / "opener-bin";
        writeFile(bin / "xdg-open", "#!/bin/sh\nexit 0\n");
        fs::permissions(bin / "xdg-open", fs::perms::owner_exec | fs::perms::owner_read, fs::perm_options::add);
        std::vector<Lines> ran;
        foxsdr::slintdesk::setRunner([&](const foxsdr::slintdesk::Command& c, std::string&) {
            ran.push_back(c.argv);
            return true;
        });
        foxsdr::slintdesk::setPathOverride(bin.string());
        LiveWorld live(nullptr, nullptr);
        CHECK(live.openAddress("https://foxsdr.com"));
        CHECK(ran.size() == 1 && (ran[0] == Lines{(bin / "xdg-open").string(), "https://foxsdr.com"}));
        foxsdr::slintdesk::setPathOverride((scratchDir() / "empty-bin").string());
        CHECK(!live.openAddress("https://foxsdr.com"));   // no xdg-open: false, so the duties say so
        foxsdr::slintdesk::setRunner({});
        foxsdr::slintdesk::clearPathOverride();
    }
#endif

    // ---- an interactive start ----
    {
        FakeWorld w;
        int closed = 0;
        HostDuties d(w, [&] { ++closed; });
        w.facts["fact.config.interface"] = interfaceDoc(true, true, "beta");
        d.start(interactive());
        CHECK((without(w.calls, {}) == Lines{"fact:fact.config.interface", "fact:fact.consent.holder", "fact:fact.consent.generation", "applyDiagnosticsSwitches:1:0",
                                             "updateCheckStart:0.99.104:beta", "phase:creating-window"}));
        CHECK(anyContains(w.said, "program: slint (foxsdr-slint 0.99.104)"));
        CHECK(anyContains(w.diagged, "program: slint (foxsdr-slint 0.99.104)"));
        CHECK(anyContains(w.said, updatePlanLine(UpdatePlan::Run)));
        CHECK(anyContains(w.said, sweepPlanLine(SweepPlan::Armed)));
        CHECK(anyContains(w.said, "lock"));
        CHECK(d.about().configPath == "C:\\profile\\foxsdr\\config.json");
        CHECK(d.about().diagnosticsDir == "C:\\profile\\foxsdr\\crashes");
        CHECK(d.about().lock.state == LockState::Held);
        CHECK(d.about().version == "0.99.104");

        // the sweep waits for the engine's first publish: no answer to the telemetry fact is "not yet", never "off"
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 0);
        CHECK(!d.sweepRunning());
        tellFacts(w);
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 1);
        CHECK(d.sweepRunning());
        CHECK(w.lastSweep.crashDir == "C:\\profile\\foxsdr\\crashes");
        CHECK(w.lastSweep.url == "https://crash.example.test/api/crash");
        CHECK(w.lastSweep.installId == "0123456789abcdef0123456789abcdef");
        CHECK(w.lastSweep.enabled);
        d.poll({});
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 1);               // started once
        CHECK(closed == 0);

        // an install id is blank while usage reporting is off, and a blank id is sent as blank, never minted
        FakeWorld off;
        HostDuties e(off, [] {});
        off.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        off.facts["fact.telemetry.enabled"] = "0";
        off.facts["fact.telemetry.installId"] = "";
        e.poll({});
        CHECK(countOf(off.calls, "sweepStart") == 1);
        CHECK(off.lastSweep.installId.empty());
    }

    // ---- the crash memory the sweep starts from is the one the engine served ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        const core::UploadPolicyState mem = someMemory();
        w.facts["fact.config.interface"] = interfaceDoc(true, true, "stable", &mem);
        tellFacts(w);
        d.start(interactive());
        d.poll({});
        CHECK(w.lastSweep.state.recent == mem.recent);
        CHECK(w.lastSweep.state.windowStart == mem.windowStart);
        CHECK(w.lastSweep.state.windowCount == mem.windowCount);
        CHECK(!mem.recent.empty());
    }

    // ---- OFF MEANS OFF: no folder, no switch, no sweep ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(false, true);
        tellFacts(w);
        d.start(interactive());
        for (int i = 0; i < 5; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "sweepStart") == 0);
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:0:0") == 1);
        CHECK(anyContains(w.said, sweepPlanLine(SweepPlan::OffBySwitch)));
        d.finish();
        CHECK(countOf(w.calls, "sweepStop") == 0);                // nothing was started, nothing is stopped or kept

        FakeWorld n;
        HostDuties e(n, [] {});
        n.facts["fact.config.interface"] = interfaceDoc(true, true);
        tellFacts(n);
        DutyStart noFolder = interactive();
        noFolder.diagnosticsDir.clear();
        e.start(noFolder);
        for (int i = 0; i < 5; ++i) { e.poll({}); }
        CHECK(countOf(n.calls, "sweepStart") == 0);
        CHECK(anyContains(n.said, sweepPlanLine(SweepPlan::NoFolder)));
    }

    // ---- a bounded run stays hermetic, except for the canned answer ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(bounded(30));
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:") == 0);
        CHECK(anyContains(w.said, updatePlanLine(UpdatePlan::Hermetic)));

        FakeWorld s;
        s.seam = true;
        HostDuties e(s, [] {});
        s.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(bounded(30));
        CHECK(countOf(s.calls, "updateCheckStart:0.99.104:") == 1);
        CHECK(anyContains(s.said, "canned answer"));              // and it says so: foxsdr.com is not asked
        CHECK(!anyContains(s.said, "asking foxsdr.com"));

        // a run with no settings file reads no half and keeps the defaults (updates on, diagnostics on)
        FakeWorld h;
        h.seam = true;
        HostDuties f(h, [] {});
        DutyStart hermetic = bounded(3);
        hermetic.configPath.clear();
        hermetic.configLoaded = false;
        f.start(hermetic);
        CHECK(countOf(h.calls, "fact:fact.config.interface") == 0);
        CHECK(countOf(h.calls, "updateCheckStart:0.99.104:") == 1);
    }

    // ---- the Updates tick, the Store and the channel ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, false);
        d.start(interactive());
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:") == 0);
        CHECK(anyContains(w.said, updatePlanLine(UpdatePlan::OffByChoice)));

        FakeWorld p;
        p.packaged = true;
        HostDuties e(p, [] {});
        p.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        CHECK(countOf(p.calls, "updateCheckStart:0.99.104:") == 0);   // a Store copy never asks foxsdr.com
        CHECK(anyContains(p.said, "Microsoft Store"));
        CHECK(!e.card().shown);

        FakeWorld stable;
        HostDuties f(stable, [] {});
        stable.facts["fact.config.interface"] = interfaceDoc(true, true, "stable");
        f.start(interactive());
        CHECK(countOf(stable.calls, "updateCheckStart:0.99.104:") == 1);   // stable is the empty channel parameter
    }

    // ---- the update flow: check, card, download, install ----
    {
        FakeWorld w;
        int closed = 0;
        HostDuties d(w, [&] { ++closed; });
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        CHECK(!d.card().shown);
        CHECK(!d.takeCardChange());

        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        d.poll({});
        CHECK(d.takeCardChange());
        CHECK(!d.takeCardChange());                               // once
        CHECK(d.card().shown);
        CHECK(d.card().headline == "Important update: FoxSDR 9.9.9");
        CHECK(d.card().primary == "Download update");
        CHECK(anyContains(w.said, "9.9.9"));

        d.updatePrimaryClicked();
        CHECK(countOf(w.calls, "downloadStart:9.9.9") == 1);
        CHECK(d.takeCardChange());
        CHECK(d.card().primary == "Downloading...");
        CHECK_NEAR(d.card().progress, 0.0, 1e-6);
        d.updatePrimaryClicked();                                  // nothing to press while it downloads
        CHECK(countOf(w.calls, "downloadStart:9.9.9") == 1);

        w.progress = 0.5f;
        d.poll({});
        CHECK(d.takeCardChange());
        CHECK_NEAR(d.card().progress, 0.5, 1e-6);

        w.downloadReady = true;
        w.downloadOutcome.ok = true;
        w.downloadOutcome.path = "C:\\temp\\foxsdr-setup-9.9.9.exe";
        d.poll({});
        CHECK(d.takeCardChange());
        CHECK(d.card().primary == "Install now and restart");
        CHECK(d.card().note == "Downloaded and verified.");

        d.updatePrimaryClicked();
        CHECK(countOf(w.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 1);
        CHECK(d.card().primary == "Starting the installer...");
        d.updatePrimaryClicked();                                  // a second press while it starts does nothing
        CHECK(countOf(w.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 1);
        CHECK(closed == 0);                                        // not until the launch has answered
        w.installerReady = true;
        w.installerStarted = true;
        d.poll({});
        CHECK(closed == 1);                                        // the installer is running: this window closes for it
        d.poll({});
        CHECK(closed == 1);
    }

    // ---- a launch that fails, a download that fails, "Not now", a check that fails ----
    {
        FakeWorld w;
        int closed = 0;
        HostDuties d(w, [&] { ++closed; });
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        d.poll({});
        d.updatePrimaryClicked();
        w.downloadReady = true;
        w.downloadOutcome.ok = true;
        w.downloadOutcome.path = "C:\\temp\\foxsdr-setup-9.9.9.exe";
        d.poll({});
        d.updatePrimaryClicked();
        w.installerReady = true;
        w.installerStarted = false;
        d.poll({});
        CHECK(closed == 0);                                        // an installer that did not start does not close the window
        CHECK(d.card().error == "could not start the installer at C:\\temp\\foxsdr-setup-9.9.9.exe");
        CHECK(d.card().primary == "Install now and restart");      // it can be pressed again

        FakeWorld f;
        HostDuties e(f, [] {});
        f.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        f.checkReady = true;
        f.checkOutcome.ok = true;
        f.checkOutcome.info = newerInfo();
        e.poll({});
        e.updatePrimaryClicked();
        f.downloadReady = true;
        f.downloadOutcome.ok = false;
        f.downloadOutcome.error = "the download's digest did not match the published one";
        e.poll({});
        CHECK(e.card().error == "the download's digest did not match the published one");   // a download failure IS shown, verbatim
        CHECK(e.card().primary == "Download update");              // and the key tries again
        e.updatePrimaryClicked();
        CHECK(countOf(f.calls, "downloadStart:9.9.9") == 2);
        CHECK(e.card().error.empty());                             // a new attempt clears the old failure

        FakeWorld g;
        HostDuties h(g, [] {});
        g.facts["fact.config.interface"] = interfaceDoc(true, true);
        h.start(interactive());
        g.checkReady = true;
        g.checkOutcome.ok = true;
        g.checkOutcome.info = newerInfo();
        h.poll({});
        CHECK(h.card().shown);
        h.updateDismissed();
        CHECK(h.takeCardChange());
        CHECK(!h.card().shown);                                    // "Not now" hides it for this launch
        h.poll({});
        CHECK(!h.card().shown);

        // THE KILL SWITCH through the duties (docs 6.63): the status the Updates row reads, the card, and no download of a withdrawn release
        {
            FakeWorld wf;
            HostDuties wd(wf, [] {});
            wf.facts["fact.config.interface"] = interfaceDoc(true, true);
            wd.start(interactive());
            wf.checkReady = true;
            wf.checkOutcome.ok = true;
            wf.checkOutcome.info = newerInfo();
            wf.checkOutcome.info.runningWithdrawn = true;
            wf.checkOutcome.info.offerWithdrawn = true;   // an inconsistent answer: the offer is withdrawn too, `newer` still set
            wd.poll({});
            const UpdateStatus st = wd.updateStatus();
            CHECK(st.runningWithdrawn);
            CHECK(!st.newer);                                      // the row is never told to offer it
            CHECK(wd.card().shown && wd.card().withdrawn && wd.card().primary.empty());
            wd.updatePrimaryClicked();                             // a key press that reaches startDownload is refused
            CHECK(countOf(wf.calls, "downloadStart:9.9.9") == 0);
            wd.updateDismissed();
            CHECK(!wd.card().shown);                               // Not now puts the notice away
            wd.updateShowAgain();
            CHECK(wd.card().shown && wd.card().withdrawn);         // and Show it again brings it back
        }

        // ---- FoxSDR's own update setup is still running (the owner's update of 2026-11-26) ----
        // The setup had opened behind FoxSDR; FoxSDR, started again, offered the same update and Download failed over the running .exe. Now it says so,
        // brings the setup forward, and offers neither a download nor a second setup while that one runs.
        {
            const std::string kRunning = "The FoxSDR update setup is already running.";
            const std::string kShowKey = "Show the setup window";
            const std::string kTaskbar = "Windows did not bring it to the front. Click it on the taskbar.";
            // 1. Already running when FoxSDR starts: found when the check answers.
            FakeWorld sw;
            HostDuties sd(sw, [] {});
            sw.facts["fact.config.interface"] = interfaceDoc(true, true);
            sd.start(interactive());
            sw.setupPids = {4321, 4322};
            sw.checkReady = true;
            sw.checkOutcome.ok = true;
            sw.checkOutcome.info = newerInfo();
            sd.poll({});
            CHECK(sd.card().shown);
            CHECK(sd.card().headline == "Important update: FoxSDR 9.9.9");
            CHECK(sd.card().primary == kShowKey);
            CHECK(sd.card().note == kRunning);
            CHECK(sd.card().progress < 0.f);
            CHECK(countOf(sw.calls, "setupShow") == 1);                // brought forward once, unasked
            CHECK(anyContains(sw.said, "setup is already running"));
            sd.updatePrimaryClicked();                                  // the key shows it again
            CHECK(countOf(sw.calls, "setupShow") == 2);
            CHECK(countOf(sw.calls, "downloadStart:9.9.9") == 0);
            // 2. Time passes with it still there: the card stays, and nothing is brought forward again by itself.
            sw.now += 10;
            sd.poll({});
            CHECK(sd.card().primary == kShowKey);
            CHECK(countOf(sw.calls, "setupShow") == 2);
            // 3. It goes away: the download is offered again, without a key press.
            sw.setupPids.clear();
            sw.now += 10;
            sd.poll({});
            CHECK(sd.takeCardChange());
            CHECK(sd.card().primary == "Download update");
            CHECK(countOf(sw.calls, "downloadStart:9.9.9") == 0);
            // 4. A setup started AFTER the card was offered: the press looks first.
            sw.setupPids = {77};
            sd.updatePrimaryClicked();
            CHECK(countOf(sw.calls, "downloadStart:9.9.9") == 0);
            CHECK(sd.card().primary == kShowKey);
            CHECK(countOf(sw.calls, "setupShow") == 3);
            // 5. The key pressed in the moment after it closed: back to the offer; nothing starts that was not asked for.
            sw.setupPids.clear();
            sd.updatePrimaryClicked();
            CHECK(sd.card().primary == "Download update");
            CHECK(countOf(sw.calls, "downloadStart:9.9.9") == 0);
            sd.updatePrimaryClicked();
            CHECK(countOf(sw.calls, "downloadStart:9.9.9") == 1);

            // 6. Downloaded and ready, and a setup is running: no second setup is started.
            sw.downloadReady = true;
            sw.downloadOutcome.ok = true;
            sw.downloadOutcome.path = "C:\\temp\\foxsdr-setup-9.9.9.exe";
            sd.poll({});
            CHECK(sd.card().primary == "Install now and restart");
            sw.setupPids = {99};
            sw.setupShowOk = false;                                     // ... and Windows will not bring it forward: say where to click
            sd.updatePrimaryClicked();
            CHECK(countOf(sw.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 0);
            CHECK(sd.card().primary == kShowKey);
            CHECK(sd.card().note == kRunning + "\n" + kTaskbar);
            sw.setupPids.clear();
            sw.now += 10;
            sd.poll({});
            CHECK(sd.card().primary == "Install now and restart");      // what was downloaded is still there to install
            CHECK(sd.card().note == "Downloaded and verified.");

            // 6b. THE SETUP THIS WINDOW IS ITSELF STARTING is not "already running": a check answered while it starts (the channel changed at that moment) must not
            // take the card over, or the window would never close for its own installer.
            {
                FakeWorld iw;
                int iclosed = 0;
                HostDuties id(iw, [&] { ++iclosed; });
                iw.facts["fact.config.interface"] = interfaceDoc(true, true);
                id.start(interactive());
                iw.checkReady = true;
                iw.checkOutcome.ok = true;
                iw.checkOutcome.info = newerInfo();
                id.poll({});
                id.updatePrimaryClicked();
                iw.downloadReady = true;
                iw.downloadOutcome.ok = true;
                iw.downloadOutcome.path = "C:\\temp\\foxsdr-setup-9.9.9.exe";
                id.poll({});
                id.updatePrimaryClicked();
                CHECK(countOf(iw.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 1);
                iw.setupPids = {123};                                   // its own setup has appeared
                id.updateSettingChanged();                              // ... and the check is asked again
                iw.checkReady = true;
                id.poll({});
                CHECK(countOf(iw.calls, "setupShow") == 0);
                iw.installerReady = true;
                iw.installerStarted = true;
                id.poll({});
                CHECK(iclosed == 1);
            }

            // 7. Nothing newer is offered (the new version, started by the setup's own last page): a setup still closing is left alone.
            FakeWorld nw;
            HostDuties nd(nw, [] {});
            nw.facts["fact.config.interface"] = interfaceDoc(true, true);
            nd.start(interactive());
            nw.setupPids = {5};
            nw.checkReady = true;
            nw.checkOutcome.ok = true;
            nw.checkOutcome.info = newerInfo();
            nw.checkOutcome.info.newer = false;
            nd.poll({});
            CHECK(!nd.card().shown);
            CHECK(countOf(nw.calls, "setupShow") == 0);
        }

        FakeWorld k;
        HostDuties m(k, [] {});
        k.facts["fact.config.interface"] = interfaceDoc(true, true);
        m.start(interactive());
        k.checkReady = true;
        k.checkOutcome.ok = false;
        k.checkOutcome.error = "no network";
        m.poll({});
        CHECK(!m.card().shown);                                    // a failed check is never a banner: the user did not ask
        CHECK(!m.takeCardChange());
        CHECK(anyContains(k.said, "no network"));

        FakeWorld o;
        HostDuties q(o, [] {});
        o.facts["fact.config.interface"] = interfaceDoc(true, true);
        q.start(interactive());
        o.checkReady = true;
        o.checkOutcome.ok = true;
        o.checkOutcome.info = newerInfo();
        o.checkOutcome.info.newer = false;                         // the newest version is already running
        q.poll({});
        CHECK(!q.card().shown);
    }

    // ---- the console's close request, the sentinel's beat and the radio ----
    {
        FakeWorld w;
        int closed = 0;
        HostDuties d(w, [&] { ++closed; });
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        d.windowUp();
        CHECK(at(w.calls, w.calls.empty() ? 0 : w.calls.size() - 1) == "phase:awaiting-first-frame");
        TickInput opening;
        opening.deviceOpening = true;
        d.poll(opening);
        d.poll({});
        CHECK(countOf(w.calls, "radioOpening:1") == 1);
        CHECK(countOf(w.calls, "radioOpening:0") == 1);
        CHECK(countOf(w.calls, "beat") == 2);
        CHECK(countOf(w.calls, "sendersPoll") == 2);
        w.consoleClose = true;
        d.poll({});
        d.poll({});
        CHECK(closed == 1);                                        // Ctrl+C or a closing console ends the event loop, once
        CHECK(anyContains(w.said, "console"));

        FakeWorld c;
        HostDuties e(c, [] {});
        c.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        for (int i = 0; i < 301; ++i) { e.poll({}); }
        CHECK(countOf(c.calls, "sentinelPoll") == 3);              // ticks 0, 150 and 300
        CHECK(countOf(c.calls, "beat") == 301);
        CHECK(e.ticks() == 301);
    }

    // ---- the exit: the order, and what is kept ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        const core::UploadPolicyState mem = someMemory();
        w.facts["fact.config.interface"] = interfaceDoc(true, true, "beta", &mem);
        tellFacts(w);
        d.start(interactive());
        d.windowUp();
        d.poll({});
        CHECK(d.sweepRunning());
        // the sweep sent a report: the dedup and rate-limit memory moved
        core::UploadPolicyState after = mem;
        core::noteSent(after, "BBBBBBBBBBBBBBBB", 1'800'000'100ull);
        w.sweepOutcome.considered = 1;
        w.sweepOutcome.sent = 1;
        w.sweepOutcome.state = after;
        w.calls.clear();
        d.finish();
        w.calls.push_back("service.stop");                         // the host stops the service between finish() and closed()
        d.closed();
        CHECK((w.calls == Lines{"phase:shutdown-begun", "sweepStop", "sendersCancel", "downloadCancel", "submitInterfaceHalf", "service.stop",
                                "phase:shutdown-closing-window", "phase:finished", "updateCheckReap"}));
        CHECK(anyContains(w.diagged, "crash upload: 1 considered, 1 sent"));
        CHECK(anyContains(w.diagged, "event loop ended after 1 ticks; shutting down"));

        // the document the engine is handed is the half it served, with the sweep's memory in it
        CHECK(w.submitted.size() == 1);
        core::AppConfig back;
        std::string error;
        CHECK(core::parseInterfaceHalf(at(w.submitted, 0), back, error));
        CHECK(back.crashUploadRecent == core::encodePolicyRecent(after));
        CHECK(back.crashUploadWindowStart == after.windowStart);
        CHECK(back.crashUploadWindowCount == after.windowCount);
        CHECK(back.crashUploadBlockedUntil == after.blockedUntil);
        CHECK(back.updateChannel == "beta");                       // everything else of the half is as it was served
        CHECK(back.diagnosticsEnabled);
        CHECK(back.updateCheckEnabled);
        CHECK(d.crashMemory().windowCount == after.windowCount);
    }
    {
        // a sweep that changed nothing hands nothing back: the engine's copy stands
        FakeWorld w;
        HostDuties d(w, [] {});
        const core::UploadPolicyState mem = someMemory();
        w.facts["fact.config.interface"] = interfaceDoc(true, true, "stable", &mem);
        tellFacts(w);
        d.start(interactive());
        d.poll({});
        w.sweepOutcome.state = mem;
        d.finish();
        CHECK(countOf(w.calls, "sweepStop") == 1);
        CHECK(countOf(w.calls, "submitInterfaceHalf") == 0);

        // a run that never swept: nothing to stop, nothing to hand back, and the order is the order
        FakeWorld n;
        HostDuties e(n, [] {});
        n.facts["fact.config.interface"] = interfaceDoc(false, true);
        e.start(interactive());
        n.calls.clear();
        e.finish();
        n.calls.push_back("service.stop");
        e.closed();
        CHECK((n.calls == Lines{"phase:shutdown-begun", "sendersCancel", "downloadCancel", "service.stop", "phase:shutdown-closing-window",
                                "phase:finished", "updateCheckReap"}));

        // THE TABLE SERVED NO HALF: there is no baseline to hand back, and a half built from defaults would put the defaults over the
        // engine's copy of every window rectangle and switch, so nothing is handed back however the sweep ended
        FakeWorld u;
        HostDuties f(u, [] {});
        tellFacts(u);
        f.start(interactive());
        CHECK(anyContains(u.said, "did not serve"));
        f.poll({});
        CHECK(f.sweepRunning());                                   // the defaults stand: Diagnostics on, with a folder
        core::UploadPolicyState moved;
        core::noteSent(moved, "CCCCCCCCCCCCCCCC", 1'800'000'200ull);
        u.sweepOutcome.state = moved;
        f.finish();
        CHECK(countOf(u.calls, "sweepStop") == 1);
        CHECK(countOf(u.calls, "submitInterfaceHalf") == 0);
        CHECK(f.crashMemory().windowCount == moved.windowCount);   // still kept in memory for the log

        // THE ENGINE REFUSES THE DOCUMENT (a full queue, a session without the grant): said, never fatal
        FakeWorld r;
        HostDuties g(r, [] {});
        const core::UploadPolicyState served = someMemory();
        r.facts["fact.config.interface"] = interfaceDoc(true, true, "stable", &served);
        tellFacts(r);
        g.start(interactive());
        g.poll({});
        r.sweepOutcome.state = moved;
        r.submitOk = false;
        g.finish();
        CHECK(countOf(r.calls, "submitInterfaceHalf") == 1);
        CHECK(anyContains(r.said, "not taken by the engine"));
    }

    // ---- an unclean last run is said ----
    {
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        DutyStart s = interactive();
        s.lastRunUnclean = true;
        d.start(s);
        CHECK(anyContains(w.said, "did not end normally"));
        FakeWorld c;
        HostDuties e(c, [] {});
        c.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        CHECK(!anyContains(c.said, "did not end normally"));
    }

    // ---- the real world, without a table ----
    {
        setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", "");
        LiveWorld w(nullptr, nullptr);
        std::string v = "stale";
        CHECK(!w.fact("fact.config.interface", v));
        CHECK(v.empty());
        CHECK(!w.submitInterfaceHalf("{}"));
        CHECK(w.nowEpoch() > 1'600'000'000ull);
        CHECK(!w.inPackage());
        CHECK(!w.manifestSeam());
        CHECK(!w.consoleCloseRequested());                         // no handler is installed in a test
        CHECK(w.crashEndpoint().rfind("http", 0) == 0);
        w.sendersPoll(w.nowEpoch());                               // idle senders: nothing to poll, nothing to cancel, nothing thrown
        w.sendersCancel();
        w.sendersCancel();
        w.phase(core::breadcrumb::Phase::Running);                 // no page attached in a test: every call is a pointer test
        w.beat();
        w.radioOpening(true);
        w.radioOpening(false);
        CHECK(w.sweepStop().considered == 0);                      // nothing was started
    }

    // ---- the real sweep over an empty folder: no report, no request ----
    {
        const fs::path crashDir = scratchDir() / "crashes";
        std::error_code ec;
        fs::create_directories(crashDir, ec);
        LiveWorld w(nullptr, nullptr);
        core::SweepParams p;
        p.crashDir = crashDir.string();
        p.url = "http://127.0.0.1:9/never";                        // nothing listens there, and there is nothing to send
        p.enabled = true;
        w.sweepStart(p);
        const core::SweepOutcome out = w.sweepStop();
        CHECK(out.considered == 0);
        CHECK(out.sent == 0);
        CHECK(out.failed == 0);
        CHECK(w.sweepStop().considered == 0);                      // stopping twice is safe
    }

    // ---- the real update check over a canned manifest, and the card it makes ----
    {
        const fs::path manifest = scratchDir() / "update.json";
        const std::string body = std::string("{\"version\":\"9.9.9\",\"url\":\"https://foxsdr.com/download/foxsdr-setup-9.9.9.exe\",\"sha256\":\"") +
                                 std::string(64, 'a') +
                                 "\",\"size\":30000000,\"notes\":[{\"version\":\"9.9.9\",\"date\":\"2026-11-03\",\"critical\":false,"
                                 "\"notes\":[\"one\",\"two\"]}]}";
        writeFile(manifest, body);
        setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", manifest.string());
        {
            LiveWorld w(nullptr, nullptr);
            CHECK(w.manifestSeam());
            w.updateCheckStart("0.99.104", "");
            core::UpdateCheckOutcome out;
            bool got = false;
            for (int i = 0; i < 500 && !got; ++i) {
                got = w.updateCheckPoll(out);
                if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            }
            CHECK(got);
            CHECK(out.ok);
            CHECK(out.info.newer);
            CHECK(out.info.version == "9.9.9");
            UpdateView v;
            v.enabled = true;
            v.installerHere = true;
            v.info = out.info;
            const UpdateCardModel c = updateCardFor(v);
            CHECK(c.shown);
            CHECK(c.headline == "FoxSDR 9.9.9 is available");
            CHECK((c.notes == Lines{"9.9.9", "one", "two"}));
            CHECK(c.note == "30.0 MB, verified against its published checksum before anything runs");
        }
        {
            // THE WHOLE PATH, with real threads and no network: the duties over the real world in a bounded run that set the seam
            LiveWorld w(nullptr, nullptr);
            int closed = 0;
            HostDuties d(w, [&] { ++closed; });
            DutyStart s = bounded(5);
            s.configPath.clear();
            s.configLoaded = false;
            d.start(s);
            bool shown = false;
            for (int i = 0; i < 500 && !shown; ++i) {
                d.poll({});
                shown = d.card().shown;
                if (!shown) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            }
            CHECK(shown);
            CHECK(d.takeCardChange());
            CHECK(d.card().headline == "FoxSDR 9.9.9 is available");
            d.finish();
            d.closed();
            CHECK(closed == 0);
        }
        // a canned answer that is not newer, and one that cannot be read
        writeFile(manifest, std::string("{\"version\":\"0.0.1\",\"url\":\"https://foxsdr.com/download/foxsdr-setup-0.0.1.exe\",\"sha256\":\"") +
                                std::string(64, 'b') + "\"}");
        {
            LiveWorld w(nullptr, nullptr);
            w.updateCheckStart("0.99.104", "");
            core::UpdateCheckOutcome out;
            bool got = false;
            for (int i = 0; i < 500 && !got; ++i) {
                got = w.updateCheckPoll(out);
                if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            }
            CHECK(got);
            CHECK(out.ok);
            CHECK(!out.info.newer);
            UpdateView v;
            v.enabled = true;
            v.installerHere = true;
            v.info = out.info;
            CHECK(!updateCardFor(v).shown);
        }
        setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", (scratchDir() / "no-such-manifest.json").string());
        {
            LiveWorld w(nullptr, nullptr);
            w.updateCheckStart("0.99.104", "");
            core::UpdateCheckOutcome out;
            bool got = false;
            for (int i = 0; i < 500 && !got; ++i) {
                got = w.updateCheckPoll(out);
                if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
            }
            CHECK(got);
            CHECK(!out.ok);
            CHECK(out.error == "the canned update manifest could not be read");
        }
        setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", "");
    }

    // ---- the real download refuses before it connects: another host, and nothing newer ----
    {
        LiveWorld w(nullptr, nullptr);
        core::UpdateInfo elsewhere = newerInfo();
        elsewhere.url = "https://evil.example.test/foxsdr-setup-9.9.9.exe";
        w.downloadStart(elsewhere);
        DownloadOutcome out;
        bool got = false;
        for (int i = 0; i < 500 && !got; ++i) {
            got = w.downloadPoll(out);
            if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(got);
        CHECK(!out.ok);
        CHECK(out.error.find("not on foxsdr.com") != std::string::npos);
        CHECK(out.path.empty());
        CHECK(!w.downloadPoll(out));                               // answered once

        core::UpdateInfo nothing = newerInfo();
        nothing.newer = false;
        w.downloadStart(nothing);
        got = false;
        for (int i = 0; i < 500 && !got; ++i) {
            got = w.downloadPoll(out);
            if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(got);
        CHECK(!out.ok);
        CHECK(out.error == "there is no update to download");
        w.downloadCancel();
    }

    // ---- the installer's launch is on a worker and answers once (the launcher is the test's: nothing is started) ----
    {
        LiveWorld w(nullptr, nullptr);
        std::vector<std::string> launched;
        w.setInstallerLauncher([&](const std::string& path) {
            launched.push_back(path);
            return path.find("good") != std::string::npos;
        });
        bool started = true;
        CHECK(!w.installerPoll(started));                          // nothing launched yet
        w.installerStart("C:\\temp\\good.exe");
        bool got = false;
        for (int i = 0; i < 500 && !got; ++i) {
            got = w.installerPoll(started);
            if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(got);
        CHECK(started);
        CHECK(!w.installerPoll(started));
        w.installerStart("C:\\temp\\bad.exe");
        got = false;
        for (int i = 0; i < 500 && !got; ++i) {
            got = w.installerPoll(started);
            if (!got) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        CHECK(got);
        CHECK(!started);
        CHECK((launched == Lines{"C:\\temp\\good.exe", "C:\\temp\\bad.exe"}));
    }

    // ---- main.cpp holds the contract's order, from its text (as tests/test_engine_service_order.cpp holds src/main.cpp's) ----
    {
        std::ifstream in(std::string(FOXSDR_SLINT_SOURCE_DIR) + "/main.cpp", std::ios::binary);
        std::stringstream buffer;
        buffer << in.rdbuf();
        const std::string raw = buffer.str();
        CHECK(!raw.empty());
        // the code without its // comments (a string literal's // is left alone)
        std::string code;
        {
            std::istringstream lines(raw);
            std::string line;
            while (std::getline(lines, line)) {
                bool quoted = false;
                std::size_t cut = std::string::npos;
                for (std::size_t i = 0; i + 1 < line.size(); ++i) {
                    if (line[i] == '\\' && quoted) { ++i; continue; }
                    if (line[i] == '"') { quoted = !quoted; }
                    if (!quoted && line[i] == '/' && line[i + 1] == '/') { cut = i; break; }
                }
                code += (cut == std::string::npos ? line : line.substr(0, cut)) + "\n";
            }
        }
        const char* order[] = {"bootProcess(",       "EngineService service(", "service.acquireConfig(", "service.restore()",
                               "open_session(",      "service.start(",         "duties.start(",          "duties.windowUp()",
                               "run_event_loop()",   "duties.finish()",        "service.stop()",         "duties.closed()",
                               "api->close_session(session)"};   // the session last: closed earlier, it would drop the half finish() queued
        std::size_t last = 0;
        bool increasing = true;
        for (const char* token : order) {
            const std::size_t at = code.find(token, last);
            if (at == std::string::npos) {
                std::printf("main.cpp: \"%s\" is missing or out of order\n", token);
                increasing = false;
                break;
            }
            last = at;
        }
        CHECK(increasing);
        // what bootProcess owns now is gone from the window's main
        CHECK(code.find("FOXSDR_SLINT_CONFIG") == std::string::npos);
        CHECK(code.find("FOXSDR_SLINT_REAL") == std::string::npos);
        CHECK(code.find("slint-preview") == std::string::npos);
        CHECK(code.find("set_preview(true)") == std::string::npos);
        CHECK(code.find("set_preview(false)") != std::string::npos);
        // the window does not clear the update card behind the duties' back
        CHECK(code.find("set_update_shown(false)") == std::string::npos);
    }

    // ---- THE REAL TABLE: the half the engine serves is handed back with the sweep's memory, and the file the stop writes holds it ----
    // A real EngineService on a settings file of its own (main.cpp's order: restore, session, start), the real LiveWorld over its table, and a
    // sweep that is the test's (nothing is sent): what is real is the read of fact.config.interface, the facts that start the sweep, the
    // FOXAPP_OP_INTERFACE_CONFIG submit, the service's final pass and the save that follows it. `closeEarly` closes the session between
    // finish() and the stop, which main.cpp does not do - to see what that order would cost.
    struct MovedSweepWorld : LiveWorld {
        using LiveWorld::LiveWorld;
        bool started = false;
        core::SweepParams params;
        core::SweepOutcome outcome;
        void sweepStart(const core::SweepParams& p) override { started = true; params = p; }
        core::SweepOutcome sweepStop() override { return outcome; }
    };
    struct RealTable {
        bool ran = false;
        bool swept = false;
        bool memoryFromFile = false;
        bool newSignatureInFile = false;
        bool earlierSignatureInFile = false;
        bool windowCountInFile = false;
        bool cleanMarker = false;
    };
    const auto realTable = [&](const char* dirName, bool closeEarly) {
        RealTable r;
        const fs::path settings = scratchDir() / dirName / "config.json";
        std::error_code ec;
        fs::create_directories(settings.parent_path(), ec);
        // the file the engine will load: the crash-upload memory as an earlier run left it
        const core::UploadPolicyState earlier = someMemory();
        {
            core::AppConfig seeded;
            seeded.crashUploadRecent = core::encodePolicyRecent(earlier);
            seeded.crashUploadWindowStart = earlier.windowStart;
            seeded.crashUploadWindowCount = earlier.windowCount;
            seeded.volume = 0.0;
            std::string error;
            CHECK(core::ConfigStore::save(settings.string(), seeded, error));
        }
        cascade::engine::WindowServiceRun run;
        run.configPath = settings.string();
        run.frames = 0;                        // a bounded run: no receiver, no heartbeat, no network
        cascade::engine::ServiceOptions options = cascade::engine::windowServiceOptions(run);
        options.stepped = false;               // as main.cpp: this window has no pass to step
        cascade::engine::EngineService service(options);
        const cascade::engine::EngineService::Restored restored = service.restore();
        CHECK(restored.loaded);
        const FoxEngineApi* api = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
        FoxEngine* handle = service.engine().apiHandle();
        CHECK(api != nullptr);
        CHECK(handle != nullptr);
        FoxSession* session = nullptr;
        if (api != nullptr && handle != nullptr) {
            FoxSessionParams sp{};
            sp.structSize = sizeof(sp);
            sp.flags = FOXAPI_SESSION_LOCAL | FOXAPI_SESSION_FRAME;
            sp.grants = FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS;
            sp.clientName = "test_slint_duties";
            sp.clientVersion = "0";
            CHECK(api->open_session(handle, &sp, &session) == FOXAPI_OK);
        }
        std::string why;
        const bool started = session != nullptr && service.start(why);
        CHECK(started);
        if (!started) {
            if (session != nullptr) { service.stop(); api->close_session(session); }
            return r;
        }
        r.ran = true;
        MovedSweepWorld world(api, session);
        HostDuties duties(world, [] {});
        DutyStart s = interactive();
        s.configPath = settings.string();
        s.configLoaded = restored.loaded;
        s.diagnosticsDir = (scratchDir() / "crashes").string();
        s.frames = 0;
        s.lastRunUnclean = restored.lastRunUnclean;
        duties.start(s);
        // the engine's first publish makes the telemetry facts answer; the sweep starts on the poll that sees them
        for (int i = 0; i < 500 && !world.started; ++i) {
            duties.poll({});
            if (!world.started) { std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
        }
        r.swept = world.started;
        // the memory the sweep starts from is the file's, through the table
        r.memoryFromFile = world.params.state.recent == earlier.recent && world.params.state.windowCount == earlier.windowCount &&
                           world.params.crashDir == s.diagnosticsDir;
        core::UploadPolicyState moved = earlier;
        core::noteSent(moved, "DDDDDDDDDDDDDDDD", 1'800'000'300ull);
        world.outcome.considered = 1;
        world.outcome.sent = 1;
        world.outcome.state = moved;
        duties.finish();
        if (closeEarly) { api->close_session(session); }
        service.stop();                        // one whole pass first, which applies the half; then the final-state save
        duties.closed();
        if (!closeEarly) { api->close_session(session); }
        std::string text;
        {
            std::ifstream in(settings, std::ios::binary);
            std::stringstream buffer;
            buffer << in.rdbuf();
            text = buffer.str();
        }
        r.newSignatureInFile = text.find("DDDDDDDDDDDDDDDD 1800000300") != std::string::npos;
        r.earlierSignatureInFile = text.find("AAAAAAAAAAAAAAAA 1799990000") != std::string::npos;
        core::AppConfig reread;
        std::string error;
        CHECK(core::ConfigStore::load(settings.string(), reread, error));
        r.windowCountInFile = reread.crashUploadWindowCount == moved.windowCount;
        r.cleanMarker = reread.telemetryCleanExit;
        return r;
    };
    {
        const RealTable good = realTable("engine", false);
        CHECK(good.ran);
        CHECK(good.swept);
        CHECK(good.memoryFromFile);
        CHECK(good.newSignatureInFile);        // the new signature is in the file the stop wrote
        CHECK(good.earlierSignatureInFile);    // and the earlier one, kept
        CHECK(good.windowCountInFile);
        CHECK(good.cleanMarker);               // the stop wrote the clean-exit marker
        // WHY MAIN CLOSES THE SESSION LAST (measured here, against the real engine): a session closed before the stop drops what it had queued
        // (the table says so: only the commands that make the transmitter safer are still applied), and the half finish() handed over is one
        // of the commands that is dropped - the sweep's memory would never reach the file.
        const RealTable early = realTable("engine-early", true);
        CHECK(early.ran);
        CHECK(early.swept);
        CHECK(!early.newSignatureInFile);
    }

    // ---- the SYSTEM bank's door (docs 6.39): the half the bank reads and saves, the diagnostics switches, the update check re-asked ----
    {
        const auto docOf = [](const std::string& document) {
            core::AppConfig parsed;
            std::string error;
            CHECK(core::parseInterfaceHalf(document, parsed, error));
            return parsed;
        };
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        CHECK(d.interfaceHalf().diagnosticsEnabled && d.interfaceHalf().updateCheckEnabled && d.interfaceHalf().uiTheme == "today");
        CHECK(w.submitted.empty());

        // the first save goes at once: the whole half, with the one change in it
        core::AppConfig half = d.interfaceHalf();
        half.uiTheme = "night";
        CHECK(d.saveInterfaceHalf(half));
        CHECK(w.submitted.size() == 1);
        CHECK(d.interfaceHalf().uiTheme == "night");
        CHECK(docOf(w.submitted.back()).uiTheme == "night" && docOf(w.submitted.back()).diagnosticsEnabled);
        // a second inside the gap is kept and held: the next poll that is a gap later sends it, with both changes
        half.interfaceScale = "150";
        CHECK(!d.saveInterfaceHalf(half));
        CHECK(w.submitted.size() == 1 && d.interfaceHalf().interfaceScale == "150");
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks - 2; ++i) { d.poll({}); }
        CHECK(w.submitted.size() == 1);
        d.poll({});
        d.poll({});
        CHECK(w.submitted.size() == 2);
        CHECK(docOf(w.submitted.back()).interfaceScale == "150" && docOf(w.submitted.back()).uiTheme == "night");
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks * 2; ++i) { d.poll({}); }
        CHECK(w.submitted.size() == 2);   // nothing held, nothing sent
        // a slider dragged every tick sends once per gap, and the last value is never lost
        for (int i = 0; i < 30; ++i) {
            half.dbMin = -150.f + static_cast<float>(i);
            (void)d.saveInterfaceHalf(half);
            d.poll({});
        }
        const std::size_t afterDrag = w.submitted.size();
        CHECK(afterDrag >= 4 && afterDrag <= 2 + 30 / HostDuties::kInterfaceSendGapTicks + 3);   // about one document per gap, not thirty
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks * 3; ++i) { d.poll({}); }
        CHECK(docOf(w.submitted.back()).dbMin == -121.f);
        // the Diagnostics switch is not made to wait
        half.dbMin = -100.f;
        CHECK(d.saveInterfaceHalf(half));   // the gap has passed: at once
        const std::size_t before = w.submitted.size();
        half.dbMin = -99.f;
        CHECK(!d.saveInterfaceHalf(half));  // inside the gap: held
        CHECK(w.submitted.size() == before);
        half.diagnosticsEnabled = false;
        CHECK(d.saveInterfaceHalf(half));   // a flip of the switch goes at once, with everything held
        CHECK(w.submitted.size() == before + 1 && !docOf(w.submitted.back()).diagnosticsEnabled && docOf(w.submitted.back()).dbMin == -99.f);
        // what is still held when the loop ends goes with the exit's last half
        half.uiTheme = "glass";
        (void)d.saveInterfaceHalf(half);
        const std::size_t beforeFinish = w.submitted.size();
        d.finish();
        CHECK(w.submitted.size() == beforeFinish + 1 && docOf(w.submitted.back()).uiTheme == "glass");
        // ...and nothing is sent twice
        FakeWorld q;
        HostDuties e(q, [] {});
        q.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        e.finish();
        CHECK(q.submitted.empty());   // nothing changed, the sweep's memory did not move: nothing to hand back
    }
    {
        // a half the engine did not serve is kept for the window and never handed over (the defaults would go over the engine's copy)
        FakeWorld w;
        HostDuties d(w, [] {});
        DutyStart hermetic = bounded(3);
        hermetic.configPath.clear();
        hermetic.configLoaded = false;
        d.start(hermetic);
        core::AppConfig half = d.interfaceHalf();
        half.uiTheme = "field";
        CHECK(!d.saveInterfaceHalf(half));
        CHECK(d.interfaceHalf().uiTheme == "field");
        CHECK(w.submitted.empty() && anyContains(w.said, "kept for this run and not saved"));
        d.finish();
        CHECK(w.submitted.empty());
        // an engine that refuses the document is asked again a gap later, and the refusal is said once
        FakeWorld r;
        HostDuties f(r, [] {});
        r.facts["fact.config.interface"] = interfaceDoc(true, true);
        f.start(interactive());
        r.submitOk = false;
        core::AppConfig h2 = f.interfaceHalf();
        h2.uiTheme = "daylight";
        CHECK(!f.saveInterfaceHalf(h2));
        CHECK(r.submitted.size() == 1);
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks * 3; ++i) { f.poll({}); }
        CHECK(r.submitted.size() >= 3 && countOf(r.said, "config: the interface's half of the settings was not taken by the engine; asking again later") == 1);
        r.submitOk = true;
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks; ++i) { f.poll({}); }
        const std::size_t taken = r.submitted.size();
        for (int i = 0; i < HostDuties::kInterfaceSendGapTicks * 2; ++i) { f.poll({}); }
        CHECK(r.submitted.size() == taken);   // taken: no longer held
    }
    {
        // TWO RUNNING COPIES (brief 83, review 4 D1): the copy that holds the settings lock follows a switch another copy turned OFF. The engine says so through fact.consent.generation and serves the
        // half with the new values; the duties do what the person's own click would have done: the crash handler, the sweep (stopped, and not started again), the update check.
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        w.facts["fact.consent.holder"] = "1";
        w.facts["fact.consent.generation"] = "0";
        tellFacts(w);
        d.start(interactive());
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 1);
        CHECK(d.sweepRunning());
        // nothing moved: a poll that sees the same generation does nothing
        for (int i = 0; i < kConsentFollowEveryTicks * 2; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:0:0") == 0);
        // another copy turned Diagnostics and the update check OFF; the engine adopted it and moved the generation
        w.facts["fact.config.interface"] = interfaceDoc(false, false);
        w.facts["fact.consent.generation"] = "1";
        for (int i = 0; i < kConsentFollowEveryTicks + 1; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:0:0") == 1);   // the crash handler (and, in the real world, the log file and the sentinel)
        CHECK(countOf(w.calls, "sweepStop") == 1);                      // the running sweep is stopped
        CHECK(!d.sweepRunning());
        CHECK(!d.interfaceHalf().diagnosticsEnabled && !d.interfaceHalf().updateCheckEnabled);
        for (int i = 0; i < 40; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "sweepStart") == 1);                     // and none starts while it is off
        CHECK(countOf(w.calls, "submitInterfaceHalf") == 0);            // nothing is sent back: the engine already holds these values
        // and ON again by another copy's click: adopted too, and a sweep starts with no restart
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        w.facts["fact.consent.generation"] = "2";
        for (int i = 0; i < kConsentFollowEveryTicks + 2; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:1:0") >= 1);
        CHECK(countOf(w.calls, "sweepStart") == 2);
    }
    {
        // A COPY WITHOUT THE SETTINGS LOCK keeps both families off: no sweep and no update check, whatever the half says, and a switch turned on in its window starts neither
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        w.facts["fact.consent.holder"] = "0";
        tellFacts(w);
        d.start(interactive());
        for (int i = 0; i < 10; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "sweepStart") == 0);
        bool anyCheck = false;
        for (const std::string& c : w.calls) { if (c.rfind("updateCheckStart:", 0) == 0) { anyCheck = true; } }
        CHECK(!anyCheck);
        core::AppConfig half = d.interfaceHalf();
        half.diagnosticsEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        half.diagnosticsEnabled = true;
        half.updateCheckEnabled = true;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        d.updateSettingChanged();
        for (int i = 0; i < 10; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "sweepStart") == 0);
        for (const std::string& c : w.calls) { if (c.rfind("updateCheckStart:", 0) == 0) { anyCheck = true; } }
        CHECK(!anyCheck);
    }
    {
        // THE NEW WINDOW'S DIAGNOSTICS SWITCH, CLICKED MID-SESSION, ALSO STOPS THE SENTINEL AND THE DIAGNOSTIC LOG (review 4 D3), as the Classic window's click does; ON starts them again with no
        // restart; a run that may not write diagnostics (no folder) moves neither
        const fs::path root = scratchDir() / "d3";
        setEnv("FOXSDR_DIAG_DIR", (root / "diag").string());
        const fs::path logs = root / "logs";
        const fs::path crashes = root / "crashes";
        std::error_code mk;
        fs::create_directories(logs, mk);
        fs::create_directories(crashes, mk);
        core::DiagLog::instance().configure(logs.string(), true);
        core::SentinelOptions so;
        so.crashDir = crashes.string();
        so.logDir = logs.string();
        so.exePath = (root / "no-such-watcher.exe").string();   // a watcher that cannot start: the switch's flag is what is read
        core::sentinelConfigure(so);
        const auto reportsOff = [] { return (core::breadcrumb::read(core::breadcrumb::g_block.load()).flags & core::breadcrumb::kFlagReportsOff) != 0u; };
        CHECK(core::DiagLog::instance().fileEnabled());
        LiveWorld world(nullptr, nullptr);
        world.setDiagnosticsDir(crashes.string());
        world.applyDiagnosticsSwitches(false, false);
        CHECK(!core::DiagLog::instance().fileEnabled());        // the log file stops
        CHECK(reportsOff());                                    // the sentinel is told: nothing is written whatever happens next
        world.applyDiagnosticsSwitches(true, false);
        CHECK(core::DiagLog::instance().fileEnabled());         // and starts again with no restart
        CHECK(!reportsOff());
        LiveWorld bounded(nullptr, nullptr);                    // no diagnostics folder: this run may not write
        bounded.applyDiagnosticsSwitches(false, false);
        CHECK(core::DiagLog::instance().fileEnabled());
        CHECK(!reportsOff());
        core::DiagLog::instance().configure(std::string(), false);
        (void)core::sentinelSetEnabled(false);
        setEnv("FOXSDR_DIAG_DIR", "");
    }
    {
        // the diagnostics switches reach the crash handler with the user's minidump choice
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        core::AppConfig half = d.interfaceHalf();
        half.diagnosticsEnabled = true;
        half.diagnosticsMinidump = true;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:1:1") == 1);
        CHECK(anyContains(w.diagged, "diagnostics: recording on, memory dump on"));
        half.diagnosticsEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        CHECK(countOf(w.calls, "applyDiagnosticsSwitches:0:1") == 1);
    }
    {
        // DIAGNOSTICS SWITCHED OFF IN THE RUNNING PROGRAM STOPS THE SWEEP AT ONCE (owner's rule of 2026-11-24, report 61 gap: the sweep was armed once at launch and
        // never disarmed): the transfer is stopped and its memory kept, no new sweep starts while the switch is off, and switching on again starts one without a restart.
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        tellFacts(w);
        d.start(interactive());
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 1);
        CHECK(d.sweepRunning());
        w.sweepOutcome.considered = 2;
        core::AppConfig half = d.interfaceHalf();
        half.diagnosticsEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        CHECK(countOf(w.calls, "sweepStop") == 1);                 // the running sweep is stopped at the switch
        CHECK(!d.sweepRunning());
        for (int i = 0; i < 5; ++i) { d.poll({}); }
        CHECK(countOf(w.calls, "sweepStart") == 1);                // and none is started while the switch is off
        half.diagnosticsEnabled = true;
        (void)d.saveInterfaceHalf(half);
        d.diagnosticsChanged();
        d.poll({});
        CHECK(countOf(w.calls, "sweepStart") == 2);                // on again: a sweep, with no restart
        CHECK(d.sweepRunning());
        d.finish();
        CHECK(countOf(w.calls, "sweepStop") == 2);                 // the quit stops the second one as before
        // a switch moved OFF before the first sweep started: it never starts
        FakeWorld n;
        HostDuties e(n, [] {});
        n.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());                                     // the engine has not published yet: the sweep is armed and waiting
        core::AppConfig h2 = e.interfaceHalf();
        h2.diagnosticsEnabled = false;
        (void)e.saveInterfaceHalf(h2);
        e.diagnosticsChanged();
        tellFacts(n);
        for (int i = 0; i < 5; ++i) { e.poll({}); }
        CHECK(countOf(n.calls, "sweepStart") == 0);
        CHECK(countOf(n.calls, "sweepStop") == 0);                  // nothing was started, nothing to stop
    }
    {
        // the Updates tick and the channel: off discards the answer, on asks again, another channel asks again, a check in flight is left alone
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:") == 1);
        UpdateStatus s = d.updateStatus();
        CHECK(s.enabled && s.started && s.pending && !s.newer && !s.packaged && s.unseenMessages == 0);
        core::AppConfig half = d.interfaceHalf();
        half.updateChannel = "beta";
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();   // the first check is still out: its answer is the one wanted
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:beta") == 0);
        // the answer comes: an update, two team messages (one already marked Seen)
        core::UpdateInfo info = newerInfo();
        core::TeamMessage m1, m2;
        m1.id = "m1";
        m1.lines = {"hello"};
        m2.id = "m2";
        m2.lines = {"again"};
        info.messages = {m1, m2};
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = info;
        half = d.interfaceHalf();
        half.messagesSeen = {"m1"};
        (void)d.saveInterfaceHalf(half);
        d.poll({});
        s = d.updateStatus();
        CHECK(s.started && !s.pending && s.newer && s.critical && s.newVersion == "9.9.9" && s.error.empty() && s.unseenMessages == 1 && !s.dismissed);
        CHECK(d.card().shown);
        // "Not now" hides the card; "Show it again" brings it back
        d.updateDismissed();
        CHECK(d.updateStatus().dismissed && !d.card().shown);
        d.updateShowAgain();
        CHECK(!d.updateStatus().dismissed && d.card().shown);
        // the channel changed with nothing in flight: the answer is dropped and the check is asked again, for the channel chosen
        d.updateSettingChanged();
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:beta") == 1);
        s = d.updateStatus();
        CHECK(s.pending && !s.newer && s.newVersion.empty() && !d.card().shown);
        // off: the answer is discarded and nobody is asked
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = info;
        d.poll({});
        CHECK(d.updateStatus().newer);
        half = d.interfaceHalf();
        half.updateCheckEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();
        CHECK(!d.updateStatus().enabled && !d.updateStatus().newer && !d.card().shown && countOf(w.calls, "updateCheckStart:0.99.104:beta") == 1);
        // on again: a re-tick asks again
        half.updateCheckEnabled = true;
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();
        CHECK(countOf(w.calls, "updateCheckStart:0.99.104:beta") == 2 && d.updateStatus().pending);
        // a check that failed is said in the status (the card never shows it)
        w.checkReady = true;
        w.checkOutcome.ok = false;
        w.checkOutcome.error = "no route";
        d.poll({});
        s = d.updateStatus();
        CHECK(!s.pending && s.started && s.error == "no route" && !d.card().shown);

        // a Store copy and a bounded run ask nobody, however often the tick is toggled
        FakeWorld p;
        p.packaged = true;
        HostDuties e(p, [] {});
        p.facts["fact.config.interface"] = interfaceDoc(true, true);
        e.start(interactive());
        core::AppConfig ph = e.interfaceHalf();
        ph.updateCheckEnabled = false;
        (void)e.saveInterfaceHalf(ph);
        e.updateSettingChanged();
        ph.updateCheckEnabled = true;
        (void)e.saveInterfaceHalf(ph);
        e.updateSettingChanged();
        CHECK(countOf(p.calls, "updateCheckStart:0.99.104:") == 0 && e.updateStatus().packaged);   // never foxsdr.com
        CHECK(countOf(p.calls, "storeCheckStart") == 1);   // asked once at the start; the check is still out, so the re-tick leaves it alone (its answer is the one wanted)
        FakeWorld b;
        HostDuties f(b, [] {});
        b.facts["fact.config.interface"] = interfaceDoc(true, true);
        f.start(bounded(30));
        core::AppConfig bh = f.interfaceHalf();
        bh.updateChannel = "beta";
        (void)f.saveInterfaceHalf(bh);
        f.updateSettingChanged();
        CHECK(countOf(b.calls, "updateCheckStart:0.99.104:beta") == 0);
    }

    // ---- THE REMOTE FEATURE SWITCHES (0.99.118, the first-launch tour): a feature is allowed only while this session holds an answer from foxsdr.com that does not switch it off ----
    {
        // an answer arrives: the tour is ON only when the answer does not name it; before the answer it is off
        const auto answered = [](bool ok, const std::vector<std::string>& off, bool unreadable) {
            FakeWorld w;
            HostDuties d(w, [] {});
            w.facts["fact.config.interface"] = interfaceDoc(true, true);
            d.start(interactive());
            CHECK(!d.featureAllowed("tour"));            // asked, nothing answered yet
            d.poll({});
            CHECK(!d.featureAllowed("tour"));
            w.checkReady = true;
            w.checkOutcome.ok = ok;
            w.checkOutcome.info = newerInfo();
            w.checkOutcome.info.off = off;
            w.checkOutcome.info.offUnreadable = unreadable;
            if (!ok) { w.checkOutcome.error = "no route"; }
            d.poll({});
            return d.featureAllowed("tour");
        };
        CHECK(answered(true, {}, false));                 // ON
        CHECK(!answered(true, {"tour"}, false));          // OFF
        CHECK(answered(true, {"popup"}, false));          // another feature's switch
        CHECK(!answered(true, {}, true));                 // an unreadable switch
        CHECK(!answered(false, {}, false));               // UNREACHABLE: a failed check is no answer
    }
    {
        // nobody is asked: the Updates tick off, a second copy, a Store copy, a bounded run without a canned answer: never allowed
        FakeWorld off;
        HostDuties d(off, [] {});
        off.facts["fact.config.interface"] = interfaceDoc(true, false);
        d.start(interactive());
        off.checkReady = true;                            // even an answer lying about is not read
        off.checkOutcome.ok = true;
        d.poll({});
        CHECK(!d.featureAllowed("tour"));

        FakeWorld second;
        HostDuties e(second, [] {});
        second.facts["fact.config.interface"] = interfaceDoc(true, true);
        second.facts["fact.consent.holder"] = "0";
        e.start(interactive());
        second.checkReady = true;
        second.checkOutcome.ok = true;
        e.poll({});
        CHECK(!e.featureAllowed("tour"));

        FakeWorld store;
        store.packaged = true;
        HostDuties f(store, [] {});
        store.facts["fact.config.interface"] = interfaceDoc(true, true);
        f.start(interactive());
        store.storeCheckReady = true;
        store.storeCheckOutcome.ok = true;
        store.checkReady = true;
        store.checkOutcome.ok = true;
        f.poll({});
        CHECK(!f.featureAllowed("tour"));

        FakeWorld boundedRun;
        HostDuties g(boundedRun, [] {});
        boundedRun.facts["fact.config.interface"] = interfaceDoc(true, true);
        g.start(bounded(30));
        boundedRun.checkReady = true;
        boundedRun.checkOutcome.ok = true;
        g.poll({});
        CHECK(!g.featureAllowed("tour"));
    }
    {
        // the Updates tick switched off mid-session discards the answer, and with it the permission; a channel change asks again and waits for the new answer
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        w.checkReady = true;
        w.checkOutcome.ok = true;
        d.poll({});
        CHECK(d.featureAllowed("tour"));
        core::AppConfig half = d.interfaceHalf();
        half.updateChannel = "beta";
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();
        CHECK(!d.featureAllowed("tour"));
        w.checkReady = true;
        d.poll({});
        CHECK(d.featureAllowed("tour"));
        half.updateCheckEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();
        CHECK(!d.featureAllowed("tour"));
    }
    {
        // the tick switched off while the check is STILL OUT: its answer arrives all the same, and must allow nothing
        FakeWorld w;
        HostDuties d(w, [] {});
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        core::AppConfig half = d.interfaceHalf();
        half.updateCheckEnabled = false;
        (void)d.saveInterfaceHalf(half);
        d.updateSettingChanged();
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        d.poll({});
        CHECK(!d.featureAllowed("tour"));
    }

    // ---- window gaps, lane 1: the Microsoft Store banner ----
    {
        FakeWorld p;
        p.packaged = true;
        p.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties e(p, [] {});
        e.start(interactive());
        CHECK(countOf(p.calls, "storeCheckStart") == 1 && countOf(p.calls, "updateCheckStart:0.99.104:") == 0);
        CHECK(e.updateStatus().pending && !e.card().shown);                       // asked, no answer yet: nothing drawn

        p.storeCheckReady = true;
        p.storeCheckOutcome.ok = true;
        p.storeCheckOutcome.updates = 1;
        e.poll({});
        CHECK(!e.updateStatus().pending && e.updateStatus().storeOffered && !e.updateStatus().storeMandatory);
        CHECK(e.takeCardChange());
        CHECK(e.card().shown && !e.card().critical && e.card().headline == "FoxSDR update available from the Microsoft Store");
        CHECK(e.card().primary == "Install from the Microsoft Store" && e.card().note.find("Windows will ask you to confirm") != std::string::npos);
        CHECK(e.card().notes.empty() && e.card().progress < 0.f);                // no version number, no notes: the Store gives none

        e.updatePrimaryClicked();                                                // the key asks the Store to install
        CHECK(countOf(p.calls, "storeInstallStart") == 1 && e.updateStatus().storeInstalling);
        CHECK(e.card().primary.empty() && e.card().note.find("Waiting for Windows...") != std::string::npos);
        e.updatePrimaryClicked();                                                // no key while Windows is asked: a second press is nothing
        CHECK(countOf(p.calls, "storeInstallStart") == 1);

        p.storeInstallReady = true;
        p.storeInstallOutcome.result = core::StoreInstallResult::Cancelled;
        e.poll({});
        CHECK(!e.updateStatus().storeInstalling && e.card().note.find("You cancelled the update") != std::string::npos);
        CHECK(e.card().primary == "Install from the Microsoft Store");           // asks again after a cancel
        e.updatePrimaryClicked();
        CHECK(countOf(p.calls, "storeInstallStart") == 2);
        p.storeInstallReady = true;
        p.storeInstallOutcome.result = core::StoreInstallResult::Failed;
        p.storeInstallOutcome.reasonKey = "the Store refused";
        p.storeInstallOutcome.detail = "0x803F6107";
        e.poll({});
        CHECK(e.card().error == "could not install: the Store refused (0x803F6107)" && e.card().primary == "Install from the Microsoft Store");
        e.updatePrimaryClicked();
        p.storeInstallReady = true;
        p.storeInstallOutcome = core::StoreInstallOutcome{core::StoreInstallResult::Installed, nullptr, ""};
        e.poll({});
        CHECK(e.card().primary.empty() && e.card().note.find("Windows reports the update installed") != std::string::npos);
        e.updateDismissed();                                                     // Not now hides it for this launch
        CHECK(!e.card().shown);

        // a mandatory package is the red banner; a failed check is never a banner, only the Updates section's line
        FakeWorld m;
        m.packaged = true;
        m.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties f(m, [] {});
        f.start(interactive());
        m.storeCheckReady = true;
        m.storeCheckOutcome.ok = true;
        m.storeCheckOutcome.updates = 2;
        m.storeCheckOutcome.mandatory = true;
        f.poll({});
        CHECK(f.card().critical && f.card().headline == "Important FoxSDR update available from the Microsoft Store" && f.updateStatus().storeMandatory);

        FakeWorld bad;
        bad.packaged = true;
        bad.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties g(bad, [] {});
        g.start(interactive());
        bad.storeCheckReady = true;
        bad.storeCheckOutcome.ok = false;
        bad.storeCheckOutcome.error = "0x80070005: denied";
        g.poll({});
        CHECK(!g.card().shown && g.updateStatus().error == "0x80070005: denied" && !g.updateStatus().storeOffered);

        // "none" is an answer too: nothing offered, nothing drawn
        FakeWorld none;
        none.packaged = true;
        none.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties h(none, [] {});
        h.start(interactive());
        none.storeCheckReady = true;
        none.storeCheckOutcome.ok = true;
        none.storeCheckOutcome.updates = 0;
        h.poll({});
        CHECK(!h.card().shown && !h.updateStatus().storeOffered);
        h.updatePrimaryClicked();
        CHECK(countOf(none.calls, "storeInstallStart") == 0);                    // nothing to install: the key does nothing

        // a bounded run asks the Store only through its canned answer
        FakeWorld b1;
        b1.packaged = true;
        b1.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties i(b1, [] {});
        i.start(bounded(30));
        CHECK(countOf(b1.calls, "storeCheckStart") == 0);
        FakeWorld b2;
        b2.packaged = true;
        b2.storeSeamOn = true;
        b2.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties j(b2, [] {});
        j.start(bounded(30));
        CHECK(countOf(b2.calls, "storeCheckStart") == 1);

        // the updateCardFor of a Store view, as data
        UpdateView sv;
        sv.enabled = true;
        sv.packaged = true;
        sv.storeOffered = true;
        CHECK(updateCardFor(sv).shown);
        sv.enabled = false;
        CHECK(!updateCardFor(sv).shown);
        sv.enabled = true;
        sv.storeOffered = false;
        CHECK(!updateCardFor(sv).shown);
        sv.storeInstallDone = true;
        sv.storeOutcome.result = core::StoreInstallResult::NothingToInstall;
        CHECK(updateCardFor(sv).shown && updateCardFor(sv).primary.empty() && updateCardFor(sv).note == "The Microsoft Store has no update to install now.");
    }

    // ---- an update is never installed over a transmission (lane E14, 2026-11-30): both ways of installing refuse while keyed, and say so ----
    {
        const std::string kStop = "stop transmitting before installing the update";
        FakeWorld w;
        int closed = 0;
        HostDuties d(w, [&] { ++closed; });
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        d.start(interactive());
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        d.poll({});
        d.updatePrimaryClicked();
        w.downloadReady = true;
        w.downloadOutcome.ok = true;
        w.downloadOutcome.path = "C:\\temp\\foxsdr-setup-9.9.9.exe";
        d.poll({});
        CHECK(d.card().primary == "Install now and restart");

        w.keyed = true;
        d.updatePrimaryClicked();
        d.poll({});
        CHECK(countOf(w.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 0);
        CHECK(closed == 0);
        CHECK(d.card().error == kStop);
        CHECK(d.card().primary == "Install now and restart");      // still there to press once the key is up
        w.keyed = false;
        d.updatePrimaryClicked();
        CHECK(countOf(w.calls, "installerStart:C:\\temp\\foxsdr-setup-9.9.9.exe") == 1);
        CHECK(d.card().error.empty());

        FakeWorld p;
        p.packaged = true;
        p.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties e(p, [] {});
        e.start(interactive());
        p.storeCheckReady = true;
        p.storeCheckOutcome.ok = true;
        p.storeCheckOutcome.updates = 1;
        e.poll({});
        p.keyed = true;
        e.updatePrimaryClicked();
        CHECK(countOf(p.calls, "storeInstallStart") == 0);
        CHECK(!e.updateStatus().storeInstalling);
        CHECK(e.card().shown && e.card().error == kStop);
        CHECK(e.card().primary == "Install from the Microsoft Store");
        p.keyed = false;
        e.updatePrimaryClicked();
        CHECK(countOf(p.calls, "storeInstallStart") == 1);
        CHECK(e.card().error.empty());
    }

    // ---- window gaps, lane 1: the team message card and its Seen list ----
    {
        core::TeamMessage a, b;
        a.id = "AAAAAAAA"; a.date = "2026-11-01"; a.lines = {"one", "two"}; a.important = true;
        b.id = "BBBBBBBB"; b.lines = {"three"};
        const std::vector<core::TeamMessage> both = {a, b};
        TeamMessageModel m = teamMessageFor(true, false, both, {});
        CHECK(m.shown && m.id == "AAAAAAAA" && m.important && m.date == "2026-11-01" && m.lines.size() == 2 && m.more == 1);
        m = teamMessageFor(true, false, both, {"AAAAAAAA"});
        CHECK(m.shown && m.id == "BBBBBBBB" && !m.important && m.more == 0);
        CHECK(!teamMessageFor(true, false, both, {"AAAAAAAA", "BBBBBBBB"}).shown);   // all seen
        CHECK(!teamMessageFor(false, false, both, {}).shown);                         // the Updates tick is off: nobody was asked
        CHECK(!teamMessageFor(true, true, both, {}).shown);                           // a Store copy never hears one
        CHECK(!teamMessageFor(true, false, {}, {}).shown);
        // the list forgets what the service no longer carries, and is bounded, newest kept
        CHECK(seenAfterCheck({"AAAAAAAA", "ZZZZZZZZ"}, both) == std::vector<std::string>{"AAAAAAAA"});
        CHECK(seenAfterCheck({"AAAAAAAA"}, {}).empty());
        std::vector<std::string> many;
        for (std::size_t k = 0; k < core::AppConfig::kMaxMessagesSeen; ++k) { many.push_back("id" + std::to_string(k)); }
        const std::vector<std::string> grown = seenWith(many, "NEWEST");
        CHECK(grown.size() == core::AppConfig::kMaxMessagesSeen && grown.back() == "NEWEST" && grown.front() == "id1");
        CHECK(seenWith({"x"}, "x") == std::vector<std::string>{"x"});               // not twice

        // through the duties: the canned check names two messages; Seen saves the first at once and brings the second
        FakeWorld w;
        w.seam = true;
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties d(w, [] {});
        d.start(bounded(30));
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        w.checkOutcome.info.newer = false;
        w.checkOutcome.info.messages = both;
        d.poll({});
        CHECK(d.takeTeamChange() && d.teamMessage().shown && d.teamMessage().id == "AAAAAAAA");
        CHECK(d.updateStatus().unseenMessages == 2);
        const std::size_t sent = w.submitted.size();
        d.teamMessageSeen();
        CHECK(w.submitted.size() == sent + 1);                                        // saved at once
        CHECK(!w.submitted.empty() && w.submitted.back().find("AAAAAAAA") != std::string::npos);
        CHECK(d.takeTeamChange() && d.teamMessage().id == "BBBBBBBB" && d.updateStatus().unseenMessages == 1);
        d.teamMessageSeen();
        CHECK(d.takeTeamChange() && !d.teamMessage().shown && d.updateStatus().unseenMessages == 0);
        for (int k = 0; k <= HostDuties::kInterfaceSendGapTicks; ++k) { d.poll({}); }   // a press that follows another within the coalescing gap is held, then sent
        CHECK(w.submitted.size() == sent + 2);
        d.teamMessageSeen();                                                          // nothing shown: nothing saved
        for (int k = 0; k <= HostDuties::kInterfaceSendGapTicks; ++k) { d.poll({}); }
        CHECK(w.submitted.size() == sent + 2);

        // a start that has already seen one: only the other is shown; the Seen list keeps an id the answer still carries
        core::AppConfig seenCfg;
        seenCfg.updateCheckEnabled = true;
        seenCfg.messagesSeen = {"AAAAAAAA", "GONE0000"};
        FakeWorld v;
        v.seam = true;
        v.facts["fact.config.interface"] = core::serializeInterfaceHalf(seenCfg);
        HostDuties e(v, [] {});
        e.start(bounded(30));
        v.checkReady = true;
        v.checkOutcome.ok = true;
        v.checkOutcome.info = newerInfo();
        v.checkOutcome.info.messages = both;
        e.poll({});
        CHECK(e.teamMessage().id == "BBBBBBBB");
        CHECK(e.interfaceHalf().messagesSeen == std::vector<std::string>{"AAAAAAAA"});   // GONE0000 was withdrawn: forgotten, and saved
    }

    // ---- THE TEAM MESSAGE IN THE LANGUAGE IN USE (lane BL2, 0.99.121): the card shows the catalogue's own translation, follows a language change without a restart, and Seen is the one id ----
    {
        core::TeamMessage t, u;
        t.id = "TTTTTTTT"; t.date = "2026-12-11"; t.lines = {"English one", "English two"}; t.translations["de"] = {"Deutsch eins"}; t.translations["pt-BR"] = {"Brasil um"};
        u.id = "UUUUUUUU"; u.lines = {"Only English"};
        const std::vector<core::TeamMessage> two = {t, u};
        // the pure rule: one translation, whole; no code, English and a language with none are the English; pt-PT is not pt-BR
        CHECK(teamMessageFor(true, false, two, {}, "de").lines == std::vector<std::string>{"Deutsch eins"});
        CHECK(teamMessageFor(true, false, two, {}, "pt-BR").lines == std::vector<std::string>{"Brasil um"});
        CHECK(teamMessageFor(true, false, two, {}, "pt-PT").lines == t.lines);
        CHECK(teamMessageFor(true, false, two, {}, "ja").lines == t.lines);
        CHECK(teamMessageFor(true, false, two, {}, "en").lines == t.lines);
        CHECK(teamMessageFor(true, false, two, {}).lines == t.lines);
        CHECK(teamMessageFor(true, false, two, {}, "de").id == "TTTTTTTT" && teamMessageFor(true, false, two, {"TTTTTTTT"}, "de").lines == u.lines);   // the id and what is behind it do not depend on the language

        // through the duties, with the catalogue in force: the card is in German, a change of language moves it at the next tick (no restart, nothing sent), and back
        const std::string was = cascade::i18n::current();
        cascade::i18n::setLanguage("de");
        FakeWorld w;
        w.seam = true;
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties d(w, [] {});
        d.start(bounded(30));
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        w.checkOutcome.info.newer = false;
        w.checkOutcome.info.messages = two;
        d.poll({});
        CHECK(d.takeTeamChange() && d.teamMessage().shown && d.teamMessage().id == "TTTTTTTT" && d.teamMessage().lines == std::vector<std::string>{"Deutsch eins"});
        d.poll({});
        CHECK(!d.takeTeamChange());                                                       // a tick in the same language changes nothing
        cascade::i18n::setLanguage("ja");                                                 // a catalogue the message has no translation for: the English
        d.poll({});
        CHECK(d.takeTeamChange() && d.teamMessage().id == "TTTTTTTT" && d.teamMessage().lines == t.lines);
        cascade::i18n::setLanguage("pt-BR");
        d.poll({});
        CHECK(d.takeTeamChange() && d.teamMessage().lines == std::vector<std::string>{"Brasil um"});
        cascade::i18n::setLanguage("en");
        d.poll({});
        CHECK(d.takeTeamChange() && d.teamMessage().lines == t.lines);
        // Seen is by id, the same in every language: the saved list holds the one id, and the next message follows
        cascade::i18n::setLanguage("de");
        d.poll({});
        (void)d.takeTeamChange();
        const std::size_t sent = w.submitted.size();
        d.teamMessageSeen();
        CHECK(w.submitted.size() == sent + 1 && w.submitted.back().find("TTTTTTTT") != std::string::npos);
        CHECK(d.takeTeamChange() && d.teamMessage().id == "UUUUUUUU" && d.teamMessage().lines == u.lines);
        cascade::i18n::setLanguage(was);
    }

    // ---- THE POPUP FOR A MESSAGE TO ONE RADIO (0.99.110, core/radio_message.hpp) ----
    {
        core::radiomessage::resetForTest();
        const std::string salt = "0123456789abcdef";
        const std::string key = "nesdr-smart-v5:00A1B2C3";
        core::RadioMessage rm;
        rm.id = "rmaaaa1111";
        rm.date = "2026-11-19";
        rm.text = "Check the antenna";
        rm.salt = salt;
        rm.hash = core::radioMessageHash(salt, key);
        const core::KnownRadio mine{key, "NESDR Smart v5", "00A1B2C3"};

        // the pure rule: the sentence names the model and the LAST FOUR characters of the serial, never the whole serial
        RadioMessageModel pm = radioMessageFor(true, false, {rm}, {mine}, {});
        CHECK(pm.shown && pm.id == "rmaaaa1111" && pm.text == "Check the antenna" && pm.date == "2026-11-19");
        CHECK(pm.radio.find("NESDR Smart v5") != std::string::npos && pm.radio.find("B2C3") != std::string::npos && pm.radio.find("00A1") == std::string::npos);
        CHECK(!radioMessageFor(true, false, {rm}, {}, {}).shown);                 // no radio found
        CHECK(!radioMessageFor(false, false, {rm}, {mine}, {}).shown);            // the Updates tick is off
        CHECK(!radioMessageFor(true, true, {rm}, {mine}, {}).shown);              // a Store copy
        CHECK(!radioMessageFor(true, false, {rm}, {mine}, {"rmaaaa1111"}).shown);  // Seen

        // the Seen list after a check keeps the radio message ids the answer still names, in order, and forgets the ones it does not
        core::TeamMessage tm;
        tm.id = "team0001";
        tm.lines = {"x"};
        CHECK(seenAfterCheck({"team0001", "rmaaaa1111", "gone"}, {tm}, {rm}) == (std::vector<std::string>{"team0001", "rmaaaa1111"}));
        CHECK(seenAfterCheck({"rmaaaa1111"}, {}, {}).empty());

        // through the duties: the answer arrives BEFORE the radio is found (nothing shown), the radio is plugged in later (shown), Seen saves at once and clears it
        FakeWorld w;
        w.seam = true;
        w.facts["fact.config.interface"] = interfaceDoc(true, true);
        HostDuties d(w, [] {});
        d.start(bounded(30));
        w.checkReady = true;
        w.checkOutcome.ok = true;
        w.checkOutcome.info = newerInfo();
        w.checkOutcome.info.newer = false;
        w.checkOutcome.info.radioMessages = {rm};
        d.poll({});
        CHECK(!d.radioMessage().shown);
        core::radiomessage::noteRadio("airspy-hf-discovery:3B52A5E9", "Airspy HF+ Discovery", "3B52A5E9");   // another radio: not this message's
        d.poll({});
        CHECK(!d.radioMessage().shown);
        core::radiomessage::noteRadio(key, "NESDR Smart v5", "00A1B2C3");                                  // the addressed radio, plugged in afterwards
        d.poll({});
        CHECK(d.takeRadioMessageChange() && d.radioMessage().shown && d.radioMessage().id == "rmaaaa1111");
        CHECK(!d.takeRadioMessageChange());                                                                 // unchanged: no second notice
        const std::size_t sent = w.submitted.size();
        d.radioMessageSeen();
        CHECK(w.submitted.size() == sent + 1 && w.submitted.back().find("rmaaaa1111") != std::string::npos);   // saved at once
        CHECK(d.takeRadioMessageChange() && !d.radioMessage().shown);
        d.radioMessageSeen();                                                                               // nothing shown: nothing saved
        CHECK(w.submitted.size() == sent + 1);
        // a start that has already seen it: not shown again
        core::AppConfig seenCfg;
        seenCfg.updateCheckEnabled = true;
        seenCfg.messagesSeen = {"rmaaaa1111"};
        FakeWorld v;
        v.seam = true;
        v.facts["fact.config.interface"] = core::serializeInterfaceHalf(seenCfg);
        HostDuties e(v, [] {});
        e.start(bounded(30));
        v.checkReady = true;
        v.checkOutcome.ok = true;
        v.checkOutcome.info = newerInfo();
        v.checkOutcome.info.radioMessages = {rm};
        e.poll({});
        CHECK(!e.radioMessage().shown);
        CHECK(e.interfaceHalf().messagesSeen == std::vector<std::string>{"rmaaaa1111"});   // still named by the answer: kept
        // switched off: the answer is dropped and nothing is shown
        core::AppConfig off = d.interfaceHalf();
        off.updateCheckEnabled = false;
        (void)d.saveInterfaceHalf(off);
        d.updateSettingChanged();
        CHECK(!d.radioMessage().shown);
        core::radiomessage::resetForTest();
    }

    std::error_code cleanup;
    fs::remove_all(scratchDir(), cleanup);
    return testSummary("test_slint_duties");
}
