// test_engine_api_wire_c_open.cpp - the engine's side of the plugin calls symbol_rate, request_open_url and request_open_library_folder (plugin_abi.h, wiring lane C row P2; engine_wire_c.cpp,
// src/engine/wire_c_open.*), against a real Engine with stand-in plugins attached to its own plugin API core. The opening itself is a STAND-IN (State::openTarget): no browser or
// file manager is ever started by this test.
//
//   O1  the symbol rate: the user's setting reaches the plugins that poll it (0 by default), a value out of range is refused and changes nothing
//   O2  a request opens NOTHING; it is listed as a fact (what, for whom, the address); the confirm op takes it and the stand-in is called once with exactly that address
//   O3  the folder request opens the plugin's OWN folder under plugin-libs (created), never a path the plugin chose; the name cannot climb out
//   O4  the refusals of the confirm op: no such request, a bad kind, a missing separator; a request is used up by the confirm that takes it; a failing open says why (fact.plugin.open.last)
//   O10 (0.99.121, TW1) THE SYSTEM'S OPEN NEVER STANDS THE PASS: a stand-in that does not return (the shell waiting on SmartScreen) is waited for at most State::openWait, the confirm answers
//       at once, the request is used up, a second confirm is refused while the first is unanswered, and the late answer - done or failed - reaches plugin.open.last on a later pass.
//       (0.99.120 field report: the control thread stood 36 s inside ShellExecute, and the Quit after it waited for that thread.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/plugin_api.hpp"
#include "core/plugin_host.hpp"
#include "core/plugin_ui.hpp"
#include "engine/wire_c_open.hpp"
#include "wire_c_rig.hpp"

using namespace wirec_test;
using cascade::core::HostServices;
using cascade::core::LoadedPlugin;
using cascade::core::PluginUi;

