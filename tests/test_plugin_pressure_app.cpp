/*
 * "THIS COMPUTER IS SHORT OF PROCESSOR TIME" - THE OFFER IN THE REAL CLASSIC WINDOW (lane TB1, 0.99.120; owner, 9 Dec 2026: tell the user, offer to close the plugins nothing is
 * using, leave the decision to the user).
 *
 * Runs cascade itself (isolated like every test that starts the application, one viewport, a scratch profile, the generator as the source, no network, no real radio, no real pointer:
 * the presses are the application's own scripted input) with THREE real plugin modules fitted (tests/fixtures/fz1_plugin.cpp copied as fz1-iq-a, -b, -c: I/Q decoders) that an
 * earlier run pinned to run always ("keep running" ticks kept in the settings file), and FOXSDR_TEST_PRESSURE_SHORT=1, which makes the decoders' shed-frame counter rise at every
 * reading - a short computer, made on purpose and nothing else (a bounded run).
 *
 *   offered   after the confirmation time (4 s) the card is on the rail with the three plugins pre-ticked and the two keys; the log says it OFFERED and that nothing was closed;
 *             and NOTHING CHANGES: no plugin is stopped however long the shortage lasts, the settings file still holds all three pins
 *   close     pressing "Close these" stops exactly the ticked plugins - the existing STOP, the same stored state ("stopped" in pluginRun) - and the card goes
 *   keep      pressing "Keep everything running" drops the card, stops nothing, and the shortage that goes on does not bring it back
 *   off       with the setting "Do not offer to close plugins when the computer is short" saved, no card ever comes
 *
 * Pictures: with FOXSDR_TB1_PICTURES set to a folder the "offered" run saves its frame there (made-up data only).
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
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

int pid() {
#if defined(_WIN32)
    return static_cast<int>(::GetCurrentProcessId());
#else
    return static_cast<int>(::getpid());
#endif
}

void setEnv(const char* name, const std::string& value) {
#if defined(_WIN32)
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
#else
    if (value.empty()) {
        ::unsetenv(name);
    } else {
        ::setenv(name, value.c_str(), 1);
    }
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

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

void writeFile(const fs::path& p, const std::string& body) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << body;
}

std::string readTree(const fs::path& dir) {
    std::string all;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file(ec)) { all += readFile(it->path()) + "\n"; }
    }
    return all;
}

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    float cx() const { return 0.5f * (x0 + x1); }
    float cy() const { return 0.5f * (y0 + y1); }
};

struct Result {
    bool ok = false;
    std::set<std::string> items;
    std::map<std::string, Rect> rects;
    std::string out, log, config;
    bool has(const std::string& item) const { return items.count(item) != 0; }
    const Rect* rect(const std::string& name) const {
        const auto it = rects.find(name);
        return it == rects.end() ? nullptr : &it->second;
    }
    bool logHas(const std::string& needle) const { return log.find(needle) != std::string::npos; }
    int logCount(const std::string& needle) const {
        int n = 0;
        for (std::size_t at = log.find(needle); at != std::string::npos; at = log.find(needle, at + 1)) { ++n; }
        return n;
    }
};

fs::path g_dir;
std::string g_module;   // the fixture module
const char* const kIds[3] = {"fz1-iq-a", "fz1-iq-b", "fz1-iq-c"};

fs::path pluginsDir() { return g_dir / "local" / "foxsdr" / "plugins"; }

void installPlugins() {
    std::error_code ec;
    fs::remove_all(pluginsDir(), ec);
    fs::create_directories(pluginsDir(), ec);
    const std::string ext = fs::path(g_module).extension().string();
    for (const char* id : kIds) {
        fs::copy_file(g_module, pluginsDir() / (std::string(id) + ext), fs::copy_options::overwrite_existing, ec);
        CHECK(!ec);
    }
}

std::string click(int frame, const Rect& at) {
    char buf[200];
    std::snprintf(buf, sizeof(buf), "%d screen %.1f %.1f\n%d down\n%d up\n", frame, at.cx(), at.cy(), frame + 2, frame + 4);
    return buf;
}

// Real time between frames: 16 ms in every frame from `from` to `to` (a bounded run otherwise draws as fast as it can, and the confirmation time is measured in milliseconds).
std::string pace(int from, int to) {
    std::string s;
    for (int f = from; f <= to; ++f) { s += std::to_string(f) + " sleep 16\n"; }
    return s;
}

struct RunOptions {
    int frames = 420;
    std::string script;
    std::string extraJson;
    bool pins = true;          // the three plugins pinned by an "earlier run"
    std::string shotDir;       // FOXSDR_SHOT_DIR: a picture of the frame FOXSDR_SHOT_AT_FRAME
    int shotAt = 0;
    bool short_ = true;        // FOXSDR_TEST_PRESSURE_SHORT
};

Result once(const std::string& tag, const RunOptions& o) {
    Result r;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    const fs::path diag = g_dir / (tag + "-diag");
    {
        std::error_code ec;
        fs::remove_all(diag, ec);
        fs::create_directories(diag, ec);
    }
    std::ostringstream c;
    c << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"uiTheme\": \"today\", \"interfaceScale\": \"100\", \"mainView\": \"receiver\", "
         "\"railBank\": 1, \"bandPlanOverlay\": false";
    if (o.pins) {
        c << ", \"pluginRun\": { ";
        for (int i = 0; i < 3; ++i) { c << (i ? ", " : "") << "\"" << kIds[i] << "\": \"always\""; }
        c << " }";
    }
    c << o.extraJson << " }\n";
    writeFile(cfg, c.str());
    const std::string scriptPath = (g_dir / (tag + ".script")).string();
    writeFile(scriptPath, o.script);
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    setEnv("FOXSDR_INPUT_SCRIPT", o.script.empty() ? std::string() : scriptPath);
    setEnv("FOXSDR_TEST_PRESSURE_SHORT", o.short_ ? "1" : "");
    setEnv("FOXSDR_SHOT_DIR", o.shotDir);
    setEnv("FOXSDR_SHOT_AT_FRAME", o.shotDir.empty() ? std::string() : std::to_string(o.shotAt));
    r.out = run("\"" + exePath() + "\" --frames " + std::to_string(o.frames) + " 2>&1");
    r.log = readTree(diag);
    r.config = readFile(cfg);
    const bool rendered = r.out.find("rendered " + std::to_string(o.frames) + " frames") != std::string::npos;
    const bool written = r.out.find("ui census written") != std::string::npos;
    if (!rendered || !written) {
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

// How many of the three ids the settings file the run left holds as `word` ("always", "stopped").
int pinned(const Result& r, const char* word) {
    int n = 0;
    for (const char* id : kIds) {
        const std::string want = std::string("\"") + id + "\": \"" + word + "\"";
        const std::string tight = std::string("\"") + id + "\":\"" + word + "\"";
        if (r.config.find(want) != std::string::npos || r.config.find(tight) != std::string::npos) { ++n; }
    }
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_plugin_pressure_app\n");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) {
        std::printf("usage: test_plugin_pressure_app <fz1 fixture module>\n");
        return 2;
    }
    g_module = argv[1];
    g_dir = fs::temp_directory_path() / ("cascade-pressure-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    fs::create_directories(g_dir / "home", ec);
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
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_WINDOW_SIZE", "1600x1000");
    setEnv("FOXSDR_FAKE_PACKAGE", "FoxSDR.StoreTest_1.0.0.0_x64__test");
    setEnv("FOXSDR_CENSUS_HOLD_BANK", "1");
    setEnv("FOXSDR_PATCH_START", "");
    setEnv("FOXSDR_PATCH_FILE", "");
    setEnv("FOXSDR_OPEN_PLUGIN_STORE", "");
    setEnv("FOXSDR_PRESS_PRESET", "");
    setEnv("FOXSDR_WINDOW_POS", "");
    setEnv("CASCADE_DECODE_TEST", "");
    setEnv("CASCADE_PLUGIN_TEST", "");
    setEnv("FOXSDR_DORMANT_AFTER_MS", "");
    const char* pic = std::getenv("FOXSDR_TB1_PICTURES");
    const std::string pictures = pic != nullptr ? pic : "";

    // --- OFFERED: the card comes, and nothing changes ------------------------------------------------------
    Rect closeKey, keepKey;
    {
        installPlugins();
        RunOptions o;
        o.frames = 420;
        o.script = pace(10, 410);
        o.shotDir = pictures;
        o.shotAt = 405;
        const Result r = once("offered", o);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.has("pressure:card"));
            for (const char* id : kIds) { CHECK(r.has(std::string("pressure:id:") + id)); }
            CHECK(r.rect("pressure:tick:0") != nullptr && r.rect("pressure:tick:2") != nullptr);
            CHECK(r.rect("pressure:close") != nullptr);
            CHECK(r.rect("pressure:keep") != nullptr);
            if (r.rect("pressure:close") != nullptr) { closeKey = *r.rect("pressure:close"); }
            if (r.rect("pressure:keep") != nullptr) { keepKey = *r.rect("pressure:keep"); }
            CHECK(r.logHas("offered to close 3 plugin(s) nothing is using (nothing was closed)"));
            CHECK(!r.logHas("closed at the user's request"));
            CHECK(pinned(r, "always") == 3);    // NOTHING CHANGED: all three pins are as they were
            CHECK(pinned(r, "stopped") == 0);
            std::printf("    offered: close key at %.0f,%.0f; keep key at %.0f,%.0f; pins kept %d\n", closeKey.cx(), closeKey.cy(), keepKey.cx(), keepKey.cy(), pinned(r, "always"));
        }
    }

    // --- NOT SHORT: no card -----------------------------------------------------------------------------------
    {
        installPlugins();
        RunOptions o;
        o.frames = 420;
        o.script = pace(10, 410);
        o.short_ = false;
        const Result r = once("notshort", o);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.has("pressure:card"));
            CHECK(!r.logHas("offered to close"));
        }
    }

    // --- CLOSE THESE: exactly the ticked ones are stopped --------------------------------------------------------
    {
        installPlugins();
        RunOptions o;
        o.frames = 470;
        o.script = pace(10, 424) + click(425, closeKey) + pace(430, 460);   // (the script is read in frame order)
        o.shotDir = pictures.empty() ? std::string() : pictures + "/after-close";
        o.shotAt = 465;
        const Result r = once("close", o);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.logHas("offered to close 3 plugin(s) nothing is using"));
            CHECK(r.logCount("closed at the user's request") == 3);
            CHECK(pinned(r, "stopped") == 3);   // the existing STOP: the same stored state
            CHECK(pinned(r, "always") == 0);
        }
    }

    // --- KEEP EVERYTHING RUNNING: nothing is stopped and the card does not come back ----------------------------------
    {
        installPlugins();
        RunOptions o;
        o.frames = 520;
        o.script = pace(10, 424) + click(425, keepKey) + pace(430, 510);
        const Result r = once("keep", o);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.logHas("the user chose to keep everything running"));
            CHECK(!r.logHas("closed at the user's request"));
            CHECK(pinned(r, "always") == 3);
            CHECK(r.logCount("offered to close") == 1);   // the shortage went on for 85 frames after the press and the offer did not come back
            CHECK(!r.logHas("went away by itself"));       // (it was answered, not withdrawn)
        }
    }

    // --- THE SETTING: saved off, no card ever comes -------------------------------------------------------------------
    {
        installPlugins();
        RunOptions o;
        o.frames = 420;
        o.script = pace(10, 410);
        o.extraJson = ", \"pluginPressureOfferOff\": true";
        const Result r = once("off", o);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(!r.has("pressure:card"));
            CHECK(!r.logHas("offered to close"));
            CHECK(pinned(r, "always") == 3);
        }
    }

    std::error_code rm;
    fs::remove_all(g_dir, rm);
    return testSummary("test_plugin_pressure_app");
}
