// test_engine_api_settings_follow.cpp - SAVED SETTINGS REACH THE PLUGIN THEY BELONG TO, against the real engine and real modules (0.99.118,
// lane E22). The module is tests/fixtures/settings_follow_plugin.cpp, built twice under two declared names; it reads its settings only when it
// first starts and when settings_seq moves.
//
//   R1  SAVED SETTINGS ARE THERE WHEN A PLUGIN HAS STARTED: the engine's start-up scan attaches a plugin before the settings file has been
//       loaded; after the load (applyConfig), the plugin's next tick has the saved values;
//   R2  A RENAME BETWEEN TWO RUNS: run 1 with the old name saves two settings; run 2 has the plugin under the new name, the same catalogue
//       id - every setting is there, the old entry is still in the file, and the record says both names;
//   R3  ONCE: settings the user then clears under the new name stay cleared in the next run;
//   R4  AN UPDATE WHILE THE PROGRAM RUNS: the module is swapped and the plugins rescanned - the same, with no restart.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/config.hpp"
#include "core/plugin_api.hpp"
#include "core/plugin_repo.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

#if !defined(FIXTURE_FOLLOW_OLD) || !defined(FIXTURE_FOLLOW_NEW)
#error "FIXTURE_FOLLOW_OLD and FIXTURE_FOLLOW_NEW are defined by tests/CMakeLists.txt"
#endif

namespace fs = std::filesystem;

