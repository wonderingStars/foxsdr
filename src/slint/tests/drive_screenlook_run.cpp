// drive_screenlook_run.cpp - WHAT THE NEW WINDOW SHOWS COMES BACK AFTER A RESTART (a tester, 0.99.117: "my settings are lost"): the Tune step, the trace mode, the colour map, the waterfall's
// speed, its time stamps, the trace's shape, the peak labels, the band zoom, and the RANGE Automatic / Manual choice with its floor.
//
// foxsdr-slint is run bounded (--frames) on ONE scratch profile, several times over, the settings file carried from each run to the next:
//   choose    each of the choices is made through its own control (the Display body's boxes, the toolbar's Manual key, the Tune step menu's own callback);
//   back      a NEW run reads every one of them back from the screen, and the engine's read-backs say the picture is drawn that way;
//   back-step the same file once more with the SIGNAL bank open, where the Tune step is shown;
//   undo      Automatic and the plain choices again, this time through the menus' callbacks;
//   plain     a new run shows those, and the user's own floor is still in the file (Automatic does not throw it away).
//
// A window is opened: the GUI gate's label, run on the hidden desktop. Isolated like every test that starts the application.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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

#include "core/config.hpp"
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
    if (value.empty()) { ::unsetenv(name); } else { ::setenv(name, value.c_str(), 1); }
#endif
}

fs::path g_dir, g_cfg;

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

// One bounded run on the profile: the bank and the open sections it starts on, the menu entries it activates and its input script. True when every step passed.
bool run(const std::string& tag, const char* bank, const char* sections, const std::string& menu, const std::string& script) {
    const fs::path steps = g_dir / (tag + ".txt");
    {
        std::ofstream f(steps, std::ios::binary | std::ios::trunc);
        f << script;
    }
    setEnv("FOXSDR_INPUT_SCRIPT", steps.string());
    setEnv("FOXSDR_SLINT_BANK", bank);
    setEnv("FOXSDR_SLINT_SECTIONS", sections);
    setEnv("FOXSDR_SLINT_MENU", menu);
    std::string out;
    const std::string cmd = "\"" FOXSDR_SLINT_EXE "\" --frames 420 2>&1";
#if defined(_WIN32)
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
#else
    FILE* p = popen(cmd.c_str(), "r");
#endif
    char buf[1024];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
    int code = -1;
#if defined(_WIN32)
    if (p != nullptr) { code = _pclose(p); }
#else
    if (p != nullptr) { const int st = pclose(p); code = WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
#endif
    {
        std::ofstream f(g_dir / (tag + ".log"), std::ios::binary | std::ios::trunc);
        f << out;
    }
    std::printf("  run %s: exit %d\n", tag.c_str(), code);
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("input script") != std::string::npos) { std::printf("    %s\n", line.c_str()); }
    }
    return code == 0;
}

