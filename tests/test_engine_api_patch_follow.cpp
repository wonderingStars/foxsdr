// test_engine_api_patch_follow.cpp - A SAVED PATCH SURVIVES A PLUGIN UPDATE (0.99.118, lane E38), against the real engine and real plugin modules.
//
// THE OWNER'S CASE (1 Dec 2026, FoxSDR 0.99.117): a patch saved with the POCSAG decoder 1.2.0 (the decoder component names the module FILE, "...-1.2.0-...dll"); the
// plugin is updated in the store, which removes that file; START opened the radio, started no decoder, wrote no line, and the component sat red under "This patch cannot run."
//
// The module is tests/fixtures/patch_follow_plugin.cpp, an I/Q decoder that counts its instances, built as two files of ONE catalogue id (1.0.0 and 2.0.0). The engine runs a
// patch of the signal generator and a decoder wired straight to the radio; the test asks the MODULE (not the engine) whether an instance was created and is being fed.
//
//   F1  A PATCH SAVED BEFORE THE ID WAS RECORDED (a 0.99.117 file: the file name only), the plugin updated, START: the decoder runs in the new module;
//   F2  A COMPONENT THAT HOLDS ITS ID, whose file name no longer means anything: the same;
//   F3  NO PLUGIN FITTED: the radio still runs, the rest of the patch is untouched, the component keeps what it needs (id and name) and the plan says so;
//   F4  AN UPDATE WHILE THE PATCH RUNS: the decoder is back in the new module without a restart, the patch still running, nothing crashed.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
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
#include "core/diag_log.hpp"
#include "core/patch_draft.hpp"
#include "core/patch_graph.hpp"
#include "core/patch_plan.hpp"
#include "core/plugin_repo.hpp"
#include "wire_a_rig.hpp"

#if !defined(FIXTURE_PATCH_FOLLOW_OLD) || !defined(FIXTURE_PATCH_FOLLOW_NEW)
#error "FIXTURE_PATCH_FOLLOW_OLD and FIXTURE_PATCH_FOLLOW_NEW are defined by tests/CMakeLists.txt"
#endif

using namespace wire_a_rig;
namespace pc = cascade::core::patch;
namespace fs = std::filesystem;