namespace cascade::gui {
// The engine's friend, as every test that reaches an engine member is.
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHook(std::string (*dir)()) { Engine::testHooks_.pluginDir = dir; }
    static cascade::core::PluginApiCore& core(Engine& e) { return *e.pluginApi_; }
    static void apply(Engine& e, const cascade::core::AppConfig& c) { e.applyConfig(c); }
    static cascade::core::AppConfig snapshot(Engine& e) {
        e.publishConfig();
        return e.configSnapshot();
    }
    static void rescan(Engine& e) { e.rescanPlugins(); }
    static const std::vector<cascade::core::LoadedPlugin>& scanned(Engine& e) { return e.pluginHost_.plugins(); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const char* const kId = "follow-fixture";
const char* const kOldName = "Follow Fixture Old";
const char* const kNewName = "Follow Fixture New";

#if defined(_WIN32)
const char* const kModExt = ".dll";
#elif defined(__APPLE__)
const char* const kModExt = ".dylib";
#else
const char* const kModExt = ".so";
#endif

fs::path g_scratch;
fs::path g_plugins;
std::string pluginDirHook() { return g_plugins.string(); }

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
    g_scratch = fs::temp_directory_path() / ("fox_follow_" + std::to_string(pid));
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
    Access::installHook(&pluginDirHook);
}

std::string moduleFile(const char* version) { return std::string(kId) + "-" + version + "-abi3-win-x64" + kModExt; }

// The plugins folder as the store leaves it: one module file and the install record that gives it its catalogue id.
void install(const char* fixture, const char* version, const char* name) {
    std::error_code ec;
    fs::create_directories(g_plugins, ec);
    for (const fs::directory_entry& e : fs::directory_iterator(g_plugins, ec)) {
        if (e.path().extension() == kModExt) { fs::remove(e.path(), ec); }
    }
    ec.clear();
    fs::copy_file(fs::path(fixture), g_plugins / moduleFile(version), fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
    cascade::core::InstalledPlugin ip;
    ip.id = kId;
    ip.name = name;
    ip.version = version;
    ip.file = moduleFile(version);
    ip.abiVersion = 3;
    std::string err;
    CHECK(cascade::core::PluginRepo::saveManifest(g_plugins.string(), {ip}, {}, err));
}

// The module the engine has mapped, asked what it knows. Null when it is not mapped.
void* mapped(const char* version) {
    const fs::path p = g_plugins / moduleFile(version);
#if defined(_WIN32)
    return reinterpret_cast<void*>(::GetModuleHandleW(p.wstring().c_str()));
#else
    void* h = ::dlopen(p.string().c_str(), RTLD_NOLOAD | RTLD_NOW);
    if (h != nullptr) { ::dlclose(h); }
    return h;
#endif
}

template <class Fn>
Fn entry(const char* version, const char* symbol) {
    void* m = mapped(version);
    if (m == nullptr) { return nullptr; }
#if defined(_WIN32)
    return reinterpret_cast<Fn>(::GetProcAddress(reinterpret_cast<HMODULE>(m), symbol));
#else
    return reinterpret_cast<Fn>(::dlsym(m, symbol));
#endif
}

std::string tick(const char* version) {
    const auto fn = entry<void (*)(char*, std::uint32_t)>(version, "settings_follow_tick");
    if (fn == nullptr) { return "<not loaded>"; }
    char buf[160] = {};
    fn(buf, sizeof(buf));
    return buf;
}

std::int32_t write(const char* version, const char* key, const char* value) {
    const auto fn = entry<std::int32_t (*)(const char*, const char*)>(version, "settings_follow_write");
    return fn == nullptr ? -1000 : fn(key, value);
}

std::unique_ptr<cascade::engine::Engine> startEngine() {
    auto e = std::make_unique<cascade::engine::Engine>();
    e->configureApi(kHooks);
    e->initialise();  // the start-up scan: every plugin is attached while the settings store is still empty
    // What the scan made of the folder, for the reader of a failed run.
    for (const cascade::core::LoadedPlugin& p : Access::scanned(*e)) {
        std::printf("  scanned %s: %s %s\n", fs::path(p.path).filename().string().c_str(), p.loaded ? p.name.c_str() : "NOT loaded", p.error.c_str());
    }
    return e;
}

void passes(cascade::engine::Engine& e, int n) {
    for (int i = 0; i < n; ++i) { e.controlPass(); }
}

void save(cascade::engine::Engine& e, const fs::path& path) {
    passes(e, 3);
    std::string err;
    CHECK(cascade::core::ConfigStore::save(path.string(), Access::snapshot(e), err));
}

cascade::core::AppConfig load(const fs::path& path) {
    cascade::core::AppConfig cfg;
    std::string err;
    CHECK(cascade::core::ConfigStore::load(path.string(), cfg, err));
    return cfg;
}

std::string entryOf(const cascade::core::AppConfig& c, const char* name, const char* key) {
    const auto p = c.pluginSettings.find(name);
    if (p == c.pluginSettings.end()) { return "<no entry>"; }
    const auto k = p->second.find(key);
    return k == p->second.end() ? std::string("<no key>") : k->second;
}

void testAcrossRuns() {
    const fs::path cfgPath = g_scratch / "config.json";
    g_plugins = g_scratch / "plugins";

    // Run 1, the old name: nothing saved yet; the plugin stores two settings of its own.
    install(FIXTURE_FOLLOW_OLD, "1.0.0", kOldName);
    {
        auto e = startEngine();
        Access::apply(*e, cascade::core::AppConfig{});
        passes(*e, 3);
        CHECK_EQ(tick("1.0.0"), std::string("(unset)|(unset)"));
        CHECK_EQ(write("1.0.0", "station", "IO91"), CASCADE_API_OK);
        CHECK_EQ(write("1.0.0", "zone", "A"), CASCADE_API_OK);
        save(*e, cfgPath);
    }
    CHECK(entryOf(load(cfgPath), kOldName, "station") == "IO91");

    // Run 2, the same plugin: R1 - the saved values are there at the first tick after the start, although the plugin was attached
    // before the settings file had been loaded.
    {
        auto e = startEngine();
        CHECK_EQ(tick("1.0.0"), std::string("(unset)|(unset)"));  // (before the load: this is the empty read the load must not leave standing)
        Access::apply(*e, load(cfgPath));
        CHECK_EQ(tick("1.0.0"), std::string("IO91|A"));
        save(*e, cfgPath);
    }

    // Run 3, R2: the plugin has been renamed, and its file replaced, while the program was shut.
    install(FIXTURE_FOLLOW_NEW, "2.0.0", kNewName);
    {
        auto e = startEngine();
        Access::apply(*e, load(cfgPath));
        passes(*e, 3);
        CHECK_EQ(tick("2.0.0"), std::string("IO91|A"));
        save(*e, cfgPath);
    }
    {
        const cascade::core::AppConfig c = load(cfgPath);
        CHECK(entryOf(c, kNewName, "station") == "IO91");
        CHECK(entryOf(c, kNewName, "zone") == "A");
        CHECK(entryOf(c, kOldName, "station") == "IO91");  // kept: an earlier FoxSDR, or the old plugin, reads it
        CHECK(entryOf(c, kOldName, "zone") == "A");
        const auto it = c.pluginSettingsNames.find(kId);
        CHECK(it != c.pluginSettingsNames.end());
        if (it != c.pluginSettingsNames.end()) { CHECK((it->second == std::vector<std::string>{kOldName, kNewName})); }
    }

    // Run 4, R3: the user clears them under the new name. Run 5: they stay cleared.
    {
        auto e = startEngine();
        Access::apply(*e, load(cfgPath));
        passes(*e, 3);
        CHECK_EQ(write("2.0.0", "station", nullptr), CASCADE_API_OK);
        CHECK_EQ(write("2.0.0", "zone", nullptr), CASCADE_API_OK);
        save(*e, cfgPath);
    }
    {
        auto e = startEngine();
        Access::apply(*e, load(cfgPath));
        passes(*e, 3);
        CHECK_EQ(tick("2.0.0"), std::string("(unset)|(unset)"));
        CHECK(entryOf(load(cfgPath), kNewName, "station") == "<no entry>");
    }
}

void testUpdateWhileRunning() {
    const fs::path cfgPath = g_scratch / "config2.json";
    g_plugins = g_scratch / "plugins2";
    install(FIXTURE_FOLLOW_OLD, "1.0.0", kOldName);
    auto e = startEngine();
    Access::apply(*e, cascade::core::AppConfig{});
    passes(*e, 3);
    CHECK_EQ(write("1.0.0", "station", "JO01"), CASCADE_API_OK);
    passes(*e, 3);
    // The store's update, seen by the rescan (R4).
    install(FIXTURE_FOLLOW_NEW, "2.0.0", kNewName);
    // (the loaded copy of the old file cannot be removed while mapped on Windows: install() above leaves it, and the rescan below unloads
    // everything before it scans - so the old file is taken out here, between the two, as the store's own clean-up does.)
    Access::rescan(*e);
    std::error_code ec;
    if (fs::exists(g_plugins / moduleFile("1.0.0"), ec)) {
        fs::remove(g_plugins / moduleFile("1.0.0"), ec);
        Access::rescan(*e);
    }
    passes(*e, 3);
    for (const cascade::core::LoadedPlugin& p : Access::scanned(*e)) {
        std::printf("  after the rescan %s: %s %s\n", fs::path(p.path).filename().string().c_str(), p.loaded ? p.name.c_str() : "NOT loaded", p.error.c_str());
    }
    CHECK_EQ(tick("2.0.0"), std::string("JO01|(unset)"));
    save(*e, cfgPath);
    CHECK(entryOf(load(cfgPath), kNewName, "station") == "JO01");
    CHECK(entryOf(load(cfgPath), kOldName, "station") == "JO01");
}

// C1  WHAT THE ENGINE'S PLUGIN_COMMANDS LIST SAYS OF A COMMAND (what both windows read): value[0] is 1 for a row-only one.
void testCommandList() {
    g_plugins = g_scratch / "plugins3";
    install(FIXTURE_FOLLOW_OLD, "1.0.0", kOldName);
    auto e = startEngine();
    Access::apply(*e, cascade::core::AppConfig{});
    testing::Session s(cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR), e->apiHandle(), FOXAPI_SESSION_LOCAL,
                       FOXAPI_GRANT_VIEW);
    passes(*e, 5);
    const FoxEngineApi* api = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
    std::string seen;
    const std::int32_t n = api->read_list(s.raw(), FOXAPI_LIST_PLUGIN_COMMANDS, 0, nullptr);
    for (std::int32_t i = 0; i < n; ++i) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        (void)api->read_list(s.raw(), FOXAPI_LIST_PLUGIN_COMMANDS, static_cast<std::uint32_t>(i), &it);
        seen += std::to_string(it.id) + "=" + it.name + (it.value[0] != 0.0 ? " [row only]" : "") + ";";
    }
    CHECK_EQ(seen, std::string("1=Plate key;2=Row only [row only];"));
}

}  // namespace

int main() {
    isolate();
    testAcrossRuns();
    testUpdateWhileRunning();
    testCommandList();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_settings_follow");
}
