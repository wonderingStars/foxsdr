// THE FREEZE REPORT'S STACK MUST BE THE STACK THE THREAD HAD WHEN ITS REGISTERS WERE READ (lane E6, CF2, report B560FFA20BB40B16).
//
// THE FIELD CASE. A 0.99.117 control-thread freeze report with an RX888 open came back with a stalled stack of one real frame (ntdll's
// NtWaitForMultipleObjects) followed by 0x414E848000000000, 0x415E848000000000, 0x416E848000000000, 0x417E848000000000: not addresses but the doubles 4e6, 8e6, 16e6
// and 32e6 - the RX888's sample rates 2 to 32 MS/s, rates[1..4] of the PublishedState the control pass puts on its own stack, with rates[5] == 0 ending the walk. The
// writer reads the thread's registers while it is suspended, lets it go, and unwinds AFTERWARDS from the live stack; a thread that wakes in between has reused that
// memory, and the report is built out of whatever it put there.
//
// WHAT IS STAGED HERE. A thread beats the watchdog once, then waits in WaitForMultipleObjects under two functions of its own (one of them with a frame pointer: an
// _alloca). The watchdog's test hook runs between "registers read" and "stack unwound": it lets the thread go and waits until the thread has returned and written the
// field's pattern over the whole region it was waiting in. The report's first stack must still name both functions, and no frame of it may be a bare address.
//
// ALSO HELD HERE: the report says whether the thread had beaten again before its registers were read (a stall that was already over when the capture came is the case
// a stack alone cannot tell from a thread still stuck), and a stack deeper than the copy ends the walk instead of reading past it.
//
// Windows x64 only: Linux walks each stack on its own thread, inside the signal handler, so it cannot move under the walk.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>

#include "test_check.hpp"

#if defined(_WIN32) && defined(_M_X64)

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <malloc.h>
#include <string>
#include <thread>
#include <vector>

#include <windows.h>

#include "core/crash_upload.hpp"
#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/frame_timing.hpp"
#include "core/hang_watchdog.hpp"
#include "core/stall_context.hpp"

namespace fs = std::filesystem;
using namespace cascade::core;