namespace {

struct Captured {
    const CascadeHostApi* api = nullptr;
};
Captured g_cap[2];
template <int I>
void attachI(const CascadeHostApi* h) {
    g_cap[I].api = h;
}
const CascadeHostClientApi kHc[2] = {{sizeof(CascadeHostClientApi), &attachI<0>}, {sizeof(CascadeHostClientApi), &attachI<1>}};

LoadedPlugin plug(int i, const char* name) {
    LoadedPlugin p;
    p.loaded = true;
    p.name = name;
    p.version = "1.0.0";
    p.path = std::string("C:/plugins/") + name + ".dll";
    p.capabilities = CASCADE_CAP_HOST_CLIENT;
    p.hostClient = &kHc[i];
    return p;
}
const CascadeHostApi* H(int i) { return g_cap[i].api; }
void* C(int i) { return g_cap[i].api != nullptr ? g_cap[i].api->ctx : nullptr; }

HostServices services() {
    HostServices s;
    s.centreHz = [] { return 145.0e6; };
    s.sampleRateHz = [] { return 2.4e6; };
    s.tune = [](double) { return static_cast<std::int32_t>(CASCADE_TUNE_OK); };
    s.unixTimeMs = [] { return static_cast<std::int64_t>(1'790'000'000'000LL); };
    return s;
}

FoxCommand op(std::uint32_t o, const std::string& text) { return testing::cmd(o, 0.0, 0, text.c_str()); }
std::string confirmText(const std::string& key, const char* kind) { return key + '\x1F' + kind; }

struct Opened {
    std::vector<std::string> targets;
    std::vector<bool> folders;
    bool fail = false;
};

void testSymbolRate(const fs::path& dir) {
    Rig r(dir);
    PluginUi ui(r.eng.pluginApiShared());
    ui.setServices(services());
    ui.rebuild({plug(0, "A")});
    if (H(0) == nullptr) { CHECK(false); return; }
    r.pass(4);
    CHECK(H(0)->symbol_rate(C(0)) == 0.0);
    CHECK(r.status(setting("sig.symbol_rate", "31.25")) == FOXAPI_OK);
    r.pass(4);
    CHECK(H(0)->symbol_rate(C(0)) == 31.25);
    CHECK(r.status(setting("sig.symbol_rate", "2000000")) == FOXAPI_OUT_OF_RANGE);
    CHECK(r.status(setting("sig.symbol_rate", "-1")) == FOXAPI_OUT_OF_RANGE);
    CHECK(r.status(setting("sig.symbol_rate", "fast")) == FOXAPI_BAD_ARGUMENT);
    r.pass(4);
    CHECK(H(0)->symbol_rate(C(0)) == 31.25);   // the refused values changed nothing
    CHECK(r.status(setting("sig.symbol_rate", "0")) == FOXAPI_OK);
    r.pass(4);
    CHECK(H(0)->symbol_rate(C(0)) == 0.0);
}

void testOpen(const fs::path& dir) {
    Opened seen;
    Rig r(dir, [&seen](cascade::engine::wirec::State& s) {
        s.openTarget = [&seen](const std::string& what, bool folder, std::string& why) {
            seen.targets.push_back(what);
            seen.folders.push_back(folder);
            if (seen.fail) {
                why = "the stand-in refused";
                return false;
            }
            return true;
        };
    });
    PluginUi ui(r.eng.pluginApiShared());
    ui.setServices(services());
    ui.rebuild({plug(0, "tgrec"), plug(1, "../../evil")});
    if (H(0) == nullptr || H(1) == nullptr) { CHECK(false); return; }
    const std::string keyA = PluginUi::tuneKey(plug(0, "tgrec"));
    const std::string keyB = PluginUi::tuneKey(plug(1, "../../evil"));
    r.pass(4);
    CHECK(r.fact("plugin.open.count") == "0");

    // O2: a request opens nothing
    CHECK(H(0)->request_open_url(C(0), "https://example.org/get/mbelib") == CASCADE_API_OK);
    CHECK(H(0)->request_open_library_folder(C(0)) == CASCADE_API_OK);
    r.pass(6);
    CHECK(seen.targets.empty());
    CHECK(r.fact("plugin.open.count") == "2");
    const std::string row1 = r.fact("plugin.open.1");
    CHECK(row1 == keyA + '\x1F' + "tgrec" + '\x1F' + "url" + '\x1F' + "https://example.org/get/mbelib");
    const std::string folderA = cascade::engine::wirec::libraryFolderFor(dir, "tgrec").string();
    CHECK(r.fact("plugin.open.2") == keyA + '\x1F' + "tgrec" + '\x1F' + "folder" + '\x1F' + folderA);
    CHECK(!fs::exists(folderA));   // listing a folder request creates nothing

    // the confirm opens exactly that address, once
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_OK);
    CHECK(seen.targets.size() == 1u && seen.targets[0] == "https://example.org/get/mbelib" && !seen.folders[0]);
    CHECK(r.fact("plugin.open.last") == "opened the page");
    CHECK(r.fact("plugin.open.count") == "1");
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_NOT_FOUND);   // used up
    CHECK(seen.targets.size() == 1u);

    // O3: the folder is the plugin's own, created at the confirm
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "folder"))) == FOXAPI_OK);
    CHECK(seen.targets.size() == 2u && seen.targets[1] == folderA && seen.folders[1]);
    CHECK(fs::is_directory(folderA));
    CHECK(r.fact("plugin.open.last") == "opened the library folder");
    CHECK(H(1)->request_open_library_folder(C(1)) == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyB, "folder"))) == FOXAPI_OK);
    if (seen.targets.size() == 3u) {
        const fs::path evil = fs::path(seen.targets[2]);
        CHECK(evil.parent_path() == fs::path(dir) / "plugin-libs");   // one level below plugin-libs: no separator survived
        CHECK(evil.filename().string().find("..") == std::string::npos || evil.filename().string() == ".._.._evil");
        CHECK(evil.filename().string().find('/') == std::string::npos && evil.filename().string().find('\\') == std::string::npos);
    } else {
        CHECK(false);
    }

    // O4: the refusals
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "exe"))) == FOXAPI_BAD_ARGUMENT);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, keyA)) == FOXAPI_BAD_ARGUMENT);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText("no-such-plugin", "url"))) == FOXAPI_NOT_FOUND);
    const std::size_t before = seen.targets.size();
    CHECK(H(0)->request_open_url(C(0), "https://example.org/again") == CASCADE_API_OK);
    r.pass(4);
    seen.fail = true;
    std::string msg;
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url")), &msg) == FOXAPI_FAILED);
    CHECK(seen.targets.size() == before + 1u);
    CHECK(r.fact("plugin.open.last") == "the stand-in refused");
    seen.fail = false;

    // (a stopped plugin's request is not listed or confirmable: tests/test_plugin_recorder.cpp [S4] holds that at the API core; the engine's own pass owns the stopped set here)
}

