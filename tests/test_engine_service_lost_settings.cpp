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
// HERMETIC: every per-user folder is a scratch tree, the telemetry endpoint is a closed local port, volume 0. The real settings file is never named.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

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
        // PUT BACK AT ONCE, before any save of this run
        CHECK(fs::is_regular_file(live));
        CHECK(logHas("config.json was missing"));
        CHECK(logHas(kCopyName));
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

    std::error_code ec;
    fs::remove_all(root, ec);
    return testSummary("test_engine_service_lost_settings");
}
