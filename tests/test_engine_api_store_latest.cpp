// test_engine_api_store_latest.cpp - THE NEWEST VERSION ON A PRESS (0.99.118, lane E33) against the real engine, real modules and a catalogue server that moves.
// Owner, 2026-12-01: "when you click update on the update it should move straight to the latest update not the next one in the row".
//
// The catalogue is served by a test transport from a scratch folder (nothing leaves this process: any other address fails) that COUNTS every request and
// can change what it lists between two requests, the way the public catalogue does when a plugin is published.
//
//   L1  the owner's case: the list in hand names 1.1.0; the server now names 2.0.0 and has taken 1.1.0 away. Update fits 2.0.0 (RED before: asked for 1.1.0, 404)
//   L2  Install: the same, for a plugin that is not fitted yet
//   L3  a read that fails fits nothing, says so in one plain line with the age of the list in hand; the same press again goes on with that list
//   L4  a download that answers 404 reads once more and tries the row it now has; the same for a checksum that does not match the row; a list that still
//       names the same build is the failure it is - the build is not downloaded twice
//   L5  update-all and install-all over several plugins: each is fitted at its newest, none at an intermediate version
//   L6  nothing is requested without a press: a quiet engine makes no catalogue request; a press makes exactly one (none when the list was read a moment ago)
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
    g_scratch = fs::temp_directory_path() / ("fox_latest_" + std::to_string(pid));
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

// ---- L1 ---------------------------------------------------------------------------------------------------------------------------------------
void testOwnersCase() {
    std::printf("L1 Update goes straight to the newest version\n");
    g_site = g_scratch / "site1";
    g_plugins = g_scratch / "plugins1";
    g_server.reset();
    fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    serve();
    publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
    Rig r;
    Access::freshMs(*r.eng, 0);   // (a press always reads: what a window's press does when the list is more than a moment old)
    CHECK(r.read(1));
    const int indexBefore = g_server.indexCount();
    // The server moves on: 1.1.0 is gone, 2.0.0 is the newest.
    publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}});
    removeFile(kNf, "1.1.0");
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK_EQ(g_server.indexCount(), indexBefore + 1);        // the press read once
    CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 0);   // never asked for the intermediate one
    CHECK_EQ(g_server.count(moduleFile(kNf, "2.0.0")), 1);
    CHECK(onDisk(kNf, "2.0.0"));
    CHECK_EQ(r.error(), std::string());
    if (!onDisk(kNf, "2.0.0")) { std::printf("  folder: %s  error: %s\n", folderWords().c_str(), r.error().c_str()); }
}

// ---- L2 ---------------------------------------------------------------------------------------------------------------------------------------
void testInstall() {
    std::printf("L2 Install fits the newest version too\n");
    g_site = g_scratch / "site2";
    g_plugins = g_scratch / "plugins2";
    g_server.reset();
    fit({});
    publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(1));
    publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}});
    removeFile(kNf, "1.1.0");
    CHECK_EQ(r.run(textCmd(FOXAPI_OP_STORE_INSTALL, kNf, 1)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(onDisk(kNf, "2.0.0"));
    CHECK(!onDisk(kNf, "1.1.0"));
    CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 0);
    CHECK_EQ(r.error(), std::string());
}

// ---- L3 ---------------------------------------------------------------------------------------------------------------------------------------
void testReadFails() {
    std::printf("L3 a read that fails fits nothing and says so; the same press again goes on with the list in hand\n");
    g_site = g_scratch / "site3";
    g_plugins = g_scratch / "plugins3";
    g_server.reset();
    fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
    Rig r;
    Access::freshMs(*r.eng, 0);
    CHECK(r.read(1));
    const std::string before = folderWords();
    { std::lock_guard<std::mutex> lk(g_server.m); g_server.indexFails = true; }
    const int moduleAsks = g_server.count(moduleFile(kNf, "1.1.0"));
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
    CHECK(r.settle());
    // nothing fetched, nothing changed, one plain line
    CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), moduleAsks);
    CHECK_EQ(folderWords(), before);
    const std::string line = r.error();
    CHECK(has(line, "could not be read again"));
    CHECK(has(line, "HTTP 503"));
    CHECK(has(line, "a minute ago"));          // the age of the list in hand
    CHECK(has(line, "Press the same key again"));
    CHECK(!has(line, "fixtures.invalid"));     // no address on the screen
    // THE SAME press again: goes on with the list in hand - 1.1.0, which is what that list names and the server still has
    { std::lock_guard<std::mutex> lk(g_server.m); g_server.indexFails = true; }
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK(onDisk(kNf, "1.1.0"));
    CHECK_EQ(r.error(), std::string());
    { std::lock_guard<std::mutex> lk(g_server.m); g_server.indexFails = false; }
}