// O5-O8 (0.99.119): the screen's confirmation has a DISMISS key, and a refused address is SAID to the user instead of looking like a dead key.
void testDismissAndRefusal(const fs::path& dir) {
    Opened seen;
    Rig r(dir, [&seen](cascade::engine::wirec::State& s) {
        s.openTarget = [&seen](const std::string& what, bool folder, std::string&) {
            seen.targets.push_back(what);
            seen.folders.push_back(folder);
            return true;
        };
    });
    PluginUi ui(r.eng.pluginApiShared());
    ui.setServices(services());
    ui.rebuild({plug(0, "tgrec"), plug(1, "other")});
    if (H(0) == nullptr || H(1) == nullptr) { CHECK(false); return; }
    const std::string keyA = PluginUi::tuneKey(plug(0, "tgrec"));
    r.pass(4);
    CHECK(r.fact("plugin.open.refused.count") == "0");

    // O5: dismiss takes the request away and opens nothing; the folder is not made
    CHECK(H(0)->request_open_url(C(0), "https://example.org/get") == CASCADE_API_OK);
    CHECK(H(0)->request_open_library_folder(C(0)) == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "url"))) == FOXAPI_OK);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "folder"))) == FOXAPI_OK);
    CHECK(r.fact("plugin.open.count") == "0");
    CHECK(seen.targets.empty());
    CHECK(!fs::exists(cascade::engine::wirec::libraryFolderFor(dir, "tgrec")));
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "url"))) == FOXAPI_NOT_FOUND);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_NOT_FOUND);   // gone: a later confirm opens nothing
    CHECK(seen.targets.empty());

    // O6: an address the host does not accept is held as a REFUSAL (never as a request), whatever made it unacceptable
    CHECK(H(0)->request_open_url(C(0), "http://example.org/plain") == CASCADE_API_BAD_ARGUMENT);
    r.pass(4);
    CHECK(r.fact("plugin.open.count") == "0");
    CHECK(r.fact("plugin.open.refused.count") == "1");
    CHECK(r.fact("plugin.open.refused.1") == keyA + '\x1F' + "tgrec");   // who asked, never the address that was refused
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_NOT_FOUND);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "refused"))) == FOXAPI_OK);
    CHECK(r.fact("plugin.open.refused.count") == "0");
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "refused"))) == FOXAPI_NOT_FOUND);
    CHECK(H(0)->request_open_url(C(0), std::string(5000, 'a').c_str()) == CASCADE_API_OUT_OF_RANGE);   // too long is a refusal too
    r.pass(4);
    CHECK(r.fact("plugin.open.refused.count") == "1");
    // a later request the host does accept replaces the refusal
    CHECK(H(0)->request_open_url(C(0), "https://example.org/good") == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.fact("plugin.open.refused.count") == "0");
    CHECK(r.fact("plugin.open.count") == "1");

    // O7: two requests in a row: the newest replaces the older one, and another plugin's stands beside it
    CHECK(H(0)->request_open_url(C(0), "https://example.org/first") == CASCADE_API_OK);
    CHECK(H(0)->request_open_url(C(0), "https://example.org/second") == CASCADE_API_OK);
    CHECK(H(1)->request_open_url(C(1), "https://example.net/theirs") == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.fact("plugin.open.count") == "2");
    CHECK(r.fact("plugin.open.1") == keyA + '\x1F' + "tgrec" + '\x1F' + "url" + '\x1F' + "https://example.org/second");

    // O8: the dismiss op's refusals, and a remote session may neither dismiss nor confirm
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, keyA)) == FOXAPI_BAD_ARGUMENT);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "exe"))) == FOXAPI_BAD_ARGUMENT);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText("no-such-plugin", "url"))) == FOXAPI_NOT_FOUND);
    testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS, "s3cret");
    CHECK(remote.ok());
    CHECK_EQ(r.sendOn(remote, op(FOXAPP_OP_PLUGIN_OPEN_DISMISS, confirmText(keyA, "url"))).status(), FOXAPI_DENIED);
    CHECK_EQ(r.sendOn(remote, op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))).status(), FOXAPI_DENIED);
    CHECK(r.fact("plugin.open.count") == "2");
    CHECK(seen.targets.empty());
}

