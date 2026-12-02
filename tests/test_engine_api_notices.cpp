// test_engine_api_notices.cpp - A PLUGIN'S NOTICES (CASCADE_CAP_NOTICES, 0.99.118) against the real engine, real modules and the real plugin UI port, with
// no window and no network: the catalogue is served by a test transport from files in a scratch folder, and the plugin folder is a scratch folder.
// The module is tests/fixtures/notices_plugin.cpp (two notices: one waiting, one accepted), built several times.
//
//   N1  the loader: a declared table is copied entry by entry (a bad entry is skipped), a bad table refuses the module, the catalogue knows the bit's name
//   N2  an older plugin - the settings fixture built against the 0.99.117 header - loads exactly as the same source built today, and declares nothing
//   N3  the port lists a STOPPED module's notices and takes an answer, with nothing created and nothing attached; the module keeps the consent; a withdrawal;
//       a record that cannot be read is "cannot tell", never accepted; an answer for a notice that is not there reaches no module
//   N4  knownCapabilities says the host shows notices only when the window attached saying so
//   N5  a release empties the feed (no pointer into a module outlives it)
//   N6  an update: the same words keep the acceptance, changed words are waiting again
//   N7  the store: the legal notice of each installed module; one batch a press, after the whole run; a failed transfer in its batch with no file; the kept
//       catalogue gives the legal notice with no fetch
//   N8  nothing of a declared notice - id, words, tick, fingerprint, date of the answer - is in any list a session can read, in the web page's status, in the
//       diagnostic log or bundle; and only the files that draw and keep notices name the data at all
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <iterator>
#include <set>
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
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/plugin_api.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_repo.hpp"
#include "core/plugin_ui_port.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "net/web_server.hpp"

#if !defined(FIXTURE_NOTICES_V1) || !defined(FIXTURE_NOTICES_V11) || !defined(FIXTURE_NOTICES_V2) || !defined(FIXTURE_NOTICES_TWO) || \
    !defined(FIXTURE_PLAIN_NOW) || !defined(FIXTURE_PLAIN_0117) || !defined(NOTICES_SOURCE_ROOT)
#error "the notices fixtures and NOTICES_SOURCE_ROOT are defined by tests/CMakeLists.txt"
#endif

namespace fs = std::filesystem;
namespace cc = cascade::core;

namespace cascade::gui {
// The engine's friend, as every test that reaches an engine member is.
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHook(std::string (*dir)()) { Engine::testHooks_.pluginDir = dir; }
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

const char* const kLegalOne = "ZZLEGAL one: receiving is allowed, passing on may not be.";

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
    g_scratch = fs::temp_directory_path() / ("fox_notices_" + std::to_string(pid));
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

// The catalogue's file-name convention (the OS word in a file name is "win", the platform's os key "windows").
std::string moduleFile(const std::string& id, const std::string& version) { return id + "-" + version + "-abi3-" + kFileOs + "-x64" + kModExt; }

struct Fitted {
    std::string id, version, name, fixture;
};

// The plugins folder as the store leaves it: module files and the records that give them their catalogue ids.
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

void* mapped(const std::string& file) {
    const fs::path p = g_plugins / file;
#if defined(_WIN32)
    return reinterpret_cast<void*>(::GetModuleHandleW(p.wstring().c_str()));
#else
    void* h = ::dlopen(p.string().c_str(), RTLD_NOLOAD | RTLD_NOW);
    if (h != nullptr) { ::dlclose(h); }
    return h;
#endif
}
template <class Fn>
Fn entry(const std::string& file, const char* symbol) {
    void* m = mapped(file);
    if (m == nullptr) { return nullptr; }
#if defined(_WIN32)
    return reinterpret_cast<Fn>(::GetProcAddress(reinterpret_cast<HMODULE>(m), symbol));
#else
    return reinterpret_cast<Fn>(::dlsym(m, symbol));
#endif
}
struct Counts {
    int creates = -1, attaches = -1, states = -1, answers = -1;
};
Counts countsOf(const std::string& file) {
    Counts c;
    if (const auto fn = entry<void (*)(int*, int*, int*, int*)>(file, "notices_fixture_counts")) { fn(&c.creates, &c.attaches, &c.states, &c.answers); }
    return c;
}

// An engine with a local session and, when asked, the window's plugin UI port.
struct Rig {
    std::unique_ptr<cascade::engine::Engine> eng;
    std::unique_ptr<testing::Session> local;
    std::unique_ptr<cc::PluginUiPort> port;

