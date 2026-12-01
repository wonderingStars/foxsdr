// The start-up guard's rules (first_frame_guard.hpp), without a window or a second process - the chain itself is drive_gfx_fallback_run.cpp's:
//   * which endings are started again: only a crash code, before the window had started, outside a closing session, once;
//   * NO LOOP: a restarted program starts no guard, and a restart that ends the same way is given up, never started again;
//   * when the window has started; the mark on the restarted program; the renderer chosen for it, put back afterwards;
//   * main.cpp holds the order the rules depend on (read from its text, as test_slint_duties holds the host's order).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "first_frame_guard.hpp"
#include "test_check.hpp"

using namespace foxsdr::slintguard;

namespace {

Ending ended(unsigned long code, bool started = false, bool restart = false, bool session = false) {
    Ending e;
    e.exitCode = code;
    e.windowHadStarted = started;
    e.wasRestart = restart;
    e.sessionEnding = session;
    return e;
}

#if defined(_WIN32)
std::string win32Env(const char* name) {
    char v[256] = {0};
    const DWORD n = ::GetEnvironmentVariableA(name, v, sizeof(v));
    return n > 0 && n < sizeof(v) ? std::string(v) : std::string();
}
#endif

}  // namespace

int main() {
    std::printf("test_slint_first_frame_guard\n");

    // ---- which endings are started again ------------------------------------------------------------------------------------------------
    CHECK(decide(ended(0xC0000409ul)) == Verdict::StartAgain);   // the field PC's panic: a fast-fail
    CHECK(decide(ended(0xC0000005ul)) == Verdict::StartAgain);   // ...and its access violation
    CHECK(decide(ended(0xC000001Dul)) == Verdict::StartAgain);   // an illegal instruction
    CHECK(decide(ended(0xE06D7363ul)) == Verdict::StartAgain);   // a C++ exception nothing caught
    CHECK(decide(ended(0)) == Verdict::LetItBe);                 // closed cleanly
    CHECK(decide(ended(1)) == Verdict::LetItBe);                 // taskkill, or the program's own refusal to start
    CHECK(decide(ended(2)) == Verdict::LetItBe);                 // a refused script
    CHECK(decide(ended(0xFFFFFFFFul)) == Verdict::LetItBe);      // Stop-Process: ended from outside
    CHECK(decide(ended(0xC000013Aul)) == Verdict::LetItBe);      // Ctrl+C: a request to end
    CHECK(decide(ended(0xCFFFFFFFul)) == Verdict::LetItBe);      // "Close the program" on a hung window: a person's choice
    CHECK(decide(ended(0xC0000409ul, /*started*/ true)) == Verdict::LetItBe);              // the window was up: not a start-up fault
    CHECK(decide(ended(0xC0000409ul, false, false, /*session*/ true)) == Verdict::LetItBe);   // the session is closing

    // ---- NO LOOP ----------------------------------------------------------------------------------------------------------------------------
    CHECK(decide(ended(0xC0000409ul, false, /*restart*/ true)) == Verdict::GiveUp);
    CHECK(decide(ended(0xC0000005ul, false, true)) == Verdict::GiveUp);
    CHECK(decide(ended(0, false, true)) == Verdict::LetItBe);          // the restart was closed: nothing to say
    CHECK(decide(ended(0xC0000005ul, true, true)) == Verdict::LetItBe);   // the restart's window was up: a later crash is an ordinary one
    CHECK(!shouldGuard(false, nullptr, /*restart*/ true));             // the restarted program starts no guard of its own...
    CHECK(!shouldGuard(true, "1", true));                              // ...not in a bounded run either

    // ---- who has a guard --------------------------------------------------------------------------------------------------------------------
    CHECK(shouldGuard(false, nullptr, false));    // a real session
    CHECK(!shouldGuard(true, nullptr, false));    // a bounded run (every other test) has none...
    CHECK(!shouldGuard(true, "", false));
    CHECK(!shouldGuard(true, "0", false));
    CHECK(shouldGuard(true, "1", false));         // ...unless it asks

    // ---- when the window has started: both the time and the ticks ---------------------------------------------------------------------------
    CHECK(!windowHasStarted(0, 0));
    CHECK(!windowHasStarted(kStartedAfterMs - 1, 1000));
    CHECK(!windowHasStarted(60000, kStartedAfterTicks - 1));   // a loop that stalled in its first frames has not started however long it took
    CHECK(windowHasStarted(kStartedAfterMs, kStartedAfterTicks));
    CHECK(!windowHasStarted(-1, kStartedAfterTicks));

    // ---- the mark ------------------------------------------------------------------------------------------------------------------------------
    {
        const Mark m = parseMark("4242:c0000409:988");
        CHECK(m.present && m.firstPid == 4242 && m.firstExit == 0xC0000409ul && m.startedEvent == 988);
    }
    for (const char* bad : {"", "4242", "4242:c0000409", "4242:c0000409:", ":c0000409:988", "x:c0000409:988", "4242:zz:988", "4242:c0000409:12x", "123456789012345678:1:1"}) {
        const Mark m = parseMark(bad);
        if (m.present) { std::printf("  taken as a mark: [%s]\n", bad); }
        CHECK(!m.present);
    }
#if defined(_WIN32)
    {
        ::SetEnvironmentVariableA(kMarkEnv, "77:c0000005:0");
        _putenv_s(kMarkEnv, "77:c0000005:0");
        const Mark m = takeMark();
        CHECK(m.present && m.firstPid == 77 && m.firstExit == 0xC0000005ul && m.startedEvent == 0);
        CHECK(win32Env(kMarkEnv).empty() && std::getenv(kMarkEnv) == nullptr);   // cleared: nothing this program starts carries it
        CHECK(!takeMark().present);
    }
    // ---- the restarted program's renderer: chosen for the window's creation, and put back ----------------------------------------------------
    {
        ::SetEnvironmentVariableA("SLINT_BACKEND", "winit-femtovg");
        {
            const RendererChoice c(true);
            CHECK(win32Env("SLINT_BACKEND") == "winit-skia-software");
        }
        CHECK(win32Env("SLINT_BACKEND") == "winit-femtovg");
        ::SetEnvironmentVariableA("SLINT_BACKEND", nullptr);
        {
            const RendererChoice c(true);
            CHECK(win32Env("SLINT_BACKEND") == kFallbackBackend);
        }
        CHECK(::GetEnvironmentVariableA("SLINT_BACKEND", nullptr, 0) == 0);   // unset again, not set to nothing
        {
            const RendererChoice c(false);
            CHECK(::GetEnvironmentVariableA("SLINT_BACKEND", nullptr, 0) == 0);   // an ordinary start chooses nothing
        }
    }
#endif

    // ---- the two sentences ---------------------------------------------------------------------------------------------------------------------
    CHECK(noticeSentence() == "FoxSDR stopped before its window appeared, so it started again without using the graphics card.");
    CHECK(gaveUpSentence() == "FoxSDR stopped again before its window appeared, even without using the graphics card, so it has not tried again.");

    // ---- main.cpp holds the order, from its text ------------------------------------------------------------------------------------------------
    {
        std::ifstream in(std::string(FOXSDR_SLINT_SOURCE_DIR) + "/main.cpp", std::ios::binary);
        const std::string code((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(!code.empty());
        std::size_t last = 0;
        for (const char* token : {"int main(int argc, char** argv)",
                                  "foxsdr::slintguard::runGuardMain(argc, argv)",      // the guard mode comes before the boot: no claim, no settings
                                  "foxsdr::slintguard::takeMark()",                    // ...as does the mark, before anything that could inherit it
                                  "bootProcess(ProcessKind::Host",
                                  "cascade::i18n::setLanguage(languageSetting)",       // the language first: the guard is given its sentence translated
                                  "windowStart.arm(",                                  // the guard before the window exists
                                  "foxsdr::slintguard::RendererChoice renderer(gfxMark.present)",
                                  "return MainWindow::create();",
                                  "foxsdr::slintguard::windowHasStarted(",             // said from the tick
                                  "slint::run_event_loop();",
                                  "windowStart.started();"}) {                         // and after a loop that ended in order
            const std::size_t at = code.find(token, last);
            if (at == std::string::npos) { std::printf("main.cpp: \"%s\" is missing or out of order\n", token); }
            CHECK(at != std::string::npos);
            if (at != std::string::npos) { last = at + 1; }
        }
        CHECK(code.find("MainWindow::create()") == code.rfind("MainWindow::create()"));   // one creation, inside the renderer's scope
    }

    return testSummary("test_slint_first_frame_guard");
}
