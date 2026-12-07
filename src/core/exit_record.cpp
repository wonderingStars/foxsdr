// See exit_record.hpp for what this is for and what it records.
//
// UNVERIFIED: written on a machine that cannot run Linux. Compiled for syntax only, against
// the real glibc and Linux headers' declarations (docs/DIAGNOSTICS.md, "The sentinel", lists
// what was and was not checked).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/exit_record.hpp"

#if defined(__linux__)

#include <signal.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>

#include "core/breadcrumb.hpp"

namespace cascade::core {

namespace {

std::atomic<bool> g_installed{false};
// The process that installed the hooks. A fork() child that has not yet exec'd shares the page
// (it is a MAP_SHARED memfd) and inherits the hooks: it must not write the application's record.
std::atomic<pid_t> g_ownerPid{0};

bool isOwner() { return ::getpid() == g_ownerPid.load(std::memory_order_relaxed); }

#if defined(__GLIBC__)
// Run by exit() with the status exit() was given, and by a return from main (which is exit()).
// The status the process ends with is the low eight bits.
void onExitStatus(int status, void* /*arg*/) {
    if (isOwner()) {
        breadcrumb::noteExit(breadcrumb::ExitHow::Exited, static_cast<std::uint32_t>(status) & 0xFFu);
    }
}
#endif

// A signal whose default action ends the process. Records it, and puts the default back
// (SA_RESETHAND did so on entry) and raises it again: the signal is blocked while this runs,
// so it is held until the handler returns and is then delivered to the default disposition,
// which ends the process with the same status the signal would have ended it with. Only
// async-signal-safe calls: getpid(), a relaxed store, and raise().
void onEndingSignal(int sig) {
    if (isOwner()) { breadcrumb::noteExit(breadcrumb::ExitHow::Signalled, static_cast<std::uint32_t>(sig)); }
    ::raise(sig);
}

}  // namespace

void installExitRecording() {
    if (g_installed.exchange(true)) { return; }
    g_ownerPid.store(::getpid(), std::memory_order_relaxed);
#if defined(__GLIBC__)
    ::on_exit(&onExitStatus, nullptr);
#endif
    for (const int sig : {SIGHUP, SIGINT, SIGQUIT, SIGTERM, SIGPIPE}) {
        struct sigaction current {};
        if (::sigaction(sig, nullptr, &current) != 0) { continue; }
        // Only a signal that would end the process: one that was ignored, or that something
        // else handles, stays as it is.
        if ((current.sa_flags & SA_SIGINFO) != 0 || current.sa_handler != SIG_DFL) { continue; }
        struct sigaction sa {};
        sa.sa_handler = &onEndingSignal;
        ::sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESETHAND;
        ::sigaction(sig, &sa, nullptr);
    }
}

}  // namespace cascade::core

#elif defined(_WIN32)

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>

#include "core/breadcrumb.hpp"
#include "core/diag_report.hpp"

namespace cascade::core {

namespace {

std::atomic<bool> g_installed{false};
std::atomic<DWORD> g_mainThread{0};

// WHO CALLED, written into the page. Both hooks run on the thread that is ending the process, with the caller still on its stack: our own frame(s), then the
// frames of whatever runs the hook (ucrtbase for exit(); ntdll and kernel32 for ExitProcess), then the code that asked. So the caller is the first frame
// past the runtime's. Under the loader lock with every other thread gone (the detach hook), so: no heap, no lock of ours, no log, no file - a stack capture,
// describeModuleContaining (which takes neither the loader's lock nor the heap's) and stores into a page that already exists.
__declspec(noinline) void recordExit(breadcrumb::ExitCall call) noexcept {
    if (!g_installed.load(std::memory_order_acquire) || !breadcrumb::exitCallerWanted()) { return; }
    DiagModule m;
    std::uintptr_t offset = 0;
    bool named = false;
    __try {
        void* frames[48];
        const USHORT n = ::RtlCaptureStackBackTrace(0, 48, frames, nullptr);
        bool pastOwn = false;
        for (USHORT i = 0; i < n; ++i) {
            const bool known = describeModuleContaining(reinterpret_cast<std::uintptr_t>(frames[i]), m, offset);
            const bool runtime = known && isRuntimeModule(m.name);
            if (runtime) {
                pastOwn = true;
                continue;
            }
            if (!pastOwn) { continue; }
            named = known;
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        named = false;  // the call is still written down: only the caller could not be read
    }
    const breadcrumb::ExitThread thread = ::GetCurrentThreadId() == g_mainThread.load(std::memory_order_relaxed)
                                              ? breadcrumb::ExitThread::Main
                                              : breadcrumb::ExitThread::Other;
    breadcrumb::noteExitCaller(call, thread, named ? m.name : nullptr, static_cast<std::uint64_t>(offset));
}

// exit(), and a return from main. An EXECUTABLE's atexit goes into ucrtbase's process-wide table, so this also runs for an exit() called from a DLL that shares
// that runtime. A module with its own copy of the C runtime does not reach it; the detach callback below sees that one.
void onCExit() { recordExit(breadcrumb::ExitCall::CExit); }

// ExitProcess, by whoever calls it: Windows tells the executable's TLS callbacks the process is detaching. TerminateProcess tells nobody, which is what makes
// an empty record mean something.
void NTAPI onProcessDetach(PVOID, DWORD reason, PVOID) {
    if (reason == DLL_PROCESS_DETACH) { recordExit(breadcrumb::ExitCall::ExitProcess); }
}

}  // namespace

}  // namespace cascade::core

// The TLS callback, in the section the loader walks. /INCLUDE keeps both the directory and the entry when the linker drops unreferenced data (/OPT:REF).
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:cascadeExitRecordTls")
#pragma section(".CRT$XLF", long, read)
extern "C" __declspec(allocate(".CRT$XLF")) const PIMAGE_TLS_CALLBACK cascadeExitRecordTls = &cascade::core::onProcessDetach;

namespace cascade::core {

void installExitRecording() {
    if (g_installed.load(std::memory_order_acquire)) { return; }
    g_mainThread.store(::GetCurrentThreadId(), std::memory_order_relaxed);
    prepareModuleAdoption();  // the healthy-path half of naming a module mapped later
    (void)std::atexit(&onCExit);  // were it refused, the detach callback still sees the exit
    g_installed.store(true, std::memory_order_release);
    breadcrumb::noteExitRecordingArmed();
}

}  // namespace cascade::core

#else

namespace cascade::core {
void installExitRecording() {}
}  // namespace cascade::core

#endif