cascade::core::AppConfig saved(const char* when) {
    cascade::core::AppConfig c;
    std::string err;
    const bool ok = cascade::core::ConfigStore::load(g_cfg.string(), c, err);
    CHECK(ok);
    const std::string text = readFile(g_cfg);
    const std::size_t at = text.find("\"screenLook\"");
    std::printf("    saved %s: waterfallRangeMode=%s dbMin=%.1f dbMax=%.1f %s\n", when, c.waterfallRangeMode.c_str(), static_cast<double>(c.dbMin), static_cast<double>(c.dbMax),
                at == std::string::npos ? "(no screenLook)" : text.substr(at, text.find('\n', at) - at).c_str());
    return c;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_screenlook_run\n");
    g_dir = fs::temp_directory_path() / ("foxsdr-slint-screenlook-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    fs::create_directories(g_dir / "profile", ec);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("USERPROFILE", (g_dir / "profile").string());
    setEnv("HOME", (g_dir / "profile").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");   // no report leaves this computer from a test or a drive (core/report_send_guard.hpp)
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_SLINT_SIZE", "1500x1900");   // tall enough for the whole Display body: no scrolling
    setEnv("CASCADE_DECODE_TEST", "1");         // a bounded run keeps the receiver stopped unless asked (engine/window_service_options.cpp); the picture's read-backs need it running
    g_cfg = g_dir / "config.json";
    {
        std::ofstream f(g_cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"diagnosticsEnabled\": false, \"sourceKind\": \"siggen\", \"mainView\": \"receiver\", "
             "\"centerHz\": 100300000, \"sampleRateHz\": 2000000, \"vfoOffsetHz\": 0, \"mode\": \"NFM\", \"volume\": 0.0, \"interfaceScale\": \"100\" }\n";
    }
    setEnv("CASCADE_CONFIG_TEST", g_cfg.string());

    // --- CHOOSE ------------------------------------------------------------------------------------------------------------------------------
    std::printf("  [choose]\n");
    CHECK(run("choose", "4", "4:0", "40:507",   // the Tune step menu: 25 kHz
              "10 state running == 1\n"
              "+20 slider \"Min dB\" 0.6\n"            // the user's own floor, from the Display body (this chooses Manual); before any dropdown, whose popup would take the next press
              "+30 state dbMin == -76\n"
              "+3 choose \"Colour map\" \"Turbo\"\n"
              "+3 state wf.palette == 11\n"
              "+3 choose \"Waterfall speed\" \"1 line/s\"\n"
              "+3 choose \"Time stamps\" \"Clock time, UTC\"\n"
              "+3 state wf.stamp == 1\n"
              "+3 choose \"Trace\" \"Average\"#2\n"
              "+3 state trace.mode == 2\n"
              "+3 choose \"Trace shape\" \"Bars\"\n"
              "+3 state lb.shape == 2\n"
              "+3 choose \"Peak labels\" \"5 strongest\"\n"
              "+3 choose \"Band zoom\" \"Tuned frequency, 200 kHz wide\"\n"
              "+3 state lb.zoomspan == 200000\n"));
    const cascade::core::AppConfig chosen = saved("after choose");
    CHECK(chosen.waterfallRangeMode == "manual");
    CHECK(chosen.dbMin != -110.0f);
    char floor[32];
    std::snprintf(floor, sizeof(floor), "%.6f", static_cast<double>(chosen.dbMin));

    // --- BACK: a new run of the same profile -------------------------------------------------------------------------------------------------
    std::printf("  [back after a restart]\n");
    CHECK(run("back", "4", "4:0", "",
              "30 state running == 1\n"
              "+30 expect \"Colour map\" value equals \"Turbo\"\n"
              "expect \"Waterfall speed\" value equals \"1 line/s\"\n"
              "expect \"Time stamps\" value equals \"Clock time, UTC\"\n"
              "expect \"Trace\" value equals \"Average\"\n"
              "expect \"Trace shape\" value equals \"Bars\"\n"
              "expect \"Peak labels\" value equals \"5 strongest\"\n"
              "expect \"Band zoom\" value equals \"Tuned frequency, 200 kHz wide\"\n"
              "state wf.palette == 11\n"                       // and the picture is drawn that way, not only lettered
              "state wf.keycustom == 1\n"
              "state wf.stamp == 1\n"
              "state trace.mode == 2\n"
              "state lb.shape == 2\n"
              "state lb.zoomspan == 200000\n"
              "expect \"Manual\" checked equals \"true\"\n"
              "state dbMin == " + std::string(floor) + "\n"
              // the peak labels in force: over the whole span, where the generator's tone is, the restored choice finds it (nothing was picked in the Peak labels box in this run)
              "+3 choose \"Band zoom\" \"Full span\"#2\n"
              "+30 state lb.peaks > 0\n"));
    std::printf("  [back after a restart: the Tune step, shown in the SIGNAL bank]\n");
    CHECK(run("back-step", "0", "0:2", "", "40 expect \"25 kHz\" value equals \"25 kHz\"\n"));
    const cascade::core::AppConfig kept = saved("after back");
    CHECK(kept.waterfallRangeMode == "manual");
    CHECK(kept.dbMin == chosen.dbMin && kept.dbMax == chosen.dbMax);

    // --- UNDO: Automatic and the plain choices, through the menus' own callbacks (Range: Automatic 301, Peak hold 202, 12.5 kHz 506) --------
    std::printf("  [undo]\n");
    CHECK(run("undo", "4", "4:0", "40:301;45:202;50:506",
              "30 state running == 1\n"
              "+40 state trace.mode == 1\n"
              "+3 choose \"Band zoom\" \"Full span\"#2\n"   // the first "Full span" is the toolbar's zoom key
              "+3 choose \"Colour map\" \"Classic\"\n"
              "+3 choose \"Peak labels\" \"Off\"\n"
              "+20 state dbMin == -110.000000\n"));
    std::printf("  [plain after a restart]\n");
    CHECK(run("plain", "4", "4:0", "",
              "30 state running == 1\n"
              "+30 expect \"Auto\" checked equals \"true\"\n"
              "state dbMin == -110.000000\n"
              "expect \"Trace\" value equals \"Peak hold\"\n"
              "expect \"Colour map\" value equals \"Classic\"\n"
              "expect \"Peak labels\" value equals \"Off\"\n"
              "expect \"Band zoom\" value equals \"Full span\"\n"
              "state lb.zoomspan == 2000000\n"
              "expect \"Waterfall speed\" value equals \"1 line/s\"\n"   // untouched by the undo: still the choice
              "expect \"Trace shape\" value equals \"Bars\"\n"));
    CHECK(run("plain-step", "0", "0:2", "", "40 expect \"12.5 kHz\" value equals \"12.5 kHz\"\n"));
    const cascade::core::AppConfig after = saved("after plain");
    CHECK(after.waterfallRangeMode == "auto");
    CHECK(after.dbMin == chosen.dbMin && after.dbMax == chosen.dbMax);   // the user's own floor and ceiling survive a spell of Automatic

    // --- THE TOOLBAR'S MANUAL KEY BY ITSELF (the tester's own path: "RANGE Manual came back Auto"). Pressing it puts the user's floor back and is remembered. -----------
    std::printf("  [toolbar Manual only]\n");
    CHECK(run("toolbar", "4", "4:0", "",
              "30 state running == 1\n"
              "+20 click \"Manual\"\n"
              "+20 expect \"Manual\" checked equals \"true\"\n"
              "state dbMin == " + std::string(floor) + "\n"));
    std::printf("  [toolbar Manual after a restart]\n");
    CHECK(run("toolbar-back", "4", "4:0", "",
              "30 state running == 1\n"
              "+30 expect \"Manual\" checked equals \"true\"\n"
              "state dbMin == " + std::string(floor) + "\n"));
    const cascade::core::AppConfig toolbar = saved("after the toolbar");
    CHECK(toolbar.waterfallRangeMode == "manual");
    CHECK(toolbar.dbMin == chosen.dbMin && toolbar.dbMax == chosen.dbMax);

    const int rc = testSummary("test_slint_screenlook_run");
    if (rc == 0) {
        fs::remove_all(g_dir, ec);
    } else {
        std::printf("  kept for inspection: %s\n", g_dir.string().c_str());
    }
    return rc;
}
