/*
 * THE CLASSIC WINDOW'S MUTE LAMP CAN BE PRESSED (lane FS2).
 *
 * Until now mute in the classic window was key M and nothing else: the MUTE lamp
 * on the deck only showed it. This runs cascade.exe, finds the lamp in the UI
 * census, presses it with the application's own input script, and reads the
 * diagnostics log for the line key M's action writes. One press mutes; a second
 * takes it off again.
 *
 * Isolated like every other test that starts the application.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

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

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

fs::path g_dir;

// One bounded run of the application: what it printed and every diagnostics line it wrote.
std::string once(const std::string& tag, const std::string& script, std::map<std::string, Rect>& rects) {
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    const fs::path scriptFile = g_dir / (tag + ".script");
    const fs::path diag = g_dir / (tag + "-diag");
    std::error_code ec;
    fs::create_directories(diag, ec);
    {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, "
             "\"sourceKind\": \"siggen\", \"uiTheme\": \"today\", \"interfaceScale\": \"100\", "
             "\"mainView\": \"receiver\", \"volume\": 0.0 }\n";
    }
    {
        std::ofstream f(scriptFile, std::ios::binary | std::ios::trunc);
        f << script;
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_WINDOW_SIZE", "1600x900");
    setEnv("FOXSDR_INPUT_SCRIPT", script.empty() ? "" : scriptFile.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    std::string out = run("\"" + exePath() + "\" --frames 90 2>&1");
    if (out.find("rendered 90 frames") == std::string::npos) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), out.c_str());
    }
    for (const auto& e : fs::recursive_directory_iterator(diag, ec)) {
        if (!e.is_regular_file()) { continue; }
        std::ifstream in(e.path(), std::ios::binary);
        std::ostringstream s;
        s << in.rdbuf();
        out += s.str();
    }
    rects.clear();
    std::ifstream in(census);
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("rect ", 0) != 0) { continue; }
        std::istringstream ss(line.substr(5));
        std::string name;
        Rect rc;
        ss >> name >> rc.x0 >> rc.y0 >> rc.x1 >> rc.y1;
        rects[name] = rc;
    }
    return out;
}

std::string press(const Rect& r, int frame) {
    std::ostringstream s;
    const float x = 0.5f * (r.x0 + r.x1), y = 0.5f * (r.y0 + r.y1);
    s << frame << " screen " << x << ' ' << y << '\n'
      << frame + 2 << " down\n"
      << frame + 3 << " up\n"
      << frame + 6 << " screen " << x << ' ' << y + 300.0f << '\n';
    return s.str();
}

std::size_t count(const std::string& hay, const std::string& needle) {
    std::size_t n = 0;
    for (std::size_t at = hay.find(needle); at != std::string::npos; at = hay.find(needle, at + 1)) { ++n; }
    return n;
}

}  // namespace

int main() {
    std::printf("test_mute_lamp_app\n");
    g_dir = fs::temp_directory_path() / ("cascade-mutelamp-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL",
                            "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_FIRST_SOUND", "0");

    std::map<std::string, Rect> rects;
    once("learn", "", rects);
    CHECK(rects.count("deck:lamp2") == 1);
    if (rects.count("deck:lamp2") != 1) { return testSummary("test_mute_lamp_app"); }
    const Rect lamp = rects.at("deck:lamp2");

    const std::string one = once("one", press(lamp, 20), rects);
    CHECK(count(one, "key: mute -> 1") == 1);
    CHECK(count(one, "key: mute -> 0") == 0);

    const std::string two = once("two", press(lamp, 20) + press(lamp, 50), rects);
    CHECK(count(two, "key: mute -> 1") == 1);
    CHECK(count(two, "key: mute -> 0") == 1);

    const int rc = testSummary("test_mute_lamp_app");
    if (rc == 0) { fs::remove_all(g_dir, ec); }
    return rc;
}
