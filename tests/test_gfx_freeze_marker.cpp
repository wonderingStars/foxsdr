// test_gfx_freeze_marker.cpp - a FREEZE of the window thread inside a graphics driver is remembered, as a crash inside one is (0.99.119, fix lane H3).
//
// 0.99.118 left graphics-fault.txt (core/relaunch_marker.hpp) from the crash handler only, so a driver that froze the window - field reports with the top
// frame in an Intel OpenGL driver - was met again at the next start. The window's freeze watchdog now leaves the same file. Driven with the real watchdog,
// a real stalled thread and the stand-in driver DLL (ig11icd64.dll, tests/CMakeLists.txt), given on the command line.
//
// THE RULE under test:
//   - a freeze that never ends (the process is killed or dies) leaves the marker;
//   - one freeze that ends takes it away again (a starved PC is not proof against the driver);
//   - a second driver freeze in the same session stays, however it ends;
//   - only the window's watchdog, only a thread whose top frame is in the driver: a WAIT with the driver beneath it is a display stall (a monitor switched off);
//   - written with diagnostics off too, as the crash handler's is.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>

#include "core/diag_report.hpp"
#include "core/hang_watchdog.hpp"
#include "core/relaunch_marker.hpp"

#if defined(_WIN32)
#include <windows.h>
#include <intrin.h>
#endif

namespace fs = std::filesystem;