    explicit Rig(const cc::AppConfig& cfg = cc::AppConfig{}) {
        eng = std::make_unique<cascade::engine::Engine>();
        eng->configureApi(kHooks);
        eng->initialise();
        cc::AppConfig c = cfg;
        c.volume = 0.0f;
        Access::apply(*eng, c);
        local = std::make_unique<testing::Session>(api(), eng->apiHandle(), FOXAPI_SESSION_LOCAL,
                                                   FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_ADMIN);
        CHECK(local->ok());
        pass();
    }
    ~Rig() {
        if (port != nullptr) {
            port->release();
            port->disconnect();
            port.reset();
        }
        local.reset();
        eng.reset();
    }
    void attach(bool showsNotices = true) {
        cc::PluginUiAttach a{};
        a.structSize = sizeof(a);
        a.session = local->raw();
        a.showsNotices = showsNotices;
        void* out = nullptr;
        CHECK_EQ(api()->get_local_extension(eng->apiHandle(), FOXAPI_EXT_PLUGIN_UI, &a, &out), FOXAPI_OK);
        port.reset(static_cast<cc::PluginUiPort*>(out));
        pass();
    }
    void pass(int n = 3) {
        for (int i = 0; i < n; ++i) {
            eng->controlPass();
            if (port != nullptr) { port->applyNewestDirective(); }
        }
    }
    template <class F>
    bool until(F done, int ms = 8000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < end) {
            pass(1);
            if (done()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return false;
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
    const cc::PluginNoticeFeed& feed() { return port->noticeFeed(); }
    const cc::HostNotice* notice(const std::string& file, const std::string& id) {
        for (const cc::HostNoticeModule& m : feed().modules) {
            if (m.file != file) { continue; }
            for (const cc::HostNotice& n : m.notices) {
                if (n.id == id) { return &n; }
            }
        }
        return nullptr;
    }
    std::string setting(const char* plugin, const char* key) {
        pass();   // the engine takes the settings store into the configuration on its pass
        const cc::AppConfig c = Access::snapshot(*eng);
        const auto p = c.pluginSettings.find(plugin);
        if (p == c.pluginSettings.end()) { return "<none>"; }
        const auto k = p->second.find(key);
        return k == p->second.end() ? std::string("<none>") : k->second;
    }
};

std::string stateWord(const cc::HostNotice* n) {
    if (n == nullptr) { return "<no notice>"; }
    switch (n->state) {
        case cc::NoticeStateKind::Unknown: return "unknown";
        case cc::NoticeStateKind::Unanswered: return "unanswered";
        case cc::NoticeStateKind::Accepted: return "accepted " + n->date;
        case cc::NoticeStateKind::Declined: return "declined " + n->date;
    }
    return "?";
}

std::string today() {
    const std::time_t t = std::time(nullptr);
    std::tm tmv{};
#if defined(_WIN32)
    gmtime_s(&tmv, &t);
#else
    gmtime_r(&t, &tmv);
#endif
    char b[16];
    std::strftime(b, sizeof(b), "%Y-%m-%d", &tmv);
    return b;
}

// ---- N1 ---------------------------------------------------------------------------------------------------------------------------------
std::int32_t fakeState(const CascadeNoticeHost*, const char*, CascadeNoticeState*) { return CASCADE_API_FAILED; }
std::int32_t fakeAnswer(const CascadeNoticeHost*, const char*, std::uint32_t) { return CASCADE_API_FAILED; }
void* fakeCreate() { return nullptr; }
std::uint32_t fakeColumns(void*, char[CASCADE_PANEL_MAX_COLUMNS][CASCADE_PANEL_CELL_CHARS]) { return 0; }
std::int32_t fakeRows(void*, CascadePanelRow*, std::uint32_t) { return 0; }
void fakeDestroy(void*) {}

cc::PluginRejection judge(const CascadeNoticesApi* table, std::uint32_t tableSize = sizeof(CascadeNoticesApi)) {
    static const CascadePanelApi panel{sizeof(CascadePanelApi), "p", &fakeCreate, &fakeColumns, &fakeRows, &fakeDestroy};
    CascadeCapabilityEntry caps[2] = {{CASCADE_CAP_PANEL, sizeof(CascadePanelApi), &panel}, {CASCADE_CAP_NOTICES, tableSize, table}};
    CascadePluginDesc d{sizeof(CascadePluginDesc), CASCADE_PLUGIN_ABI_VERSION, "n", "1", "a", "MIT",
                        CASCADE_CAP_PANEL | CASCADE_CAP_NOTICES, table == nullptr ? 1u : 2u, caps};
    return cc::validatePluginDesc(&d);
}

CascadeNoticeSpec specOf(const char* id, const char* title, const char* body, const char* tick) {
    CascadeNoticeSpec s{};
    s.structSize = sizeof(s);
    std::strncpy(s.id, id, sizeof(s.id));  // (an id of 32 bytes is left with no terminator on purpose)
    s.title = title;
    s.body = body;
    s.tickLabel = tick;
    return s;
}

void testLoader() {
    std::printf("N1 the loader\n");
    static CascadeNoticeSpec one[1] = {specOf("a", "T", "B", "K")};
    const CascadeNoticesApi good{sizeof(CascadeNoticesApi), 1u, one, &fakeState, &fakeAnswer};
    CHECK(judge(&good) == cc::PluginRejection::None);
    CHECK(judge(nullptr) == cc::PluginRejection::MissingNoticesApi);
    CascadeNoticesApi bad = good;
    bad.structSize = sizeof(CascadeNoticesApi) + 8u;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesStructSizeMismatch);
    bad = good;
    bad.count = 0;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesBadTable);
    bad = good;
    bad.count = CASCADE_MAX_NOTICES + 1u;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesBadTable);
    bad = good;
    bad.notices = nullptr;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesBadTable);
    bad = good;
    bad.get_state = nullptr;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesBadTable);
    bad = good;
    bad.answer = nullptr;
    CHECK(judge(&bad) == cc::PluginRejection::NoticesBadTable);

    static const std::string longTitle(CASCADE_NOTICE_TITLE_BYTES, 't');
    static const std::string longBody(CASCADE_NOTICE_BODY_BYTES, 'b');
    static const std::string longTick(CASCADE_NOTICE_TICK_BYTES, 'k');
    static CascadeNoticeSpec many[8];
    many[0] = specOf("ok.one", "Title", "Line one\nLine two", "Tick");
    many[1] = specOf("has space", "T", "B", "K");                              // an id outside the alphabet
    many[2] = specOf("ok.one", "Again", "B", "K");                             // a second entry for one id
    many[3] = specOf("two-lines", "T\nU", "B", "K");                           // a title of two lines
    many[4] = specOf("0123456789012345678901234567890123", "T", "B", "K");     // an id with no room for its terminator
    many[5] = specOf("bad-utf8", "T", "B\xC3", "K");                           // not UTF-8
    many[6] = specOf("no-tick", "T", "B", "");                                 // nothing beside the box
    many[7] = specOf("ok_two", "T2", "B2", "K2");
    CascadeNoticesApi api8{sizeof(CascadeNoticesApi), 8u, many, &fakeState, &fakeAnswer};
    std::vector<cc::PluginNoticeSpec> read = cc::noticeSpecsFrom(&api8);
    std::string ids;
    for (const cc::PluginNoticeSpec& s : read) { ids += s.id + ";"; }
    CHECK_EQ(ids, std::string("ok.one;ok_two;"));
    static CascadeNoticeSpec longs[4];
    longs[0] = specOf("t", longTitle.c_str(), "B", "K");
    longs[1] = specOf("b", "T", longBody.c_str(), "K");
    longs[2] = specOf("k", "T", "B", longTick.c_str());
    longs[3] = specOf("size", "T", "B", "K");
    longs[3].structSize = sizeof(CascadeNoticeSpec) + 4u;                      // a later host's entry size
    CascadeNoticesApi api4{sizeof(CascadeNoticesApi), 4u, longs, &fakeState, &fakeAnswer};
    CHECK(cc::noticeSpecsFrom(&api4).empty());

    CHECK_EQ(cc::PluginRepo::capabilityBitForName("CASCADE_CAP_NOTICES"), static_cast<std::uint32_t>(CASCADE_CAP_NOTICES));

    fit({{"notice-fixture", "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    cc::PluginHost host;
    host.scan(g_plugins.string());
    CHECK(host.plugins().size() == 1 && host.plugins()[0].loaded);
    if (host.plugins().size() == 1) {
        const cc::LoadedPlugin& p = host.plugins()[0];
        CHECK(p.noticesApi != nullptr);
        CHECK_EQ(p.notices.size(), std::size_t{2});
        if (p.notices.size() == 2) {
            CHECK_EQ(p.notices[0].id, std::string("zzn-positions"));
            CHECK_EQ(p.notices[1].tickLabel, std::string("ZZNOTICE Send what I decode."));
        }
    }
}

// ---- N2 ---------------------------------------------------------------------------------------------------------------------------------
void testOlderPlugin() {
    std::printf("N2 a plugin built against the 0.99.117 header\n");
    fit({{"plain-fixture", "1.0.0", "Settings Form Fixture", FIXTURE_PLAIN_0117}});
    cc::PluginHost before;
    before.scan(g_plugins.string());
    CHECK(before.plugins().size() == 1 && before.plugins()[0].loaded);
    const std::uint32_t oldCaps = before.plugins().empty() ? 0u : before.plugins()[0].capabilities;
    if (!before.plugins().empty()) {
        CHECK(before.plugins()[0].noticesApi == nullptr && before.plugins()[0].notices.empty());
        CHECK(before.plugins()[0].settingsUi != nullptr && before.plugins()[0].decoder != nullptr && before.plugins()[0].panel != nullptr);
    }
    before.unloadAll();
    fit({{"plain-fixture", "1.0.0", "Settings Form Fixture", FIXTURE_PLAIN_NOW}});
    cc::PluginHost now;
    now.scan(g_plugins.string());
    CHECK(now.plugins().size() == 1 && now.plugins()[0].loaded);
    if (!now.plugins().empty()) { CHECK_EQ(now.plugins()[0].capabilities, oldCaps); }
    now.unloadAll();

    fit({{"plain-fixture", "1.0.0", "Settings Form Fixture", FIXTURE_PLAIN_0117}});
    Rig r;
    r.attach();
    CHECK(r.feed().modules.empty());   // an older plugin declares nothing
    CHECK_EQ(r.feed().loadedFiles.size(), std::size_t{1});
}

// ---- N3, N5 -----------------------------------------------------------------------------------------------------------------------------
void testAnswers() {
    std::printf("N3 a stopped module: listed, answered, nothing created or attached\n");
    const std::string file = moduleFile("notice-fixture", "1.0.0");
    fit({{"notice-fixture", "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    cc::AppConfig cfg;
    cfg.pluginRun["notice-fixture"] = "stopped";
    Rig r(cfg);
    // Loaded afresh while STOPPED (the start-up scan ran before the settings were applied): nothing of this load is created or attached.
    Access::rescan(*r.eng);
    r.attach();
    r.pass();
    {
        const Counts c = countsOf(file);
        CHECK_EQ(c.creates, 0);
        CHECK_EQ(c.attaches, 0);
    }
    CHECK_EQ(stateWord(r.notice(file, "zzn-positions")), std::string("unanswered"));
    CHECK_EQ(stateWord(r.notice(file, "zzn-upload")), std::string("accepted 2026-11-20"));
    // NOTHING IS ANSWERED BY ASKING.
    CHECK_EQ(countsOf(file).answers, 0);
    CHECK_EQ(r.setting("Notice Fixture", "zzn.positions"), std::string("<none>"));

    // An answer for a notice that is not there, or a module that is not there, reaches no module.
    CHECK(!r.port->answerNotice(file, "no-such-notice", true));
    CHECK(!r.port->answerNotice("no-such-module.dll", "zzn-positions", true));
    CHECK_EQ(countsOf(file).answers, 0);

    const std::uint64_t before = r.feed().revision;
    CHECK(r.port->answerNotice(file, "zzn-positions", true));
    CHECK_EQ(stateWord(r.notice(file, "zzn-positions")), std::string("accepted ") + today());
    CHECK(r.feed().revision > before);
    const std::string kept = r.setting("Notice Fixture", "zzn.positions");
    CHECK(kept.size() > 28 && kept.substr(16, 1) == ";" && kept.substr(17, 10) == today());   // the plugin's own record, as it keeps it
    {
        const Counts c = countsOf(file);
        CHECK_EQ(c.answers, 1);
        CHECK_EQ(c.creates, 0);    // not one instance, not one attach, through all of it
        CHECK_EQ(c.attaches, 0);
    }

    CHECK(r.port->answerNotice(file, "zzn-upload", false));
    CHECK_EQ(stateWord(r.notice(file, "zzn-upload")), std::string("declined ") + today());

    // A RECORD THAT CANNOT BE READ is "cannot tell" - never accepted. (The states are asked again after kNoticeRefreshMs.)
    if (const auto refuse = entry<void (*)(int)>(file, "notices_fixture_refuse")) {
        refuse(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        CHECK_EQ(stateWord(r.notice(file, "zzn-positions")), std::string("unknown"));
        refuse(0);
        std::this_thread::sleep_for(std::chrono::milliseconds(700));
        CHECK_EQ(stateWord(r.notice(file, "zzn-positions")), std::string("accepted ") + today());
    } else {
        CHECK(false);
    }

    std::printf("N5 a release empties the feed\n");
    r.port->release();
    CHECK(r.port->noticeFeed().modules.empty());
    CHECK(r.port->noticeFeed().loadedFiles.empty());
    CHECK(!r.port->answerNotice(file, "zzn-positions", false));
}

// ---- N4 ---------------------------------------------------------------------------------------------------------------------------------
void testSupportBit() {
    std::printf("N4 the host says it shows notices only for a window that does\n");
    const std::string file = moduleFile("notice-fixture", "1.0.0");
    for (const bool shows : {false, true}) {
        fit({{"notice-fixture", "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
        cc::AppConfig cfg;
        cfg.pluginRun["notice-fixture"] = "always";
        Rig r(cfg);
        r.attach(shows);
        CHECK(r.until([&] { return countsOf(file).attaches > 0; }));
        const auto known = entry<std::uint32_t (*)()>(file, "notices_fixture_known");
        CHECK(known != nullptr);
        if (known != nullptr) {
            const std::uint32_t word = known();
            CHECK_EQ((word & CASCADE_CAP_NOTICES) != 0u, shows);
            CHECK_EQ(word | CASCADE_CAP_NOTICES, static_cast<std::uint32_t>(CASCADE_CAP_ALL_KNOWN));
        }
        // A RUNNING INSTANCE HEARS OF THE ANSWER: its own read, through its own host table.
        if (shows) {
            const auto on = entry<int (*)()>(file, "notices_fixture_feature_on");
            CHECK(on != nullptr);
            if (on != nullptr) {
                CHECK_EQ(on(), 0);
                CHECK(r.port->answerNotice(file, "zzn-positions", true));
                CHECK_EQ(on(), 1);
                CHECK(r.port->answerNotice(file, "zzn-positions", false));
                CHECK_EQ(on(), 0);
            }
        }
    }
}

// ---- N6 ---------------------------------------------------------------------------------------------------------------------------------
void testUpdateReasks() {
    std::printf("N6 an update: the same words stay accepted, changed words ask again\n");
    fit({{"notice-fixture", "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    Rig r;
    r.attach();
    CHECK(r.port->answerNotice(moduleFile("notice-fixture", "1.0.0"), "zzn-positions", true));
    fit({{"notice-fixture", "1.1.0", "Notice Fixture", FIXTURE_NOTICES_V11}});
    Access::rescan(*r.eng);
    r.pass();
    CHECK_EQ(stateWord(r.notice(moduleFile("notice-fixture", "1.1.0"), "zzn-positions")), std::string("accepted ") + today());
    fit({{"notice-fixture", "2.0.0", "Notice Fixture", FIXTURE_NOTICES_V2}});
    Access::rescan(*r.eng);
    r.pass();
    CHECK_EQ(stateWord(r.notice(moduleFile("notice-fixture", "2.0.0"), "zzn-positions")), std::string("unanswered"));
}

// ---- N7 ---------------------------------------------------------------------------------------------------------------------------------
struct Row {
    std::string id, name, version, legal, fixture;
    bool wrongSha = false;
};
fs::path g_site;
void publishCatalogue(const std::vector<Row>& rows) {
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
             "\",\"author\":\"t\",\"licence\":\"MIT\",\"summary\":\"s\",\"legalNotice\":\"" + r.legal + "\",\"abiVersion\":3,\"platforms\":[{\"os\":\"" + kOs +
             "\",\"arch\":\"x64\",\"file\":\"" + file + "\",\"url\":\"https://fixtures.invalid/" + file + "\",\"sha256\":\"" + sha + "\"}]}";
    }
    j += "]}";
    std::ofstream(g_site / "index.json", std::ios::binary) << j;
}
void serveCatalogue() {
    // Every transfer is answered from the scratch folder; any other address fails. Nothing leaves this process.
    cc::PluginRepo::setTransportForTest([](const std::string& url, std::uint64_t, const std::function<bool(const void*, std::size_t)>& sink, std::string& error) {
        const std::string head = "https://fixtures.invalid/";
        if (url.rfind(head, 0) != 0) {
            error = "the test transport serves fixtures only";
            return false;
        }
        std::ifstream in(g_site / url.substr(head.size()), std::ios::binary);
        if (!in) {
            error = "HTTP 404";
            return false;
        }
        std::ostringstream all;
        all << in.rdbuf();
        const std::string body = all.str();
        return sink(body.data(), body.size());
    });
}

FoxCommand textCmd(std::uint32_t op, const std::string& text, long long i0 = 0, long long i1 = 0) {
    FoxCommand c = testing::cmd(op, 0, i0, text.c_str());
    c.ival[1] = i1;
    return c;
}

bool fetch(Rig& r, int entries) {
    if (r.run(textCmd(FOXAPP_OP_SET_CATALOGUE_URL, "https://fixtures.invalid/index.json")) != FOXAPI_OK) { return false; }
    if (r.run(testing::cmd(FOXAPI_OP_STORE_FETCH)) != FOXAPI_OK) { return false; }
    return r.until([&] {
        return api()->read_list(r.local->raw(), FOXAPI_LIST_CATALOGUE, 0, nullptr) == entries &&
               api()->read_list(r.local->raw(), FOXAPI_LIST_STORE_ACTIVITY, 0, nullptr) == 0;
    });
}

std::string batchWords(const cc::NoticeBatch& b) {
    std::vector<std::string> parts;
    for (const cc::NoticeArrival& a : b.arrivals) { parts.push_back(a.catalogueKey + "=" + (a.file.empty() ? std::string("(failed)") : a.file)); }
    std::sort(parts.begin(), parts.end());
    std::string out;
    for (const std::string& p : parts) { out += p + ";"; }
    return out;
}

std::string legalOf(const cc::PluginNoticeFeed& f, const std::string& key) {
    for (const cc::InstalledNoticeFact& i : f.store.installed) {
        if (i.catalogueKey == key) { return i.legalNotice; }
    }
    return "<not listed>";
}

void testStore() {
    std::printf("N7 the store\n");
    g_site = g_scratch / "site";
    g_plugins = g_scratch / "store-plugins";
    std::error_code ec;
    fs::remove_all(g_plugins, ec);
    fs::create_directories(g_plugins, ec);
    serveCatalogue();
    publishCatalogue({{"notice-fixture", "Notice Fixture", "1.0.0", kLegalOne, FIXTURE_NOTICES_V1},
                      {"plain-fixture", "Settings Form Fixture", "1.0.0", "", FIXTURE_PLAIN_NOW},
                      {"broken-fixture", "Broken Fixture", "1.0.0", "", FIXTURE_NOTICES_TWO, true}});
    {
        Rig r;
        r.attach();
        CHECK(fetch(r, 3));
        CHECK(r.feed().store.batches.empty());

        // One Install: one batch, once the module is in place.
        CHECK_EQ(r.run(textCmd(FOXAPI_OP_STORE_INSTALL, "notice-fixture", 1)), FOXAPI_OK);
        CHECK(r.until([&] { return r.feed().store.batches.size() == 1; }));
        if (!r.feed().store.batches.empty()) {
            CHECK_EQ(batchWords(r.feed().store.batches.back()), "notice-fixture=" + moduleFile("notice-fixture", "1.0.0") + ";");
        }
        CHECK_EQ(legalOf(r.feed(), "notice-fixture"), std::string(kLegalOne));
        CHECK_EQ(stateWord(r.notice(moduleFile("notice-fixture", "1.0.0"), "zzn-positions")), std::string("unanswered"));

        // A transfer that fails is in its batch with no file.
        CHECK_EQ(r.run(textCmd(FOXAPI_OP_STORE_INSTALL, "broken-fixture", 0)), FOXAPI_OK);
        CHECK(r.until([&] { return r.feed().store.batches.size() == 2; }));
        if (r.feed().store.batches.size() == 2) { CHECK_EQ(batchWords(r.feed().store.batches.back()), std::string("broken-fixture=(failed);")); }

        // GET EVERYTHING over two plugins and an update: ONE batch, when the whole run is over.
        publishCatalogue({{"notice-fixture", "Notice Fixture", "1.1.0", kLegalOne, FIXTURE_NOTICES_V11},
                          {"plain-fixture", "Settings Form Fixture", "1.0.0", "", FIXTURE_PLAIN_NOW}});
        CHECK(fetch(r, 2));
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_ADD_ALL, "", 1, 0)), FOXAPI_OK);
        CHECK(r.until([&] { return r.feed().store.batches.size() == 3; }));
        r.pass(10);
        CHECK_EQ(r.feed().store.batches.size(), std::size_t{3});
        if (r.feed().store.batches.size() == 3) {
            CHECK_EQ(batchWords(r.feed().store.batches.back()), "notice-fixture=" + moduleFile("notice-fixture", "1.1.0") + ";plain-fixture=" +
                                                                    moduleFile("plain-fixture", "1.0.0") + ";");
        }

        // UPDATE (one plugin), by the Update key's own op.
        publishCatalogue({{"notice-fixture", "Notice Fixture", "2.0.0", kLegalOne, FIXTURE_NOTICES_V2},
                          {"plain-fixture", "Settings Form Fixture", "1.0.0", "", FIXTURE_PLAIN_NOW}});
        CHECK(fetch(r, 2));
        CHECK_EQ(r.run(textCmd(FOXAPP_OP_STORE_UPDATE, "notice-fixture")), FOXAPI_OK);
        CHECK(r.until([&] { return r.feed().store.batches.size() == 4; }));
        if (r.feed().store.batches.size() == 4) {
            CHECK_EQ(batchWords(r.feed().store.batches.back()), "notice-fixture=" + moduleFile("notice-fixture", "2.0.0") + ";");
        }
    }
    {
        // A NEW RUN, no fetch: the legal notice comes from the kept copy of the catalogue.
        cc::PluginRepo::setTransportForTest([](const std::string&, std::uint64_t, const std::function<bool(const void*, std::size_t)>&, std::string& error) {
            error = "no network in this part";
            return false;
        });
        Rig r;
        r.attach();
        CHECK_EQ(legalOf(r.feed(), "notice-fixture"), std::string(kLegalOne));
        CHECK(r.feed().store.batches.empty());
    }
    cc::PluginRepo::setTransportForTest(nullptr);
}

// ---- N8 ---------------------------------------------------------------------------------------------------------------------------------
std::string everyList(testing::Session& s) {
    std::string all;
    for (std::uint32_t list = 0; list < 80; ++list) {
        const std::int32_t n = api()->read_list(s.raw(), list, 0, nullptr);
        for (std::int32_t i = 0; i < n && i < 4000; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            (void)api()->read_list(s.raw(), list, static_cast<std::uint32_t>(i), &it);
            all.append(reinterpret_cast<const char*>(&it), sizeof(it));
            all.push_back('\n');
        }
    }
    return all;
}

void noMarker(const char* where, const std::string& text, const std::vector<std::string>& markers) {
    for (const std::string& m : markers) {
        const bool found = text.find(m) != std::string::npos;
        if (found) { std::printf("FAIL %s carries \"%s\"\n", where, m.c_str()); }
        CHECK(!found);
    }
}

void testNothingLeaves() {
    std::printf("N8 nothing of a declared notice leaves this window\n");
    g_plugins = g_scratch / "leak-plugins";
    const std::string file = moduleFile("notice-fixture", "1.0.0");
    fit({{"notice-fixture", "1.0.0", "Notice Fixture", FIXTURE_NOTICES_V1}});
    cc::AppConfig cfg;
    cfg.pluginRun["notice-fixture"] = "always";
    Rig r(cfg);
    r.attach();
    testing::Session remote(api(), r.eng->apiHandle(), FOXAPI_SESSION_REMOTE, FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_ADMIN, "s3cret");
    CHECK(remote.ok());
    CHECK(r.port->answerNotice(file, "zzn-positions", true));
    CHECK(r.port->answerNotice(file, "zzn-upload", false));
    CHECK_EQ(stateWord(r.notice(file, "zzn-positions")), std::string("accepted ") + today());
    r.pass(10);

    // A REMOTE session cannot open the port at all - so it can neither see nor answer.
    {
        cc::PluginUiAttach a{};
        a.structSize = sizeof(a);
        a.session = remote.raw();
        void* out = nullptr;
        CHECK_EQ(api()->get_local_extension(r.eng->apiHandle(), FOXAPI_EXT_PLUGIN_UI, &a, &out), FOXAPI_DENIED);
        CHECK(out == nullptr);
    }

    const std::string kept = r.setting("Notice Fixture", "zzn.positions");
    CHECK(kept.size() > 16);
    // The ids ("zzn-", and the plugin's setting keys "zzn."), every word, and the fingerprint the plugin keeps.
    const std::vector<std::string> markers = {"ZZNOTICE", "zzn-", "zzn.", kept.substr(0, 16)};
    // (The check itself: a text that does carry a marker is seen. The notice the port hands the window carries all of them.)
    CHECK(r.notice(file, "zzn-positions") != nullptr && r.notice(file, "zzn-positions")->title.find("ZZNOTICE") != std::string::npos);

    noMarker("a list a REMOTE session reads", everyList(remote), markers);
    noMarker("a list the local session reads", everyList(*r.local), markers);
    const std::string web = cascade::net::statusJson(r.eng->webStatusNow(), [](std::size_t) { return false; });
    CHECK(web.find("Notice Fixture") != std::string::npos);   // (the sweep reads a status that does list the plugin)
    noMarker("the web page's status", web, markers);

    std::string ring;
    for (const std::string& line : cc::DiagLog::instance().ringSnapshot()) { ring += line + "\n"; }
    CHECK(ring.find("plugin: loaded Notice Fixture") != std::string::npos);   // (the ring does speak of the plugin)
    noMarker("the diagnostic log", ring, markers);
    cc::DiagBundleInput in;
    in.contextBlock = cc::diagContextBlock();
    in.logLines = cc::DiagLog::instance().ringSnapshot();
    noMarker("the diagnostics bundle", cc::buildDiagnosticsBundle(in), markers);

    // AND BY CONSTRUCTION: only the files that keep, hand over and draw notices name the data. A report builder, a table list or the web server that came to
    // name it would have to be added here, by someone who meant to.
    const std::set<std::string> allowed = {
        "core/plugin_notices.hpp",  "core/plugin_notices.cpp",  "core/plugin_host_data.hpp", "core/plugin_ui.hpp",      "core/plugin_ui.cpp",
        "core/plugin_ui_port.hpp",  "core/plugin_ui_port.cpp",  "engine/plugin_ui_port.hpp", "engine/plugin_ui_port.cpp", "engine/engine.hpp",
        "engine/engine_store.cpp",  "slint/notices_logic.hpp",  "slint/notices_logic.cpp",   "slint/notices_publish.hpp", "slint/notices_publish.cpp",
        "slint/plugin_kit.hpp",     "slint/plugin_kit.cpp",     "slint/kit_publish.hpp",     "slint/kit_publish.cpp",     "slint/extend_publish.hpp",
        "slint/extend_publish.cpp", "slint/main.cpp"};
    // (Plain substrings: a regular expression over every source file takes minutes with this compiler.)
    const char* const names[] = {"HostNotice",  "PluginNoticeFeed", "NoticeBoard",   "noticeBoard",        "noticeFeed",
                                 "noticeModules(", "answerNotice",    "InstalledNoticeFact"};
    const fs::path root = fs::path(NOTICES_SOURCE_ROOT) / "src";
    std::size_t scanned = 0, naming = 0;
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(root)) {
        const std::string ext = e.path().extension().string();
        if (!e.is_regular_file() || (ext != ".cpp" && ext != ".hpp" && ext != ".h")) { continue; }
        const std::string rel = fs::relative(e.path(), root).generic_string();
        if (rel.rfind("slint/tests/", 0) == 0) { continue; }
        std::ifstream f(e.path(), std::ios::binary);
        std::ostringstream all;
        all << f.rdbuf();
        ++scanned;
        const std::string text = all.str();
        if (std::none_of(std::begin(names), std::end(names), [&](const char* n) { return text.find(n) != std::string::npos; })) { continue; }
        ++naming;
        if (allowed.count(rel) == 0) { std::printf("FAIL %s names notice data\n", rel.c_str()); }
        CHECK(allowed.count(rel) == 1);
    }
    CHECK(scanned > 300);
    CHECK(naming >= 8);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // (a run that is cut short still says how far it got)
    isolate();
    g_plugins = g_scratch / "plugins";
    testLoader();
    testOlderPlugin();
    testAnswers();
    testSupportBit();
    testUpdateReasks();
    testStore();
    testNothingLeaves();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_notices");
}
