// test_engine_service_lost_settings.cpp - THE SERVICE'S START WHEN THE SETTINGS FILE IS NOT THERE OR CANNOT BE LOOKED AT (0.99.118: an update
// must never arrive as a fresh install). The loader's own rules are held in tests/test_config.cpp; here is what a start does with them, on real
// EngineServices over scratch settings files.
//
//   A  config.json is missing and a dated copy is beside it: the start is a restore (same install identifier, same settings), the live file is
//      PUT BACK AT ONCE - before any save, so no later step can find "no file" and write a fresh one over what was recovered - one plain log line
//      says so, and no crash is invented out of the copy's unfinished exit marker.
//   B  the same with the Usage switch OFF in the copy: it stays off, no identifier is made, and the file put back holds every other setting.
//   C  the existence check fails with something other than "not found": the load has FAILED. The file is not renamed and not written, by the
//      start, a click's merge or the stop.
//
//   E  a rejected settings file: nothing is sent, and the "off" written into the new file is marked as not the person's choice, until a click.
//   F  the file gone and no dated copy readable: the same.
//   H  (review core-1 finding 2) the way out when a saved value stops FoxSDR from starting: a file named start-fresh beside config.json sets the
//      settings file and its dated copies aside, in a folder beside them, before anything is loaded; the start is then a first run.
//   D  the real foxsdr-engine over such a profile writes the line naming what it found, and the line saying what it loaded, into its log.
//
// HERMETIC: every per-user folder is a scratch tree, the telemetry endpoint is a closed local port, volume 0. The real settings file is never named.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/diag_log.hpp"
#include "core/plugin_marker.hpp"
#include "engine/engine.hpp"
#include "engine/engine_service.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_main_proc.hpp"
#include "test_check.hpp"

namespace emt = engine_main_test;
namespace fs = std::filesystem;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using cascade::engine::EngineService;
using cascade::engine::ServiceOptions;

namespace {

const char* const kId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const char* const kCopyName = "config.json.20261126-101500.bak";

void writeBytes(const fs::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << bytes;
}

AppConfig seed(bool usageOn) {
    AppConfig c;
    c.volume = 0.0f;
    c.sourceKind = "siggen";
    c.centerHz = 145500000.0;
    c.telemetryEnabled = usageOn;
    c.telemetryInstallId = usageOn ? kId : "";
    c.telemetryLaunches = usageOn ? 41 : 0;
    c.telemetryCleanExit = false;   // a dated copy is made mid-run: its marker is never the clean one
    return c;
}

bool logHas(const std::string& needle) {
    for (const std::string& line : cascade::core::DiagLog::instance().ringSnapshot()) {
        if (line.find(needle) != std::string::npos) { return true; }
    }
    return false;
}

int countStarting(const fs::path& dir, const std::string& prefix) {
    int n = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind(prefix, 0) == 0) { ++n; }
    }
    return n;
}

void testRecovered(const fs::path& work, bool usageOn) {
    std::printf("  %s: no config.json, a dated copy with usage reporting %s\n", usageOn ? "A" : "B", usageOn ? "on" : "off");
    const fs::path dir = work / (usageOn ? "a" : "b");
    fs::create_directories(dir);
    const fs::path live = dir / "config.json";
    writeBytes(dir / kCopyName, ConfigStore::serialize(seed(usageOn)));
    {
        ServiceOptions o;
        o.configPath = live.string();
        EngineService svc(o);
        std::string sentence;
        CHECK(svc.acquireConfig(sentence));
        const EngineService::Restored r = svc.restore();
        CHECK(r.loaded);
        CHECK(!r.damaged);
        CHECK(!r.lastRunUnclean);   // nothing says how the last run ended: no crash is invented
        CHECK(r.restoredFrom == kCopyName);   // (review core-1 finding 2) the window says so, once, and offers a fresh start
        // PUT BACK AT ONCE, before any save of this run
        CHECK(fs::is_regular_file(live));
        CHECK(logHas("config.json was missing"));
        CHECK(logHas(kCopyName));
        // the WHOLE line: a log line is cut at core::DiagLog::kLineBytes, and what a reader needs is at its end
        CHECK(logHas("(put back; newer unreadable: 0)"));
        const AppConfig now = svc.engine().configSnapshot();
        CHECK(now.telemetryEnabled == usageOn);
        CHECK(now.telemetryInstallId == (usageOn ? std::string(kId) : std::string()));
        CHECK(now.telemetryLaunches == (usageOn ? 42u : 0u));
        CHECK(now.telemetryCrashes == 0u);
        CHECK(now.centerHz == 145500000.0);
        svc.stop();
    }
    AppConfig after;
    std::string err;
    CHECK(ConfigStore::load(live.string(), after, err));
    CHECK(after.telemetryEnabled == usageOn);
    CHECK(after.telemetryInstallId == (usageOn ? std::string(kId) : std::string()));
    CHECK(after.centerHz == 145500000.0);
    CHECK(fs::exists(dir / kCopyName) || !ConfigStore::backupsOf(live.string()).empty());
    cascade::core::marker::resetForTest();
}

