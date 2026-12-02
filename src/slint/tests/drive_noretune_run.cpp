// drive_noretune_run.cpp - NOTHING MOVES THE RADIO BEHIND THE USER'S BACK (lane E18; testers' report on 0.99.117: looking at three plugin pages moved the radio three
// times; a mode or band change wiped a passband they had set; a plugin started once kept starting, with little to show it).
//
// foxsdr-slint is run bounded (--frames) on ONE scratch profile, with three fixture plugins of its own (tests/fixtures/page_probe_plugin.cpp: each a page, a preset
// and a decoder), the signal generator and volume 0:
//   walk       the three pages are opened from the DECODE bank: the frequency, the mode and the passband do not move, and the log says no preset was applied
//              (the pages did wake their plugins, so the clicks did land);
//   goback     a preset key moves all three and the window says "Retuned for ..."; Go back puts them back; a tuning step by hand lets the line go;
//   running    the strip over the status bar: two plugins started by their presets (marked "starts next time") and one by its open page (not marked); one is
//              stopped from the strip, and the settings file says so;
//   restart    the one still marked runs again, with its mark, and retunes nothing; the mark is switched off, and the settings file says so;
//   stopall    the next start does not run it; two are started again, and Stop all, from the sheet, stops them;
//   quiet      one more start: nothing runs.
//
// A window is opened: the GUI gate's label, run on the hidden desktop. Isolated like every test that starts the application.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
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
std::string g_log;   // what the last run wrote to its diagnostics log
std::string g_out;   // what the last run printed (the input script's verdicts and dumps)

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

int countOf(const std::string& needle) {
    int n = 0;
    for (std::size_t at = g_log.find(needle); at != std::string::npos; at = g_log.find(needle, at + needle.size())) { ++n; }
    return n;
}

// One bounded run on the profile: the bank and the open sections it starts on, and its input script. True when every step passed. Afterwards g_log holds the
// run's own output followed by the diagnostics log it wrote (each run has a diagnostics folder of its own, so a line can only be this run's).
bool run(const std::string& tag, const char* bank, const std::string& script, int frames = 420) {
    const fs::path steps = g_dir / (tag + ".txt");
    {
        std::ofstream f(steps, std::ios::binary | std::ios::trunc);
        f << script;
    }
    const fs::path diag = g_dir / ("diag-" + tag);
    std::error_code ec;
    fs::create_directories(diag, ec);
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    setEnv("FOXSDR_INPUT_SCRIPT", steps.string());
    setEnv("FOXSDR_SLINT_BANK", bank);
    std::string out;
    const std::string cmd = "\"" FOXSDR_SLINT_EXE "\" --frames " + std::to_string(frames) + " 2>&1";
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
    g_out = out;
    std::istringstream lines(out);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("input script") != std::string::npos) { std::printf("    %s\n", line.c_str()); }
    }
    g_log.clear();
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(diag, ec)) {
        if (e.is_regular_file(ec) && e.path().extension() == ".log") { g_log += readFile(e.path()); }
    }
    std::istringstream dlines(g_log);
    for (std::string line; std::getline(dlines, line);) {
        if (line.find("plugin: ") != std::string::npos || line.find("retune") != std::string::npos || line.find("mode: ") != std::string::npos || line.find("bandwidth: ") != std::string::npos) {
            std::printf("    log| %s\n", line.c_str());
        }
    }
    return code == 0;
}

// The saved run state of each page probe ("" = no entry: AUTO), by the id the settings file keys it by.
std::map<std::string, std::string> savedRunStates(const char* when) {
    cascade::core::AppConfig c;
    std::string err;
    CHECK(cascade::core::ConfigStore::load(g_cfg.string(), c, err));
    std::map<std::string, std::string> out = {{"page_probe_a", ""}, {"page_probe_b", ""}, {"page_probe_c", ""}};
    std::printf("    saved %s: pluginRun {", when);
    for (const auto& [id, word] : c.pluginRun) {
        out[id] = word;
        std::printf(" %s=%s", id.c_str(), word.c_str());
    }
    std::printf(" }\n");
    return out;
}