// The staged functions are external and never inlined, so each keeps its own frame and its own unwind record.
namespace hangstack {

volatile std::uint64_t g_sink = 0;

struct Stage {
    HANDLE go = nullptr;         // set: the waiting thread is let out of its wait
    HANDLE clobbered = nullptr;  // set by the thread once it has written over the region it waited in
    HANDLE release = nullptr;    // set: the thread may end
    HANDLE parked = nullptr;     // set just before the thread waits
    HANDLE beatNow = nullptr;    // set: the thread beats the watchdog (while still being staged as stalled)
    HANDLE beaten = nullptr;
    HangWatchdog* watchdog = nullptr;
    Stage() {
        for (HANDLE* h : {&go, &clobbered, &release, &parked, &beatNow, &beaten}) { *h = ::CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    }
    ~Stage() {
        for (HANDLE h : {go, clobbered, release, parked, beatNow, beaten}) { ::CloseHandle(h); }
    }
};

__declspec(noinline) void parkOnTwoEvents(Stage& s) {
    ::SetEvent(s.parked);
    for (;;) {
        HANDLE two[2] = {s.go, s.beatNow};
        const DWORD r = ::WaitForMultipleObjects(2, two, FALSE, INFINITE);
        if (r != WAIT_OBJECT_0 + 1) { break; }
        ::ResetEvent(s.beatNow);
        s.watchdog->heartbeat();
        ::SetEvent(s.beaten);
    }
    g_sink = g_sink + 1;  // (no tail call out of the wait)
}

// A FRAME WITH A FRAME POINTER: _alloca makes the compiler address this frame through a register, which the unwinder must read as an address in the COPY.
__declspec(noinline) void allocaThenPark(Stage& s, std::size_t bytes) {
    volatile char* p = static_cast<volatile char*>(_alloca(bytes));
    for (std::size_t i = 0; i < bytes; i += 64) { p[i] = static_cast<char>(i); }
    parkOnTwoEvents(s);
    g_sink = g_sink + static_cast<std::uint64_t>(p[0]);
}

// THE FIELD'S PATTERN: the RX888's five rates and the zeros after them, as they sit in PublishedState::rates.
__declspec(noinline) void writeRatesOverTheStack(Stage& s) {
    volatile double rates[8192];
    static const double kField[8] = {2.0e6, 4.0e6, 8.0e6, 16.0e6, 32.0e6, 0.0, 0.0, 0.0};
    for (std::size_t i = 0; i < 8192; ++i) { rates[i] = kField[i % 8]; }
    // ...and, as the field's thread had, gone on to a LATER step before the report's header is written.
    cascade::core::stall::setPassPhase(cascade::core::stall::PassPhase::Workers);
    const cascade::core::FrameScopeGuard later(cascade::core::FrameScope::Recorder);
    ::SetEvent(s.clobbered);
    ::WaitForSingleObject(s.release, INFINITE);
    g_sink = g_sink + static_cast<std::uint64_t>(rates[1]);
}

__declspec(noinline) void stalledOuter(Stage& s, std::size_t allocaBytes) {
    // 4 KiB of this frame's own, so that everything BELOW it lies well under the frame the pattern is later written from.
    volatile char spacer[4096];
    for (std::size_t i = 0; i < sizeof(spacer); i += 64) { spacer[i] = static_cast<char>(i); }
    allocaThenPark(s, allocaBytes);
    g_sink = g_sink + static_cast<std::uint64_t>(spacer[128]);
}

// ...and the pattern is written by a call made from ONE LEVEL UP, after stalledOuter has returned: its array covers every frame the thread was waiting in, return
// addresses, saved registers and frame pointer included. (Called from stalledOuter itself, the second call's own return address and saved registers landed in the very
// slots the first had used, and an unwind of the LIVE stack still read plausible values there: the register rebasing below it went untested.)
__declspec(noinline) void stalledThenOverwrite(Stage& s, std::size_t allocaBytes) {
    stalledOuter(s, allocaBytes);
    writeRatesOverTheStack(s);
    g_sink = g_sink + 1;
}

// A STACK DEEPER THAN THE COPY: each level holds 8 KiB; `levels` of them, then the wait.
__declspec(noinline) void deepThenPark(Stage& s, int levels) {
    volatile char block[8192];
    for (std::size_t i = 0; i < sizeof(block); i += 128) { block[i] = static_cast<char>(levels); }
    if (levels > 0) {
        deepThenPark(s, levels - 1);
    } else {
        parkOnTwoEvents(s);
    }
    g_sink = g_sink + static_cast<std::uint64_t>(block[64]);
}

}  // namespace hangstack

namespace {

fs::path scratchDir(const std::string& tag) {
    const char* tmp = std::getenv("TEMP");
    const fs::path base = (tmp != nullptr && *tmp != '\0') ? fs::path(tmp) : fs::path(".");
    return base / (std::string("cascade-hangstack-") + tag + "-" + std::to_string(::GetCurrentProcessId()));
}

std::string readFile(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct FunctionRange {
    std::uint64_t lo = 0;  // offsets from the image base, as the report's frame lines print them
    std::uint64_t hi = 0;
};

FunctionRange rangeOf(const void* fn) {
    FunctionRange r;
    DWORD64 base = 0;
    const PRUNTIME_FUNCTION rf = ::RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(fn), &base, nullptr);
    if (rf != nullptr) {
        r.lo = rf->BeginAddress;
        r.hi = rf->EndAddress;
    }
    return r;
}

// The lines of the stalled thread's section: "--- thread N (gui, stalled) ---" to the next "--- ".
std::vector<std::string> stalledFrames(const std::string& report) {
    std::vector<std::string> out;
    const std::size_t head = report.find(" (gui, stalled) ---\n");
    if (head == std::string::npos) { return out; }
    std::size_t pos = report.find('\n', head) + 1;
    while (pos < report.size()) {
        const std::size_t eol = report.find('\n', pos);
        const std::string line = report.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
        if (line.compare(0, 4, "--- ") == 0) { break; }
        out.push_back(line);
        if (eol == std::string::npos) { break; }
        pos = eol + 1;
    }
    return out;
}

// How many frames of `frames` are a return into `fn` of this program.
int framesIn(const std::vector<std::string>& frames, const FunctionRange& fn) {
    int n = 0;
    for (const std::string& line : frames) {
        const std::size_t at = line.find("test_hang_moving_stack.exe+0x");
        if (at == std::string::npos) { continue; }
        const std::uint64_t off = std::strtoull(line.c_str() + at + std::string("test_hang_moving_stack.exe+0x").size(), nullptr, 16);
        if (off > fn.lo && off <= fn.hi) { ++n; }
    }
    return n;
}

int bareAddresses(const std::vector<std::string>& frames) {
    int n = 0;
    for (const std::string& line : frames) {
        if (line.compare(0, 4, "  0x") == 0) { ++n; }
    }
    return n;
}

void printFrames(const char* what, const std::vector<std::string>& frames) {
    std::printf("%s: %zu frame(s)\n", what, frames.size());
    for (const std::string& f : frames) { std::printf("%s\n", f.c_str()); }
}

enum class Move {
    Nothing,                  // the thread stays in its wait
    AfterRegisters,           // it leaves the wait and writes over its stack between "registers read" and "unwound"
    BeatBeforeRegisters,      // it beats the watchdog before its registers are read (the stall was already over)
};

struct Capture {
    std::string report;
    std::vector<std::string> frames;
};

template <typename Body>
Capture captureOne(const char* tag, Move move, Body body, HangWatchdog::Role role = HangWatchdog::Role::Window) {
    Capture out;
    const fs::path dir = scratchDir(tag);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    DiagLog::instance().resetForTest();  // (the log ring is the process's: each report carries only its own case's lines)

    hangstack::Stage stage;
    HangWatchdog w;
    stage.watchdog = &w;
    w.setRole(role);
    w.setSuppressionForTest(HangWatchdog::SuppressionForTest::NeverSuppress);
    std::atomic<int> hookCalls{0};
    w.setCaptureHookForTest([&](HangWatchdog::CaptureStageForTest at) {
        if (move == Move::AfterRegisters && at == HangWatchdog::CaptureStageForTest::AfterRegisters) {
            ++hookCalls;
            ::SetEvent(stage.go);
            CHECK(::WaitForSingleObject(stage.clobbered, 10000) == WAIT_OBJECT_0);
        }
        if (move == Move::BeatBeforeRegisters && at == HangWatchdog::CaptureStageForTest::BeforeRegisters) {
            ++hookCalls;
            ::SetEvent(stage.beatNow);
            CHECK(::WaitForSingleObject(stage.beaten, 10000) == WAIT_OBJECT_0);
        }
    });
    w.start(dir.string(), 800);
    std::thread stalled([&] {
        // THE STEP THE THREAD IS STUCK IN: a pass phase (what a control report says) and a frame scope (what a window report says).
        cascade::core::stall::setPassPhase(cascade::core::stall::PassPhase::Remote);
        const cascade::core::FrameScopeGuard inRail(cascade::core::FrameScope::Rail);
        w.heartbeat();  // (this thread is now the one the watchdog watches)
        body(stage);
    });
    CHECK(::WaitForSingleObject(stage.parked, 10000) == WAIT_OBJECT_0);
    // (A ceiling, not a requirement: a capture walks every thread of the process and takes seconds on a loaded machine.)
    for (int i = 0; i < 1200 && w.reportsWritten() == 0u; ++i) { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }
    CHECK(w.reportsWritten() >= 1u);
    // The report is counted when its header is on disk; the stacks and the log follow. stop() joins the watchdog, so the file is whole after it.
    w.stop();
    ::SetEvent(stage.go);
    ::SetEvent(stage.release);
    stalled.join();
    if (move != Move::Nothing) { CHECK(hookCalls.load() == 1); }
    out.report = readFile(fs::path(w.lastReportPath()));
    out.frames = stalledFrames(out.report);
    if (g_checksFailed == 0) { fs::remove_all(dir, ec); }
    return out;
}

}  // namespace

int main() {
    refreshModuleTable();
    const FunctionRange park = rangeOf(reinterpret_cast<const void*>(&hangstack::parkOnTwoEvents));
    const FunctionRange middle = rangeOf(reinterpret_cast<const void*>(&hangstack::allocaThenPark));
    const FunctionRange outer = rangeOf(reinterpret_cast<const void*>(&hangstack::stalledOuter));
    const FunctionRange deep = rangeOf(reinterpret_cast<const void*>(&hangstack::deepThenPark));
    CHECK(park.hi > park.lo);
    CHECK(middle.hi > middle.lo);
    CHECK(outer.hi > outer.lo);
    CHECK(deep.hi > deep.lo);

    // 1. A thread that stays put: the three functions it waits under are in the stack (the control for everything below).
    {
        const Capture c = captureOne("still", Move::Nothing, [](hangstack::Stage& s) { hangstack::stalledThenOverwrite(s, 512); });
        printFrames("still", c.frames);
        CHECK(framesIn(c.frames, park) == 1);
        CHECK(framesIn(c.frames, middle) == 1);
        CHECK(framesIn(c.frames, outer) == 1);
        CHECK(bareAddresses(c.frames) == 0);
        CHECK(c.report.find("beat again before its registers were read: no") != std::string::npos);
    }

    // 2. THE FIELD CASE: the thread leaves its wait and writes the RX888's rates over its own stack between the register read and the unwind.
    {
        const Capture c = captureOne("moved", Move::AfterRegisters, [](hangstack::Stage& s) { hangstack::stalledThenOverwrite(s, 512); });
        printFrames("moved", c.frames);
        CHECK(bareAddresses(c.frames) == 0);
        CHECK(framesIn(c.frames, park) == 1);
        CHECK(framesIn(c.frames, middle) == 1);
        CHECK(framesIn(c.frames, outer) == 1);
        // The field's four "addresses" (4e6, 8e6, 16e6, 32e6 as doubles) are nowhere in the report.
        CHECK(c.report.find("0x414E848000000000") == std::string::npos);
        CHECK(c.report.find("0x417E848000000000") == std::string::npos);
        CHECK(c.report.find("beat again before its registers were read: no") != std::string::npos);
    }

    // 2b. THE HEADER'S WORDS ARE FROM THE SAME INSTANT AS THE STACK. The thread went on to the step `workers` (and the frame scope `recorder`) after its registers
    //     were read: a window report still says the frame scope it was stuck in, and a control report the pass step it was stuck in - not where it got to afterwards.
    {
        const Capture c = captureOne("moved-window", Move::AfterRegisters, [](hangstack::Stage& s) { hangstack::stalledThenOverwrite(s, 512); });
        CHECK(c.report.find("\nframe-scope: rail\n") != std::string::npos);
        CHECK(c.report.find("\nframe-scope: recorder\n") == std::string::npos);
    }
    {
        const Capture c = captureOne("moved-control", Move::AfterRegisters, [](hangstack::Stage& s) { hangstack::stalledThenOverwrite(s, 512); },
                                     HangWatchdog::Role::Control);
        CHECK(c.report.find("\npass-phase: remote\n") != std::string::npos);
        CHECK(c.report.find("\npass-phase: workers\n") == std::string::npos);
        // ...and the line about whether the stall was already over reaches the uploaded report as written.
        ParsedReport parsed;
        CHECK(parseReportText(c.report, parsed));
        CHECK(parsed.passPhase == "remote");
        const std::string wire = uploadJson(parsed, "000000");
        CHECK(wire.find("beat again before its registers were read: no") != std::string::npos);
    }

    // 3. A stall that was already over when the registers were read: the report says so.
    {
        const Capture c = captureOne("beaten", Move::BeatBeforeRegisters, [](hangstack::Stage& s) { hangstack::stalledThenOverwrite(s, 512); });
        CHECK(c.report.find("beat again before its registers were read: yes") != std::string::npos);
        CHECK(c.report.find("beat again before its registers were read: no") == std::string::npos);
        CHECK(framesIn(c.frames, outer) == 1);
    }

    // 4. A stack deeper than the copy (64 levels of 8 KiB: over half a megabyte): the walk ends at the copy's edge with the frames it has, and
    //    nothing past the edge is read or printed as a frame.
    {
        const Capture c = captureOne("deep", Move::AfterRegisters, [](hangstack::Stage& s) {
            hangstack::deepThenPark(s, 64);
            hangstack::writeRatesOverTheStack(s);
        });
        std::printf("deep: %zu frame(s), %d in the recursion\n", c.frames.size(), framesIn(c.frames, deep));
        CHECK(framesIn(c.frames, park) == 1);
        CHECK(framesIn(c.frames, deep) >= 20);
        CHECK(bareAddresses(c.frames) == 0);
    }

    // 5. THE LOG FILE IS STUCK (the stalled thread is inside a write to a slow disk, holding the file's lock): the report is still written whole, with its log and
    //    the line about the stall. The watchdog's own line must not wait for that lock.
    {
        const fs::path dir = scratchDir("stuckfile");
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        DiagLog::instance().resetForTest();
        DiagLog::instance().configure(dir.string(), true);
        CHECK(DiagLog::instance().fileEnabled());
        hangstack::Stage stage;
        HangWatchdog w;
        stage.watchdog = &w;
        w.setSuppressionForTest(HangWatchdog::SuppressionForTest::NeverSuppress);
        bool whole = false;
        {
            std::thread stalled;
            {
                const auto diskStuck = DiagLog::instance().lockForTest();
                w.start(dir.string(), 800);
                stalled = std::thread([&] {
                    w.heartbeat();
                    hangstack::stalledThenOverwrite(stage, 512);
                });
                CHECK(::WaitForSingleObject(stage.parked, 10000) == WAIT_OBJECT_0);
                // (a ceiling for a loaded machine; a writer that waited for the file's lock would not be whole at any ceiling, with the lock held here)
                for (int i = 0; i < 1200 && !whole; ++i) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    if (w.reportsWritten() >= 1u) {
                        const std::string text = readFile(fs::path(w.lastReportPath()));
                        whole = text.find("\n--- log (last ") != std::string::npos && text.find("beat again before its registers were read: no") != std::string::npos;
                    }
                }
                CHECK(whole);
            }  // the disk comes back: whatever was waiting for the lock goes on
            ::SetEvent(stage.go);
            ::SetEvent(stage.release);
            w.stop();
            stalled.join();
        }
        DiagLog::instance().resetForTest();
        if (g_checksFailed == 0) { fs::remove_all(dir, ec); }
    }

    return testSummary("test_hang_moving_stack");
}

#else

int main() {
    std::printf("test_hang_moving_stack: Windows x64 only (Linux unwinds each thread on itself)\n");
    return testSummary("test_hang_moving_stack");
}

#endif