std::string g_blind;
bool blindTo(const std::string& path) { return path == g_blind; }

void testCannotLook(const fs::path& work) {
    std::printf("  C: the settings file cannot be looked at\n");
    const fs::path dir = work / "c";
    fs::create_directories(dir);
    const fs::path live = dir / "config.json";
    const std::string bytes = ConfigStore::serialize(seed(true));
    writeBytes(live, bytes);
    g_blind = live.string();
    ConfigStore::setLookFaultForTest(&blindTo);
    {
        ServiceOptions o;
        o.configPath = live.string();
        EngineService svc(o);
        std::string sentence;
        CHECK(svc.acquireConfig(sentence));
        const EngineService::Restored r = svc.restore();
        CHECK(!r.loaded);
        CHECK(r.damaged);
        CHECK(r.writesForbidden);
        CHECK(!r.error.empty());
        CHECK(!svc.engine().configSnapshot().telemetryEnabled);   // the stored choice was not read: nothing is sent
        CHECK(svc.engine().configSnapshot().telemetryInstallId.empty());
        // a click on the Usage switch is the one write that does not go through the settings writer: it must not write over the file either.
        // (The receiver is not started: a refused load is on the construction defaults, whose volume is not 0.)
        (void)svc.engine().applyCommand(cascade::core::cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, 1));
        svc.keep();
        svc.stop();
    }
    ConfigStore::setLookFaultForTest(nullptr);
    CHECK(emt::readFile(live) == bytes);                  // never written
    CHECK(countStarting(dir, "config.json.bad-") == 0);   // never renamed
    CHECK(ConfigStore::backupsOf(live.string()).empty());
    cascade::core::marker::resetForTest();
}

// D: the REAL engine program, started over a profile that has lost its settings file: its log (written to a scratch diagnostics folder) names what it
// found, before it says what it loaded. A start whose settings file is there says neither.
void testTheProgramSaysSo(const fs::path& root, const fs::path& home) {
    std::printf("  D: the program's own log at such a start\n");
    const fs::path dir = root / "d";
    const fs::path diag = root / "d-diag";
    const fs::path cwd = root / "d-cwd";
    const fs::path outDir = root / "d-out";
    for (const fs::path& p : {dir, diag / "logs", cwd, outDir}) { fs::create_directories(p); }
    writeBytes(dir / kCopyName, ConfigStore::serialize(seed(false)));
    writeBytes(diag / "logs" / "foxsdr.log", "00:00:00.000 [info] an earlier run\n");
    emt::isolate(home);
    emt::setEnv("FOXSDR_DIAG_DIR", diag.string());
    const fs::path engineExe = emt::appExe("foxsdr-engine");
    CHECK(fs::exists(engineExe));
    const fs::path live = dir / "config.json";
    const emt::RunResult r = emt::run(engineExe, {"--config", live.string(), "--seconds", "0"}, cwd, outDir, "d1", 120000);
    CHECK(r.started && !r.timedOut && r.exitCode == 0);
    const std::string log = emt::readFile(diag / "logs" / "foxsdr.log");
    const std::size_t found = log.find("settings: no settings file at this start, but FoxSDR files are here: dated settings copies: 1");
    CHECK(found != std::string::npos);
    CHECK(emt::contains(log, "log files from earlier runs: 1"));
    const std::size_t loaded = log.find("config.json was missing; loaded the newest readable dated copy beside it");
    CHECK(loaded != std::string::npos);
    CHECK(found < loaded);
    CHECK(fs::is_regular_file(live));
    // the next start has its file: neither line again
    const std::size_t had = log.size();
    const emt::RunResult again = emt::run(engineExe, {"--config", live.string(), "--seconds", "0"}, cwd, outDir, "d2", 120000);
    CHECK(again.started && !again.timedOut && again.exitCode == 0);
    const std::string after = emt::readFile(diag / "logs" / "foxsdr.log");
    CHECK(after.size() > had);
    const std::string added = after.size() > had ? after.substr(had) : std::string();
    CHECK(!emt::contains(added, "no settings file at this start"));
    CHECK(!emt::contains(added, "was missing"));
    emt::unsetEnv("FOXSDR_DIAG_DIR");
}