// O10: a shell call that does not return must not hold the pass.
struct Gate {   // the stand-in's door: the open waits here until the test lets it go (or 5 s, so a failing test cannot hang)
    std::mutex m;
    std::condition_variable cv;
    bool open = false;
    std::atomic<int> entered{0};
    void release() {
        { std::lock_guard<std::mutex> lk(m); open = true; }
        cv.notify_all();
    }
    void wait() {
        std::unique_lock<std::mutex> lk(m);
        cv.wait_for(lk, std::chrono::seconds(5), [this] { return open; });
    }
};

void testBlockedOpen(const fs::path& dir) {
    const auto gate = std::make_shared<Gate>();
    const auto answer = std::make_shared<std::atomic<bool>>(true);
    Rig r(dir, [gate, answer](cascade::engine::wirec::State& s) {
        s.openWait = std::chrono::milliseconds(150);
        s.openTarget = [gate, answer](const std::string&, bool, std::string& why) {
            gate->entered.fetch_add(1);
            gate->wait();
            if (!answer->load()) { why = "the shell refused"; return false; }
            return true;
        };
    });
    PluginUi ui(r.eng.pluginApiShared());
    ui.setServices(services());
    ui.rebuild({plug(0, "tgrec")});
    if (H(0) == nullptr) { CHECK(false); return; }
    const std::string keyA = PluginUi::tuneKey(plug(0, "tgrec"));
    r.pass(4);

    // a confirm whose open does not return: the pass is NOT held (RED on the 0.99.120 tree: the confirm waited the stand-in's whole 5 s)
    CHECK(H(0)->request_open_url(C(0), "https://example.org/slow") == CASCADE_API_OK);
    r.pass(4);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_OK);
    const auto tookMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(tookMs < 2000);
    CHECK(gate->entered.load() == 1);
    CHECK(r.fact("plugin.open.last") == "asked the system to open it; it has not answered yet");
    CHECK(r.fact("plugin.open.count") == "0");   // the request is used up: it was handed to the system

    // while the system has not answered, a second confirm is refused and its request stays listed
    CHECK(H(0)->request_open_url(C(0), "https://example.org/second") == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_FAILED);
    CHECK(r.fact("plugin.open.count") == "1");
    CHECK(gate->entered.load() == 1);   // nothing else was started

    // the late answer: a pass after the shell returned says so
    gate->release();
    for (int i = 0; i < 100 && r.fact("plugin.open.last") != "opened the page"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        r.pass(1);
    }
    CHECK(r.fact("plugin.open.last") == "opened the page");
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_OK);   // the held request can be pressed again, and answers at once now that the gate stands open
    CHECK(r.fact("plugin.open.last") == "opened the page");

    // a late FAILURE is said too (the shell returned, but refused)
    answer->store(false);
    gate->open = false;
    gate->entered.store(0);
    CHECK(H(0)->request_open_url(C(0), "https://example.org/third") == CASCADE_API_OK);
    r.pass(4);
    CHECK(r.status(op(FOXAPP_OP_PLUGIN_OPEN_CONFIRM, confirmText(keyA, "url"))) == FOXAPI_OK);
    CHECK(r.fact("plugin.open.last") == "asked the system to open it; it has not answered yet");
    gate->release();
    for (int i = 0; i < 100 && r.fact("plugin.open.last") != "the shell refused"; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        r.pass(1);
    }
    CHECK(r.fact("plugin.open.last") == "the shell refused");
}

// O9 (0.99.119): the opener of a bounded (scripted) run opens nothing at all and writes what it would have opened to the file it is given.
void testBoundedOpener(const fs::path& dir) {
    const fs::path record = dir / "opened.txt";
    const auto opener = cascade::engine::wirec::recordingOpener(record.string());
    std::string why;
    CHECK(opener("https://example.org/get", false, why));
    CHECK(opener((dir / "plugin-libs" / "x").string(), true, why));
    std::ifstream f(record, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    CHECK(text == "url https://example.org/get\nfolder " + (dir / "plugin-libs" / "x").string() + "\n");
    CHECK(cascade::engine::wirec::recordingOpener("")("https://example.org/get", false, why));   // no file named: still nothing is opened
}

}  // namespace

int main() {
    engine_api_test::hermetic("wire_c_open");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const fs::path root = scratch("open");
    int n = 0;
    for (auto fn : {testSymbolRate, testOpen, testDismissAndRefusal, testBlockedOpen, testBoundedOpener}) {
        const fs::path d = root / std::to_string(n++);
        std::error_code ec;
        fs::create_directories(d, ec);
        fn(d);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return check::finish("test_engine_api_wire_c_open");
}