// ---- L4 ---------------------------------------------------------------------------------------------------------------------------------------
void testRetry() {
    std::printf("L4 a 404 or a wrong checksum reads once more and tries the row it has then\n");
    // (a) the list was read a moment ago (so the press does not read), then the server moved: 404 -> read -> 2.0.0
    {
        g_site = g_scratch / "site4a";
        g_plugins = g_scratch / "plugins4a";
        g_server.reset();
        fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
        Rig r;                                    // (the default freshness: 30 s)
        CHECK(r.read(1));
        const int indexBefore = g_server.indexCount();
        publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}});
        removeFile(kNf, "1.1.0");
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 1);   // asked once, got 404
        CHECK_EQ(g_server.indexCount(), indexBefore + 1);        // then read once
        CHECK_EQ(g_server.count(moduleFile(kNf, "2.0.0")), 1);
        CHECK(onDisk(kNf, "2.0.0"));
        CHECK_EQ(r.error(), std::string());
    }
    // (b) the checksum in the row is wrong; the row is corrected by the next read
    {
        g_site = g_scratch / "site4b";
        g_plugins = g_scratch / "plugins4b";
        g_server.reset();
        fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11, true}});
        Rig r;
        CHECK(r.read(1));
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 2);   // the first answer was not the row's; the second is
        CHECK(onDisk(kNf, "1.1.0"));
        CHECK_EQ(r.error(), std::string());
    }
    // (c) the list still names the same build: the failure is reported, the build is not downloaded again
    {
        g_site = g_scratch / "site4c";
        g_plugins = g_scratch / "plugins4c";
        g_server.reset();
        fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
        Rig r;
        CHECK(r.read(1));
        const int indexBefore = g_server.indexCount();
        removeFile(kNf, "1.1.0");                                 // gone, and nothing newer
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 1);
        CHECK_EQ(g_server.indexCount(), indexBefore + 1);
        CHECK(has(r.error(), "HTTP 404"));
        CHECK(!onDisk(kNf, "1.1.0"));
        CHECK(onDisk(kNf, "1.0.0"));                              // what was fitted is untouched
    }
}

