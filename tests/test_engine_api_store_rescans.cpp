// test_engine_api_store_rescans.cpp - ONE PLUGIN RESCAN PER STORE RUN (0.99.118, fix lane A1), against the real engine, real modules and a catalogue server.
// Field reports of 5 and 6 December (14 freeze reports from 6 installs): every plugin install, and each step of ADD ALL, ran a full rescan on the
// control thread - unload every module, re-hash every installed file, load every module again - so ADD ALL over 70 plugins was 70 of them.
//
//   R1  ADD ALL over five plugins: ONE rescan for the run (RED before: five), and all five are on disk and loaded by it
//   R2  one plugin installed on its own: one rescan, as before (the single press is not deferred)
//   R3  a run in which one transfer fails (a cancelled one reads the same: "cancelled"): still ONE rescan, and the four that arrived are loaded
//   R4  UPDATE ALL over two fitted plugins: ONE rescan for the run, and the superseded copies of both are cleared after it
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "check.hpp"
#include "core/config.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"

#if !defined(FIXTURE_NOTICES_V1) || !defined(FIXTURE_NOTICES_V11) || !defined(FIXTURE_NOTICES_V2) || !defined(FIXTURE_NOTICES_TWO) || \
    !defined(FIXTURE_NOTICES_TWO_V11)
