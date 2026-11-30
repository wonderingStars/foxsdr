/*
 * THE CLASSIC WINDOW AND AN UPDATE SETUP THAT IS ALREADY RUNNING, IN THE REAL APPLICATION. The owner's own update (2026-11-26): the setup opened behind
 * FoxSDR, FoxSDR started again offered the same update, and Download failed over the .exe the setup was using. The rules are pinned in
 * tests/test_update_setup.cpp and the Slint window's in src/slint/tests/test_slint_duties.cpp; this runs cascade itself, with the update service's answer
 * canned (FOXSDR_FAKE_UPDATE_MANIFEST) and told to look at the machine's processes (FOXSDR_LOOK_FOR_UPDATE_SETUP, which a bounded run needs):
 *
 *   free      an update is offered and no setup runs: the banner, and nothing about a setup;
 *   running   the same with a stand-in setup running under a setup's file name, with a window: the banner says the setup is running and has the key
 *             that shows it, the log says it was found, and nothing was downloaded.
 *
 * The stand-in is tests/fixtures/update_setup_fixture.cpp, started with CreateProcess (no prompt is possible). Everything runs on the hidden desktop like
 * every test that starts the application, with its own config, APPDATA, LOCALAPPDATA and diagnostics tree and every address pointed at a closed port.
 *
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>

#if defined(_WIN32)
#include <process.h>
#endif

#include "fixture_process.hpp"
#include "test_check.hpp"

namespace fs = std::filesystem;

#if defined(_WIN32)
namespace {

constexpr int kFrames = 70;
fs::path g_dir;

void setEnv(const char* name, const std::string& value) {
    ::SetEnvironmentVariableA(name, value.empty() ? nullptr : value.c_str());
    _putenv_s(name, value.c_str());
}

std::string run(const std::string& cmd) {
    std::string out;
    FILE* p = _popen(("\"" + cmd + "\"").c_str(), "r");
    char buf[512];
    while (p != nullptr && std::fgets(buf, sizeof(buf), p) != nullptr) { out += buf; }
    if (p != nullptr) { _pclose(p); }
    return out;
}

struct Result {
    bool ok = false;
    std::set<std::string> items;
    std::set<std::string> rects;
    std::string log;
    bool has(const char* item) const { return items.count(item) == 1; }
    bool logs(const char* text) const { return log.find(text) != std::string::npos; }
};

Result once(const std::string& tag) {
    Result out;
    const fs::path cfg = g_dir / (tag + ".json");
    const fs::path census = g_dir / (tag + ".census");
    const fs::path diag = g_dir / (tag + "-diag");
    const fs::path canned = g_dir / (tag + ".manifest.json");
    std::error_code ec;
    fs::create_directories(diag, ec);
    {
        std::ofstream f(cfg, std::ios::binary | std::ios::trunc);
        f << "{ \"telemetryEnabled\": false, \"diagnosticsEnabled\": true, \"updateCheckEnabled\": true, "
          << "\"sourceKind\": \"siggen\", \"uiTheme\": \"today\", \"interfaceScale\": \"100\" }\n";
    }
    {
        std::ofstream f(canned, std::ios::binary | std::ios::trunc);
        f << "{\"ok\":true,\"version\":\"99.0.0\",\"url\":\"https://foxsdr.com/download/foxsdr-setup-99.0.0.exe\","
             "\"sha256\":\"393e5fd91b7b2292611c52af7e9f2db1e2c730d78f1639adefceaf0fb5cca0ea\",\"size\":3274221,\"notes\":[]}";
    }
    setEnv("CASCADE_CONFIG_TEST", cfg.string());
    setEnv("FOXSDR_UI_CENSUS", census.string());
    setEnv("FOXSDR_DIAG_DIR", diag.string());
    setEnv("FOXSDR_FAKE_UPDATE_MANIFEST", canned.string());
    const std::string text = run("\"" + std::string(CASCADE_APP_BINDIR) + "/cascade.exe\" --frames " + std::to_string(kFrames) + " 2>&1");
    if (text.find("rendered " + std::to_string(kFrames) + " frames") == std::string::npos || text.find("ui census written") == std::string::npos) {
        std::printf("  %s: the run did not finish cleanly:\n%s\n", tag.c_str(), text.c_str());
        return out;
    }
    {
        std::ifstream in(census);
        std::string line;
        while (std::getline(in, line)) {
            if (line.rfind("item ", 0) == 0) { out.items.insert(line.substr(5)); }
            if (line.rfind("rect ", 0) == 0) {
                std::istringstream ss(line.substr(5));
                std::string name;
                ss >> name;
                out.rects.insert(name);
            }
        }
    }
    {
        std::ifstream in(diag / "logs" / "foxsdr.log", std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        out.log = ss.str();
    }
    out.ok = !out.log.empty();
    std::printf("    %s: banner=%d setup-running=%d show-key=%d logged=%d\n", tag.c_str(), out.has("update:site-banner") ? 1 : 0,
                out.has("update:setup-running") ? 1 : 0, out.rects.count("update:setup-show") != 0 ? 1 : 0,
                out.logs("the FoxSDR update setup is already running") ? 1 : 0);
    return out;
}

}  // namespace
#endif

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_update_setup_app\n");
#if defined(_WIN32)
    if (argc < 2 || !fs::exists(argv[1])) {
        std::printf("FAIL: pass the path of update_setup_fixture.exe\n");
        return 1;
    }
    g_dir = fs::temp_directory_path() / ("cascade-update-setup-" + std::to_string(_getpid()));
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir / "appdata", ec);
    fs::create_directories(g_dir / "local", ec);
    setEnv("APPDATA", (g_dir / "appdata").string());
    setEnv("LOCALAPPDATA", (g_dir / "local").string());
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL",
                            "FOXSDR_PROBLEM_URL", "FOXSDR_BETA_API_URL", "FOXSDR_TESTER_USAGE_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_PATCH_START", "");
    setEnv("FOXSDR_INPUT_SCRIPT", "");
    setEnv("FOXSDR_WINDOW_SIZE", "1920x1080");
    setEnv("FOXSDR_FAKE_PACKAGE", "none");
    setEnv("FOXSDR_FAKE_STORE_UPDATE", "");
    setEnv("FOXSDR_LOOK_FOR_UPDATE_SETUP", "1");

    // FREE first: nothing is running under a setup's name that this test started. (A real FoxSDR setup open on this machine would show here, and
    // rightly: it could not be seen from the hidden desktop's windows, but it is running.)
    const Result free = once("free");
    CHECK(free.ok);
    CHECK(free.has("update:site-banner"));
    CHECK(!free.has("update:setup-running"));
    CHECK(!free.logs("the FoxSDR update setup is already running"));

    const fs::path setupExe = g_dir / "foxsdr-setup-99.0.0.exe";
    fs::copy_file(argv[1], setupExe, ec);
    CHECK(!ec);
    {
        testfixture::RunningCopy setup;
        CHECK(setup.start(setupExe, 120000, L"Setup - FoxSDR (test stand-in)"));
        const Result running = once("running");
        CHECK(setup.running());
        CHECK(running.ok);
        CHECK(running.has("update:site-banner"));
        CHECK(running.has("update:setup-running"));
        CHECK(running.rects.count("update:setup-show") == 1);
        CHECK(running.logs("the FoxSDR update setup is already running"));
        CHECK(!running.logs("update: downloading"));
    }

    const int rc = testSummary("test_update_setup_app");
    if (rc == 0) { fs::remove_all(g_dir, ec); }
    return rc;
#else
    (void)argc;
    (void)argv;
    SKIP_LINUX("there is no FoxSDR installer on Linux");
    return testSummary("test_update_setup_app");
#endif
}
