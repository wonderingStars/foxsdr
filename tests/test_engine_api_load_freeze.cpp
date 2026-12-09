// test_engine_api_load_freeze.cpp - ADD ALL MUST NOT END IN ONE LONG PASS (0.99.119). A field report of 7 December: ADD ALL into an empty
// plugin folder fetched 96 modules, and the one rescan at its end loaded all of them in one pass of the control thread, which stood in
// Windows' loader for 33 s. A module's load is the slow part (antivirus reads a new library before it may be mapped), so a store run now
// loads each file as it arrives, one a pass, and the closing rescan takes those as loaded.
//
//   L1  ADD ALL over eight modules that each take a while to load: no pass of the run is as long as two loads; each is loaded ONCE; the
//       engine publishes and answers a command while the run goes on; the modules listed afterwards, and their order, are what a rescan
//       of the same folder lists
//   L2  one of them faults as it loads: it is contained and listed as not loaded, in the words a rescan gives it, and the rest are loaded
//   L3  a RESCAN pressed in the middle of a run loses nothing, and a module removed in the middle of one stays removed
//   L4  the engine destroyed in the middle of a run unmaps what the run had loaded
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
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
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

namespace fs = std::filesystem;
namespace cc = cascade::core;

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHook(std::string (*dir)()) { Engine::testHooks_.pluginDir = dir; }
    static void apply(Engine& e, const cascade::core::AppConfig& c) { e.applyConfig(c); }
    static bool busy(Engine& e) {
        return e.catalogPending_ || e.installPending_ || e.addAllRun_.active || e.cleanupPending_ || e.screenshotPending_ ||
               e.pressRun_.kind != Engine::PressRun::Kind::None;
    }
    static bool running(Engine& e) { return e.addAllRun_.active; }
    static void freshMs(Engine& e, int ms) { e.pressFreshMs_ = ms; }
    static std::string addAllSummary(Engine& e) { return e.addAllSummary_; }
    static const std::vector<cascade::core::LoadedPlugin>& records(Engine& e) { return e.pluginHost_.plugins(); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

using Clock = std::chrono::steady_clock;
constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

#if defined(_WIN32)
const char* const kOs = "windows";
const char* const kFileOs = "win";
#else
const char* const kOs = "linux";
const char* const kFileOs = "linux";
#endif

fs::path g_scratch, g_plugins, g_site, g_queryLog;
std::string pluginDirHook() { return g_plugins.string(); }

std::string moduleFile(const std::string& id) { return id + "-1.0.0-abi3-" + kFileOs + "-x64" + fs::path(FIXTURE_FZ1_PLUGIN).extension().string(); }

double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

void serve() {
    cc::PluginRepo::setTransportForTest([](const std::string& url, std::uint64_t, const std::function<bool(const void*, std::size_t)>& sink, std::string& error) {
        const std::string head = "https://fixtures.invalid/";
        std::ifstream in(g_site / (url.rfind(head, 0) == 0 ? url.substr(head.size()) : std::string("-")), std::ios::binary);
        if (!in) {
            error = "the server returned HTTP 404";
            return false;
        }
        std::ostringstream all;
        all << in.rdbuf();
        const std::string body = all.str();
        return sink(body.data(), body.size());
    });
}

// A catalogue of these ids (each the one fixture module under the id's file name), an empty plugins folder, an empty record of loads.
void world(const std::string& tag, const std::vector<std::string>& ids) {
    g_site = g_scratch / ("site-" + tag);
    g_plugins = g_scratch / ("plugins-" + tag);
    g_queryLog = g_scratch / ("queries-" + tag + ".txt");
    std::error_code ec;
    fs::create_directories(g_site, ec);
    fs::create_directories(g_plugins, ec);
    std::string j = "{\"schemaVersion\":1,\"plugins\":[";
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::string file = moduleFile(ids[i]);
        fs::copy_file(fs::path(FIXTURE_FZ1_PLUGIN), g_site / file, fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
        std::string sha, err;
        CHECK(cc::PluginRepo::sha256File((g_site / file).string(), sha, err));
        j += std::string(i == 0 ? "{" : ",{") + "\"id\":\"" + ids[i] + "\",\"name\":\"" + ids[i] + "\",\"version\":\"1.0.0\",\"author\":\"t\"," +
             "\"licence\":\"MIT\",\"summary\":\"s\",\"abiVersion\":3,\"platforms\":[{\"os\":\"" + kOs + "\",\"arch\":\"x64\",\"file\":\"" + file +
             "\",\"url\":\"https://fixtures.invalid/" + file + "\",\"sha256\":\"" + sha + "\"}]}";
    }
    j += "]}";
    std::ofstream(g_site / "index.json", std::ios::binary) << j;
    engine_api_test::setEnv("FZ1_QUERY_LOG", g_queryLog.string());
    serve();
}

// The module files the fixture said it was asked to describe itself from, one a load.
std::vector<std::string> queries() {
    std::vector<std::string> out;
    std::ifstream in(g_queryLog);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) { out.push_back(line); }
    }
    return out;
}
std::size_t queriesOf(const std::string& id) {
    const std::vector<std::string> all = queries();
    return static_cast<std::size_t>(std::count_if(all.begin(), all.end(), [&](const std::string& s) { return s.rfind(id + "-", 0) == 0; }));
}

