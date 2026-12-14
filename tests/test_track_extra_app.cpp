/*
 * The map's target list shows what a track source says beyond its tracks (FoxSDR 0.99.121; CASCADE_CAP_TRACK_EXTRA, docs/PLUGIN-API.md): the CLASSIC window,
 * the real application on a scratch profile, one run of it with the fixture that fills the values and one with the same source built against the frozen
 * 0.99.117 header (no such capability: the older plugin).
 *
 * Both runs open the fixture's map page with the saved column choice "callsign,id,vertical_rate,selected_altitude,selected_heading" (what a user's click on the
 * Columns menu leaves in the settings file) and read the cells from the UI census (tracklist:cell:<id>:<column>=<text>):
 *   - the climbing aircraft reads "+1500 ft/min", "35000 ft" and "045"; the descending one "-800 ft/min" and "270" with an empty selected altitude; the level one "0 ft/min";
 *   - the aircraft the source gave no entry for, and the one whose rate was last heard 120 s ago, read empty cells;
 *   - the one heard without a position is listed with its rate ("+600 ft/min");
 *   - with the frozen-header module EVERY cell of the three columns is empty and the list is otherwise the same.
 * Nothing is read from a screen and no input is sent: the census is the program's own record of what it drew.
 *
 * NO NETWORK: every telemetry address is a discard port and the update check is off.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cmath>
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

#if defined(_WIN32)
const char* const kExt = ".dll";
#elif defined(__APPLE__)
const char* const kExt = ".dylib";
#else
const char* const kExt = ".so";
#endif

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

struct Result {
    bool ok = false;
    std::set<std::string> items;  // "item <name>" lines of the census
    std::map<std::string, Rect> rects;
    std::string out;  // what the process printed
    bool has(const std::string& name) const { return items.count(name) != 0u; }
    const Rect* rect(const std::string& name) const {
        const auto it = rects.find(name);
        return it == rects.end() ? nullptr : &it->second;
    }
    // What follows "<prefix>" in EVERY census item that starts with it. The census keeps each
    // distinct name drawn in the run, so a heading that read "0/0" before the plugin's first poll
    // and "1/1" after it leaves both; the last frame's is the one in the set that is not an
    // earlier state, which the checks below name (they assert what the set holds and what it
    // must not).
    std::set<std::string> itemsWith(const std::string& prefix) const {
        std::set<std::string> out;
        for (const std::string& s : items) {
            if (s.rfind(prefix, 0) == 0) { out.insert(s.substr(prefix.size())); }
        }
        return out;
    }
    static std::string join(const std::set<std::string>& s) {
        std::string out;
        for (const std::string& v : s) { out += (out.empty() ? "" : ",") + v; }
        return out;
    }
};

fs::path g_dir;

fs::path pluginsDir() { return g_dir / "local" / "foxsdr" / "plugins"; }

void writeFile(const fs::path& p, const std::string& body) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f << body;
}

void installFixture(const std::string& dll) {
    std::error_code ec;
    fs::remove_all(pluginsDir(), ec);
    fs::create_directories(pluginsDir(), ec);
    fs::copy_file(dll, pluginsDir() / (std::string("track_extra_fixture") + kExt), fs::copy_options::overwrite_existing, ec);
    CHECK(!ec);
}

Result once(const std::string& tag, const std::string& fixtureName, int frames) {
    Result r;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    const fs::path diag = g_dir / (tag + "-diag");
    {
        std::error_code ec;
        fs::remove_all(diag, ec);
        fs::create_directories(diag, ec);
    }
    writeFile(cfg, "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"sourceKind\": \"siggen\", \"uiTheme\": \"today\", "
                   "\"interfaceScale\": \"100\", \"mainView\": \"receiver\", \"bandPlanOverlay\": false, \"mapListOnScreenOnly\": false, "
                   "\"mapListColumns\": \"callsign,id,vertical_rate,selected_altitude,selected_heading\" }\n");
    setEnv("FOXSDR_OPEN_MAP", fixtureName);
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    r.out = run("\"" + exePath() + "\" --frames " + std::to_string(frames) + " 2>&1");
    const bool rendered = r.out.find("rendered " + std::to_string(frames) + " frames") != std::string::npos;
    const bool written = r.out.find("ui census written") != std::string::npos;
    if (!rendered || !written) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), r.out.c_str());
        return r;
    }
    std::ifstream in(census);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("item ", 0) == 0) { r.items.insert(line.substr(5)); }
    }
    r.ok = true;
    return r;
}

// The cell text of one row's column, as the census recorded it: the one value, "" when it was drawn empty, "<none>" when nothing was recorded for the row at all.
std::string cell(const Result& r, const std::string& id, const std::string& col) {
    const std::set<std::string> v = r.itemsWith("tracklist:cell:" + id + ":" + col + "=");
    if (v.empty()) { return "<none>"; }
    std::string best;
    for (const std::string& s : v) { if (!s.empty()) { best = s; } }   // the first frames may record before the plugin's first poll: the last non-empty one is the state
    return best;
}

}  // namespace

int main(int argc, char** argv) {
    std::printf("test_track_extra_app\n");
    if (argc < 3) {
        std::printf("usage: test_track_extra_app <fixture module built with this header> <fixture module built with the frozen 0.99.117 header>\n");
        return 2;
    }
    g_dir = fs::temp_directory_path() / ("cascade-trackextra-" + std::to_string(pid()));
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
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_WINDOW_SIZE", "1600x1000");
    setEnv("FOXSDR_FAKE_PACKAGE", "FoxSDR.StoreTest_1.0.0.0_x64__test");
    for (const char* v : {"FOXSDR_PATCH_START", "FOXSDR_PATCH_FILE", "FOXSDR_OPEN_PLUGIN_STORE", "FOXSDR_OPEN_FITTED_MODULES", "FOXSDR_OPEN_DECODER_OUTPUT",
                          "FOXSDR_OPEN_DECODERS", "FOXSDR_PRESS_PRESET", "FOXSDR_SHOT_DIR", "FOXSDR_SHOT_AT_FRAME", "FOXSDR_WINDOW_POS", "FOXSDR_INPUT_SCRIPT",
                          "CASCADE_DECODE_TEST", "CASCADE_PLUGIN_TEST"}) {
        setEnv(v, "");
    }

    // --- the module that fills the values -------------------------------------------------------------------------------------------------
    {
        installFixture(argv[1]);
        const Result r = once("extra", "Track Extra Fixture", 80);
        CHECK(r.ok);
        if (r.ok) {
            std::printf("    columns: %s\n", Result::join(r.itemsWith("tracklist:columns:")).c_str());
            CHECK(r.itemsWith("tracklist:columns:").count("callsign,id,vertical_rate,selected_altitude,selected_heading,note") == 1u);
            CHECK(cell(r, "CLIMB", "vertical_rate") == "+1500 ft/min");
            CHECK(cell(r, "CLIMB", "selected_altitude") == "35000 ft");
            CHECK(cell(r, "CLIMB", "selected_heading") == "045");
            CHECK(cell(r, "DESCEND", "vertical_rate") == "-800 ft/min");
            CHECK(cell(r, "DESCEND", "selected_altitude").empty() || cell(r, "DESCEND", "selected_altitude") == "<none>");
            CHECK(cell(r, "DESCEND", "selected_heading") == "270");
            CHECK(cell(r, "LEVEL", "vertical_rate") == "0 ft/min");
            // no entry, and a rate last heard 120 s ago: empty cells, never a made-up figure
            CHECK(cell(r, "NOEXTRA", "vertical_rate").empty() || cell(r, "NOEXTRA", "vertical_rate") == "<none>");
            CHECK(cell(r, "STALE", "vertical_rate").empty() || cell(r, "STALE", "vertical_rate") == "<none>");
            CHECK(cell(r, "CLIMB", "callsign") == "G-CLIMB");   // the list is otherwise as it is
            // heard without a position: listed, with its rate (the host said it lists such targets, so the fixture published it)
            CHECK(cell(r, "HEARD", "vertical_rate") == "+600 ft/min");
        }
    }
    // --- the same source built against the frozen 0.99.117 header: the older plugin ----------------------------------------------------------
    {
        installFixture(argv[2]);
        const Result r = once("frozen", "Track Extra Fixture 0117", 80);
        CHECK(r.ok);
        if (r.ok) {
            CHECK(r.itemsWith("tracklist:columns:").count("callsign,id,vertical_rate,selected_altitude,selected_heading,note") == 1u);
            CHECK(cell(r, "CLIMB", "callsign") == "G-CLIMB");   // it loaded and its rows are listed
            CHECK(cell(r, "DESCEND", "callsign") == "G-DOWN");
            for (const char* id : {"CLIMB", "DESCEND", "LEVEL", "NOEXTRA", "STALE", "HEARD"}) {
                for (const char* col : {"vertical_rate", "selected_altitude", "selected_heading"}) {
                    const std::string c = cell(r, id, col);
                    CHECK(c.empty() || c == "<none>");
                    if (!(c.empty() || c == "<none>")) { std::printf("    %s %s = %s\n", id, col, c.c_str()); }
                }
            }
        }
    }
    std::error_code ec2;
    fs::remove_all(g_dir, ec2);
    return testSummary("test_track_extra_app");
}
