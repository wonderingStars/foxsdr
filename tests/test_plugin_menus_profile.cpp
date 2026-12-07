// test_plugin_menus_profile.cpp - WHICH PLUGIN MENUS A PROFILE GETS (0.99.119, core/plugin_menus.hpp), asked of a real service.
//
//   a new profile                 "simple" is written during the first start, and is still there at the second
//   a settings file without the key (every profile from before)   nothing is written: it follows the one constant for an existing profile
//   a chosen word                 kept
//   only a dated copy, a damaged file                              not a new profile
//
// and the usage record of the new window carries the mode in use while Usage is on, and no record is written at all with it off.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/config_halves.hpp"
#include "core/plugin_marker.hpp"
#include "core/plugin_menus.hpp"
#include "engine/engine_service.hpp"
#include "engine/window_service_options.hpp"
#include "nlohmann/json.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;
using cascade::core::AppConfig;
using cascade::core::ConfigStore;
using cascade::engine::EngineService;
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

std::string diagnosticsDir;

// A person's start of the NEW window: the options main() builds for a run with no --frames, then restore, start and stop.
void personStart(const std::string& configPath) {
    {
        cascade::engine::WindowServiceRun run;
        run.configPath = configPath;
        run.diagnosticsDir = diagnosticsDir;
        run.frames = -1;
        ServiceOptions o = cascade::engine::windowServiceOptions(run);
        o.windowKind = "new";             // as src/slint/main.cpp says it
        o.networkRadioSearch = false;     // no search of the local network from a test
        o.frontEndFollows = false;        // no window attaches here
        auto svc = std::make_unique<EngineService>(o);
        std::string why;
        CHECK(svc->acquireConfig(why));
        svc->restore();
        CHECK(svc->start(why));
        svc->stop();
    }
    cascade::core::marker::resetForTest();
}

AppConfig loadOf(const std::string& path) {
    AppConfig cfg;
    std::string error;
    CHECK(ConfigStore::load(path, cfg, error));
    return cfg;
}

// the journalled usage record's "plugin_menus"; "-" = a record without the field, "" = no record
std::string recordWord(const AppConfig& cfg) {
    if (cfg.telemetryPending.empty()) { return ""; }
    const nlohmann::json j = nlohmann::json::parse(cfg.telemetryPending, nullptr, false);
    CHECK(j.is_object());
    if (!j.is_object() || !j.contains("plugin_menus")) { return "-"; }
    return j["plugin_menus"].get<std::string>();
}

// a settings file from before the key existed, with the usage switch as asked
std::string oldFile(bool usage) {
    AppConfig c;
    c.telemetryEnabled = usage;
    nlohmann::json j = nlohmann::json::parse(ConfigStore::serialize(c), nullptr, false);
    j.erase("pluginMenus");
    return j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string fileWith(const std::string& menus, bool usage) {
    AppConfig c;
    c.telemetryEnabled = usage;
    c.pluginMenus = menus;
    return ConfigStore::serialize(c);
}

}  // namespace

