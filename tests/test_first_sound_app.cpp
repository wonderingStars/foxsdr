// test_first_sound_app.cpp - FIRST SOUND IN THE OLD WINDOW (cascade.exe; 0.99.119), in the real application: AppWindow::run on the host main.cpp builds, the real
// engine, and a stand-in RTL-SDR that makes real FM (tests/fm_fixture_radio.hpp). Each case runs in a child of this test: one window to a process.
//
//   new    a settings folder with nothing in it: the radio is found (this window searches for none at start-up otherwise), opened, put at 2.048 MS/s, the strongest
//          station tuned and played as WFM, and the line is drawn at the foot of the rail
//   saved  the same with a settings file there: no radio is opened and no line is drawn
//
// The runs ask for it (FOXSDR_FIRST_SOUND=1): a bounded run and a test run do not do it by themselves (tests/test_first_sound.cpp holds that). Nothing is
// audible (FOXSDR_CI_NULL_AUDIO), nothing leaves the computer, and the owner's settings are never named.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/setup_flow.hpp"
#include "fm_fixture_radio.hpp"
#include "gui/app_window.hpp"   // named here so tests/CMakeLists.txt links the window's library (it reads a test's own include lines)
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;

namespace {

std::vector<cascade::source::NativeDeviceInfo> oneRadio() {
    cascade::source::NativeDeviceInfo d;
    d.driver = "rtlsdr";
    d.label = "Mock RTL-SDR (serial 00000001)";
    d.args = "serial=00000001";
    return {d};
}
std::vector<cascade::source::SoapyDeviceInfo> noSoapy() { return {}; }

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void install() {
        cascade::engine::Engine::testHooks_.makeDevice = &fmfixture::makeFm;
        cascade::engine::Engine::testHooks_.nativeScan = &oneRadio;
        cascade::engine::Engine::testHooks_.soapyScan = &noSoapy;
    }
};
}  // namespace cascade::gui

