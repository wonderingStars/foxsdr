/*
 * A PLUGIN'S REQUEST TO OPEN A PAGE OR ITS FOLDER, IN THE LEGACY WINDOW, END TO END (0.99.119).
 *
 * THE FAULT. A plugin's panel row ("Open the download page") calls request_open_url; the host holds the request until the USER confirms it - and this window drew
 * nothing at all for it, so the row looked dead and the request could never be confirmed.
 *
 * Runs cascade itself, isolated like every test that starts the application (one viewport, scratch profile, every address a discard port), with the fixture of
 * tests/fixtures/open_ask_plugin.cpp fitted and pinned to run, presses its rows with the input script and reads the UI census. A bounded run's opener is a
 * stand-in (engine/wire_c_open.hpp recordingOpener): it opens NOTHING and writes what it would have opened to the file FOXSDR_OPEN_RECORD names.
 *
 *   press    a click on "Open the download page" brings up the confirmation naming the plugin and the full address, with an Open key and a Dismiss key;
 *            nothing has been opened;
 *   open     a click on Open records exactly that address;
 *   dismiss  a click on Dismiss records nothing, and a click where Open was records nothing (the confirmation is gone);
 *   folder   the folder row's confirmation names the plugin's own folder, and Open records it;
 *   refused  the plain-http row brings up a notice with a Dismiss key and no Open key, and nothing is recorded.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "test_check.hpp"

namespace fs = std::filesystem;

namespace {

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    _putenv_s(name, value.c_str());
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
#else
    if (value.empty()) {
        unsetenv(name);
    } else {
        setenv(name, value.c_str(), 1);
    }
#endif
}

int pid() {
#if defined(_WIN32)
    return static_cast<int>(::GetCurrentProcessId());
#else
    return static_cast<int>(getpid());
#endif
}

std::string exePath() {
#if defined(_WIN32)
    return std::string(CASCADE_APP_BINDIR) + "/cascade.exe";
#else
    return std::string(CASCADE_APP_BINDIR) + "/cascade";
#endif
}

std::string run(const std::string& cmd) {
    std::string out;
#if defined(_WIN32)
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
#if defined(_WIN32)
    if (p != nullptr) { _pclose(p); }
#else
    if (p != nullptr) { pclose(p); }
#endif
    return out;
}

#if defined(_WIN32)
const char* const kExt = ".dll";
#else
const char* const kExt = ".so";
#endif

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float cx() const { return 0.5f * (x0 + x1); }
    float cy() const { return 0.5f * (y0 + y1); }
};

struct Result {
    bool ok = false;
    std::set<std::string> items;
    std::map<std::string, Rect> rects;
    std::string out;
    std::string opened;   // what the stand-in opener recorded
    bool has(const std::string& name) const { return items.count(name) != 0u; }
    bool anyContains(const std::string& part) const {
        for (const std::string& s : items) {
            if (s.find(part) != std::string::npos) { return true; }
        }
        return false;
    }
    const Rect* rect(const std::string& name) const {
        const auto it = rects.find(name);
        return it == rects.end() ? nullptr : &it->second;
    }
};

fs::path g_dir;
std::string g_fixtureDll;
const std::string kFile = "open-ask-fixture";
const std::string kPlugin = "Open Ask Fixture";
const std::string kRail = "switchrow:Open Ask Panel";

fs::path pluginsDir() { return g_dir / "local" / "foxsdr" / "plugins"; }

void writeFile(const fs::path& p, const std::string& body) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << body;
}

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

Result once(const std::string& tag, int frames, const std::string& script) {
    Result r;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    const fs::path diag = g_dir / (tag + "-diag");
    const fs::path record = g_dir / (tag + ".opened");
    std::error_code ec;
    fs::remove_all(diag, ec);
    fs::create_directories(diag, ec);
    fs::remove(record, ec);
    writeFile(cfg,
              "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"uiTheme\": \"today\", \"interfaceScale\": \"100\", "
              "\"mainView\": \"receiver\", \"railBank\": 1, \"bandPlanOverlay\": false, \"volume\": 0.0, \"pluginRun\": { \"" +
                  kFile + "\": \"always\" } }\n");
    const std::string scriptPath = (g_dir / (tag + ".script")).string();
    writeFile(scriptPath, script);
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    setEnv("FOXSDR_INPUT_SCRIPT", script.empty() ? std::string() : scriptPath);
    setEnv("FOXSDR_SCRIPT_TRACE", (g_dir / (tag + ".trace")).string());
    setEnv("FOXSDR_OPEN_DECODERS", "1");
    setEnv("FOXSDR_OPEN_RECORD", record.string());
    const auto started = std::chrono::steady_clock::now();
    r.out = run("\"" + exePath() + "\" --frames " + std::to_string(frames) + " 2>&1");
    std::printf("  run %s: ended after %.1f s\n", tag.c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    r.opened = readFile(record);
    if (r.out.find("rendered " + std::to_string(frames) + " frames") == std::string::npos || r.out.find("ui census written") == std::string::npos) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), r.out.c_str());
        return r;
    }
    std::ifstream in(census);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("item ", 0) == 0) { r.items.insert(line.substr(5)); }
        if (line.rfind("rect ", 0) != 0) { continue; }
        std::istringstream ss(line.substr(5));
        std::vector<std::string> tok;
        std::string t;
        while (ss >> t) { tok.push_back(t); }
        if (tok.size() < 5) { continue; }
        const std::size_t n = tok.size();
        Rect rc;
        rc.x0 = std::strtof(tok[n - 4].c_str(), nullptr);
        rc.y0 = std::strtof(tok[n - 3].c_str(), nullptr);
        rc.x1 = std::strtof(tok[n - 2].c_str(), nullptr);
        rc.y1 = std::strtof(tok[n - 1].c_str(), nullptr);
        std::string name = tok[0];
        for (std::size_t i = 1; i + 4 < n; ++i) { name += " " + tok[i]; }
        r.rects[name] = rc;
    }
    r.ok = true;
    return r;
}

// A click at `fx` of the way across: pointer there at `frame`, down two frames later, up two after that.
std::string click(int frame, const Rect& at, float fx = 0.5f) {
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%d screen %.1f %.1f\n%d down\n%d up\n", frame, at.x0 + fx * (at.x1 - at.x0), at.cy(), frame + 2, frame + 4);
    return buf;
}
std::string wait(int frame, int ms) { return std::to_string(frame) + " sleep " + std::to_string(ms) + "\n"; }
std::string rowItem(int id) { return "panelrow:" + kPlugin + ":" + std::to_string(id) + ":key"; }

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_open_ask_app\n");
    if (argc < 2) {
        std::printf("usage: test_open_ask_app <open ask fixture module>\n");
        return 2;
    }
    g_fixtureDll = argv[1];
    g_dir = fs::temp_directory_path() / ("cascade-openask-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    for (const char* d : {"appdata", "local", "home"}) { fs::create_directories(g_dir / d, ec); }
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    setEnv("USERPROFILE", (g_dir / "home").string());
    setEnv("HOME", (g_dir / "home").string());
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_FIRST_SOUND", "0");
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_WINDOW_SIZE", "1600x1000");
    setEnv("FOXSDR_FAKE_PACKAGE", "FoxSDR.StoreTest_1.0.0.0_x64__test");
    setEnv("FOXSDR_CENSUS_HOLD_BANK", "1");
    for (const char* off : {"FOXSDR_PATCH_START", "FOXSDR_PATCH_FILE", "FOXSDR_OPEN_PLUGIN_STORE", "FOXSDR_OPEN_DECODER_OUTPUT", "FOXSDR_OPEN_MAP", "FOXSDR_PRESS_PRESET",
                            "FOXSDR_SHOT_DIR", "FOXSDR_SHOT_AT_FRAME", "FOXSDR_WINDOW_POS", "CASCADE_DECODE_TEST", "CASCADE_PLUGIN_TEST", "FOXSDR_OPEN_FITTED_MODULES"}) {
        setEnv(off, "");
    }
    fs::create_directories(pluginsDir(), ec);
    fs::copy_file(g_fixtureDll, pluginsDir() / (kFile + kExt), fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);

    // where the rail row is, and then where the rows are once the panel is open
    const Result layout = once("layout", 80, wait(30, 600));
    const Rect* rail = layout.rect(kRail);
    CHECK(rail != nullptr);
    if (rail == nullptr) { return testSummary("test_open_ask_app"); }
    const std::string openPanel = wait(30, 600) + click(40, *rail) + wait(60, 900);
    const Result open = once("open", 120, openPanel);
    const Rect* urlRow = open.rect(rowItem(1));
    const Rect* folderRow = open.rect(rowItem(2));
    const Rect* plainRow = open.rect(rowItem(3));
    CHECK(urlRow != nullptr && folderRow != nullptr && plainRow != nullptr);
    if (urlRow == nullptr || folderRow == nullptr || plainRow == nullptr) { return testSummary("test_open_ask_app"); }
    CHECK(!open.anyContains("openask:"));   // nothing asked, nothing drawn

    const auto pressRow = [&](const Rect& row) { return openPanel + click(80, row, 0.25f) + wait(90, 600) + wait(100, 400); };

    // --- PRESS: the confirmation comes up, and nothing is opened by the press itself
    const Result press = once("press", 160, pressRow(*urlRow));
    CHECK(press.has("openask:url:" + kPlugin + ":https://example.org/mbelib-neo/releases"));
    const Rect* openKey = press.rect("openask:url:open");
    const Rect* dismissKey = press.rect("openask:url:dismiss");
    CHECK(openKey != nullptr && dismissKey != nullptr);
    CHECK(press.opened.empty());
    if (openKey == nullptr || dismissKey == nullptr) { return testSummary("test_open_ask_app"); }

    // --- OPEN: exactly that address, once
    const Result opened = once("confirm", 200, pressRow(*urlRow) + click(130, *openKey) + wait(140, 600));
    CHECK(opened.opened == std::string("url https://example.org/mbelib-neo/releases\n"));

    // --- DISMISS: nothing is opened, and a click where Open was finds nothing there
    const Result dismissed = once("dismiss", 220, pressRow(*urlRow) + click(130, *dismissKey) + wait(140, 600) + click(170, *openKey) + wait(180, 400));
    CHECK(dismissed.opened.empty());

    // --- FOLDER
    const Result folder = once("folder", 160, pressRow(*folderRow));
    CHECK(folder.anyContains("openask:folder:" + kPlugin + ":"));
    CHECK(folder.anyContains("Open_Ask_Fixture"));
    const Rect* folderOpen = folder.rect("openask:folder:open");
    CHECK(folderOpen != nullptr);
    if (folderOpen != nullptr) {
        const Result f2 = once("folder-open", 200, pressRow(*folderRow) + click(130, *folderOpen) + wait(140, 600));
        CHECK(f2.opened.rfind("folder ", 0) == 0);
        CHECK(f2.opened.find("Open_Ask_Fixture") != std::string::npos);
    }

    // --- REFUSED: a notice with a Dismiss key and no Open key
    const Result refused = once("refused", 160, pressRow(*plainRow));
    CHECK(refused.has("openask:refused:" + kPlugin));
    CHECK(refused.rect("openask:refused:dismiss") != nullptr);
    CHECK(!refused.anyContains("openask:url:"));
    CHECK(refused.opened.empty());

    if (g_checksFailed.load() == 0) { fs::remove_all(g_dir, ec); }
    return testSummary("test_open_ask_app");
}