#if defined(_WIN32)
namespace {

using cascade::core::clearGraphicsFaultMarker;
using cascade::core::decideGraphicsStart;
using cascade::core::DriverIdentity;
using cascade::core::GlChoice;
using cascade::core::GraphicsFaultMarker;
using cascade::core::GraphicsStartDecision;
using cascade::core::GraphicsStartRule;
using cascade::core::HangWatchdog;
using cascade::core::readGraphicsFaultMarker;
using cascade::core::renderGraphicsFaultMarker;
using cascade::core::writeGraphicsFaultMarker;

using Spin = unsigned long (*)(const volatile long*);
using Block = unsigned long (*)(void*, unsigned long);

constexpr unsigned kThresholdMs = 700;

fs::path scratch(const char* tag) {
    const fs::path p = fs::temp_directory_path() / ("foxsdr-gfxfreeze-" + std::to_string(::GetCurrentProcessId()) + "-" + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

template <class Pred>
bool waitFor(Pred pred, unsigned timeoutMs) {
    for (unsigned t = 0; t < timeoutMs; t += 20) {
        if (pred()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return pred();
}

// The window thread comes back and goes on drawing, until the watchdog has seen it: the newest report gets its outcome section then, after the marker
// has been dealt with.
void beatUntilRecovered(HangWatchdog& w) {
    CHECK(waitFor(
        [&] {
            w.heartbeat(false);
            return readFile(fs::path(w.lastReportPath())).find("recovered-after-ms") != std::string::npos;
        },
        20000));
}

// THE CALLING THREAD STALLS inside the stand-in driver until the watchdog's `report`-th report is on disk (the marker is dealt with before the report),
// and `during` receives the marker file as it stood then - what a kill at that moment would leave behind.
void stallInDriver(HangWatchdog& w, Spin spin, unsigned report, const std::string& marker, std::string* during) {
    volatile long release = 0;
    std::thread releaser([&] {
        CHECK(waitFor([&] { return w.reportsWritten() >= report; }, 20000));
        if (during != nullptr) { *during = readFile(marker); }
        release = 1;
    });
    w.heartbeat(false);
    spin(&release);
    releaser.join();
}

// This executable's own busy loop: the same stall, not in a driver.
__declspec(noinline) void stallHere(const std::atomic<bool>& release) {
    while (!release.load(std::memory_order_relaxed)) { _mm_pause(); }
}

void arm(HangWatchdog& w, const std::string& marker, const fs::path& reports) {
    w.setSuppressionForTest(HangWatchdog::SuppressionForTest::NeverSuppress);
    w.setGraphicsFaultMarkerPath(marker);
    w.start(reports.string(), kThresholdMs);
    w.heartbeat(false);
}

void testOneRecoveredFreezeLeavesNoMarker(Spin spin) {
    std::printf("one driver freeze that ends: the marker is there while it lasts and gone after\n");
    const fs::path dir = scratch("one");
    const std::string marker = (dir / "graphics-fault.txt").string();
    HangWatchdog w;
    arm(w, marker, dir);
    std::string during;
    stallInDriver(w, spin, 1, marker, &during);
    const GraphicsFaultMarker m = cascade::core::parseGraphicsFaultMarker(during);
    CHECK(m.present);
    CHECK(m.module == "ig11icd64.dll");
    CHECK(m.count == 1);
    beatUntilRecovered(w);
    CHECK(!fs::exists(marker));
    w.stop();
    CHECK(!fs::exists(marker));
}

void testTheEndSeenOnlyByStop(Spin spin) {
    std::printf("the window comes back and closes before the watchdog looks again: no marker\n");
    const fs::path dir = scratch("stop");
    const std::string marker = (dir / "graphics-fault.txt").string();
    HangWatchdog w;
    arm(w, marker, dir);
    std::string during;
    stallInDriver(w, spin, 1, marker, &during);
    CHECK(!during.empty());
    w.stop();
    CHECK(!fs::exists(marker));
}

void testTheSecondFreezeStays(Spin spin) {
    std::printf("a second driver freeze in the same session stays\n");
    const fs::path dir = scratch("two");
    const std::string marker = (dir / "graphics-fault.txt").string();
    HangWatchdog w;
    arm(w, marker, dir);
    stallInDriver(w, spin, 1, marker, nullptr);
    beatUntilRecovered(w);
    CHECK(!fs::exists(marker));
    stallInDriver(w, spin, 2, marker, nullptr);
    beatUntilRecovered(w);
    GraphicsFaultMarker m = readGraphicsFaultMarker(marker);
    CHECK(m.present);
    CHECK(m.count == 2);
    CHECK(!m.noticeShown);
    // A third one adds ONE: the two before it are already in the file.
    stallInDriver(w, spin, 3, marker, nullptr);
    beatUntilRecovered(w);
    CHECK(readGraphicsFaultMarker(marker).count == 3);
    w.stop();
    CHECK(readGraphicsFaultMarker(marker).count == 3);
}

void testAMarkerAlreadyThereIsPutBack(Spin spin) {
    std::printf("a marker that was already there is put back as it was after one freeze that ends\n");
    const fs::path dir = scratch("before");
    const std::string marker = (dir / "graphics-fault.txt").string();
    GraphicsFaultMarker seed;
    seed.present = true;
    seed.module = "ig9icd64.dll";
    seed.count = 3;
    seed.stamp = 0x1234;
    seed.imageSize = 0x5000;
    seed.noticeShown = true;
    CHECK(writeGraphicsFaultMarker(marker, seed));
    HangWatchdog w;
    arm(w, marker, dir);
    std::string during;
    stallInDriver(w, spin, 1, marker, &during);
    CHECK(cascade::core::parseGraphicsFaultMarker(during).count == 4);
    beatUntilRecovered(w);
    CHECK(readFile(marker) == renderGraphicsFaultMarker(seed));
    w.stop();
}

// Waits for the report of a stall this thread is in, then lets it go: used by the cases that must leave NOTHING.
void expectNoMarkerFromAStallHere(HangWatchdog& w, const std::string& marker) {
    std::atomic<bool> release{false};
    std::thread releaser([&] {
        CHECK(waitFor([&] { return w.reportsWritten() >= 1u; }, 20000));
        CHECK(!fs::exists(marker));
        release = true;
    });
    w.heartbeat(false);
    stallHere(release);
    releaser.join();
}

void testNotADriverNoMarker(Spin spin, Block block) {
    std::printf("the same stall outside a driver: no marker\n");
    {
        const fs::path dir = scratch("own");
        const std::string marker = (dir / "graphics-fault.txt").string();
        HangWatchdog w;
        arm(w, marker, dir);
        expectNoMarkerFromAStallHere(w, marker);
        CHECK(!fs::exists(marker));
        w.stop();
    }
    std::printf("a WAIT with the driver beneath it is a display stall, not a driver freeze: no marker\n");
    {
        const fs::path dir = scratch("wait");
        const std::string marker = (dir / "graphics-fault.txt").string();
        HangWatchdog w;
        arm(w, marker, dir);
        HANDLE ev = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread releaser([&] {
            CHECK(waitFor([&] { return w.reportsWritten() >= 1u; }, 20000));
            CHECK(!fs::exists(marker));
            ::SetEvent(ev);
        });
        w.heartbeat(false);
        block(ev, 30000);
        releaser.join();
        CHECK(readFile(fs::path(w.lastReportPath())).find("kind: stall") != std::string::npos);
        CHECK(!fs::exists(marker));
        w.stop();
        ::CloseHandle(ev);
    }
    std::printf("only the window's watchdog, and only one that was given a marker path\n");
    {
        const fs::path dir = scratch("control");
        const std::string marker = (dir / "graphics-fault.txt").string();
        HangWatchdog w;
        w.setRole(HangWatchdog::Role::Control);
        arm(w, marker, dir);
        std::string during = "x";
        stallInDriver(w, spin, 1, marker, &during);
        CHECK(during.empty());
        w.stop();
        CHECK(!fs::exists(marker));
    }
    {
        const fs::path dir = scratch("nopath");
        HangWatchdog w;
        arm(w, std::string(), dir);
        stallInDriver(w, spin, 1, std::string(), nullptr);
        w.stop();
        CHECK(!fs::exists(dir / "graphics-fault.txt"));
    }
}

// ---- a freeze that never ends: a real process, killed as Task Manager would kill it ---------------------------------------------------

// The child: diagnostics OFF (no report folder), its window thread spins inside the driver for good.
int frozenChild(const char* dll, const char* marker) {
    const HMODULE mod = ::LoadLibraryA(dll);
    if (mod == nullptr) { return 7; }
    const Spin spin = reinterpret_cast<Spin>(reinterpret_cast<void*>(::GetProcAddress(mod, "lateFixtureSpin")));
    if (spin == nullptr) { return 8; }
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        ::ExitProcess(9);   // nobody killed it: never left behind
    }).detach();
    HangWatchdog w;
    arm(w, marker, fs::path());
    volatile long never = 0;
    spin(&never);
    return 0;
}

void testAKilledFreezeIsRemembered(const char* self, const char* dll) {
    std::printf("a driver freeze that never ends, then a kill: the marker, and what the next start does with it\n");
    const fs::path dir = scratch("killed");
    const std::string marker = (dir / "graphics-fault.txt").string();
    std::string cmd = std::string("\"") + self + "\" --frozen \"" + dll + "\" \"" + marker + "\"";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    CHECK(::CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0);
    if (pi.hProcess == nullptr) { return; }
    CHECK(waitFor([&] { return readFile(marker).find("notice: pending\n") != std::string::npos; }, 20000));
    CHECK(::WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT);   // still frozen when it is killed
    ::TerminateProcess(pi.hProcess, 1);
    ::WaitForSingleObject(pi.hProcess, 5000);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);

    const GraphicsFaultMarker m = readGraphicsFaultMarker(marker);
    CHECK(m.present);
    CHECK(m.module == "ig11icd64.dll");
    CHECK(m.count == 1);
    CHECK(m.stamp != 0);
    CHECK(m.imageSize != 0);
    CHECK(!m.noticeShown);
    CHECK(readFile(marker) == renderGraphicsFaultMarker(m));   // the same five lines the crash handler writes, nothing else

    // The next start: software, told once; and the three ways it clears.
    const DriverIdentity unread;
    GraphicsStartDecision d = decideGraphicsStart(m, unread, GlChoice::Unset);
    CHECK(d.rule == GraphicsStartRule::Remembered);
    CHECK(d.software && d.showNotice);
    d = decideGraphicsStart(cascade::core::withNoticeShown(m), unread, GlChoice::Unset);
    CHECK(d.software && !d.showNotice);
    DriverIdentity updated;
    updated.found = true;
    updated.stamp = m.stamp + 1;
    updated.imageSize = m.imageSize;
    CHECK(decideGraphicsStart(m, updated, GlChoice::Unset).clearMarker);
    CHECK(decideGraphicsStart(m, unread, GlChoice::Hardware).clearMarker);
    clearGraphicsFaultMarker(marker);   // deleting the file
    CHECK(!decideGraphicsStart(readGraphicsFaultMarker(marker), unread, GlChoice::Unset).software);
}

// The classic window's watchdog is given the marker's path before it starts (the new window has no freeze watchdog of its own: slint/host_duties.hpp).
// On the source with // comments removed, as tests/test_watchdog_startup_wired.cpp does.
void testTheClassicWindowGivesThePath() {
    std::printf("the classic window gives its watchdog the marker's path, before starting it\n");
#ifdef CASCADE_SOURCE_DIR
    const fs::path src = fs::path(CASCADE_SOURCE_DIR) / "src";
#else
    const fs::path src = fs::current_path() / "src";
#endif
    std::ifstream in(src / "gui" / "app_window.cpp", std::ios::binary);
    std::string code;
    std::string line;
    while (std::getline(in, line)) {
        if (const std::size_t c = line.find("//"); c != std::string::npos) { line.erase(c); }
        code += line;
        code += '\n';
    }
    const std::size_t path = code.find("watchdog_.setGraphicsFaultMarkerPath(");
    const std::size_t start = code.find("watchdog_.start(");
    CHECK(path != std::string::npos);
    CHECK(start != std::string::npos);
    CHECK(path < start);
}

}  // namespace
#endif  // _WIN32

int main(int argc, char** argv) {
    std::printf("test_gfx_freeze_marker\n");
#if defined(_WIN32)
    if (argc == 4 && std::strcmp(argv[1], "--frozen") == 0) { return frozenChild(argv[2], argv[3]); }
    CHECK(argc == 2);   // the stand-in driver DLL's path (tests/CMakeLists.txt)
    if (argc != 2) { return testSummary("test_gfx_freeze_marker"); }

    // The table is taken BEFORE the driver is mapped, as a real session's can be: the watchdog has to name a module that arrived later.
    cascade::core::refreshModuleTable();
    const HMODULE mod = ::LoadLibraryA(argv[1]);
    CHECK(mod != nullptr);
    if (mod == nullptr) { return testSummary("test_gfx_freeze_marker"); }
    const Spin spin = reinterpret_cast<Spin>(reinterpret_cast<void*>(::GetProcAddress(mod, "lateFixtureSpin")));
    const Block block = reinterpret_cast<Block>(reinterpret_cast<void*>(::GetProcAddress(mod, "lateFixtureBlock")));
    CHECK(spin != nullptr && block != nullptr);
    if (spin == nullptr || block == nullptr) { return testSummary("test_gfx_freeze_marker"); }

    testAKilledFreezeIsRemembered(argv[0], argv[1]);
    testOneRecoveredFreezeLeavesNoMarker(spin);
    testTheEndSeenOnlyByStop(spin);
    testTheSecondFreezeStays(spin);
    testAMarkerAlreadyThereIsPutBack(spin);
    testNotADriverNoMarker(spin, block);
    testTheClassicWindowGivesThePath();
#else
    (void)argc;
    (void)argv;
    std::printf("skipped: the graphics-fault marker is Windows only\n");
#endif
    return testSummary("test_gfx_freeze_marker");
}
