// core/update_setup: finding FoxSDR's own update setup while it is still running, finding its window, and the rules both windows follow about it.
//
// THE REPORT (the owner's own update, 2026-11-26). The setup opened behind FoxSDR; FoxSDR, started again, offered the same update; Download then
// failed over the .exe the setup was using.
//
// The process and window questions are asked of REAL processes: tests/fixtures/update_setup_fixture.cpp copied to a setup's file names and started
// with CreateProcess (which never shows a prompt), on the hidden desktop like every test here. Nothing is installed, nothing is elevated.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/update_setup.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "core/package_identity.hpp"
#include "fixture_process.hpp"
#include "test_check.hpp"

#ifdef _WIN32
#include <process.h>
#define TEST_GETPID _getpid
#else
#include <unistd.h>
#define TEST_GETPID getpid
#endif

namespace core = cascade::core;
namespace fs = std::filesystem;

namespace {

void testWhichNamesAreASetup() {
    CHECK(core::isUpdateSetupImageName("foxsdr-setup-0.99.117.exe"));
    CHECK(core::isUpdateSetupImageName("foxsdr-setup-0.99.117.tmp"));   // the process that shows the wizard
    CHECK(core::isUpdateSetupImageName("FoxSDR-Setup-0.99.117.EXE"));
    CHECK(core::isUpdateSetupImageName("foxsdr-setup-0.57.0-nightly.20260819.b97092e.exe"));
    CHECK(!core::isUpdateSetupImageName(""));
    CHECK(!core::isUpdateSetupImageName("foxsdr-setup-.exe"));
    CHECK(!core::isUpdateSetupImageName("foxsdr-setup-0.99.117"));
    CHECK(!core::isUpdateSetupImageName("foxsdr-setup-0.99.117.msi"));
    CHECK(!core::isUpdateSetupImageName("foxsdr-setup-notes.exe"));
    CHECK(!core::isUpdateSetupImageName("foxsdr-setup-0.99.117.exe.bak"));
    CHECK(!core::isUpdateSetupImageName("foxsdr.exe"));
    CHECK(!core::isUpdateSetupImageName("foxsdr-slint.exe"));
    CHECK(!core::isUpdateSetupImageName("setup.exe"));
    CHECK(!core::isUpdateSetupImageName("my-foxsdr-setup-0.99.117.exe"));
}

void testThePureList() {
    const std::vector<core::ProcessEntry> list = {{4, "System"},
                                                  {100, "foxsdr-setup-0.99.117.exe"},
                                                  {101, "foxsdr-setup-0.99.117.tmp"},
                                                  {102, "foxsdr-slint.exe"},
                                                  {103, "foxsdr-setup-0.99.116.exe"}};
    CHECK((core::updateSetupAmong(list, 102) == std::vector<unsigned long>{100, 101, 103}));
    // Never this process, whatever it is called.
    CHECK((core::updateSetupAmong(list, 100) == std::vector<unsigned long>{101, 103}));
    CHECK(core::updateSetupAmong({}, 1).empty());
}

// The rules both windows follow, with the two lists supplied by the test.
void testTheWatch() {
    std::vector<unsigned long> running;
    int shown = 0;
    int looked = 0;
    bool showWorks = true;
    core::UpdateSetupWatch watch(
        [&] {
            ++looked;
            return running;
        },
        [&](const std::vector<unsigned long>& pids) {
            ++shown;
            CHECK(pids == running);
            return showWorks;
        });

    // Nothing running: nothing claimed, nothing brought forward.
    CHECK(!watch.claim(10));
    CHECK(!watch.active());
    CHECK(shown == 0);
    CHECK(!watch.poll(100));
    CHECK(looked == 1);                    // an inactive watch does not look

    running = {55};
    CHECK(watch.claim(100));
    CHECK(watch.active());
    CHECK(!watch.showFailed());
    CHECK(shown == 1);

    // Looking again is paced, and brings nothing forward by itself.
    CHECK(!watch.poll(100));
    CHECK(!watch.poll(101));
    CHECK(looked == 2);
    CHECK(!watch.poll(100 + core::kUpdateSetupLookAgainSeconds));
    CHECK(looked == 3);
    CHECK(watch.active());
    CHECK(shown == 1);

    // A window that cannot be brought forward is said.
    showWorks = false;
    CHECK(watch.claim(200));
    CHECK(watch.showFailed());

    // Gone: said once.
    running.clear();
    CHECK(watch.poll(300));
    CHECK(!watch.active());
    CHECK(!watch.showFailed());
    CHECK(!watch.poll(400));
}

#ifdef _WIN32

bool has(const std::vector<unsigned long>& pids, unsigned long pid) { return std::find(pids.begin(), pids.end(), pid) != pids.end(); }

// Waits, bounded, for `answer` to become true.
template <typename F>
bool eventually(F answer) {
    for (int i = 0; i < 500; ++i) {
        if (answer()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

void testRealProcessesAndWindows(const fs::path& fixture) {
    const fs::path dir = fs::temp_directory_path() / ("foxsdr-update-setup-" + std::to_string(TEST_GETPID()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path exe = dir / "foxsdr-setup-9.9.9.exe";
    const fs::path tmp = dir / "foxsdr-setup-9.9.9.tmp";
    const fs::path other = dir / "foxsdr-setup-notes.exe";
    fs::copy_file(fixture, exe);
    fs::copy_file(fixture, tmp);
    fs::copy_file(fixture, other);
    {
        testfixture::RunningCopy loader;
        testfixture::RunningCopy wizard;
        testfixture::RunningCopy bystander;
        CHECK(loader.start(exe, 60000));
        CHECK(wizard.start(tmp, 60000, L"Setup - FoxSDR (test stand-in)"));
        CHECK(bystander.start(other, 60000, L"Not a setup"));

        const std::vector<unsigned long> found = core::runningUpdateSetups();
        CHECK(has(found, loader.pid()));
        CHECK(has(found, wizard.pid()));
        CHECK(!has(found, bystander.pid()));
        CHECK(!has(found, ::GetCurrentProcessId()));

        // The window is the wizard's, found among both processes of the setup.
        const std::vector<unsigned long> ours = {loader.pid(), wizard.pid()};
        CHECK(eventually([&] { return core::updateSetupWindow(ours) != nullptr; }));
        DWORD owner = 0;
        ::GetWindowThreadProcessId(static_cast<HWND>(core::updateSetupWindow(ours)), &owner);
        CHECK(owner == wizard.pid());
        // A process with no window has none to find, and bringing it forward says so.
        CHECK(core::updateSetupWindow({loader.pid()}) == nullptr);
        CHECK(!core::bringUpdateSetupForward({loader.pid()}));
        CHECK(core::updateSetupWindow({}) == nullptr);
        CHECK(!core::bringUpdateSetupForward({}));

        // A minimised setup is still found (and asked to restore).
        const HWND w = static_cast<HWND>(core::updateSetupWindow(ours));
        ::ShowWindowAsync(w, SW_MINIMIZE);
        CHECK(eventually([&] { return ::IsIconic(w) != FALSE; }));
        CHECK(core::updateSetupWindow(ours) == w);
        (void)core::bringUpdateSetupForward(ours);   // (whether Windows grants the foreground is Windows' to say, and a hidden desktop has none)
        CHECK(eventually([&] { return ::IsIconic(w) == FALSE; }));

        // WHAT THE WINDOWS CALL. This is a test run (the package seams are open), so it does not look unless it is told to.
        ::SetEnvironmentVariableA("FOXSDR_LOOK_FOR_UPDATE_SETUP", nullptr);
        (void)_putenv_s("FOXSDR_LOOK_FOR_UPDATE_SETUP", "");
        CHECK(core::runningUpdateSetupsForWindow().empty());
        (void)_putenv_s("FOXSDR_LOOK_FOR_UPDATE_SETUP", "1");
        CHECK(has(core::runningUpdateSetupsForWindow(), wizard.pid()));
        (void)_putenv_s("FOXSDR_LOOK_FOR_UPDATE_SETUP", "");

        // A PRODUCT RUN ALWAYS LOOKS. (One way: nothing below this line needs a test run.)
        core::lockFakePackageSeams();
        CHECK(has(core::runningUpdateSetupsForWindow(), wizard.pid()));

        loader.stop();
        wizard.stop();
        const std::vector<unsigned long> after = core::runningUpdateSetups();
        CHECK(!has(after, loader.pid()));
        CHECK(!has(after, wizard.pid()));
    }
    fs::remove_all(dir, ec);
}

#endif  // _WIN32

}  // namespace

int main(int argc, char** argv) {
    testWhichNamesAreASetup();
    testThePureList();
    testTheWatch();
#ifdef _WIN32
    if (argc < 2 || !fs::exists(argv[1])) {
        std::printf("FAIL: pass the path of update_setup_fixture.exe\n");
        return 1;
    }
    testRealProcessesAndWindows(argv[1]);
#else
    (void)argc;
    (void)argv;
    CHECK(core::runningUpdateSetups().empty());
    SKIP_LINUX("there is no FoxSDR installer on Linux, so no running setup to find");
#endif
    return testSummary("test_update_setup");
}