namespace {

const char* const kId = "patch-follow-fixture";
const char* const kName = "Patch Follow Fixture";

#if defined(_WIN32)
const char* const kModExt = ".dll";
#else
const char* const kModExt = ".so";
#endif

fs::path g_scratch, g_plugins;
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
    g_scratch = fs::temp_directory_path() / ("fox_pfollow_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    for (const char* v : {"LOCALAPPDATA", "APPDATA", "USERPROFILE", "HOME", "XDG_CONFIG_HOME", "XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME"}) { setEnv(v, g_scratch.string()); }
    setEnv("FOXSDR_TELEMETRY_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_CRASH_URL", "http://127.0.0.1:9");
    setEnv("FOXSDR_UPDATE_URL", "http://127.0.0.1:9");
    Access::installPluginDirHook(&pluginDirHook);
}

std::string moduleFile(const char* version) { return std::string(kId) + "-" + version + "-abi3-win-x64" + kModExt; }

// The folder as the store leaves it after an install or an update: ONE module file and the install record that gives it its catalogue id. (A file of another version is
// taken out first, as the store's update does - on Windows a module that is still mapped cannot be removed, so the test removes it after the engine has let go: unfit().)
void fit(const char* fixture, const char* version) {
    std::error_code ec;
    fs::create_directories(g_plugins, ec);
    fs::copy_file(fs::path(fixture), g_plugins / moduleFile(version), fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
    cascade::core::InstalledPlugin ip;
    ip.id = kId;
    ip.name = kName;
    ip.version = version;
    ip.file = moduleFile(version);
    ip.abiVersion = 3;
    std::string err;
    CHECK(cascade::core::PluginRepo::saveManifest(g_plugins.string(), {ip}, {}, err));
}
void removeFile(const char* version) {
    std::error_code ec;
    fs::remove(g_plugins / moduleFile(version), ec);
}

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
int creates(const char* version) {
    const auto fn = entry<std::int32_t (*)()>(version, "patch_follow_creates");
    return fn == nullptr ? -1 : fn();
}
int destroys(const char* version) {
    const auto fn = entry<std::int32_t (*)()>(version, "patch_follow_destroys");
    return fn == nullptr ? -1 : fn();
}
std::uint64_t frames(const char* version) {
    const auto fn = entry<std::uint64_t (*)()>(version, "patch_follow_frames");
    return fn == nullptr ? 0u : fn();
}
// A PATCH DECODER IS RUNNING in a module when the module has been FED. (An instance may exist without it: the receiver's own plugin runner creates one for a fitted decoder and feeds
// it only while the receiver runs - which this test never starts - so `creates` alone proves nothing about the patch.)
bool runningIn(Rig& r, const char* version, int ms = 12000) {
    return r.until([&] { return frames(version) > 0; }, ms);
}

// The engine's log as the program keeps it for its reports: the ring of its last 256 lines (the log FILE is off in a test). Read right after the event it is looked for.
std::string logText() {
    std::vector<char> buf(static_cast<std::size_t>(cascade::core::DiagLog::kRingLines) * static_cast<std::size_t>(cascade::core::DiagLog::kLineBytes) + 16u);
    const std::size_t n = cascade::core::DiagLog::instance().copyRingRaw(buf.data(), buf.size());
    std::string out(buf.data(), n);
    for (char& c : out) { if (c == 0) { c = 10; } }
    return out;
}

pc::Graph engineGraph(Rig& r) {
    r.eng.controlPass();
    pc::Graph g;
    std::string why;
    CHECK(pc::graphFromCommandText(r.fact("patch.graph"), g, why));
    return g;
}
bool sendGraph(Rig& r, const pc::Graph& g) {
    const std::string text = pc::graphCommandText(g);
    const testing::Outcome o = r.send(testing::cmd(FOXAPP_OP_PATCH_SET_GRAPH, 0.0, 0), &text);
    return o.landed && o.result.status == FOXAPI_OK;
}
bool run(Rig& r, bool on) { return r.send(testing::cmd(FOXAPI_OP_PATCH_RUN, 0.0, on ? 1 : 0)).landed; }

struct Parts {
    pc::NodeId radio = 0, decoder = 0;
};
// The generator radio, a spectrum, a channel with its demodulator to a file speaker (so the patch has something to run beside the decoder), and an I/Q decoder on the radio.
Parts patchWith(pc::Graph& g, const std::string& pluginKey, const std::string& pluginId) {
    using pc::NodeKind;
    using pc::PortType;
    Parts p;
    p.radio = g.addNode(NodeKind::Radio, "Radio", PortType::Iq, 40.0f, 60.0f);
    pc::Node* r = g.mutableNode(p.radio);
    r->device = "siggen";
    r->freqHz = 100.0e6;
    r->centreChosen = true;
    r->rateHz = 2.0e6;
    const pc::NodeId view = g.addNode(NodeKind::Display, "Spectrum", PortType::Iq, 40.0f, 260.0f);
    const pc::NodeId channel = g.addNode(NodeKind::Channel, "Alpha", PortType::Iq, 340.0f, 60.0f);
    g.mutableNode(channel)->freqHz = 100.3e6;
    const pc::NodeId demod = g.addNode(NodeKind::Demod, "Demod", PortType::Iq, 640.0f, 60.0f);
    g.mutableNode(demod)->squelch = false;
    const pc::NodeId speaker = g.addNode(NodeKind::Sink, "Alpha", PortType::Audio, 940.0f, 60.0f);
    g.mutableNode(speaker)->device = "wav";
    p.decoder = g.addNode(NodeKind::Decoder, "Decoder", PortType::Iq, 340.0f, 360.0f);
    pc::Node* d = g.mutableNode(p.decoder);
    d->plugin = pluginKey;
    d->pluginId = pluginId;
    CHECK(g.connect(p.radio, 0, view, 0) == pc::Connect::Ok);
    CHECK(g.connect(p.radio, 0, channel, 0) == pc::Connect::Ok);
    CHECK(g.connect(channel, 0, demod, 0) == pc::Connect::Ok);
    CHECK(g.connect(demod, 0, speaker, 0) == pc::Connect::Ok);
    CHECK(g.connect(p.radio, 0, p.decoder, 0) == pc::Connect::Ok);
    return p;
}

std::unique_ptr<Rig> startRig(const fs::path& rec) {
    auto r = std::make_unique<Rig>(fs::path(), rec);
    r->settle(200);
    return r;
}

bool radioReading(Rig& r, pc::NodeId radio, std::uint64_t atLeast = 20) {
    return r.until([&] {
        pc::PatchRadio* p = Access::patchRadio(r.eng, radio);
        return p != nullptr && p->blocksRead() > atLeast;
    }, 20000);
}

// F1 ------------------------------------------------------------------------------------------------------------------------------------------------
void savedBeforeTheIdWasRecorded(const fs::path& rec) {
    std::printf("F1: a patch saved by 0.99.117 (the file name only), the plugin updated, START\n");
    g_plugins = g_scratch / "plugins1";
    fit(FIXTURE_PATCH_FOLLOW_OLD, "1.0.0");
    pc::Graph saved;
    Parts p;
    {
        auto r = startRig(rec);
        p = patchWith(saved, moduleFile("1.0.0"), std::string());   // as 0.99.117 wrote it: no id
        CHECK(sendGraph(*r, saved));
        CHECK(run(*r, true));
        CHECK(radioReading(*r, p.radio));
        CHECK(runningIn(*r, "1.0.0"));   // (the control: before the update the decoder does run)
        CHECK(run(*r, false));
    }
    // The store's update: the new file is fitted and the old one removed (the engine of the first run has gone, so the old file can be taken out).
    fit(FIXTURE_PATCH_FOLLOW_NEW, "2.0.0");
    removeFile("1.0.0");
    {
        auto r = startRig(rec);
        CHECK(sendGraph(*r, saved));   // the saved patch is loaded
        CHECK(run(*r, true));
        CHECK(radioReading(*r, p.radio));
        const bool decoding = runningIn(*r, "2.0.0");
        CHECK(decoding);   // RED today: the node names a file that is gone, so no decoder starts
        const pc::Graph now = engineGraph(*r);
        const pc::Node* d = now.find(p.decoder);
        CHECK(d != nullptr);
        if (d != nullptr) {
            CHECK_EQ(d->plugin, moduleFile("2.0.0"));
            CHECK_EQ(d->pluginId, std::string(kId));
            CHECK_EQ(d->pluginName, std::string(kName));
        }
        CHECK(logText().find("patch: decoder node " + std::to_string(p.decoder) + " follows its plugin") != std::string::npos);
        CHECK(run(*r, false));
    }
}

// F2 ------------------------------------------------------------------------------------------------------------------------------------------------
void holdsItsId(const fs::path& rec) {
    std::printf("F2: a component that holds its id, its file name meaning nothing now\n");
    g_plugins = g_scratch / "plugins2";
    fit(FIXTURE_PATCH_FOLLOW_NEW, "2.0.0");
    auto r = startRig(rec);
    pc::Graph g;
    const Parts p = patchWith(g, "renamed-by-the-author-3.1.4.dll", kId);
    CHECK(sendGraph(*r, g));
    CHECK(run(*r, true));
    CHECK(radioReading(*r, p.radio));
    CHECK(runningIn(*r, "2.0.0"));
    CHECK(run(*r, false));
}

// F3 ------------------------------------------------------------------------------------------------------------------------------------------------
void nothingFitted(const fs::path& rec) {
    std::printf("F3: no plugin of that id is fitted\n");
    g_plugins = g_scratch / "plugins3";
    fit(FIXTURE_PATCH_FOLLOW_NEW, "2.0.0");   // (another plugin is fitted; the one the node needs is not)
    auto r = startRig(rec);
    pc::Graph g;
    const Parts p = patchWith(g, "not-fitted-plugin-1.0.0-abi3-win-x64.dll", "not-fitted-plugin");
    g.mutableNode(p.decoder)->pluginName = "Not Fitted Plugin";
    CHECK(sendGraph(*r, g));
    CHECK(run(*r, true));
    CHECK(radioReading(*r, p.radio));   // the radio and the rest of the patch run
    r->settle(300);
    CHECK_EQ(frames("2.0.0"), std::uint64_t{0});   // and the decoder of ANOTHER plugin is not started in its place
    const pc::Graph now = engineGraph(*r);
    const pc::Node* d = now.find(p.decoder);
    CHECK(d != nullptr);
    if (d != nullptr) {
        CHECK_EQ(d->pluginId, std::string("not-fitted-plugin"));        // what it needs is kept, so it can be asked for by name
        CHECK_EQ(d->pluginName, std::string("Not Fitted Plugin"));
        CHECK_EQ(d->plugin, std::string("not-fitted-plugin-1.0.0-abi3-win-x64.dll"));
    }
    // the plan says so (PATCH_PROBLEMS: the node, code PluginMissing)
    const std::string code = std::to_string(static_cast<int>(pc::Problem::PluginMissing));
    bool said = false;
    const int32_t n = r->api()->read_list(r->local->raw(), FOXAPI_LIST_PATCH_PROBLEMS, 0, nullptr);
    for (int32_t i = 0; i < n; ++i) {
        FoxListItem it{};
        it.structSize = sizeof(it);
        (void)r->api()->read_list(r->local->raw(), FOXAPI_LIST_PATCH_PROBLEMS, static_cast<uint32_t>(i), &it);
        said = said || (it.id == p.decoder && std::string(it.name) == code);
    }
    CHECK(said);
    CHECK(logText().find("needs the plugin \"Not Fitted Plugin\"") != std::string::npos);
    CHECK(run(*r, false));
}

// F4 ------------------------------------------------------------------------------------------------------------------------------------------------
void updatedWhileRunning(const fs::path& rec) {
    std::printf("F4: the plugin is updated while the patch runs\n");
    g_plugins = g_scratch / "plugins4";
    fit(FIXTURE_PATCH_FOLLOW_OLD, "1.0.0");
    auto r = startRig(rec);
    pc::Graph g;
    const Parts p = patchWith(g, moduleFile("1.0.0"), std::string());
    CHECK(sendGraph(*r, g));
    CHECK(run(*r, true));
    CHECK(radioReading(*r, p.radio));
    CHECK(runningIn(*r, "1.0.0"));
    // The store's update, seen by the rescan: the new file is fitted, the loaded old one is let go by the rescan and taken out, and the folder is scanned again.
    fit(FIXTURE_PATCH_FOLLOW_NEW, "2.0.0");
    Access::rescanPlugins(r->eng);
    if (fs::exists(g_plugins / moduleFile("1.0.0"))) {
        removeFile("1.0.0");
        Access::rescanPlugins(r->eng);
    }
    CHECK(Access::patchRunning(r->eng));                  // still running: nothing about an update stops the patch
    CHECK(runningIn(*r, "2.0.0"));                        // RED today: the decoder is gone and nothing brings it back
    const pc::Graph now = engineGraph(*r);
    const pc::Node* d = now.find(p.decoder);
    CHECK(d != nullptr);
    if (d != nullptr) { CHECK_EQ(d->plugin, moduleFile("2.0.0")); }
    CHECK(Access::patchRunning(r->eng));
    CHECK(run(*r, false));
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_patch_follow\n");
    engine_api_test::hermetic("patch_follow");
    isolate();
    const fs::path rec = g_scratch / "rec";
    std::error_code ec;
    fs::create_directories(rec, ec);
    savedBeforeTheIdWasRecorded(rec);
    holdsItsId(rec);
    nothingFitted(rec);
    updatedWhileRunning(rec);
    fs::remove_all(g_scratch, ec);
    return check::finish("test_engine_api_patch_follow");
}
