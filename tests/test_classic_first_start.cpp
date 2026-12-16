// test_classic_first_start.cpp - WHAT THE CLASSIC WINDOW (cascade.exe) SHOWS A PERSON'S FIRST START (0.99.121, lane LG1; gui/classic_first_start.hpp).
//
// Lane FR1 (10 Dec) found that a new profile in the Classic window opens on the PATCH page, with a starter Radio node reading "Signal generator 0.000000 MHz" and, in red, "This patch
// cannot run." / "Nothing selected." while first sound is already playing a station. Proved here:
//
//   pure     opensOnPatchPage (a new profile never; an existing one as it was saved), patchHasNothingBuilt (the starter patch yes; a built patch no), and the hand-over to the first-time setup
//            both ways (setup not done: the setup program runs and the window opens after it; done: nothing runs; a bounded run never; the new program started and showing the setup: this
//            window ends instead of opening; the real answers map by name; the program no longer names a stand-in)
//   app      the real application (AppWindow::run on the host main.cpp builds, the real engine, a stand-in RTL-SDR making real FM): each case runs in a child of this test
//              new     an empty settings folder: first sound plays, the window is on the RECEIVER view (never the patch view), and the settings it saves say receiver
//              again   the same folder started a second time: the receiver view still (it is an existing profile now, and it was left on the receiver)
//              saved   a settings file saying nothing about the view (patch, the long-standing default): the PATCH view, and its information pane carries the grey sentence about an
//                      empty patch and NOT the red "cannot run"
//              recv    a settings file saying receiver: the receiver view
//
// Nothing is audible (FOXSDR_CI_NULL_AUDIO), nothing leaves the computer, the owner's settings are never named, and no radio is opened but the stand-in.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#if defined(_WIN32)
#include <process.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "core/config.hpp"
#include "core/patch_graph.hpp"
#include "fm_fixture_radio.hpp"
#include "gui/app_window.hpp"   // named here so tests/CMakeLists.txt links the window's library (it reads a test's own include lines)
#include "gui/classic_first_start.hpp"
#include "test_check.hpp"
#include "test_host.hpp"

namespace fs = std::filesystem;
namespace fsx = cascade::gui::firststart;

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

constexpr int kFrames = 900;   // 15 s at the 60 frames a second the run is held to: first sound is a matter of seconds

// ---------------------------------------------------------------- the pure parts