#error "the notices fixtures are defined by tests/CMakeLists.txt"
#endif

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
    static std::string error(Engine& e) { return e.installError_; }
    static std::string report(Engine& e) { return e.installReport_; }
    static void freshMs(Engine& e, int ms) { e.pressFreshMs_ = ms; }
    static void forgetRead(Engine& e) { e.haveReadOk_ = false; }
    static std::string addAllSummary(Engine& e) { return e.addAllSummary_; }
    static std::uint64_t scans(Engine& e) { return e.pluginScans_; }
    static std::size_t moduleRecords(Engine& e) { return e.pluginHost_.plugins().size(); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

#if defined(_WIN32)
const char* const kModExt = ".dll";
const char* const kOs = "windows";
const char* const kFileOs = "win";
#else
const char* const kModExt = ".so";
const char* const kOs = "linux";
const char* const kFileOs = "linux";
#endif

fs::path g_scratch, g_plugins, g_site;
std::string g_cancelPath;   // a download of this file answers "cancelled", the words a pressed CANCEL gives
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
    g_scratch = fs::temp_directory_path() / ("fox_rescans_" + std::to_string(pid));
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

std::string moduleFile(const std::string& id, const std::string& version) { return id + "-" + version + "-abi3-" + kFileOs + "-x64" + kModExt; }

// ---- the server ------------------------------------------------------------------------------------------------------------------------------
struct Server {
    std::mutex m;
    std::map<std::string, int> requests;   // path -> how many times asked
    bool indexFails = false;               // the index answers "the server returned HTTP 503"
    int indexCount() {
        std::lock_guard<std::mutex> lk(m);
        const auto it = requests.find("index.json");
        return it == requests.end() ? 0 : it->second;
    }
    int count(const std::string& path) {
        std::lock_guard<std::mutex> lk(m);
        const auto it = requests.find(path);
        return it == requests.end() ? 0 : it->second;
    }
    int total() {
        std::lock_guard<std::mutex> lk(m);
        int n = 0;
        for (const auto& kv : requests) { n += kv.second; }
        return n;
    }
    void reset() {
        std::lock_guard<std::mutex> lk(m);
        requests.clear();
        indexFails = false;
    }
} g_server;

void serve() {
    cc::PluginRepo::setTransportForTest([](const std::string& url, std::uint64_t, const std::function<bool(const void*, std::size_t)>& sink, std::string& error) {
        const std::string head = "https://fixtures.invalid/";
        if (url.rfind(head, 0) != 0) {
            error = "the test transport serves fixtures only";
            return false;
        }
        const std::string path = url.substr(head.size());
        bool indexFails = false;
        {
            std::lock_guard<std::mutex> lk(g_server.m);
            ++g_server.requests[path];
            indexFails = g_server.indexFails;
        }
        if (!g_cancelPath.empty() && path == g_cancelPath) {
            error = "cancelled";
            return false;
        }
        if (path == "index.json" && indexFails) {
            error = "the server returned HTTP 503";
            return false;
        }
        std::ifstream in(g_site / path, std::ios::binary);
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

struct Row {
    std::string id, name, version, fixture;
    bool wrongSha = false;
};

// What the catalogue lists NOW: the module files of these rows are put in the folder (a file the catalogue no longer lists is taken away by removeFile).
void publish(const std::vector<Row>& rows) {
    std::error_code ec;
    fs::create_directories(g_site, ec);
    std::string j = "{\"schemaVersion\":1,\"plugins\":[";
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const Row& r = rows[i];
        const std::string file = moduleFile(r.id, r.version);
        fs::copy_file(fs::path(r.fixture), g_site / file, fs::copy_options::overwrite_existing, ec);
        std::string sha, err;
        CHECK(cc::PluginRepo::sha256File((g_site / file).string(), sha, err));
        if (r.wrongSha) { sha = std::string(64, '0'); }
        j += std::string(i == 0 ? "{" : ",{") + "\"id\":\"" + r.id + "\",\"name\":\"" + r.name + "\",\"version\":\"" + r.version +
             "\",\"author\":\"t\",\"licence\":\"MIT\",\"summary\":\"s\",\"abiVersion\":3,\"platforms\":[{\"os\":\"" + kOs + "\",\"arch\":\"x64\",\"file\":\"" +
             file + "\",\"url\":\"https://fixtures.invalid/" + file + "\",\"sha256\":\"" + sha + "\"}]}";
    }
    j += "]}";
    std::ofstream(g_site / "index.json", std::ios::binary) << j;
}
void removeFile(const std::string& id, const std::string& version) {
    std::error_code ec;
    fs::remove(g_site / moduleFile(id, version), ec);
}

// The plugins folder as the store leaves it.
struct Fitted {
    std::string id, version, name, fixture;
};
void fit(const std::vector<Fitted>& modules) {
    std::error_code ec;
    fs::remove_all(g_plugins, ec);
    fs::create_directories(g_plugins, ec);
    std::vector<cc::InstalledPlugin> records;
    for (const Fitted& m : modules) {
        fs::copy_file(fs::path(m.fixture), g_plugins / moduleFile(m.id, m.version), fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
        cc::InstalledPlugin ip;
        ip.id = m.id;
        ip.name = m.name;
        ip.version = m.version;
        ip.file = moduleFile(m.id, m.version);
        ip.abiVersion = 3;
        records.push_back(ip);
    }
    std::string err;
    CHECK(cc::PluginRepo::saveManifest(g_plugins.string(), records, {}, err));
}
bool onDisk(const std::string& id, const std::string& version) { return fs::exists(g_plugins / moduleFile(id, version)); }
std::string folderWords() {
    std::vector<std::string> names;
    for (const fs::directory_entry& e : fs::directory_iterator(g_plugins)) {
        const std::string n = e.path().filename().string();
        if (n.size() > 4 && (n.find(".dll") != std::string::npos || n.find(".so") != std::string::npos || n.find(".part") != std::string::npos)) { names.push_back(n); }
    }
    std::sort(names.begin(), names.end());
    std::string out;
    for (const std::string& n : names) { out += n + ";"; }
    return out;
}

FoxCommand textCmd(std::uint32_t op, const std::string& text, long long i0 = 0, long long i1 = 0, double n0 = 0.0) {
    FoxCommand c = testing::cmd(op, 0, i0, text.c_str());
    c.ival[1] = i1;
    c.num[0] = n0;
    return c;
}

struct Rig {
    std::unique_ptr<cascade::engine::Engine> eng;
    std::unique_ptr<testing::Session> local;
    Rig() {
        eng = std::make_unique<cascade::engine::Engine>();
        eng->configureApi(kHooks);
        eng->initialise();
        cc::AppConfig c;
        c.volume = 0.0f;
        c.pluginCatalogueUrl = "https://fixtures.invalid/index.json";
        Access::apply(*eng, c);
        local = std::make_unique<testing::Session>(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL,
                                                   FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_ADMIN);
        CHECK(local->ok());
        pass();
    }
    ~Rig() {
        local.reset();
        eng.reset();
    }
    void pass(int n = 3) {
        for (int i = 0; i < n; ++i) { eng->controlPass(); }
    }
    template <class F>
    bool until(F done, int ms = 10000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            pass(1);
            if (done()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return false;
    }
    bool settle(int ms = 10000) {
        pass(2);
        return until([&] { return !Access::busy(*eng); }, ms);
    }
    std::int32_t run(const FoxCommand& c) {
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const std::int32_t n = api()->submit(local->raw(), &c, 1, &sr);
        if (n < 0 || sr.status != FOXAPI_OK) { return n < 0 ? n : sr.status; }
        for (int i = 0; i < 20; ++i) {
            pass(1);
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const std::int32_t got = api()->poll_results(local->raw(), r, 16);
            for (std::int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) { return r[k].status; }
            }
        }
        return FOXAPI_FAILED;
    }
    // The catalogue read the way CHECK AGAIN reads it.
    bool read(int entries) {
        if (run(testing::cmd(FOXAPI_OP_STORE_FETCH)) != FOXAPI_OK) { return false; }
        return until([&] {
            return api()->read_list(local->raw(), FOXAPI_LIST_CATALOGUE, 0, nullptr) == entries && !Access::busy(*eng);
        });
    }
    std::string error() { return Access::error(*eng); }
};

bool has(const std::string& hay, const char* needle) { return hay.find(needle) != std::string::npos; }

const std::string kNf = "notice-fixture", kTwo = "notice-fixture-two";

const std::vector<std::string> kFive = {"rescan-a", "rescan-b", "rescan-c", "rescan-d", "rescan-e"};

std::vector<Row> fiveRows() {
    std::vector<Row> rows;
    for (const std::string& id : kFive) { rows.push_back({id, "Rescan " + id, "1.0.0", FIXTURE_NOTICES_V1}); }
    return rows;
}

// ---- R1 ---------------------------------------------------------------------------------------------------------------------------------------
void testAddAllOnce() {
    std::printf("R1 ADD ALL over five plugins rescans once\n");
    g_site = g_scratch / "site1";
    g_plugins = g_scratch / "plugins1";
    g_server.reset();
    g_cancelPath.clear();
    fit({});
    serve();
    publish(fiveRows());
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(5));
    r.settle();
    const std::uint64_t before = Access::scans(*r.eng);
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 1, 0)), FOXAPI_OK);
    CHECK(r.settle());
    for (const std::string& id : kFive) { CHECK(onDisk(id, "1.0.0")); }
    CHECK(has(Access::addAllSummary(*r.eng), "5 installed, 0 failed"));
    CHECK_EQ(Access::scans(*r.eng) - before, 1u);
    CHECK_EQ(Access::moduleRecords(*r.eng), 5u);   // the one rescan came AFTER the last file landed
    std::printf("  rescans over the run: %llu\n", static_cast<unsigned long long>(Access::scans(*r.eng) - before));
}