int main() {
#if defined(_WIN32)
    const int pid = _getpid();
#else
    const int pid = static_cast<int>(getpid());
#endif
    const fs::path scratch = fs::temp_directory_path() / ("cascade-plugin-menus-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch / "home", ec);
    for (const char* v : {"APPDATA", "LOCALAPPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME"}) {
        setEnv(v, (scratch / "home").string());
    }
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");   // the starts below run the receiver: nothing audible
    diagnosticsDir = (scratch / "diag").string();

    // --- the document ---
    {
        // the key is always written (the interface half's document carries every one of its keys), and only the two words are read back
        const nlohmann::json j = nlohmann::json::parse(ConfigStore::serialize(AppConfig{}), nullptr, false);
        CHECK(j.contains("pluginMenus") && j["pluginMenus"] == "");
        write(scratch / "doc" / "simple.json", fileWith("simple", true));
        CHECK(loadOf((scratch / "doc" / "simple.json").string()).pluginMenus == "simple");
        write(scratch / "doc" / "junk.json", fileWith("junk", true));
        CHECK(loadOf((scratch / "doc" / "junk.json").string()).pluginMenus == "");
        // it is the interface's own setting
        AppConfig in;
        in.pluginMenus = "expert";
        AppConfig out;
        cascade::core::copyInterfaceHalf(in, out, /*includeShared=*/false);
        CHECK(out.pluginMenus == "expert");
        AppConfig engineSide;
        cascade::core::copyEngineHalf(in, engineSide);
        CHECK(engineSide.pluginMenus.empty());
    }

    const std::string newWord = cascade::core::pluginMenusWord(cascade::core::kPluginMenusForNewProfile);
    const std::string oldWord = cascade::core::pluginMenusWord(cascade::core::kPluginMenusForExistingProfile);

    // --- a new profile: written at the first start, still there at the second ---
    {
        const std::string path = (scratch / "fresh" / "config.json").string();
        fs::create_directories(scratch / "fresh", ec);
        personStart(path);
        const AppConfig first = loadOf(path);
        std::printf("  new profile, first start: saved '%s', record '%s'\n", first.pluginMenus.c_str(), recordWord(first).c_str());
        CHECK(first.pluginMenus == newWord);
        if (first.telemetryEnabled) { CHECK(recordWord(first) == newWord); }   // (the usage record kept for the next start)
        personStart(path);
        const AppConfig second = loadOf(path);
        std::printf("  new profile, second start: saved '%s', record '%s'\n", second.pluginMenus.c_str(), recordWord(second).c_str());
        CHECK(second.pluginMenus == newWord);
    }

    // --- a profile from before: nothing is written for it, and the record says the mode in use ---
    {
        const std::string path = (scratch / "old" / "config.json").string();
        write(path, oldFile(true));
        personStart(path);
        const AppConfig after = loadOf(path);
        std::printf("  existing profile: saved '%s', record '%s'\n", after.pluginMenus.c_str(), recordWord(after).c_str());
        CHECK(after.pluginMenus == "");
        CHECK(recordWord(after) == oldWord);
        personStart(path);
        CHECK(loadOf(path).pluginMenus == "");
    }

    // --- a chosen word is kept, and is what the record says ---
    for (const char* word : {"simple", "expert"}) {
        const std::string path = (scratch / (std::string("chosen-") + word) / "config.json").string();
        write(path, fileWith(word, true));
        personStart(path);
        const AppConfig after = loadOf(path);
        std::printf("  chosen %s: saved '%s', record '%s'\n", word, after.pluginMenus.c_str(), recordWord(after).c_str());
        CHECK(after.pluginMenus == word);
        CHECK(recordWord(after) == word);
        // Usage off: no record is written at all, so there is nothing a later start could send
        write(path, fileWith(word, false));
        personStart(path);
        const AppConfig off = loadOf(path);
        std::printf("  chosen %s, Usage off: record '%s'\n", word, recordWord(off).c_str());
        CHECK(off.pluginMenus == word);
        CHECK(off.telemetryPending.empty());
    }

    // --- not new: only a dated copy of a settings file; a damaged file ---
    {
        const std::string path = (scratch / "copy" / "config.json").string();
        write(scratch / "copy" / "config.json.20261201-120000.bak", oldFile(false));
        personStart(path);
        CHECK(loadOf(path).pluginMenus == "");
        const std::string bad = (scratch / "damaged" / "config.json").string();
        write(bad, "{");
        personStart(bad);
        std::ifstream f(bad, std::ios::binary);
        std::stringstream text;
        text << f.rdbuf();
        CHECK(text.str().find("\"simple\"") == std::string::npos);
    }

    fs::remove_all(scratch, ec);
    return testSummary("test_plugin_menus_profile");
}
