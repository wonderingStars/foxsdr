// test_engine_service_new_profile.cpp - WHEN IS A PROFILE NEW (EngineService::Restored::newProfile, 0.99.119).
//
// Both windows' first-run behaviour (the setup sheet, the tour card, first sound) hangs on this one answer. Until 0.99.119 the new window asked for a restore that had
// NOT loaded; a missing settings file loads (defaults), so on a real first run the answer was never yes. Each case is a real service restoring a scratch folder:
//
//   an empty folder, and a folder that is not there yet          new
//   a settings file; only a dated copy of one; an unreadable     not new
//   copy; a damaged file; only the first-run mark; hermetic;
//   a folder that does not answer; a second copy beside a holder
//
// AND THE TWO STARTS OF A PERSON (the case no earlier test had): a window's own service options for an UNBOUNDED run (frames -1, as main() builds them) over an empty
// folder - restore, start (which writes the settings file), stop - then the same again. New the first time, not the second. Every earlier test either handed the rule
// booleans of its own or ran bounded, where the windows' expression could not be reached, so the dead flag passed them all.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/config_lock.hpp"
#include "core/plugin_marker.hpp"
#include "core/setup_flow.hpp"
#include "core/sys_first_run.hpp"
#include "engine/engine_service.hpp"
#include "engine/window_service_options.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using cascade::engine::EngineService;
using cascade::engine::ServiceLock;
using cascade::engine::ServiceOptions;

namespace {

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value.c_str());
    _putenv_s(name, value.c_str());
#else
    ::setenv(name, value.c_str(), 1);
#endif
}

void write(const fs::path& file, const std::string& text) {
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream f(file, std::ios::binary | std::ios::trunc);
    f << text;
}

EngineService::Restored restoreOf(const std::string& configPath, ServiceLock lock = ServiceLock::Strict) {
    EngineService::Restored out;
    {
        ServiceOptions o;
        o.configPath = configPath;
        o.lock = lock;
        auto svc = std::make_unique<EngineService>(o);
        std::string sentence;
        CHECK(svc->acquireConfig(sentence));
        out = svc->restore();
    }
    cascade::core::marker::resetForTest();
    return out;
}

// A person's start: the options main() builds for a run with no --frames, then restore, start and stop.
EngineService::Restored personStartOf(const std::string& configPath, const std::string& diagnosticsDir) {
    EngineService::Restored out;
    {
        cascade::engine::WindowServiceRun run;
        run.configPath = configPath;
        run.diagnosticsDir = diagnosticsDir;
        run.frames = -1;
        ServiceOptions o = cascade::engine::windowServiceOptions(run);
        CHECK(o.receive);                 // (it is the unbounded set that is being run)
        CHECK(!o.stepped);
        o.networkRadioSearch = false;     // no search of the local network from a test
        o.frontEndFollows = false;        // no window attaches here
        auto svc = std::make_unique<EngineService>(o);
        std::string why;
        CHECK(svc->acquireConfig(why));
        out = svc->restore();
        CHECK(svc->start(why));
        svc->stop();
    }
    cascade::core::marker::resetForTest();
    return out;
}

std::string g_noAnswer;
bool noAnswer(const std::string& path) { return path == g_noAnswer; }

std::string slurp(const fs::path& file) {
    std::ifstream f(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

cascade::core::AppConfig configOf(const fs::path& dir) {
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load((dir / "config.json").string(), cfg, err));
    return cfg;
}

void expect(const char* what, const EngineService::Restored& r, bool loaded, bool newProfile) {
    std::printf("  %s: loaded %d, new %d\n", what, r.loaded ? 1 : 0, r.newProfile ? 1 : 0);
    CHECK(r.loaded == loaded);
    CHECK(r.newProfile == newProfile);
}

}  // namespace