// "file=loaded;" for every module record, in the host's order.
std::string records(cascade::engine::Engine& e) {
    std::string out;
    for (const cc::LoadedPlugin& p : Access::records(e)) {
        out += fs::path(p.path).filename().string() + (p.loaded ? "=1;" : "=0;");
    }
    return out;
}

struct Rig {
    std::unique_ptr<cascade::engine::Engine> eng;
    std::unique_ptr<testing::Session> local;
    double longest = 0.0;   // the longest control pass since it was last zeroed
    Rig() {
        eng = std::make_unique<cascade::engine::Engine>();
        eng->configureApi(kHooks);
        eng->initialise();
        cc::AppConfig c;
        c.volume = 0.0f;
        c.pluginCatalogueUrl = "https://fixtures.invalid/index.json";
        Access::apply(*eng, c);
        local = std::make_unique<testing::Session>(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(local->ok());
        pass(3);
    }
    ~Rig() {
        local.reset();
        eng.reset();
    }
    void pass(int n = 1) {
        for (int i = 0; i < n; ++i) {
            const Clock::time_point t = Clock::now();
            eng->controlPass();
            longest = (std::max)(longest, msSince(t));
        }
    }
    template <class F>
    bool until(F done, int ms = 30000) {
        const Clock::time_point start = Clock::now();
        while (msSince(start) < ms) {
            pass();
            if (done()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return false;
    }
    bool settle() {
        pass(2);
        return until([&] { return !Access::busy(*eng); });
    }
    std::int32_t run(const FoxCommand& c) {
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const std::int32_t n = api()->submit(local->raw(), &c, 1, &sr);
        if (n < 0 || sr.status != FOXAPI_OK) { return n < 0 ? n : sr.status; }
        for (int i = 0; i < 20; ++i) {
            pass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const std::int32_t got = api()->poll_results(local->raw(), r, 16);
            for (std::int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) { return r[k].status; }
            }
        }
        return FOXAPI_FAILED;
    }
    bool readCatalogue(int entries) {
        Access::freshMs(*eng, 0);
        if (run(testing::cmd(FOXAPI_OP_STORE_FETCH)) != FOXAPI_OK) { return false; }
        return until([&] { return api()->read_list(local->raw(), FOXAPI_LIST_CATALOGUE, 0, nullptr) == entries && !Access::busy(*eng); });
    }
    std::int32_t addAll() {
        FoxCommand c = testing::cmd(FOXAPP_OP_STORE_ADD_ALL, 0, 1, "");
        return run(c);
    }
};

std::vector<std::string> slowIds(int n) {
    std::vector<std::string> ids;
    for (int i = 1; i <= n; ++i) { ids.push_back("fz1-load-" + std::to_string(i)); }
    return ids;
}

constexpr int kLoadMs = 400;

void testNoPassAsLongAsTheRun() {
    std::printf("L1 ADD ALL over eight slow modules\n");
    const std::vector<std::string> ids = slowIds(8);
    world("l1", ids);
    Rig r;
    CHECK(r.readCatalogue(8));
    r.settle();
    CHECK_EQ(r.addAll(), FOXAPI_OK);
    r.longest = 0.0;
    // half way: something has arrived, the run is still going
    CHECK(r.until([&] { return queries().size() >= 3u; }));
    CHECK(Access::running(*r.eng));
    CHECK_EQ(r.run(testing::cmd(FOXAPI_OP_SET_FREQUENCY, 101.1e6)), FOXAPI_OK);   // answered while the run goes on
    // THE PROGRESS THE WINDOW SHOWS ("installing 4 of 8: ..."), read from what the engine published, pass by pass
    std::vector<int> shown;
    CHECK(r.until([&] {
        const std::int32_t n = api()->read_list(r.local->raw(), FOXAPI_LIST_STORE_ACTIVITY, 0, nullptr);
        for (std::int32_t i = 0; i < n; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            api()->read_list(r.local->raw(), FOXAPI_LIST_STORE_ACTIVITY, static_cast<std::uint32_t>(i), &it);
            if (it.id == 2u && (shown.empty() || shown.back() != static_cast<int>(it.value[0]))) { shown.push_back(static_cast<int>(it.value[0])); }
        }
        return !Access::busy(*r.eng);
    }));
    std::printf("  positions the published progress passed through: %zu, the last %d of 8\n", shown.size(), shown.empty() ? 0 : shown.back());
    CHECK(shown.size() >= 4u);
    CHECK(r.settle());
    std::printf("  the longest pass of the run: %.0f ms (one load is %d ms, eight are %d ms)\n", r.longest, kLoadMs, 8 * kLoadMs);
    CHECK(r.longest < 2.0 * kLoadMs);
    CHECK(Access::addAllSummary(*r.eng).find("8 installed, 0 failed") != std::string::npos);
    for (const std::string& id : ids) { CHECK_EQ(queriesOf(id), 1u); }
    const std::string afterRun = records(*r.eng);
    CHECK_EQ(std::count(afterRun.begin(), afterRun.end(), '1') >= 8, true);
    CHECK_EQ(r.run(testing::cmd(FOXAPI_OP_PLUGIN_RESCAN)), FOXAPI_OK);
    r.settle();
    CHECK_EQ(afterRun, records(*r.eng));   // the same modules in the same order as a rescan of the folder
}

void testAFaultingModuleIsContained() {
    std::printf("L2 one module faults as it loads\n");
    std::vector<std::string> ids = slowIds(3);
    ids.push_back("fz1-fault-1");
    world("l2", ids);
    Rig r;
    CHECK(r.readCatalogue(4));
    r.settle();
    CHECK_EQ(r.addAll(), FOXAPI_OK);
    CHECK(r.settle());
    int loaded = 0;
    std::string error;
    for (const cc::LoadedPlugin& p : Access::records(*r.eng)) {
        if (p.loaded) { ++loaded; }
        if (fs::path(p.path).filename().string() == moduleFile("fz1-fault-1")) {
            CHECK(!p.loaded);
            error = p.error;
        }
    }
    std::printf("  loaded %d; the faulting one says: %s\n", loaded, error.c_str());
    CHECK_EQ(loaded, 3);
    CHECK(!error.empty());
    CHECK_EQ(queriesOf("fz1-fault-1"), 1u);   // it ran once: the closing rescan did not load it a second time
}

void testRescanAndRemoveDuringARun() {
    std::printf("L3 a rescan and a removal in the middle of a run\n");
    const std::vector<std::string> ids = slowIds(6);
    world("l3", ids);
    Rig r;
    CHECK(r.readCatalogue(6));
    r.settle();
    CHECK_EQ(r.addAll(), FOXAPI_OK);
    CHECK(r.until([&] { return queries().size() >= 2u; }));
    CHECK(Access::running(*r.eng));
    CHECK_EQ(r.run(testing::cmd(FOXAPI_OP_PLUGIN_RESCAN)), FOXAPI_OK);
    CHECK_EQ(r.addAll(), FOXAPI_OK);   // a second press while one runs is not a second run
    CHECK(r.until([&] { return queries().size() >= 7u; }));   // two before the rescan, which loaded them again, and more since
    const std::string gone = moduleFile("fz1-load-1");
    CHECK_EQ(r.run(testing::cmd(FOXAPI_OP_STORE_REMOVE, 0, 0, gone.c_str())), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(!fs::exists(g_plugins / gone));
    int loaded = 0;
    for (const cc::LoadedPlugin& p : Access::records(*r.eng)) {
        if (p.loaded) { ++loaded; }
    }
    CHECK_EQ(loaded, 5);
    CHECK(Access::addAllSummary(*r.eng).find("6 installed, 0 failed") != std::string::npos);
}

bool mapped(const fs::path& file) {
#if defined(_WIN32)
    return ::GetModuleHandleW(file.filename().wstring().c_str()) != nullptr;
#else
    void* h = ::dlopen(file.string().c_str(), RTLD_NOLOAD | RTLD_LAZY);
    if (h != nullptr) { ::dlclose(h); }
    return h != nullptr;
#endif
}

// THE FILE OF A MODULE THAT HAS ARRIVED BUT IS NOT LISTED YET is held by the process until it is let go: a removal has to do that first,
// or the delete fails and the module stays.
void testRemoveOneThatHasOnlyArrived() {
    std::printf("L5 a removal of a module that has arrived and is not listed yet\n");
    const std::vector<std::string> ids = slowIds(6);
    world("l5", ids);
    Rig r;
    CHECK(r.readCatalogue(6));
    r.settle();
    CHECK_EQ(r.addAll(), FOXAPI_OK);
    CHECK(r.until([&] { return queries().size() >= 2u; }));
    CHECK(Access::running(*r.eng));
    const std::string gone = moduleFile("fz1-load-1");
    CHECK(Access::records(*r.eng).empty());   // nothing listed yet: the run's one rescan has not been
    CHECK_EQ(r.run(testing::cmd(FOXAPI_OP_STORE_REMOVE, 0, 0, gone.c_str())), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(!fs::exists(g_plugins / gone));
    CHECK(!mapped(g_plugins / gone));
    int loaded = 0;
    for (const cc::LoadedPlugin& p : Access::records(*r.eng)) {
        if (p.loaded) { ++loaded; }
    }
    CHECK_EQ(loaded, 5);
}

void testQuitDuringARun() {
    std::printf("L4 the engine destroyed in the middle of a run\n");
    const std::vector<std::string> ids = slowIds(6);
    world("l4", ids);
    {
        Rig r;
        CHECK(r.readCatalogue(6));
        r.settle();
        CHECK_EQ(r.addAll(), FOXAPI_OK);
        CHECK(r.until([&] { return queries().size() >= 2u; }));
        CHECK(Access::running(*r.eng));
        CHECK(mapped(g_plugins / moduleFile("fz1-load-1")) || mapped(g_plugins / moduleFile("fz1-load-2")));
    }
    for (const std::string& id : ids) { CHECK(!mapped(g_plugins / moduleFile(id))); }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    engine_api_test::hermetic("load_freeze");
    g_scratch = fs::temp_directory_path() / ("fox_loadfreeze_" + std::to_string(
#if defined(_WIN32)
        _getpid()
#else
        getpid()
#endif
    ));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    engine_api_test::setEnv("FZ1_LOAD_MS", std::to_string(kLoadMs));
    Access::installHook(&pluginDirHook);
    testNoPassAsLongAsTheRun();
    testAFaultingModuleIsContained();
    testRescanAndRemoveDuringARun();
    testRemoveOneThatHasOnlyArrived();
    testQuitDuringARun();
    cc::PluginRepo::setTransportForTest(nullptr);
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_load_freeze");
}