// ---- R2 ---------------------------------------------------------------------------------------------------------------------------------------
void testSingleInstall() {
    std::printf("R2 one plugin on its own rescans once, at once\n");
    g_site = g_scratch / "site2";
    g_plugins = g_scratch / "plugins2";
    g_server.reset();
    g_cancelPath.clear();
    fit({});
    serve();
    publish(fiveRows());
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(5));
    r.settle();
    const std::uint64_t before = Access::scans(*r.eng);
    CHECK_EQ(r.run(textCmd(FOXAPI_OP_STORE_INSTALL, kFive[0], 1)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(onDisk(kFive[0], "1.0.0"));
    CHECK_EQ(Access::scans(*r.eng) - before, 1u);
    CHECK_EQ(Access::moduleRecords(*r.eng), 1u);
}

// ---- R3 ---------------------------------------------------------------------------------------------------------------------------------------
void testRunWithAFailure() {
    std::printf("R3 a run with one cancelled transfer still rescans once, and loads what arrived\n");
    g_site = g_scratch / "site3";
    g_plugins = g_scratch / "plugins3";
    g_server.reset();
    fit({});
    serve();
    publish(fiveRows());
    g_cancelPath = moduleFile(kFive[2], "1.0.0");
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(5));
    r.settle();
    const std::uint64_t before = Access::scans(*r.eng);
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 1, 0)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(has(Access::addAllSummary(*r.eng), "4 installed, 1 failed"));
    CHECK(!onDisk(kFive[2], "1.0.0"));
    CHECK_EQ(Access::scans(*r.eng) - before, 1u);
    CHECK_EQ(Access::moduleRecords(*r.eng), 4u);
    g_cancelPath.clear();
}

// ---- R4 ---------------------------------------------------------------------------------------------------------------------------------------
void testUpdateAll() {
    std::printf("R4 UPDATE ALL rescans once and still clears the copies it superseded\n");
    g_site = g_scratch / "site4";
    g_plugins = g_scratch / "plugins4";
    g_server.reset();
    g_cancelPath.clear();
    fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}, {kTwo, "1.0.0", "Notice Fixture Two", FIXTURE_NOTICES_TWO}});
    serve();
    publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}, {kTwo, "Notice Fixture Two", "1.1.0", FIXTURE_NOTICES_TWO_V11}});
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(2));
    r.settle();
    const std::uint64_t before = Access::scans(*r.eng);
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 0, 1)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(onDisk(kNf, "1.1.0"));
    CHECK(onDisk(kTwo, "1.1.0"));
    CHECK(has(Access::addAllSummary(*r.eng), "2 installed, 0 failed"));
    // one rescan for the run, and one more once the old copies are deleted (a clean-up that removed something is followed by a rescan)
    CHECK(Access::scans(*r.eng) - before <= 2u);
    CHECK(!onDisk(kNf, "1.0.0"));
    CHECK(!onDisk(kTwo, "1.0.0"));
    std::printf("  rescans over the run: %llu; folder: %s\n", static_cast<unsigned long long>(Access::scans(*r.eng) - before), folderWords().c_str());
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    isolate();
    testAddAllOnce();
    testSingleInstall();
    testRunWithAFailure();
    testUpdateAll();
    cc::PluginRepo::setTransportForTest(nullptr);
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_store_rescans");
}