int main() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("cascade-new-profile-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch / "home", ec);
    for (const char* v : {"APPDATA", "LOCALAPPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, (scratch / "home").string());
    }
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");   // the unbounded starts below run the receiver: nothing audible

    const std::string saved = cascade::core::ConfigStore::serialize(cascade::core::AppConfig{});

    fs::create_directories(scratch / "empty", ec);
    expect("an empty folder", restoreOf((scratch / "empty" / "config.json").string()), true, true);
    expect("a folder that is not there", restoreOf((scratch / "absent" / "config.json").string()), true, true);

    write(scratch / "file" / "config.json", saved);
    expect("a settings file", restoreOf((scratch / "file" / "config.json").string()), true, false);

    write(scratch / "copy" / "config.json.20261201-120000.bak", saved);
    const EngineService::Restored copy = restoreOf((scratch / "copy" / "config.json").string());
    expect("only a dated copy", copy, true, false);
    CHECK(!copy.restoredFrom.empty());   // (it was the copy that was seen, not nothing)

    write(scratch / "badcopy" / "config.json.20261201-120000.bak", "{");
    expect("only an unreadable copy", restoreOf((scratch / "badcopy" / "config.json").string()), true, false);

    write(scratch / "damaged" / "config.json", "{");
    expect("a damaged file", restoreOf((scratch / "damaged" / "config.json").string()), false, false);

    fs::create_directories(scratch / "mark", ec);
    CHECK(cascade::core::sys::markFirstRunDone(scratch / "mark"));
    expect("only the first-run mark", restoreOf((scratch / "mark" / "config.json").string()), true, false);

    expect("hermetic", restoreOf(std::string()), false, false);

    fs::create_directories(scratch / "silent", ec);
    g_noAnswer = (scratch / "silent" / "config.json").string();
    cascade::core::ConfigStore::setLookFaultForTest(&noAnswer);
    expect("a folder that does not answer", restoreOf(g_noAnswer), false, false);
    cascade::core::ConfigStore::setLookFaultForTest(nullptr);

    {
        fs::create_directories(scratch / "second", ec);
        const std::string path = (scratch / "second" / "config.json").string();
        cascade::core::ConfigLock holder;
        CHECK(holder.acquire(path, "cascade") == cascade::core::ConfigLock::State::Held);
        expect("a second copy beside the holder", restoreOf(path, ServiceLock::BestEffort), true, false);
    }

    {
        using cascade::core::setup::SetupNeed;
        using cascade::core::setup::setupNeed;
        const fs::path dir = scratch / "person";
        fs::create_directories(dir, ec);
        const std::string path = (dir / "config.json").string();
        expect("a person's first start", personStartOf(path, (scratch / "diag").string()), true, true);
        CHECK(fs::exists(dir / "config.json"));   // the start itself writes it, which is why the answer is taken at the restore
        // 0.99.121's WORST FAULT: the setup asked "is this a new profile?" after that file was there, was told no, and a new person got the old welcome box. The answer is
        // now written down by the restore, so it reads the same however late it is asked - and nothing is reported until the person has been asked.
        CHECK(setupNeed(dir) == SetupNeed::Resume);
        cascade::core::AppConfig cfg = configOf(dir);
        CHECK(!cfg.telemetryEnabled && cfg.telemetryChoiceUnread && cfg.telemetryInstallId.empty());
        CHECK(cfg.mainView == "receiver");   // (0.99.122) Classic, whenever it is first opened, shows the receiver: the new window has written it down
        expect("the same person's second start", personStartOf(path, (scratch / "diag").string()), true, false);
        CHECK(setupNeed(dir) == SetupNeed::Resume);                                    // closed without finishing: asked again
        cfg = configOf(dir);
        CHECK(!cfg.telemetryEnabled && cfg.telemetryInstallId.empty());                // ...and still nothing
        CHECK(cfg.mainView == "receiver");
    }
    {   // a person who updated: their choice stands, and the restore writes no setup record for them
        using cascade::core::setup::SetupNeed;
        const fs::path dir = scratch / "old-hand";
        cascade::core::AppConfig mine;
        mine.telemetryEnabled = true;
        write(dir / "config.json", cascade::core::ConfigStore::serialize(mine));
        expect("an existing person's start", personStartOf((dir / "config.json").string(), (scratch / "diag").string()), true, false);
        CHECK(cascade::core::setup::setupNeed(dir) == SetupNeed::Update);
        CHECK(!fs::exists(dir / cascade::core::setup::kSetupFile));
        CHECK(configOf(dir).telemetryEnabled && !configOf(dir).telemetryInstallId.empty());
        CHECK(configOf(dir).mainView == "patch");   // an existing profile is left as it was
    }
    {   // a bounded or tool run of an empty folder asks nobody anything, so it writes no setup record
        const fs::path dir = scratch / "tool";
        fs::create_directories(dir, ec);
        expect("a tool's run", restoreOf((dir / "config.json").string()), true, true);
        CHECK(!fs::exists(dir / cascade::core::setup::kSetupFile));
    }

    fs::remove_all(scratch, ec);
    return testSummary("test_engine_service_new_profile");
}