// A screenshot a run took is kept when FOXSDR_DRIVE_KEEP_SHOTS names a folder (a person looks at what was drawn).
void keepShot(const char* name) {
    const char* to = std::getenv("FOXSDR_DRIVE_KEEP_SHOTS");
    if (to == nullptr || *to == '\0') { return; }
    std::error_code ec;
    fs::create_directories(to, ec);
    for (const fs::directory_entry& e : fs::recursive_directory_iterator(g_dir, ec)) {
        if (e.is_regular_file(ec) && e.path().filename() == name) { fs::copy_file(e.path(), fs::path(to) / name, fs::copy_options::overwrite_existing, ec); }
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_slint_noretune_run\n");
    g_dir = fs::temp_directory_path() / ("foxsdr-slint-noretune-" + std::to_string(pid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    fs::create_directories(g_dir / "profile", ec);
    fs::create_directories(g_dir / "plugins", ec);
    int copied = 0;
    for (const fs::directory_entry& e : fs::directory_iterator(fs::path(FOXSDR_PAGE_PROBES_DIR), ec)) {
        const std::string ext = e.path().extension().string();
        if (ext != ".dll" && ext != ".so" && ext != ".dylib") { continue; }
        fs::copy_file(e.path(), g_dir / "plugins" / e.path().filename(), fs::copy_options::overwrite_existing, ec);
        ++copied;
    }
    CHECK(copied == 3);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    setEnv("USERPROFILE", (g_dir / "profile").string());
    setEnv("HOME", (g_dir / "profile").string());
    setEnv("XDG_CONFIG_HOME", (g_dir / "appdata").string());
    setEnv("XDG_DATA_HOME", (g_dir / "local").string());
    setEnv("XDG_STATE_HOME", (g_dir / "local").string());
    setEnv("CASCADE_PLUGIN_DIR_TEST", (g_dir / "plugins").string());
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");   // no report leaves this computer from a test or a drive (core/report_send_guard.hpp)
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    // (1600x1500, was 1600x1200: the plugins drawer's rows are as tall as their sentences since lane E29's DrawerSentence, so the third plugin's page key lay below a
    // 1200-high window's foot, where the scripted input finds no control; the smallest window is looked at separately below)
    setEnv("FOXSDR_SLINT_SIZE", "1600x1500");
    setEnv("CASCADE_DECODE_TEST", "1");   // a bounded run keeps the receiver stopped unless asked (engine/window_service_options.cpp)
    g_cfg = g_dir / "config.json";
    {
        // The tester's state: NFM at 100.3 MHz with a passband of their own, 82.65 kHz.
        std::ofstream f(g_cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"updateCheckEnabled\": false, \"diagnosticsEnabled\": true, \"sourceKind\": \"siggen\", \"mainView\": \"receiver\", "
             "\"centerHz\": 100300000, \"sampleRateHz\": 2000000, \"vfoOffsetHz\": 0, \"mode\": \"NFM\", \"bandwidthHz\": 82650, \"volume\": 0.0, \"interfaceScale\": \"100\" }\n";
    }
    setEnv("CASCADE_CONFIG_TEST", g_cfg.string());

    // --- THE THREE-PAGE WALK -----------------------------------------------------------------------------------------------------------------
    std::printf("  [walk: three plugin pages]\n");
    CHECK(run("walk", "1",
              "20 state running == 1\n"
              "+10 state mode == NFM\n"
              "state bandwidthHz == 82650\n"
              "state tunedHz == 100300000\n"
              "+5 click \"Probe page A\"\n"
              "+20 click \"Probe page B\"\n"
              "+20 click \"Probe page C\"\n"
              "+40 state tunedHz == 100300000\n"
              "state mode == NFM\n"
              "state bandwidthHz == 82650\n"));
    CHECK(countOf("woke - window open") == 3);          // the three pages were opened, and each woke its own plugin
    CHECK(countOf("applied its preset") == 0);          // ...and not one of them retuned the radio

    // --- A PRESET KEY, THEN GO BACK; A HAND ON THE TUNE LETS IT GO --------------------------------------------------------------------------
    std::printf("  [a preset, Go back, then a hand]\n");
    CHECK(run("goback", "1",
              "20 state running == 1\n"
              "state tunedHz == 100300000\n"
              "+5 click \"Turn on and off plugins\"\n"
              "+15 click \"Probe C 225.648\"\n"                       // the plugin's preset key
              "+25 state tunedHz == 225648000\n"
              "state mode == RAW\n"
              "expect \"Retuned for Page Probe C\" label equals \"Retuned for Page Probe C\"\n"
              "shot \"retuned.png\"\n"
              "+5 click \"Go back\"\n"
              "+25 state tunedHz == 100300000\n"
              "state mode == NFM\n"
              "state bandwidthHz == 82650\n"
              "state fact.retune.what == \"\"\n"
              "+5 click \"Probe B 446.000\"\n"
              "+25 state tunedHz == 446000000\n"
              "state fact.retune.what == \"Page Probe B\"\n"
              "+5 key ctrl+up\n"                                       // a tuning step by hand
              "+25 state fact.retune.what == \"\"\n"));
    CHECK(countOf("retune: retuned for Page Probe C") == 1);
    CHECK(countOf("retune: went back") == 1);
    keepShot("retuned.png");

    // --- THE RUNNING PLUGINS, ON THE STRIP OVER THE STATUS BAR -----------------------------------------------------------------------------
    // (the runs above pressed presets, which pins: the profile's run states are put back to nothing so this part starts clean)
    {
        cascade::core::AppConfig c;
        std::string err;
        CHECK(cascade::core::ConfigStore::load(g_cfg.string(), c, err));
        c.pluginRun.clear();
        CHECK(cascade::core::ConfigStore::save(g_cfg.string(), c, err));
    }
    std::printf("  [running: two by preset, one by its open page, one stopped from the strip]\n");
    CHECK(run("running", "1",
              "20 state running == 1\n"
              "+10 expect \"No plugin is running\" label equals \"No plugin is running\"\n"
              "+5 click \"Turn on and off plugins\"\n"
              "+15 click \"Probe A 144.800\"\n"
              "+25 click \"Probe B 446.000\"\n"
              "+25 click \"Probe page C\"\n"
              "+40 expect \"Running plugins: 3\" label equals \"Running plugins: 3\"\n"
              "expect \"Page Probe A: starts next time\" label equals \"Page Probe A: starts next time\"\n"
              "expect \"Page Probe B: starts next time\" label equals \"Page Probe B: starts next time\"\n"
              "+2 dump\n"
              "+2 shot \"running.png\"\n"
              "+3 click \"Stop Page Probe B\"\n"
              "+30 expect \"Running plugins: 2\" label equals \"Running plugins: 2\"\n"));
    CHECK(g_out.find("Page Probe C: starts next time") == std::string::npos);   // running only while its page is open: no mark (the dump names every control)
    CHECK(g_out.find("Page Probe C") != std::string::npos);
    keepShot("running.png");
    {
        const auto states = savedRunStates("after the running run");
        CHECK(states.at("page_probe_a") == "always");    // the mark's own source: AppConfig::pluginRun
        CHECK(states.at("page_probe_b") == "stopped");   // stopped from the strip is stopped in the engine, and saved so
        CHECK(states.at("page_probe_c") == "");          // its open page wanted it: nothing saved, nothing starts it next time
    }

    std::printf("  [after a restart: the pinned one runs again and says so]\n");
    CHECK(run("restart", "1",
              "20 state running == 1\n"
              "+30 expect \"Running plugins: 1\" label equals \"Running plugins: 1\"\n"
              "expect \"Page Probe A: starts next time\" label equals \"Page Probe A: starts next time\"\n"
              "+2 shot \"restart.png\"\n"
              "+3 click \"Page Probe A: starts next time\"\n"           // switch it off: still running, no longer saved
              "+25 expect \"Running plugins: 1\" label equals \"Running plugins: 1\"\n"));
    CHECK(countOf("applied its preset") == 0);   // a plugin that starts again at launch retunes nothing
    keepShot("restart.png");
    CHECK(savedRunStates("after the mark was switched off").at("page_probe_a") == "");   // the switch itself: nothing starts it next time

    std::printf("  [the next start does not run it; two are started again and Stop all stops them]\n");
    CHECK(run("stopall", "1",
              "20 state running == 1\n"
              "+30 expect \"No plugin is running\" label equals \"No plugin is running\"\n"   // switched off: it did not start by itself
              "+5 click \"Turn on and off plugins\"\n"
              "+15 click \"Probe A 144.800\"\n"
              "+25 click \"Probe page C\"\n"
              "+40 expect \"Running plugins: 2\" label equals \"Running plugins: 2\"\n"
              "+3 click \"Running plugins: 2\"\n"                       // the same list as a sheet
              "+5 shot \"running-list.png\"\n"
              "+3 click \"Stop all\"#2\n"                               // the sheet's (the strip's is the first)
              "+30 expect \"No plugin is running\" label equals \"No plugin is running\"\n"));
    keepShot("running-list.png");
    {
        const auto states = savedRunStates("after Stop all");
        CHECK(states.at("page_probe_a") == "stopped");
        CHECK(states.at("page_probe_c") == "stopped");
    }
    std::printf("  [and after one more restart nothing runs]\n");
    CHECK(run("quiet", "1",
              "20 state running == 1\n"
              "+30 expect \"No plugin is running\" label equals \"No plugin is running\"\n"));

    // --- AT THE SMALLEST WINDOW the drag edges allow, the strip pushes nothing off it -------------------------------------------------------
    // (the status bar is the bottom 28 px: its keys are inside the window and below 612, and the strip ends above it)
    {
        cascade::core::AppConfig c;
        std::string err;
        CHECK(cascade::core::ConfigStore::load(g_cfg.string(), c, err));
        c.pluginRun = {{"page_probe_a", "always"}};
        CHECK(cascade::core::ConfigStore::save(g_cfg.string(), c, err));
    }
    setEnv("FOXSDR_SLINT_SIZE", "1024x640");
    std::printf("  [at 1024 x 640 the status bar is still whole]\n");
    CHECK(run("smallest", "1",
              "20 state running == 1\n"
              "+30 expect \"Running plugins: 1\" label equals \"Running plugins: 1\"\n"
              "+2 shot \"smallest.png\"\n"
              "expect \"Report a bug / dislike\" bottom <= \"640\"\n"
              "expect \"Report a bug / dislike\" top >= \"612\"\n"
              "expect \"Stop all\" bottom <= \"612\"\n"
              "expect \"Stop all\" right <= \"1024\"\n"));
    keepShot("smallest.png");

    const int rc = testSummary("test_slint_noretune_run");
    if (rc == 0) {
        fs::remove_all(g_dir, ec);
    } else {
        std::printf("  kept for inspection: %s\n", g_dir.string().c_str());
    }
    return rc;
}