void pureParts() {
    std::printf("pure: the page a profile opens on\n");
    CHECK(!fsx::opensOnPatchPage(true, true));     // a new profile, whatever the default says
    CHECK(!fsx::opensOnPatchPage(true, false));
    CHECK(fsx::opensOnPatchPage(false, true));     // an existing profile opens where it was left
    CHECK(!fsx::opensOnPatchPage(false, false));

    std::printf("pure: an empty patch\n");
    using cascade::core::patch::Graph;
    using cascade::core::patch::NodeKind;
    Graph g;
    CHECK(fsx::patchHasNothingBuilt(g));                                  // nothing at all
    CHECK(fsx::saysPatchIsEmpty(g));                                      // ...and the words may say so
    const auto radio = g.addNode(NodeKind::Radio, "Radio");
    CHECK(fsx::patchHasNothingBuilt(g));                                  // the starter patch: one radio, nothing wired
    CHECK(!fsx::saysPatchIsEmpty(g));                                     // a node is on the canvas: "empty" would contradict it
    g.addNode(NodeKind::Radio, "Second radio");
    CHECK(fsx::patchHasNothingBuilt(g));                                  // radios only
    const auto chan = g.addNode(NodeKind::Channel, "Channel");
    CHECK(!fsx::patchHasNothingBuilt(g));                                 // a part that is not a radio: somebody is building
    g.removeNode(chan);
    CHECK(fsx::patchHasNothingBuilt(g));
    const auto ch2 = g.addNode(NodeKind::Channel, "Channel");
    const auto wired = g.connect(radio, 0, ch2, 0);
    CHECK(wired == cascade::core::patch::Connect::Ok);
    CHECK(!g.wires().empty());
    CHECK(!fsx::patchHasNothingBuilt(g));                                 // a wire: a patch that can be judged

    std::printf("pure: the hand-over to the first-time setup\n");
    int asked = 0;
    int ran = 0;
    fsx::SetupRun result = fsx::SetupRun::Finished;
    bool done = false;
    fsx::SetupHooks hooks;
    hooks.setupDone = [&] { ++asked; return done; };
    hooks.runSetup = [&] { ++ran; return result; };

    done = false;   // setup not done: the program runs, is waited for, and the window opens after it
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks) == fsx::HandOver::SetupRan);
    CHECK(asked == 1 && ran == 1);
    result = fsx::SetupRun::Unavailable;   // ...and when it cannot be started the window still opens
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks) == fsx::HandOver::SetupMissing);
    CHECK(ran == 2);
    done = true;    // setup done: nothing runs
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks) == fsx::HandOver::NotNeeded);
    CHECK(ran == 2);
    done = false;   // a bounded or test run never starts another program, and does not even ask
    asked = 0;
    CHECK(fsx::handOverToSetupIfNeeded(true, hooks) == fsx::HandOver::NotNeeded);
    CHECK(asked == 0 && ran == 2);
    fsx::SetupHooks none;   // hooks that were never filled in: the window opens
    CHECK(fsx::handOverToSetupIfNeeded(false, none) == fsx::HandOver::NotNeeded);
    fsx::SetupHooks noRunner;
    noRunner.setupDone = [] { return false; };
    CHECK(fsx::handOverToSetupIfNeeded(false, noRunner) == fsx::HandOver::SetupMissing);
    // THE NEW PROGRAM WAS STARTED AND IS SHOWING THE SETUP (0.99.121 join: the real run-setup does not wait, so success is HandedOver): this window must END, not open (two programs would
    // fight for the settings lock). main() returns on SetupHandedOver.
    done = false;
    result = fsx::SetupRun::HandedOver;
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks) == fsx::HandOver::SetupHandedOver);
    CHECK(ran == 3);
    result = fsx::SetupRun::Finished;
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks) == fsx::HandOver::SetupRan);   // LG1's two shapes still mean what they meant
    // A window the new one handed back to never asks again in the same run (0.99.122): a marker that could not be written cannot send the two back and forth
    CHECK(fsx::handOverToSetupIfNeeded(false, hooks, true) == fsx::HandOver::NotNeeded);

    // THE REAL ANSWERS (no stand-ins any more): the core's three words map to this header's by name, nothing is invented.
    CHECK(fsx::fromCore(cascade::core::setup::SetupRun::Unavailable) == fsx::SetupRun::Unavailable);
    CHECK(fsx::fromCore(cascade::core::setup::SetupRun::Finished) == fsx::SetupRun::Finished);
    CHECK(fsx::fromCore(cascade::core::setup::SetupRun::HandedOver) == fsx::SetupRun::HandedOver);
    {
        const fsx::SetupHooks real = fsx::classicSetupHooks();
        CHECK(static_cast<bool>(real.setupDone) && static_cast<bool>(real.runSetup));
        // a bounded run asks and starts nothing, whatever the real answers are
        CHECK(fsx::handOverToSetupIfNeeded(true, real) == fsx::HandOver::NotNeeded);
    }

    // THE WIRING IN cascade.exe's main(), read as text (a product start is not made here): the hand-over is asked with the bounded-run flag, and BEFORE the engine restores the
    // profile - the restore writes the settings the setup model reads, so a call after it would see a profile that is no longer new.
    std::ifstream in(fs::path(CASCADE_SOURCE_DIR) / "src" / "main.cpp", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::size_t ask = text.find("handOverToSetupIfNeeded(boot.frames >= 0");
    CHECK(text.find("classicSetupHooks(") != std::string::npos && text.find("}), boot.handover.present);") != std::string::npos);
    const std::size_t restore = text.find("service.restore()");
    CHECK(ask != std::string::npos);
    CHECK(restore != std::string::npos);
    CHECK(ask < restore);
    // THE STAND-INS ARE GONE FROM THE PROGRAM (0.99.121 join), and a hand-over that went well ends this process before the engine, the lock or the window exist.
    CHECK(text.find("standInSetupHooks") == std::string::npos);
    CHECK(text.find("classicSetupHooks(") != std::string::npos);
    const std::size_t handed = text.find("HandOver::SetupHandedOver");
    CHECK(handed != std::string::npos);
    CHECK(handed < restore);
    const std::size_t retAfter = text.find("return 0;", handed);
    CHECK(retAfter != std::string::npos && retAfter < restore);
}

// ---------------------------------------------------------------- the application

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
    bool receiverView = false;
    bool patchView = false;
    bool emptyHelp = false;      // the grey help of a patch with nothing built
    bool cannotRun = false;      // the red "This patch cannot run."
    bool firstSoundLine = false;
    cascade::core::AppConfig saved;
};