// ---- L5 ---------------------------------------------------------------------------------------------------------------------------------------
void testSeveral() {
    std::printf("L5 update-all and install-all: every plugin at its newest\n");
    // UPDATE ALL: two fitted plugins; the list in hand names only the first one's update
    {
        g_site = g_scratch / "site5a";
        g_plugins = g_scratch / "plugins5a";
        g_server.reset();
        fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}, {kTwo, "1.0.0", "Notice Fixture Two", FIXTURE_NOTICES_TWO}});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}, {kTwo, "Notice Fixture Two", "1.0.0", FIXTURE_NOTICES_TWO}});
        Rig r;
        Access::freshMs(*r.eng, 0);
        CHECK(r.read(2));
        publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}, {kTwo, "Notice Fixture Two", "1.1.0", FIXTURE_NOTICES_TWO_V11}});
        removeFile(kNf, "1.1.0");
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 0, 1)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK(onDisk(kNf, "2.0.0"));
        CHECK(onDisk(kTwo, "1.1.0"));
        CHECK_EQ(g_server.count(moduleFile(kNf, "1.1.0")), 0);
        CHECK(has(Access::addAllSummary(*r.eng), "2 installed, 0 failed"));
        if (!has(Access::addAllSummary(*r.eng), "2 installed, 0 failed")) { std::printf("  summary: %s  folder: %s\n", Access::addAllSummary(*r.eng).c_str(), folderWords().c_str()); }
    }
    // GET EVERYTHING: one plugin is new in the list since the read, the other moved on
    {
        g_site = g_scratch / "site5b";
        g_plugins = g_scratch / "plugins5b";
        g_server.reset();
        fit({});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
        Rig r;
        Access::freshMs(*r.eng, 0);
        CHECK(r.read(1));
        publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}, {kTwo, "Notice Fixture Two", "1.1.0", FIXTURE_NOTICES_TWO_V11}});
        removeFile(kNf, "1.1.0");
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 1, 0)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK(onDisk(kNf, "2.0.0"));
        CHECK(onDisk(kTwo, "1.1.0"));
        CHECK(!onDisk(kNf, "1.1.0"));
    }
    // A download that 404s inside the run: the catalogue is read once, and the run goes on with that plugin's new row
    {
        g_site = g_scratch / "site5c";
        g_plugins = g_scratch / "plugins5c";
        g_server.reset();
        fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}, {kTwo, "1.0.0", "Notice Fixture Two", FIXTURE_NOTICES_TWO}});
        publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}, {kTwo, "Notice Fixture Two", "1.1.0", FIXTURE_NOTICES_TWO_V11}});
        Rig r;                                                   // default freshness: the press does not read
        CHECK(r.read(2));
        const int indexBefore = g_server.indexCount();
        publish({{kNf, "Notice Fixture", "2.0.0", FIXTURE_NOTICES_V2}, {kTwo, "Notice Fixture Two", "1.1.0", FIXTURE_NOTICES_TWO_V11}});
        removeFile(kNf, "1.1.0");
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 0, 1)), FOXAPI_OK);
        CHECK(r.settle());
        CHECK(onDisk(kNf, "2.0.0"));
        CHECK(onDisk(kTwo, "1.1.0"));
        CHECK_EQ(g_server.indexCount(), indexBefore + 1);
        CHECK(has(Access::addAllSummary(*r.eng), "2 installed, 0 failed"));
        if (!has(Access::addAllSummary(*r.eng), "2 installed, 0 failed")) { std::printf("  summary: %s  folder: %s\n", Access::addAllSummary(*r.eng).c_str(), folderWords().c_str()); }
    }
}

// ---- L6 ---------------------------------------------------------------------------------------------------------------------------------------
void testNothingWithoutAPress() {
    std::printf("L6 nothing is requested without a press\n");
    g_site = g_scratch / "site6";
    g_plugins = g_scratch / "plugins6";
    g_server.reset();
    fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    publish({{kNf, "Notice Fixture", "1.1.0", FIXTURE_NOTICES_V11}});
    {
    Rig r;
    CHECK(r.read(1));
    const int total = g_server.total();
    // a quiet engine: a second of passes
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);
    while (std::chrono::steady_clock::now() < end) {
        r.pass(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK_EQ(g_server.total(), total);
    // a press with a list read a moment ago makes NO catalogue request (only the download)
    const int indexAsks = g_server.indexCount();
    CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
    CHECK(r.settle());
    CHECK_EQ(g_server.indexCount(), indexAsks);
    CHECK(onDisk(kNf, "1.1.0"));
    }
    // a press with a list that is not fresh reads exactly once
    fit({{kNf, "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    Rig r2;
    Access::freshMs(*r2.eng, 30000);                  // (nothing read yet in this engine: the list is not fresh)
    const int before = g_server.indexCount();
    CHECK_EQ(r2.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_NOT_FOUND);   // (no list in hand: nothing is planned, and nothing is requested)
    CHECK_EQ(g_server.indexCount(), before);
    CHECK(r2.read(1));
    Access::forgetRead(*r2.eng);
    const int beforePress = g_server.indexCount();
    CHECK_EQ(r2.run(textCmd(FOXAPP_OP_STORE_UPDATE, kNf)), FOXAPI_OK);
    CHECK(r2.settle());
    CHECK_EQ(g_server.indexCount(), beforePress + 1);
    CHECK(onDisk(kNf, "1.1.0"));
    // and after it, quiet again
    const int after = g_server.total();
    r2.pass(50);
    CHECK_EQ(g_server.total(), after);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    isolate();
    testOwnersCase();
    testInstall();
    testReadFails();
    testRetry();
    testSeveral();
    testNothingWithoutAPress();
    cc::PluginRepo::setTransportForTest(nullptr);
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_store_latest");
}