namespace {

constexpr int kFrames = 1500;   // 25 s at the 60 frames a second the run is held to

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

int childMain(const char* configPath) {
    fmfixture::g_air = {{91.3e6, 0.04}, {98.8e6, 0.20}, {104.9e6, 0.08}};
    cascade::gui::AppWindowTestAccess::install();
    int rc = 0;
    {
        th::TestWindow app(configPath, false, kFrames);
        rc = th::run(app);
    }
    std::printf("fixture-opens %d\n", fmfixture::g_opens.load());
    return rc;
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

struct Result {
    bool finished = false;
    int opens = -1;
    bool line = false;
    cascade::core::AppConfig saved;
};

Result once(const std::string& self, const fs::path& dir, bool withSettings) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path cfg = dir / "config.json";
    const fs::path census = dir / "census.txt";
    if (withSettings) {
        std::string err;
        CHECK(cascade::core::ConfigStore::writeFile(cfg.string(), cascade::core::ConfigStore::serialize(cascade::core::AppConfig{}), err));
    }
    setEnv("FOXSDR_UI_CENSUS", census.string());
    const std::string out = run("\"" + self + "\" --child \"" + cfg.string() + "\" 2>&1");
    Result r;
    r.finished = out.find("rendered " + std::to_string(kFrames) + " frames") != std::string::npos;
    const std::size_t at = out.find("fixture-opens ");
    if (at != std::string::npos) { r.opens = std::atoi(out.c_str() + at + 14); }
    std::ifstream in(census);
    for (std::string l; std::getline(in, l);) { r.line = r.line || l.rfind("item firstsound:line", 0) == 0; }
    std::string err;
    CHECK(cascade::core::ConfigStore::load(cfg.string(), r.saved, err));
    if (!r.finished || r.opens < 0) { std::printf("  the run did not finish cleanly:\n%s\n", out.c_str()); }
    return r;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--child") == 0) { return childMain(argv[2]); }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#if defined(_WIN32)
    const int pid = _getpid();
    char selfBuf[MAX_PATH * 2] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, selfBuf, static_cast<DWORD>(sizeof(selfBuf)));
    const std::string self = (n > 0 && n < sizeof(selfBuf)) ? std::string(selfBuf, n) : std::string(argv[0]);
#else
    const int pid = static_cast<int>(getpid());
    const std::string self = argv[0];
#endif
    const fs::path scratch = fs::temp_directory_path() / ("cascade-first-sound-" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    for (const char* v : {"APPDATA", "LOCALAPPDATA", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME"}) { setEnv(v, scratch.string()); }
    for (const char* url : {"FOXSDR_TELEMETRY_URL", "FOXSDR_CRASH_URL", "FOXSDR_UPDATE_URL", "FOXSDR_REPORTS_URL", "FOXSDR_FEATURE_URL", "FOXSDR_PROBLEM_URL"}) {
        setEnv(url, "http://127.0.0.1:9/");
    }
    setEnv("FOXSDR_NO_OUTSIDE_REPORTS", "1");
    setEnv("FOXSDR_CI_NULL_AUDIO", "1");   // nothing audible, run by hand too
    setEnv("FOXSDR_SINGLE_VIEWPORT", "1");
    setEnv("FOXSDR_FRAME_CAP_HZ", "60");
    setEnv("FOXSDR_FIRST_SOUND", "1");

    std::printf("new: an empty settings folder\n");
    const Result fresh = once(self, scratch / "new", false);
    std::printf("  opens %d, line drawn %d, saved: source %s, mode %s, %.3f MS/s, tuned %.4f MHz\n", fresh.opens, fresh.line ? 1 : 0, fresh.saved.sourceKind.c_str(),
                fresh.saved.mode.c_str(), fresh.saved.sampleRateHz / 1e6, (fresh.saved.centerHz + fresh.saved.vfoOffsetHz) / 1e6);
    CHECK(fresh.finished);
    CHECK(fresh.opens == 1);
    CHECK(fresh.line);
    CHECK(fresh.saved.sourceKind != "siggen");
    CHECK(fresh.saved.mode == "WFM");
    CHECK(std::fabs(fresh.saved.sampleRateHz - 2048000.0) < 1.0);
    CHECK(std::fabs(fresh.saved.centerHz + fresh.saved.vfoOffsetHz - 98.8e6) < 2000.0);

    std::printf("saved: a settings file is there\n");
    const Result old = once(self, scratch / "saved", true);
    std::printf("  opens %d, line drawn %d, saved source %s\n", old.opens, old.line ? 1 : 0, old.saved.sourceKind.c_str());
    CHECK(old.finished);
    CHECK(old.opens == 0);
    CHECK(!old.line);
    CHECK(old.saved.sourceKind == "siggen");

    // A NEW PERSON WHO PICKED CLASSIC IN THE SETUP (0.99.122): the choice brings this window from the next start, when there is a settings file and the profile
    // is no longer "new" - the search is still owed to them, and its answer is written here too.
    namespace cs = cascade::core::setup;
    std::printf("owed: a settings file is there and the search is still owed (no radio left selected)\n");
    fs::create_directories(scratch / "owed", ec);
    CHECK(cs::markNewProfile(scratch / "owed"));
    const Result owed = once(self, scratch / "owed", true);
    std::printf("  opens %d, line drawn %d, owed after %d\n", owed.opens, owed.line ? 1 : 0, cs::firstSoundOwed(scratch / "owed") ? 1 : 0);
    CHECK(owed.finished);
    CHECK(owed.opens == 1);
    CHECK(owed.line);
    CHECK(std::fabs(owed.saved.centerHz + owed.saved.vfoOffsetHz - 98.8e6) < 2000.0);
    CHECK(!cs::firstSoundOwed(scratch / "owed"));
    const Result again = once(self, scratch / "owed", false);
    std::printf("  and the start after: line drawn %d\n", again.line ? 1 : 0);
    CHECK(again.finished);
    CHECK(!again.line);

    std::printf("left: the setup left a radio selected\n");
    fs::create_directories(scratch / "left", ec);
    fs::copy_file(scratch / "new" / "config.json", scratch / "left" / "config.json", ec);
    CHECK(cs::markNewProfile(scratch / "left"));
    const Result left = once(self, scratch / "left", false);
    std::printf("  opens %d, line drawn %d, owed after %d\n", left.opens, left.line ? 1 : 0, cs::firstSoundOwed(scratch / "left") ? 1 : 0);
    CHECK(left.finished);
    CHECK(left.opens == 1);   // the remembered radio, opened once by the program: the search takes it and opens no other
    CHECK(left.line);
    CHECK(!cs::firstSoundOwed(scratch / "left"));

    fs::remove_all(scratch, ec);
    return testSummary("test_first_sound_app");
}