// E: A SETTINGS FILE THAT IS REJECTED. The person's Usage choice cannot be read. Nothing is sent - and the "off" that goes into the new file is NOT
// recorded as their choice. It stays so across starts until a click on the switch says what the person wants.
nlohmann::json fileJson(const fs::path& p) {
    const nlohmann::json j = nlohmann::json::parse(emt::readFile(p), nullptr, false);
    return j.is_object() ? j : nlohmann::json::object();
}

// One start and stop over `live`; `during` runs between them. What the engine held at the end of the start comes back.
AppConfig oneRun(const fs::path& live, bool* loaded, const std::function<void(EngineService&)>& during = {}) {
    ServiceOptions o;
    o.configPath = live.string();
    EngineService svc(o);
    std::string sentence;
    CHECK(svc.acquireConfig(sentence));
    const EngineService::Restored r = svc.restore();
    if (loaded != nullptr) { *loaded = r.loaded; }
    const AppConfig held = svc.engine().configSnapshot();
    if (during) { during(svc); }
    svc.stop();
    cascade::core::marker::resetForTest();
    return held;
}

void click(EngineService& svc, bool on) {
    (void)svc.engine().applyCommand(cascade::core::cmd::makeInt(FOXAPP_OP_TELEMETRY_CONSENT, on ? 1 : 0));
    svc.keep();
}

void checkMarked(const fs::path& live) {
    const nlohmann::json j = fileJson(live);
    CHECK(!j.value("telemetryEnabled", true));
    CHECK(j.value("telemetryChoiceUnread", false));
    CHECK(j.value("telemetryInstallId", std::string("x")).empty());
    CHECK(j.value("telemetryPending", std::string("x")).empty());
}

void testRejectedFile(const fs::path& work) {
    std::printf("  E: a rejected settings file does not save usage reporting as switched off by the person\n");
    const fs::path dir = work / "e";
    fs::create_directories(dir);
    const fs::path live = dir / "config.json";
    const std::string whole = ConfigStore::serialize(seed(true));
    writeBytes(live, whole.substr(0, whole.size() / 2));   // cut off mid-write
    bool loaded = true;
    // (review core-1 finding 3) the other two data switches are off until they can be read too: Diagnostics and the update check
    std::string diag = "?", upd = "?";
    AppConfig held = oneRun(live, &loaded, [&](EngineService& svc) { (void)svc.engine().consentFact("diagnostics", diag); (void)svc.engine().consentFact("updateCheck", upd); });
    CHECK(!loaded);
    CHECK(diag == "0");
    CHECK(upd == "0");
    CHECK(!held.telemetryEnabled);
    CHECK(held.telemetryInstallId.empty());
    CHECK(countStarting(dir, "config.json.bad-") == 1);
    CHECK(logHas("the stored usage-reporting choice could not be read"));
    checkMarked(live);
    // the next start loads that new file: still nothing sent, no identifier made, still not the person's choice
    held = oneRun(live, &loaded);
    CHECK(loaded);
    CHECK(!held.telemetryEnabled);
    CHECK(held.telemetryInstallId.empty());
    CHECK(held.telemetryChoiceUnread);
    checkMarked(live);
    // a click ON is a choice: the mark goes, in the file too
    AppConfig on;
    (void)oneRun(live, &loaded, [&on](EngineService& svc) { click(svc, true); svc.engine().publishConfig(); on = svc.engine().configSnapshot(); });
    CHECK(on.telemetryEnabled);
    CHECK(!on.telemetryInstallId.empty());
    CHECK(!on.telemetryChoiceUnread);
    CHECK(fileJson(live).value("telemetryEnabled", false));
    CHECK(!fileJson(live).value("telemetryChoiceUnread", true));
    // and a click OFF after it is a real "off"
    (void)oneRun(live, &loaded, [](EngineService& svc) { click(svc, false); });
    CHECK(!fileJson(live).value("telemetryEnabled", true));
    CHECK(!fileJson(live).value("telemetryChoiceUnread", true));
    held = oneRun(live, &loaded);
    CHECK(!held.telemetryEnabled && !held.telemetryChoiceUnread && held.telemetryInstallId.empty());

    // G: ON and then OFF within the very run that rejected the file: that OFF is the person's, and is saved as theirs.
    const fs::path dir3 = work / "g";
    fs::create_directories(dir3);
    const fs::path live3 = dir3 / "config.json";
    writeBytes(live3, "{ cut");
    (void)oneRun(live3, &loaded, [](EngineService& svc) { click(svc, true); click(svc, false); });
    CHECK(!fileJson(live3).value("telemetryEnabled", true));
    CHECK(!fileJson(live3).value("telemetryChoiceUnread", true));

    // F: the file is gone and no dated copy of it can be read: settings were here, the choice cannot be read - nothing is sent, nothing is chosen.
    const fs::path dir2 = work / "f";
    fs::create_directories(dir2);
    const fs::path live2 = dir2 / "config.json";
    writeBytes(dir2 / kCopyName, "{ cut");
    diag = upd = "?";
    held = oneRun(live2, &loaded, [&](EngineService& svc) { (void)svc.engine().consentFact("diagnostics", diag); (void)svc.engine().consentFact("updateCheck", upd); });
    CHECK(loaded);
    CHECK(diag == "0");
    CHECK(upd == "0");
    CHECK(!held.telemetryEnabled);
    CHECK(held.telemetryInstallId.empty());
    checkMarked(live2);
}