enum class Seed { Nothing, Keep, Default, Receiver };   // Nothing: an empty folder is wanted; Keep: whatever the folder holds is left alone

Result once(const std::string& self, const fs::path& dir, Seed seed) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path cfg = dir / "config.json";
    const fs::path census = dir / "census.txt";
    if (seed == Seed::Nothing) { fs::remove(cfg, ec); }
    if (seed == Seed::Default || seed == Seed::Receiver) {
        cascade::core::AppConfig c;
        if (seed == Seed::Receiver) { c.mainView = "receiver"; }
        std::string err;
        CHECK(cascade::core::ConfigStore::writeFile(cfg.string(), cascade::core::ConfigStore::serialize(c), err));
    }
    fs::remove(census, ec);
    setEnv("FOXSDR_UI_CENSUS", census.string());
    const std::string out = run("\"" + self + "\" --child \"" + cfg.string() + "\" 2>&1");
    Result r;
    r.finished = out.find("rendered " + std::to_string(kFrames) + " frames") != std::string::npos;
    std::ifstream in(census);
    for (std::string l; std::getline(in, l);) {
        r.receiverView = r.receiverView || l.rfind("item view:receiver", 0) == 0;
        r.patchView = r.patchView || l.rfind("item view:patch", 0) == 0;
        r.emptyHelp = r.emptyHelp || l.rfind("item patch:empty-help", 0) == 0;
        r.cannotRun = r.cannotRun || l.rfind("item patch:cannot-run", 0) == 0;
        r.firstSoundLine = r.firstSoundLine || l.rfind("item firstsound:line", 0) == 0;
    }
    std::string err;
    CHECK(cascade::core::ConfigStore::load(cfg.string(), r.saved, err));
    if (!r.finished) { std::printf("  the run did not finish cleanly:\n%s\n", out.c_str()); }
    return r;
}

void show(const char* what, const Result& r) {
    std::printf("  %s: receiver view %d, patch view %d, empty-patch help %d, red cannot-run %d, first sound line %d, saved view %s, source %s\n", what, r.receiverView ? 1 : 0,
                r.patchView ? 1 : 0, r.emptyHelp ? 1 : 0, r.cannotRun ? 1 : 0, r.firstSoundLine ? 1 : 0, r.saved.mainView.c_str(), r.saved.sourceKind.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--child") == 0) { return childMain(argv[2]); }
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    pureParts();
#if defined(_WIN32)
    const int pid = _getpid();
    char selfBuf[MAX_PATH * 2] = {};
    const DWORD n = ::GetModuleFileNameA(nullptr, selfBuf, static_cast<DWORD>(sizeof(selfBuf)));
    const std::string self = (n > 0 && n < sizeof(selfBuf)) ? std::string(selfBuf, n) : std::string(argv[0]);
#else
    const int pid = static_cast<int>(getpid());
    const std::string self = argv[0];
#endif
    const fs::path scratch = fs::temp_directory_path() / ("cascade-classic-first-start-" + std::to_string(pid));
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

    std::printf("app new: an empty settings folder, first sound on\n");
    const Result fresh = once(self, scratch / "new", Seed::Nothing);
    show("new", fresh);
    CHECK(fresh.finished);
    CHECK(fresh.firstSoundLine);                    // the same run that chose the radio...
    CHECK(fresh.saved.sourceKind != "siggen");
    CHECK(fresh.receiverView);                      // ...is on the receiver, with the spectrum and the waterfall
    CHECK(!fresh.patchView);                        // ...and never showed the patch page
    CHECK(fresh.saved.mainView == "receiver");      // ...and the next start opens there too

    std::printf("app again: the same folder, started a second time\n");
    const Result again = once(self, scratch / "new", Seed::Keep);
    show("again", again);
    CHECK(again.finished);
    CHECK(again.receiverView);
    CHECK(!again.patchView);

    std::printf("app saved: a settings file that says nothing about the view\n");
    const Result old = once(self, scratch / "saved", Seed::Default);
    show("saved", old);
    CHECK(old.finished);
    CHECK(old.patchView);
    CHECK(!old.receiverView);
    CHECK(old.emptyHelp);
    CHECK(!old.cannotRun);

    std::printf("app recv: a settings file that says receiver\n");
    const Result recv = once(self, scratch / "recv", Seed::Receiver);
    show("recv", recv);
    CHECK(recv.finished);
    CHECK(recv.receiverView);
    CHECK(!recv.patchView);

    fs::remove_all(scratch, ec);
    return testSummary("test_classic_first_start");
}