// H: THE START-FRESH FILE. A person whose saved value stops the program from starting cannot reach any screen: a file named start-fresh beside the
// settings sets config.json and the dated copies aside (moved, not deleted), and this start is a first run.
void testStartFreshFile(const fs::path& work) {
    std::printf("  H: a start-fresh file beside the settings sets the file and its copies aside\n");
    const fs::path dir = work / "h";
    fs::create_directories(dir);
    const fs::path live = dir / "config.json";
    writeBytes(live, ConfigStore::serialize(seed(true)));
    writeBytes(dir / kCopyName, ConfigStore::serialize(seed(true)));
    writeBytes(dir / "config.json.20261127-090000.bak", ConfigStore::serialize(seed(true)));
    writeBytes(dir / "start-fresh", "");
    writeBytes(dir / "bookmarks.json", "[]");   // not a settings file of this kind: stays
    {
        ServiceOptions o;
        o.configPath = live.string();
        EngineService svc(o);
        std::string sentence;
        CHECK(svc.acquireConfig(sentence));
        const EngineService::Restored r = svc.restore();
        CHECK(r.loaded);
        CHECK(r.restoredFrom.empty());   // nothing was brought back from a copy
        CHECK(svc.engine().configSnapshot().telemetryInstallId != std::string(kId));   // a first run: a new identifier, not the old one
        CHECK(logHas("start-fresh"));
        svc.stop();
    }
    CHECK(!fs::exists(dir / "start-fresh"));   // used once
    CHECK(fs::exists(dir / "bookmarks.json"));
    int folders = 0;
    int moved = 0;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory() || it->path().filename().string().rfind("fresh-start-", 0) != 0) { continue; }
        ++folders;
        for (const auto& f : fs::directory_iterator(it->path())) {
            const std::string n = f.path().filename().string();
            if (n == "config.json" || n == kCopyName || n == "config.json.20261127-090000.bak") { ++moved; }
        }
    }
    CHECK(folders == 1);
    CHECK(moved == 3);   // the settings and BOTH copies, kept
    CHECK(!fs::exists(dir / kCopyName));   // the old copies are not beside the live file any more
    cascade::core::marker::resetForTest();
}

}  // namespace

int main() {
    std::printf("test_engine_service_lost_settings\n");
    const fs::path root = emt::scratch("lost-settings");
    const fs::path home = root / "home";
    fs::create_directories(home / "tmp");
    emt::isolate(home);
    const fs::path work = root / "work";
    fs::create_directories(work);

    testRecovered(work, true);
    testRecovered(work, false);
    testCannotLook(work);
    testRejectedFile(work);
    testStartFreshFile(work);
    testTheProgramSaysSo(root, home);

    std::error_code ec;
    fs::remove_all(root, ec);
    return testSummary("test_engine_service_lost_settings");
}
