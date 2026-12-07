// See crash_handler.hpp for which four entry points are covered and why, what
// is deliberately NOT covered, and the rules the fault path obeys.
//
// WHAT THE FAULT PATH TOUCHES, in full, so the claim in the header can be
// checked rather than believed:
//
//   NtCreateFile / WriteFile / CloseHandle  kernel calls, no CRT buffering
//   GetLocalTime / GetCurrentProcessId      TEB and shared-page reads
//   RtlCaptureStackBackTrace or
//   RtlLookupFunctionEntry + RtlVirtualUnwind
//   VirtualQuery + NtQueryVirtualMemory, only for an address in a module the
//     table was not refreshed for (adoptModuleContaining, diag_report.cpp):
//     reads of the address space's own bookkeeping, no loader lock, no heap
//   Sleep, only while ANOTHER thread's report is being written
//   memcpy, and integer rendering written by hand
//
// It allocates nothing, opens no CRT stream, takes none of this application's
// locks, and calls no snprintf (which can take a locale lock).
//
// NOT EVEN THE PROCESS HEAP, and that was not true until F204602B5329B268
// (0.99.35). The report used to be opened with CreateFileA, whose DOS-to-NT
// path conversion allocates from the process heap - so a fault on a thread
// whose neighbour held the heap lock stalled the handler (6 of 8 staged runs
// never wrote a report and were killed at the timeout), and a heap that the
// fault itself had trashed left no report in 5 of 8. The report is now
// created with NtCreateFile on an NT path built on the HEALTHY path (see
// prepareNtCrashDir), which is a system call and nothing else. The two large
// buffers it needs - the log ring copy and a CONTEXT to unwind - are STATIC,
// not stack locals, because the fault this most needs to survive is a stack
// overflow, where there is barely a page of stack left.
//
// THE ONE HONEST CAVEAT. Unwinding a stack on x64 means asking ntdll where a
// function's unwind data is (RtlLookupFunctionEntry), and that reads the
// loader's inverted function table under a lock another thread could hold. It
// is not avoidable - there is no unwind without it - so the report is written
// INCREMENTALLY, in decreasing order of value: the fault kind, the faulting
// address as module+offset and the application context reach the disk BEFORE
// the walk is attempted. If the walk ever does deadlock, the file already on
// disk still names the bug.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/crash_handler.hpp"

#include "core/diag_log.hpp"
#include "core/diag_report.hpp"
#include "core/hang_watchdog.hpp"
#include "core/plugin_fault.hpp"
#include "core/plugin_marker.hpp"
#include "core/relaunch_marker.hpp"
#include "core/event_trail.hpp"
#include "core/ubsan_exempt.hpp"

#include <csignal>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <chrono>
#include <exception>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <windows.h>

#include <dbghelp.h>
#include <intrin.h>
#include <io.h>
#include <winternl.h>
#pragma comment(lib, "dbghelp.lib")
#elif defined(__linux__)
// The Linux implementation of every entry point below - see
// crash_handler_posix.cpp for what it covers and why it is a separate file
// rather than a parallel block in this one: it needs its own headers
// (libunwind, <signal.h>, sigaltstack) that would otherwise sit beside
// dbghelp.h's Windows-only equivalents above with nothing in common.
#include "core/crash_handler_posix.hpp"
#endif

namespace cascade::core {

namespace {

constexpr std::size_t kPathBytes = 512;
constexpr int kMaxFrames = 62;

// ALL FIXED STORAGE, prepared while the process is still healthy.
char g_crashDir[kPathBytes] = {};
char g_lastPath[kPathBytes] = {};
bool g_enabled = false;
bool g_minidump = false;
bool g_exitAfterReport = false;
long g_reportSeq = 0;

// THE GRAPHICS-FAULT MARKER's path and the count already in it, both prepared on the healthy path (installCrashHandlers); empty path = no marker is
// written (a tool or a helper process, not a real session). See noteGraphicsDriverFault.
char g_gfxMarkerPath[kPathBytes] = {};
unsigned long g_gfxMarkerPrevCount = 0;

// The ring copy. 48 KiB in BSS rather than on a stack that may have just
// overflowed. Safe to be static because the fault path (acquireFaultPath)
// admits exactly one writer at a time.
char g_ringBuf[DiagLog::kRingLines * DiagLog::kLineBytes + 1] = {};

// Everything else the fault path needs is static for the same reason: a stack
// overflow leaves roughly one page of stack, and 62 frames plus two paths plus
// a module record is more than that page can safely hold. Static is safe here
// only because acquireFaultPath admits exactly one writer at a time.
char g_reportPath[kPathBytes] = {};
char g_dumpPath[kPathBytes] = {};

// WHAT THIS PROCESS IS, appended to every `reason:` line (CrashHandlerConfig::
// reasonSuffix). Filled on the healthy path by installCrashHandlers and only
// ever READ from the fault path, as plain bytes. 128 including the terminator.
constexpr std::size_t kReasonSuffixBytes = 128;
char g_reasonSuffix[kReasonSuffixBytes] = {};

// WHAT THE SIGNATURE HASHES when the faulting address resolves to no module
// (CrashHandlerConfig::unresolvedSignatureTag); empty means "?". Same storage
// rules as the suffix.
constexpr std::size_t kSignatureTagBytes = 96;
char g_unresolvedTag[kSignatureTagBytes] = {};

#if defined(_WIN32)
// HEALTHY PATH ONLY: `src` as printable ASCII, cut to what fits. (The Linux
// handler keeps its own copy of the storage and of this, in
// crash_handler_posix.cpp.)
void copyPrintable(char* dst, std::size_t cap, const std::string& src) {
    std::size_t at = 0;
    for (; at < src.size() && at + 1 < cap; ++at) {
        const unsigned char c = static_cast<unsigned char>(src[at]);
        dst[at] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '?';
    }
    dst[at] = '\0';
}
#endif

#if defined(_WIN32)
// ---------------------------------------------------------------------------
// ONE WRITER AT A TIME, and a second thread WAITS for it rather than killing it
// ---------------------------------------------------------------------------
//
// Field report F204602B5329B268 (0.99.35): the enumeration child probing
// driver=uhd died with 0xE0000002, this file's "entered twice" code. Until
// then every entry point shared one flag and treated ANY second entry as a
// fault inside the handler: TerminateProcess, at once. But UHD's discovery
// runs every device family's find function on a thread of its own, and the
// memory the known libusb fault corrupts is shared by all of them - so two
// threads dying together is the ordinary shape of that fault, not an
// exotic one. The second thread's TerminateProcess killed the FIRST thread
// in the middle of its report: measured, 8 of 8 staged runs left a truncated
// report and the exit code 0xE0000002, which names nothing
// (tests/test_crash_second_fault.cpp).
//
// So the entry records WHICH thread holds the fault path:
//
//   - the SAME thread entering again is a fault inside the handler. That is
//     still fatal - retrying would recurse - but it now says so on the way
//     out (handlerCannotRun) instead of vanishing.
//   - ANOTHER thread waits, up to kOtherThreadWaitMs, for the first report to
//     finish. With exitAfterReport the first handler then terminates the
//     process with the FIRST fault's code and a complete report; otherwise it
//     releases the path and this thread writes its own report after it.
//
// The absorbed-fault entry points take the same path, which they did not
// before: they write into the same static buffers, and nothing stopped an
// absorbed report and a fatal one from building their paths in the same
// g_reportPath at once.
volatile LONG g_faultPathThread = 0;  // the thread id holding it; 0 = free
volatile LONG g_cannotRunEntries = 0;

// Long enough for any report that is going to finish (they take
// milliseconds), and well inside the 20 s the enumeration parent waits for a
// child - so a handler that really is stuck still leaves the parent a line
// saying so instead of a timeout.
constexpr DWORD kOtherThreadWaitMs = 10000;

enum class FaultPathEntry { Acquired, SameThread, TimedOut };

FaultPathEntry acquireFaultPath(DWORD waitMs) {
    const LONG me = static_cast<LONG>(::GetCurrentThreadId());
    const ULONGLONG start = ::GetTickCount64();
    for (;;) {
        const LONG held = ::InterlockedCompareExchange(&g_faultPathThread, me, 0);
        if (held == 0) { return FaultPathEntry::Acquired; }
        if (held == me) { return FaultPathEntry::SameThread; }
        if (::GetTickCount64() - start >= waitMs) { return FaultPathEntry::TimedOut; }
        ::Sleep(5);
    }
}

void releaseFaultPath() { ::InterlockedExchange(&g_faultPathThread, 0); }

// The report file currently open, so a fault INSIDE the handler can still say
// so at the end of it. Written only by the thread holding the fault path.
volatile HANDLE g_openReport = INVALID_HANDLE_VALUE;

// Where faultLineToStdout writes; captured on the healthy path.
HANDLE g_faultLine = INVALID_HANDLE_VALUE;

// ---------------------------------------------------------------------------
// Opening the report WITHOUT the process heap
// ---------------------------------------------------------------------------
using NtCreateFileFn = LONG(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                    PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
NtCreateFileFn g_ntCreateFile = nullptr;
constexpr std::size_t kNtPathChars = 1024;
// "\??\C:\Users\...\crashes\" - the crash directory as an NT path, built on
// the healthy path; the fault path only appends a file name to it.
wchar_t g_ntDir[kNtPathChars] = {};
std::size_t g_ntDirLen = 0;
wchar_t g_ntFile[kNtPathChars] = {};

// From ntifs.h, which a user-mode build does not include.
constexpr ULONG kFileOverwriteIf = 0x00000005;
constexpr ULONG kFileNonDirectoryFile = 0x00000040;
constexpr ULONG kFileSynchronousIoNonalert = 0x00000020;
constexpr ULONG kObjCaseInsensitive = 0x00000040;

// HEALTHY PATH ONLY. g_crashDir is interpreted exactly as CreateFileA would
// interpret it (the ANSI code page, which is UTF-8 when the manifest says so),
// made absolute, and given the NT prefix for its kind: a drive path, a UNC
// share, or one that already carries the \\?\ prefix. Anything this cannot
// render leaves g_ntDirLen 0, and the fault path falls back to CreateFileA -
// which is what every build before this one did.
void prepareNtCrashDir() {
    g_ntDirLen = 0;
    g_ntDir[0] = L'\0';
    if (g_ntCreateFile == nullptr) {
        HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
        if (ntdll != nullptr) {
            g_ntCreateFile = reinterpret_cast<NtCreateFileFn>(
                reinterpret_cast<void*>(::GetProcAddress(ntdll, "NtCreateFile")));
        }
    }
    if (g_ntCreateFile == nullptr || g_crashDir[0] == '\0') { return; }
    wchar_t wide[kNtPathChars] = {};
    if (::MultiByteToWideChar(CP_ACP, 0, g_crashDir, -1, wide, static_cast<int>(kNtPathChars)) ==
        0) {
        return;
    }
    wchar_t full[kNtPathChars] = {};
    const DWORD n = ::GetFullPathNameW(wide, static_cast<DWORD>(kNtPathChars), full, nullptr);
    if (n == 0 || n >= kNtPathChars) { return; }
    const wchar_t* rest = full;
    const wchar_t* prefix = L"\\??\\";
    if (std::wcsncmp(full, L"\\\\?\\", 4) == 0 || std::wcsncmp(full, L"\\\\.\\", 4) == 0) {
        rest = full + 4;  // already a device path: "\\?\X:\..." or "\\?\UNC\..."
    } else if (std::wcsncmp(full, L"\\\\", 2) == 0) {
        prefix = L"\\??\\UNC\\";
        rest = full + 2;
    }
    std::size_t at = 0;
    for (std::size_t i = 0; prefix[i] != L'\0' && at + 1 < kNtPathChars; ++i) {
        g_ntDir[at++] = prefix[i];
    }
    for (std::size_t i = 0; rest[i] != L'\0' && at + 1 < kNtPathChars; ++i) {
        g_ntDir[at++] = rest[i];
    }
    if (at == 0 || at + 2 >= kNtPathChars) { return; }
    if (g_ntDir[at - 1] != L'\\') { g_ntDir[at++] = L'\\'; }
    g_ntDir[at] = L'\0';
    g_ntDirLen = at;
}

// Opens `win32Path` (built by buildReportPath, so its last component is plain
// ASCII) for writing. NtCreateFile on the prepared NT directory when there is
// one; CreateFileA otherwise.
HANDLE openForFaultPath(const char* win32Path) {
    if (g_ntCreateFile != nullptr && g_ntDirLen > 0) {
        const char* name = win32Path;
        for (const char* p = win32Path; *p != '\0'; ++p) {
            if (*p == '\\' || *p == '/') { name = p + 1; }
        }
        std::size_t at = 0;
        for (; at < g_ntDirLen; ++at) { g_ntFile[at] = g_ntDir[at]; }
        for (std::size_t i = 0; name[i] != '\0' && at + 1 < kNtPathChars; ++i) {
            g_ntFile[at++] = static_cast<wchar_t>(static_cast<unsigned char>(name[i]));
        }
        g_ntFile[at] = L'\0';
        UNICODE_STRING us;
        us.Buffer = g_ntFile;
        us.Length = static_cast<USHORT>(at * sizeof(wchar_t));
        us.MaximumLength = static_cast<USHORT>((at + 1) * sizeof(wchar_t));
        OBJECT_ATTRIBUTES oa;
        std::memset(&oa, 0, sizeof(oa));
        oa.Length = sizeof(oa);
        oa.ObjectName = &us;
        oa.Attributes = kObjCaseInsensitive;
        IO_STATUS_BLOCK iosb;
        std::memset(&iosb, 0, sizeof(iosb));
        HANDLE h = nullptr;
        const LONG status = g_ntCreateFile(&h, FILE_GENERIC_WRITE, &oa, &iosb, nullptr,
                                           FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                                           kFileOverwriteIf,
                                           kFileNonDirectoryFile | kFileSynchronousIoNonalert,
                                           nullptr, 0);
        if (status >= 0 && h != nullptr) { return h; }
    }
    return ::CreateFileA(win32Path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
}

unsigned long long g_frames[kMaxFrames] = {};
CONTEXT g_walkContext;  // ditto: 1.2 KiB, and unwinding mutates it
// The base of the main executable image, read at install time, so the fault
// path can ask "does any frame of the faulting stack lie in our own code"
// with a table walk and no loader call.
std::uintptr_t g_selfBase = 0;
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, MINIDUMP_TYPE,
                                          PMINIDUMP_EXCEPTION_INFORMATION,
                                          PMINIDUMP_USER_STREAM_INFORMATION,
                                          PMINIDUMP_CALLBACK_INFORMATION);
// Resolved at INSTALL time, never from the fault path: LoadLibrary takes the
// loader lock, which is the one lock a crash handler must never wait on.
MiniDumpWriteDumpFn g_miniDumpWriteDump = nullptr;

LPTOP_LEVEL_EXCEPTION_FILTER g_prevSehFilter = nullptr;
std::terminate_handler g_prevTerminate = nullptr;

// ---------------------------------------------------------------------------
// The allocation-free writer
// ---------------------------------------------------------------------------
struct Emit {
    HANDLE h = INVALID_HANDLE_VALUE;
    // With `buf` set, everything is appended there instead (at most cap-1
    // bytes) and nothing is written until the caller writes it in ONE call -
    // see faultLine for why that matters. Fixed storage, never the heap.
    char* buf = nullptr;
    std::size_t cap = 0;
    mutable std::size_t len = 0;

    void raw(const char* s, std::size_t n) const {
        if (buf != nullptr) {
            for (std::size_t i = 0; i < n && len + 1 < cap; ++i) { buf[len++] = s[i]; }
            return;
        }
        if (h == INVALID_HANDLE_VALUE || n == 0) { return; }
        DWORD written = 0;
        ::WriteFile(h, s, static_cast<DWORD>(n), &written, nullptr);
    }
    void str(const char* s) const {
        if (s == nullptr) { return; }
        std::size_t n = 0;
        while (s[n] != '\0') { ++n; }
        raw(s, n);
    }
    void hex(unsigned long long v, int digits) const {
        char buf[24];
        static const char kHex[] = "0123456789ABCDEF";
        if (digits <= 0) {
            digits = 1;
            for (unsigned long long t = v >> 4; t != 0; t >>= 4) { ++digits; }
        }
        if (digits > 16) { digits = 16; }
        for (int i = 0; i < digits; ++i) {
            buf[i] = kHex[(v >> ((digits - 1 - i) * 4)) & 0xFull];
        }
        raw(buf, static_cast<std::size_t>(digits));
    }
    void dec(unsigned long long v) const {
        char buf[24];
        int n = 0;
        if (v == 0) {
            buf[n++] = '0';
        } else {
            char tmp[24];
            int t = 0;
            while (v != 0 && t < 24) {
                tmp[t++] = static_cast<char>('0' + (v % 10));
                v /= 10;
            }
            while (t > 0) { buf[n++] = tmp[--t]; }
        }
        raw(buf, static_cast<std::size_t>(n));
    }
    // "<module>+0x<offset>", or the bare address when the address belongs to
    // no module the snapshot knows about. The raw address is preserved rather
    // than dropped - a known limit, not a hang. See diag_report.hpp.
    void addr(std::uintptr_t a) const {
        DiagModule m;
        std::uintptr_t off = 0;
        if (resolveAddress(a, m, off)) {
            str(m.name);
            str("+0x");
            hex(static_cast<unsigned long long>(off), 0);
        } else {
            str("0x");
            hex(static_cast<unsigned long long>(a), 16);
        }
    }
};

// Two-digit unpadded append, used only for the file name.
void appendPad2(char* dst, std::size_t& at, std::size_t cap, unsigned v) {
    if (at + 2 >= cap) { return; }
    dst[at++] = static_cast<char>('0' + ((v / 10) % 10));
    dst[at++] = static_cast<char>('0' + (v % 10));
}

// Every decimal digit of v, used only for the file name.
void appendDecimal(char* dst, std::size_t& at, std::size_t cap, unsigned long v) {
    char digits[16];
    int n = 0;
    if (v == 0) {
        digits[n++] = '0';
    } else {
        while (v != 0 && n < 16) {
            digits[n++] = static_cast<char>('0' + (v % 10));
            v /= 10;
        }
    }
    while (n > 0 && at + 1 < cap) { dst[at++] = digits[--n]; }
}

// "<dir>\crash-YYYYMMDD-HHMMSS-<pid>-<seq>.txt", built by hand. Unique per
// process AND per report, so a second fault cannot silently overwrite the
// first one's evidence - which is why <seq> is written in FULL. The name only
// resolves to the second and the file is opened CREATE_ALWAYS, so the sequence
// number is all that separates two reports written in the same second; this
// used to print only its last digit, and the 11th report of a second then
// truncated the 1st (tests/test_crash_absorbed_child.cpp, the burst case).
void buildReportPath(char* out, std::size_t cap, const char* prefix, long seq) {
    std::size_t at = 0;
    for (std::size_t i = 0; g_crashDir[i] != '\0' && at + 1 < cap; ++i) { out[at++] = g_crashDir[i]; }
    if (at + 1 < cap) { out[at++] = '\\'; }
    for (std::size_t i = 0; prefix[i] != '\0' && at + 1 < cap; ++i) { out[at++] = prefix[i]; }

    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    if (at + 4 < cap) {
        appendPad2(out, at, cap, st.wYear / 100u);
        appendPad2(out, at, cap, st.wYear % 100u);
    }
    appendPad2(out, at, cap, st.wMonth);
    appendPad2(out, at, cap, st.wDay);
    if (at + 1 < cap) { out[at++] = '-'; }
    appendPad2(out, at, cap, st.wHour);
    appendPad2(out, at, cap, st.wMinute);
    appendPad2(out, at, cap, st.wSecond);
    if (at + 1 < cap) { out[at++] = '-'; }

    appendDecimal(out, at, cap, ::GetCurrentProcessId());
    if (at + 1 < cap) { out[at++] = '-'; }
    appendDecimal(out, at, cap, static_cast<unsigned long>(seq));
    const char* ext = ".txt";
    for (int i = 0; ext[i] != '\0' && at + 1 < cap; ++i) { out[at++] = ext[i]; }
    out[at] = '\0';
}

// x64 unwind. POD-only and wrapped in __except so a bad frame pointer ends the
// walk instead of the process - MSVC forbids SEH in a function holding objects
// that need unwinding, which is why this is its own function.
#if defined(_M_X64)
int walkFromContext(CONTEXT* ctx, ULONG64* frames, int maxFrames) {
    int n = 0;
    __try {
        // A CALL THROUGH A NULL FUNCTION POINTER faults AT address 0: the instruction pointer is 0, there is nothing to look up and nothing to unwind from - and the
        // call that was made pushed its return address, which is at the top of the stack and is the code that made it (deep review of engine/stage4, batch A;
        // docs/engine-stage4.md 6.31). The walk used to give up here with no frames at all, so a plugin's unguarded hot-path callback that called null after the
        // first-pass allowance was never found on the stack, never blamed, and the next start loaded it again. Frame 0 is the fetch at 0 itself (shown as 0x0: the
        // report says what happened), the next is the caller, and the walk goes on from there as ever. One hop only, like the leaf rule below: a stack with nothing
        // readable at the top (Rsp 0) gives nothing.
        if (ctx->Rip == 0 && ctx->Rsp != 0 && n < maxFrames) {
            frames[n++] = 0;
            ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
            ctx->Rsp += 8;
        }
        while (n < maxFrames && ctx->Rip != 0) {
            frames[n++] = ctx->Rip;
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION rf = ::RtlLookupFunctionEntry(ctx->Rip, &imageBase, nullptr);
            if (rf == nullptr) {
                // A leaf function has no unwind data: its return address is at
                // the top of the stack. One hop only - guessing further would
                // manufacture frames.
                if (ctx->Rsp == 0) { break; }
                ctx->Rip = *reinterpret_cast<DWORD64*>(ctx->Rsp);
                ctx->Rsp += 8;
            } else {
                PVOID handlerData = nullptr;
                DWORD64 establisher = 0;
                ::RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx->Rip, rf, ctx,
                                   &handlerData, &establisher, nullptr);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Whatever was collected before the bad frame is still worth having.
    }
    return n;
}
#endif

void writeContextBlock(const Emit& e) {
    // A pointer into storage rendered on the healthy path. Nothing is
    // formatted here and nothing is allocated - diagContextBlock() would have
    // meant a std::string, and a std::string means the heap.
    e.str("--- context ---\n");
    int len = 0;
    const char* block = diagContextRaw(len);
    e.raw(block, static_cast<std::size_t>(len));
    // The window's last-known state and its age, rendered with no allocation and no
    // formatting call (core/diag_report.hpp): the same line a freeze report carries.
    char stateLine[192];
    e.raw(stateLine, renderWindowStateLine(stateLine, sizeof(stateLine)));
}

void writeModules(const Emit& e) {
    e.str("--- modules ---\n");
    const int n = moduleCount();
    for (int i = 0; i < n; ++i) {
        DiagModule m;
        if (!moduleAt(i, m)) { continue; }
        e.str("  ");
        e.str(m.name);
        e.str(" base=0x");
        e.hex(static_cast<unsigned long long>(m.base), 16);
        e.str(" size=0x");
        e.hex(static_cast<unsigned long long>(m.size), 0);
        e.str(" pdb=");
        e.str(m.pdb[0] != '\0' ? m.pdb : "(none)");
        e.str(" build=");
        e.str(m.buildId[0] != '\0' ? m.buildId : "(none)");
        e.str("\n");
    }
}

void writeRing(const Emit& e) {
    const std::uint64_t total = DiagLog::instance().linesWritten();
    const std::uint64_t kept =
        (total < static_cast<std::uint64_t>(DiagLog::kRingLines))
            ? total
            : static_cast<std::uint64_t>(DiagLog::kRingLines);
    e.str("--- log (last ");
    e.dec(kept);
    e.str(" of ");
    e.dec(total);
    e.str(" lines) ---\n");
    const std::size_t used = DiagLog::instance().copyRingRaw(g_ringBuf, sizeof(g_ringBuf));
    e.raw(g_ringBuf, used);
}

// The one thing the process still does with a CRT stream, and only because it
// predates this file: a single line on stderr naming the fault. Kept because a
// terminal user seeing "cascade: fatal exception ... in SoapyUHD.dll" has
// already been the whole diagnosis once (2026-08-15, libusb inside SoapyUHD).
void stderrAttribution(unsigned long code, std::uintptr_t addr) {
    char buf[256];
    std::size_t at = 0;
    const char* head = "cascade: fatal exception 0x";
    for (std::size_t i = 0; head[i] != '\0'; ++i) { buf[at++] = head[i]; }
    static const char kHex[] = "0123456789ABCDEF";
    for (int i = 7; i >= 0; --i) { buf[at++] = kHex[(code >> (i * 4)) & 0xFul]; }
    buf[at++] = ' ';
    buf[at++] = 'a';
    buf[at++] = 't';
    buf[at++] = ' ';
    DiagModule m;
    std::uintptr_t off = 0;
    if (resolveAddress(addr, m, off)) {
        for (std::size_t i = 0; m.name[i] != '\0' && at < 200; ++i) { buf[at++] = m.name[i]; }
        buf[at++] = '+';
        buf[at++] = '0';
        buf[at++] = 'x';
        for (int i = 15; i >= 0; --i) {
            buf[at++] = kHex[(static_cast<unsigned long long>(off) >> (i * 4)) & 0xFull];
        }
    } else {
        buf[at++] = '0';
        buf[at++] = 'x';
        for (int i = 15; i >= 0; --i) {
            buf[at++] = kHex[(static_cast<unsigned long long>(addr) >> (i * 4)) & 0xFull];
        }
    }
    buf[at++] = '\n';
    DWORD written = 0;
    // While the stderr capture is on, STD_ERROR_HANDLE is the pipe that feeds
    // the log - and this line, written there, would be read back and logged
    // as "vendor: cascade: fatal exception" by a thread racing the report's
    // own ring copy. It goes to the stderr the process had before the capture
    // instead, which is where a terminal user would have seen it anyway.
    HANDLE h = static_cast<HANDLE>(originalStderrHandle());
    if (h == nullptr) { h = ::GetStdHandle(STD_ERROR_HANDLE); }
    ::WriteFile(h, buf, static_cast<DWORD>(at), &written, nullptr);
}

// HOW MUCH STACK MUST BE LEFT BEFORE A WALK IS ATTEMPTED.
//
// RtlCaptureStackBackTrace itself needs very little, but the report that
// motivated this measured ZERO: the faulting instruction was the CALL, which
// faults while pushing its return address. 64 KiB is the size of the default
// stack reserve's first few commits and is far more than any of the work below
// this point needs, so a thread with less than this left is one that has
// already been driven to the edge by whatever ran before the fault - exactly
// the PPL worker in the two reports. Cheap to be generous: the cost of
// refusing is one stack section, and the cost of being wrong is the process.
constexpr std::uintptr_t kStackWalkMarginBytes = 64u * 1024u;

using GetThreadStackLimitsFn = void(WINAPI*)(PULONG_PTR, PULONG_PTR);
GetThreadStackLimitsFn g_getThreadStackLimits = nullptr;

// Resolved on the HEALTHY path (installCrashHandlers). GetProcAddress from a
// fault handler would be one more call into the loader than the handler's own
// contract allows.
void resolveStackLimitsApi() {
    if (g_getThreadStackLimits != nullptr) { return; }
    HMODULE k32 = ::GetModuleHandleW(L"kernel32.dll");
    if (k32 == nullptr) { return; }
    g_getThreadStackLimits = reinterpret_cast<GetThreadStackLimitsFn>(
        reinterpret_cast<void*>(::GetProcAddress(k32, "GetCurrentThreadStackLimits")));
}

// True when this thread has room to spare. UNRESOLVABLE ANSWERS ARE "YES", not
// "no": the API is present on every version this product supports, and a build
// or platform where it is not must not lose the stack of every terminate,
// purecall and abort report - those paths have always walked here and have
// never been the ones that ran out.
bool stackHeadroomIsSafe() {
    if (g_getThreadStackLimits == nullptr) { return true; }
    ULONG_PTR low = 0;
    ULONG_PTR high = 0;
    g_getThreadStackLimits(&low, &high);
    if (low == 0 || high <= low) { return true; }
    // _AddressOfReturnAddress is one slot above the current frame's return
    // address: near enough to the stack pointer for a 64 KiB margin, and it
    // needs no inline assembly or intrinsic that differs per architecture.
    const std::uintptr_t here = reinterpret_cast<std::uintptr_t>(_AddressOfReturnAddress());
    if (here <= static_cast<std::uintptr_t>(low)) { return false; }
    return (here - static_cast<std::uintptr_t>(low)) >= kStackWalkMarginBytes;
}

void writeMinidump(EXCEPTION_POINTERS* ep, const char* txtPath) {
    if (!g_minidump || g_miniDumpWriteDump == nullptr) { return; }
    // <report>.dmp beside the text report. LOCAL ONLY and never uploaded: a
    // minidump is process memory, which on this application can include file
    // paths and captured IQ. See PRIVACY.md.
    std::size_t at = 0;
    while (txtPath[at] != '\0' && at + 8 < kPathBytes) {
        g_dumpPath[at] = txtPath[at];
        ++at;
    }
    if (at >= 4) { at -= 4; }  // drop ".txt"
    const char* ext = ".dmp";
    for (int i = 0; i < 4; ++i) { g_dumpPath[at++] = ext[i]; }
    g_dumpPath[at] = '\0';

    HANDLE h = openForFaultPath(g_dumpPath);
    if (h == INVALID_HANDLE_VALUE) { return; }
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = ::GetCurrentThreadId();
    mei.ExceptionPointers = ep;
    mei.ClientPointers = FALSE;
    g_miniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), h,
                        MiniDumpWithDataSegs, (ep != nullptr) ? &mei : nullptr, nullptr,
                        nullptr);
    ::CloseHandle(h);
}

// THE STACK WALK IS BEST EFFORT, AND MUST NEVER BE ABLE TO KILL THE PROCESS
// IT IS DOCUMENTING. That is not a general principle applied for neatness; it
// is a fix for a crash observed in the field (B9D41A8D, 0.64.0).
//
// The faulting instruction was the CALL to RtlCaptureStackBackTrace itself,
// at crash_handler.cpp:402 - the branch reached only when there is no
// exception context, which is exactly how reportAbsorbedFault arrives when
// soapy_enum_proc reports an enumeration child dying. A call instruction
// faults while PUSHING ITS RETURN ADDRESS, so the stack it was about to walk
// had no room left: this path runs on a PPL worker thread owned by the
// std::async device scan, not on the main thread or a thread this code
// created, and it is the one caller that reaches here with a nearly spent
// stack.
//
// The report is deliberately written INCREMENTALLY, most valuable first - the
// header, the signature and the application context are already on disk by
// the time this runs. So the correct answer to a fault here is a stack
// section that says it could not be taken, not a dead process and no report
// at all. The irony of the crash reporter being the thing that crashed is
// worth one guard.
// AND THE GUARD WAS NOT ENOUGH, which is field report "crash cascade.exe @
// captureFramesGuarded" (0.96.3, Windows 10.0.22631).
//
// Same shape as B9D41A8D above and the same caller - an enumeration child died,
// reportAbsorbedFault ran on the std::async worker thread of the scanSoapy
// lambda with no exception context of its own, and the fallback below walked
// that worker's own nearly-spent stack. The __try did not save it, and could
// not: a STACK OVERFLOW leaves no room for the exception dispatcher either, so
// the second-chance fault kills the process at the same instruction the first
// one happened on. A guard that needs stack cannot guard a stack overflow.
//
// So the guard is now structural rather than only __try:
//
//   1. `mayWalkCurrentThread` false means the caller has said its own stack is
//      not the answer, and the current thread is never touched. An absorbed
//      CHILD-PROCESS fault is exactly that case: the child died, this process
//      did not, and the frames of whichever worker noticed describe the
//      noticing and not the fault. See reportAbsorbedChildFault.
//   2. THE HEADROOM IS MEASURED BEFORE THE CALL. GetCurrentThreadStackLimits
//      gives the committed low bound of this thread's stack; the distance from
//      it to the current frame is how much is left. Below kStackWalkMarginBytes
//      the walk is refused rather than attempted, because attempting it is what
//      crashed. A refusal costs a stack section that says it could not be
//      taken; attempting it costs the report AND the process.
//   3. A SUPPLIED CONTEXT IS THE ONLY STACK WALKED. A null or zeroed
//      ContextRecord used to fall through to "walk whatever thread is running
//      this handler", silently substituting one thread's story for another's -
//      which is how this fault reached the unguarded call in the first place.
//      A caller that supplies EXCEPTION_POINTERS is asking for THAT stack, and
//      gets no frames rather than somebody else's.
// `skipReporterFrames`: frames to leave out of the walk of the CURRENT thread (no exception context): the reporter's own - this function, writeReport and
// the handler that called it (three) - so that a walk made for an abort, a terminate, a pure call or a bad parameter starts at the CRT's call and not at the
// crash reporter (field: 3 abort reports that all named captureFramesGuarded whatever aborted). The three are __declspec(noinline) so the count holds.
__declspec(noinline) int captureFramesGuarded(EXCEPTION_POINTERS* ep, bool mayWalkCurrentThread, int skipReporterFrames = 0) {
    __try {
        int n = 0;
        if (ep != nullptr) {
#if defined(_M_X64)
            // The FAULTING stack, not the handler's: unwound from the context
            // Windows captured at the moment of the fault. A context with no
            // stack pointer has nothing to unwind and says so with zero frames; one
            // whose instruction pointer is 0 (a call through a null pointer) is
            // walked from the return address the call pushed (walkFromContext).
            if (ep->ContextRecord != nullptr && (ep->ContextRecord->Rip != 0 || ep->ContextRecord->Rsp != 0)) {
                std::memcpy(&g_walkContext, ep->ContextRecord, sizeof(CONTEXT));
                n = walkFromContext(&g_walkContext, g_frames, kMaxFrames);
            }
#endif
            return n;
        }
        if (!mayWalkCurrentThread) { return 0; }
        // No exception context (terminate, purecall, invalid parameter, abort):
        // the handler runs on the offending thread, so its own stack IS the
        // answer - provided there is enough of it left to ask the question.
        if (!stackHeadroomIsSafe()) { return 0; }
        n = static_cast<int>(
            ::RtlCaptureStackBackTrace(static_cast<ULONG>(skipReporterFrames), static_cast<ULONG>(kMaxFrames),
                                       reinterpret_cast<PVOID*>(g_frames), nullptr));
        return n;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Still here, and still worth having: it catches the bad frame pointer
        // and the unreadable context, which are recoverable. It is the stack
        // overflow it cannot catch, and the headroom check above is what stands
        // in for it.
        return 0;
    }
}

// The reporter's own frames at the top of a walk of the calling thread: captureFramesGuarded, writeReport, and the handler (onTerminate, onAbortSignal,
// onPureCall, onInvalidParameter) that called it. All three are never inlined (__declspec(noinline); the handlers are called through a pointer).
constexpr int kReporterFrames = 3;

// The C/C++ runtime's and the system's own modules: a frame in one of these is "how the program was ended", not "what ended it".
bool isRuntimeModule(const char* name) {
    if (name == nullptr) { return false; }
    static const char* const kPrefixes[] = {"ucrtbase", "vcruntime", "msvcp", "msvcr", "concrt", "ntdll", "kernelbase", "kernel32", "api-ms-"};
    for (const char* p : kPrefixes) {
        std::size_t i = 0;
        for (; p[i] != '\0'; ++i) {
            char c = name[i];
            if (c == '\0') { break; }
            if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
            if (c != p[i]) { break; }
        }
        if (p[i] == '\0') { return true; }
    }
    return false;
}

// WHAT A CHILD PROCESS'S ABSORBED FAULT ADDS TO A REPORT, and what it takes
// away. Present (non-null) only on the reportAbsorbedChildFault path: the fault
// happened in ANOTHER PROCESS, so this one has no frames to offer and no
// minidump worth writing, and the two facts that do identify it - what the
// child died of and which attempt it was - go in the process block.
struct ChildFault {
    unsigned long exitCode = 0;
    int attempt = 0;
    // Hashed into the signature in place of the (absent) faulting module, so
    // one child death does not group with every other of its exit code. Null
    // keeps the old "?". See reportAbsorbedChildFault.
    const char* signatureTag = nullptr;
};

// The whole report, written incrementally so a deadlock in the unwinder still
// leaves the identifying half on disk. See the file header.
__declspec(noinline) void writeReport(const char* reason, unsigned long code, std::uintptr_t faultAddr,
                                      EXCEPTION_POINTERS* ep, const ChildFault* child = nullptr) {
    if (!g_enabled || g_crashDir[0] == '\0') { return; }

    const long seq = ::InterlockedIncrement(&g_reportSeq);
    buildReportPath(g_reportPath, kPathBytes, "crash-", seq);

    Emit e;
    e.h = openForFaultPath(g_reportPath);
    if (e.h == INVALID_HANDLE_VALUE) { return; }
    g_openReport = e.h;

    // A MODULE MAPPED SINCE THE TABLE WAS LAST REFRESHED is named here, before
    // the address is resolved: the signature, the `address:` line and the
    // frames below would otherwise be bare numbers for the very code that most
    // needs a name (a vendor DLL a probe mapped itself - the 2026-10-01 ASIO
    // driver). See adoptModuleContaining for why this is allowed on this path.
    // A no-op for an address the table already covers, and for address 0.
    adoptModuleContaining(faultAddr);

    // WHICH FRAME NAMES AN ABORT (field: three abort reports that all read "captureFramesGuarded", whatever aborted). The four endings that arrive with no
    // exception context - std::terminate, a pure call, a bad CRT parameter and abort() - are reported from inside the handler the CRT called, so the
    // address the handler can see (its own return address) is in the C runtime and the first frames of a walk are the reporter's own. The walk is made
    // HERE, before the header, skipping the reporter's three frames; the signature, the `address:` line and the head of the stack section then name the
    // first frame that is not the C/C++ runtime's (ucrtbase, vcruntime, msvcp, ntdll, kernel): the code that aborted. Every abort cause therefore has
    // its own group, and one cause is one group on every Windows build (the runtime's offsets differ per build, the program's do not). When no such
    // frame is found the address is the handler's, as before.
    int preWalked = -1;
    std::uintptr_t namedAddr = faultAddr;
    if (ep == nullptr && child == nullptr && code >= 0xE0000003ul && code <= 0xE0000006ul) {
        preWalked = captureFramesGuarded(nullptr, true, kReporterFrames);
        for (int i = 0; i < preWalked; ++i) { adoptModuleContaining(static_cast<std::uintptr_t>(g_frames[i])); }
        int pick = -1;
        for (int i = 0; i < preWalked && pick < 0; ++i) {
            DiagModule m;
            std::uintptr_t off = 0;
            if (resolveAddress(static_cast<std::uintptr_t>(g_frames[i]), m, off) && !isRuntimeModule(m.name)) { pick = i; }
        }
        if (pick >= 0) {
            for (int i = pick; i < preWalked; ++i) { g_frames[i - pick] = g_frames[i]; }
            preWalked -= pick;
            namedAddr = static_cast<std::uintptr_t>(g_frames[0]);
        }
    }

    DiagModule fm;
    std::uintptr_t foff = 0;
    const bool resolved = resolveAddress(namedAddr, fm, foff);
    char sig[17];
    const char* sigModule = resolved ? fm.name : "?";
    // A fault in no module at all hashes the process's own tag when it has one
    // (the enumeration child's walk or driver), not the "?" every such fault
    // shares: see CrashHandlerConfig::unresolvedSignatureTag.
    if (!resolved && g_unresolvedTag[0] != '\0') { sigModule = g_unresolvedTag; }
    if (child != nullptr && child->signatureTag != nullptr && child->signatureTag[0] != '\0') {
        sigModule = child->signatureTag;
    }
    crashSignatureRaw(code, sigModule, foff, sig);

    // THE HEADER. Every "name: value" line below is inventoried in
    // crashReportFieldNames() and documented in PRIVACY.md, and
    // tests/test_crash_capture.cpp compares the two as SETS, both ways,
    // against a report from a real fault. A line added here without being
    // added there fails that test rather than shipping undocumented.
    e.str("kind: crash\n");
    e.str("reason: ");
    e.str(reason);
    // What this process is (CrashHandlerConfig::reasonSuffix): empty in every
    // process but the enumeration child, where it names the driver and the
    // attempt. Bytes copied in on the healthy path; nothing is formatted here.
    e.str(g_reasonSuffix);
    e.str("\ncode: 0x");
    e.hex(code, 8);
    e.str("\naddress: ");
    e.addr(namedAddr);
    e.str("\nsignature: ");
    e.str(sig);
    e.str("\nthread: ");
    e.dec(::GetCurrentThreadId());
    e.str("\n");
    writeContextBlock(e);

    e.str("--- stack (thread ");
    e.dec(::GetCurrentThreadId());
    e.str(") ---\n");
    // A CHILD-PROCESS FAULT NEVER WALKS. The frames of whichever of this
    // process's threads noticed the death describe the noticing, not the fault
    // - and walking them is what crashed the parent in the 0.96.3 report. The
    // reason string, the child's exit code and the attempt number are the whole
    // of what this process knows, and they are worth more than a stack of the
    // observer.
    const int nFrames = (child != nullptr) ? 0 : (preWalked >= 0 ? preWalked : captureFramesGuarded(ep, true));
    // The same naming for every frame the walk found: a late-mapped DLL is
    // usually the top of the stack, not its only appearance.
    for (int i = 0; i < nFrames; ++i) {
        adoptModuleContaining(static_cast<std::uintptr_t>(g_frames[i]));
    }
    if (nFrames == 0) {
        // SAID, not left as an empty section. A stack section with no frames
        // and no explanation reads as "this fault had no stack", which is
        // never true; it means the walk could not be taken, and a reader needs
        // to know which of the two they are looking at.
        if (child != nullptr) {
            e.str("  (no frames: the fault was in a child process, so this "
                  "process has no stack to show)\n");
        } else {
            e.str("  (no frames: the stack could not be walked)\n");
        }
    }
    for (int i = 0; i < nFrames; ++i) {
        e.str("  ");
        e.addr(static_cast<std::uintptr_t>(g_frames[i]));
        e.str("\n");
    }

    // THE PROCESS BLOCK: two facts a reader asked for and the report could
    // not answer. "uptime-sec" is how long the session had run - a fault 45 s
    // after a rate change and one three hours in are different bugs at the
    // same address. "fault-thread-own" is whether the faulting thread was one
    // of ours: any frame of the walked stack inside the main executable
    // means our code is somewhere beneath the fault; none means a thread a
    // vendor driver created and ran entirely in its own code, which is where
    // the 0.88.0 RTL-SDR report could not be placed. Written AFTER the stack
    // because it is derived from it, and the header must reach disk before
    // the walk (see the file header); it is parsed by crash_upload.cpp and
    // sent as `uptimeSec` and `faultThreadOwn`.
    e.str("--- process ---\nuptime-sec: ");
    e.dec(processUptimeSec());
    e.str("\nfault-thread-own: ");
    if (nFrames == 0) {
        // A walk that could not be taken answers neither yes nor no.
        e.str("unknown");
    } else {
        bool own = false;
        for (int i = 0; i < nFrames && !own; ++i) {
            DiagModule m;
            std::uintptr_t off = 0;
            if (resolveAddress(static_cast<std::uintptr_t>(g_frames[i]), m, off) &&
                m.base == g_selfBase) {
                own = true;
            }
        }
        e.str(own ? "yes" : "no");
    }
    e.str("\n");
    // WHICH PLUGIN THE FAULT BELONGS TO, if any (plugin containment P1, docs 6.28): a plugin MODULE on the walked stack, else a plugin
    // whose guarded call was in flight on this thread. The PUBLIC id (an official plugin's catalogue id, a hash for any other), its
    // version and origin, and how it was found. Always written, `none` when no plugin is involved. Read from lock-free tables;
    // allocates nothing.
    {
        fault::Attribution a;
        (void)fault::attributeCrash(reinterpret_cast<const std::uintptr_t*>(g_frames), nFrames,
                                    static_cast<unsigned long>(::GetCurrentThreadId()), a);
        e.str("blamed-plugin: ");
        e.str(a.found ? a.id : "none");
        e.str("\nblamed-plugin-version: ");
        e.str(a.found && a.version[0] != '\0' ? a.version : "none");
        e.str("\nblamed-plugin-origin: ");
        e.str(a.found ? a.origin : "none");
        e.str("\nblamed-plugin-how: ");
        e.str(a.found ? a.how : "none");
        e.str("\nblamed-plugin-entry: ");
        e.str(a.found && a.entry[0] != '\0' ? a.entry : "none");
        e.str("\n");
        // A DEATH, NOT A SURVIVED FAULT: the crash-loop breaker's marker is told whose death this was (core/plugin_marker.hpp), so the next start
        // begins without the plugin. An absorbed fault (the process went on) and a child's death are not this process's death.
        const bool survived = child != nullptr || reasonStartsWith(reason, kAbsorbedFaultReasonPrefix) ||
                              reasonStartsWith(reason, kAbsorbedPluginFaultReasonPrefix);
        if (a.found && !survived) { marker::blame(a.runId); }
    }
    // WHAT LED UP TO IT (field-early-warning, core/event_trail.hpp): the last thirty state
    // transitions, oldest first, as fixed words from the trail's closed tables. Formatted into a
    // static buffer - no allocation, no lock - like everything on this path; `none` for an empty
    // ring. It is parsed by crash_upload.cpp and sent as `context.trail`.
    {
        static char trailBuf[cascade::core::trail::kMaxFormatted];
        const std::size_t n = cascade::core::trail::format(trailBuf, sizeof(trailBuf));
        e.str("trail: ");
        e.str(n > 0 ? trailBuf : "none");
        e.str("\n");
    }
    // THE TWO FACTS A CHILD DEATH ACTUALLY CARRIES. In the process block rather
    // than the header because the header's field set is inventoried in
    // crashReportFieldNames() and compared BOTH WAYS against a report from a
    // real fault (tests/test_crash_capture.cpp) - a line that appears on one
    // path and not another would fail that comparison for every report that is
    // not a child death.
    if (child != nullptr) {
        e.str("child-exit-code: 0x");
        e.hex(child->exitCode, 8);
        e.str("\nchild-attempt: ");
        e.dec(static_cast<unsigned long>(child->attempt));
        e.str("\n");
    }

    writeModules(e);
    writeRing(e);
    g_openReport = INVALID_HANDLE_VALUE;
    ::CloseHandle(e.h);

    std::memcpy(g_lastPath, g_reportPath, kPathBytes);
    // NO MINIDUMP FOR A CHILD FAULT: a dump of this process's memory describes
    // the process that SURVIVED, and dumps are the most revealing artefact this
    // product can write (PRIVACY.md). One that cannot document the fault is not
    // worth the pages it would put on the user's disk.
    if (child == nullptr) { writeMinidump(ep, g_reportPath); }
}

void finish(unsigned long exitCode) {
    if (!g_exitAfterReport) { return; }
    // THE LOG FILE'S WRITER MAY STILL HOLD LINES (0.99.118: the file is written by a thread of its own; the report above already carries every line, from the ring). A bounded wait
    // on atomics alone, so the file holds what the report holds; a writer that is stuck on a disk costs this half second and no more.
    DiagLog::instance().waitForFileWrites(500);
    // TerminateProcess, not exit(): a CRT exit from a broken process runs
    // atexit handlers and static destructors over state that has already
    // failed once.
    ::TerminateProcess(::GetCurrentProcess(), exitCode);
}

// THE LINE FOR THE PARENT (CrashHandlerConfig::faultLineToStdout), written
// FIRST, before the report: whatever becomes of the report, the process that
// reads this one's stdout learns what it died of.
//
// BUILT WHOLE, THEN WRITTEN ONCE (review of 5e7b968). It used to go out in
// eight WriteFile calls, and any other thread writing to the same pipe - a
// vendor module's printf - landed between them: 7 of 8 staged runs carried
// that thread's bytes into the line, and so into the uploaded reason
// (tests/test_crash_second_fault.cpp, noisy-stdout). A single write of a line
// this short reaches the pipe in one piece. Two buffers, not one: this one is
// written only by the thread holding the fault path, the next only by the
// first thread that finds it cannot run - which may be a different thread at
// the same moment.
char g_faultLineBuf[512] = {};
char g_cannotRunLineBuf[512] = {};

void writeLineOnce(const Emit& built) {
    if (g_faultLine == INVALID_HANDLE_VALUE || built.len == 0) { return; }
    DWORD written = 0;
    ::WriteFile(g_faultLine, built.buf, static_cast<DWORD>(built.len), &written, nullptr);
}

void faultLine(const char* what, unsigned long code, std::uintptr_t addr) {
    if (g_faultLine == INVALID_HANDLE_VALUE) { return; }
    Emit e;
    e.buf = g_faultLineBuf;
    e.cap = sizeof(g_faultLineBuf);
    e.str(kFaultLinePrefix);
    e.str(what);
    e.str(" 0x");
    e.hex(code, 8);
    e.str(" at ");
    e.addr(addr);
    // The newline survives a truncation: without it the line runs into
    // whatever the pipe carries next.
    if (e.len + 1 >= e.cap) { e.len = e.cap - 2; }
    e.str("\n");
    writeLineOnce(e);
}

// THE HANDLER CANNOT RUN, and says so on the way out rather than vanishing.
// `sameThread` is a fault INSIDE the handler (this thread already holds the
// fault path); otherwise another thread's report did not finish within
// kOtherThreadWaitMs. Either way the process dies with 0xE0000002, as it
// always has - but the parent's line and the end of the half-written report
// now carry what this thread was about to report.
//
// Entered at most once: anything here that faults again comes straight back
// in, and the second arrival just terminates.
[[noreturn]] void handlerCannotRun(bool sameThread, const char* what, unsigned long code,
                                   std::uintptr_t addr) {
    if (::InterlockedIncrement(&g_cannotRunEntries) == 1) {
        const char* why = sameThread ? "second fault inside the crash handler"
                                     : "crash handler did not finish on another thread";
        if (g_faultLine != INVALID_HANDLE_VALUE) {
            Emit e;
            e.buf = g_cannotRunLineBuf;
            e.cap = sizeof(g_cannotRunLineBuf);
            e.str(kFaultLinePrefix);
            e.str(why);
            e.str(": ");
            e.str(what);
            e.str(" 0x");
            e.hex(code, 8);
            if (e.len + 1 >= e.cap) { e.len = e.cap - 2; }
            e.str("\n");
            writeLineOnce(e);
        }
        const HANDLE open = g_openReport;
        if (open != INVALID_HANDLE_VALUE) {
            Emit e;
            e.h = open;
            e.str("\n--- ");
            e.str(why);
            e.str(" ---\n");
            e.str(what);
            e.str(" 0x");
            e.hex(code, 8);
            e.str(" at ");
            e.addr(addr);
            e.str("\n");
        }
    }
    ::TerminateProcess(::GetCurrentProcess(), 0xE0000002ul);
    for (;;) { ::Sleep(INFINITE); }
}

// Every fatal entry point starts here: take the fault path, or report why it
// cannot be taken. Returns only when this thread holds it.
void enterFatal(const char* what, unsigned long code, std::uintptr_t addr) {
    const FaultPathEntry entry = acquireFaultPath(kOtherThreadWaitMs);
    if (entry == FaultPathEntry::Acquired) {
        // The faulting address is named BEFORE anything is written with it:
        // the line the enumeration child writes to its parent's pipe
        // (faultLine) and the stderr line both print it as module+offset, and
        // for code mapped since the table was last refreshed they used to
        // print a bare address - "cascade: fatal exception 0xC0000005 at
        // 0x00007FFF52E84E94" in the 0.99.57 field log. Only the thread that
        // holds the fault path may add to the table. See adoptModuleContaining.
        adoptModuleContaining(addr);
        return;
    }
    handlerCannotRun(entry == FaultPathEntry::SameThread, what, code, addr);
}

// THE GRAPHICS-FAULT MARKER (core/relaunch_marker.hpp): when the faulting module is a graphics-card vendor's driver, a five-line file is left in the
// per-machine folder, so that the next start draws without the graphics card. Written on the fault path, so: no allocation, no lock, no CRT stream -
// the text is formatted by hand into a stack buffer and written with one CreateFile/WriteFile (the same calls the report's fallback uses), and the
// module's time stamp is read from its mapped header under __try. The path and the count already in the file were prepared on the healthy path
// (installCrashHandlers). Written whether or not diagnostics reporting is on: it is the program's own memory of what its machine cannot do, it holds
// a module's file name, a count and two numbers, and it is never sent.
void noteGraphicsDriverFault(std::uintptr_t addr) {
    if (g_gfxMarkerPath[0] == '\0') { return; }
    DiagModule fm;
    std::uintptr_t off = 0;
    if (!resolveAddress(addr, fm, off) || !isGraphicsDriverModule(fm.name)) { return; }
    unsigned long stamp = 0;
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(fm.base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(fm.base + static_cast<std::uintptr_t>(dos->e_lfanew));
            if (nt->Signature == IMAGE_NT_SIGNATURE) { stamp = nt->FileHeader.TimeDateStamp; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        stamp = 0;
    }
    char text[256];
    Emit e;
    e.buf = text;
    e.cap = sizeof(text);
    e.str("module: ");
    e.str(fm.name);
    e.str("\ncount: ");
    e.dec(g_gfxMarkerPrevCount + 1);
    e.str("\nstamp: 0x");
    e.hex(stamp, 8);
    e.str("\nsize: 0x");
    e.hex(static_cast<unsigned long long>(fm.size), 8);
    e.str("\nnotice: pending\n");
    const HANDLE h = ::CreateFileA(g_gfxMarkerPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { return; }
    DWORD written = 0;
    ::WriteFile(h, text, static_cast<DWORD>(e.len), &written, nullptr);
    ::CloseHandle(h);
}

LONG WINAPI sehFilter(EXCEPTION_POINTERS* ep) {
    const unsigned long code =
        (ep != nullptr && ep->ExceptionRecord != nullptr)
            ? static_cast<unsigned long>(ep->ExceptionRecord->ExceptionCode)
            : 0ul;
    const auto addr =
        (ep != nullptr && ep->ExceptionRecord != nullptr)
            ? reinterpret_cast<std::uintptr_t>(ep->ExceptionRecord->ExceptionAddress)
            : 0u;
    const char* reason = "structured exception";
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION: reason = "access violation"; break;
        case EXCEPTION_STACK_OVERFLOW: reason = "stack overflow"; break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO: reason = "integer divide by zero"; break;
        case EXCEPTION_ILLEGAL_INSTRUCTION: reason = "illegal instruction"; break;
        case 0xE06D7363ul: reason = "unhandled c++ exception"; break;
        default: break;
    }
    enterFatal(reason, code, addr);
    noteGraphicsDriverFault(addr);
    faultLine(reason, code, addr);
    stderrAttribution(code, addr);
    writeReport(reason, code, addr, ep);
    finish(code != 0 ? code : 0xE0000001ul);
    // Production default: let the original exception continue to Windows, so
    // WER still behaves exactly as it always has on a user's machine. Any
    // filter that was already installed still gets its turn.
    releaseFaultPath();
    if (g_prevSehFilter != nullptr) { return g_prevSehFilter(ep); }
    return EXCEPTION_CONTINUE_SEARCH;
}

void onTerminate() {
    // The faulting address is this handler's own return site, which resolves
    // to the module whose exception escaped - which is the useful half.
    void* here = _ReturnAddress();
    enterFatal("std::terminate", 0xE0000003ul, reinterpret_cast<std::uintptr_t>(here));
    faultLine("std::terminate", 0xE0000003ul, reinterpret_cast<std::uintptr_t>(here));
    writeReport("std::terminate", 0xE0000003ul, reinterpret_cast<std::uintptr_t>(here), nullptr);
    finish(0xE0000003ul);
    // The report is already written, so the SIGABRT net must not write a
    // second one for the same fault: stand it down and let the process die
    // exactly the way it always did.
    std::signal(SIGABRT, SIG_DFL);
    releaseFaultPath();
    if (g_prevTerminate != nullptr && g_prevTerminate != &onTerminate) { g_prevTerminate(); }
    ::abort();
}

// THE NET UNDER std::set_terminate, and it is not decoration.
//
// MSVC's set_terminate installs a PER-THREAD handler ("each thread is in
// charge of its own termination handling"), so the one installed on the main
// thread does not apply to a thread this application never created - which is
// exactly the case the terminate registration exists for: a vendor SDR driver
// throwing out of its own stream-read thread. Measured, not assumed: with only
// set_terminate installed, an exception escaping a std::thread killed the
// process with 0xC0000409 (__fastfail from the default terminate's abort) and
// left no report at all.
//
// abort() is where every one of those paths converges, on whatever thread they
// happen on, and a SIGABRT handler IS process-wide - the UCRT's abort() raises
// SIGABRT before it fast-fails. So this catches the default terminate on any
// thread, a failed assert, and a direct abort().
void __cdecl onAbortSignal(int) {
    void* here = _ReturnAddress();
    const char* reason = "abort (std::terminate on a thread with no handler, or a direct abort)";
    enterFatal("abort", 0xE0000006ul, reinterpret_cast<std::uintptr_t>(here));
    faultLine("abort", 0xE0000006ul, reinterpret_cast<std::uintptr_t>(here));
    writeReport(reason, 0xE0000006ul, reinterpret_cast<std::uintptr_t>(here), nullptr);
    finish(0xE0000006ul);
    ::_exit(3);
}

void __cdecl onPureCall() {
    void* here = _ReturnAddress();
    enterFatal("purecall", 0xE0000004ul, reinterpret_cast<std::uintptr_t>(here));
    faultLine("purecall", 0xE0000004ul, reinterpret_cast<std::uintptr_t>(here));
    writeReport("purecall", 0xE0000004ul, reinterpret_cast<std::uintptr_t>(here), nullptr);
    finish(0xE0000004ul);
    std::signal(SIGABRT, SIG_DFL);  // see onTerminate: one fault, one report
    releaseFaultPath();
    ::abort();
}

void __cdecl onInvalidParameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int,
                                uintptr_t) {
    // The wide-character arguments are DELIBERATELY dropped: they are only
    // populated in a debug CRT, and formatting them would mean a CRT call on
    // the fault path for a string that is empty in every shipped build.
    void* here = _ReturnAddress();
    enterFatal("invalid parameter", 0xE0000005ul, reinterpret_cast<std::uintptr_t>(here));
    faultLine("invalid parameter", 0xE0000005ul, reinterpret_cast<std::uintptr_t>(here));
    writeReport("invalid parameter", 0xE0000005ul, reinterpret_cast<std::uintptr_t>(here),
                nullptr);
    finish(0xE0000005ul);
    std::signal(SIGABRT, SIG_DFL);  // see onTerminate: one fault, one report
    releaseFaultPath();
    ::abort();
}
#endif  // _WIN32

}  // namespace

void installCrashHandlers(const CrashHandlerConfig& cfg) {
#if defined(_WIN32)
    g_enabled = cfg.enabled;
    g_minidump = cfg.minidump;
    g_exitAfterReport = cfg.exitAfterReport;

    // THE REASON'S TAIL and THE SIGNATURE'S STAND-IN for an unresolved fault,
    // rendered by the caller and copied into fixed storage here, on the healthy
    // path: printable ASCII, cut to what fits. Replaced (and so cleared) by
    // every install, like the rest of the configuration.
    copyPrintable(g_reasonSuffix, kReasonSuffixBytes, cfg.reasonSuffix);
    copyPrintable(g_unresolvedTag, kSignatureTagBytes, cfg.unresolvedSignatureTag);

    // THE GRAPHICS-FAULT MARKER's path and its count so far, for noteGraphicsDriverFault: only for a real session (the caller hands a reports folder
    // to a session that may write; a tool or a helper process hands none). Healthy path: this allocates and reads a file.
    g_gfxMarkerPath[0] = '\0';
    g_gfxMarkerPrevCount = 0;
    if (!cfg.crashDir.empty()) {
        const std::string markerPath = graphicsFaultMarkerPath();
        if (!markerPath.empty() && markerPath.size() < kPathBytes) {
            std::memcpy(g_gfxMarkerPath, markerPath.c_str(), markerPath.size() + 1);
            g_gfxMarkerPrevCount = readGraphicsFaultMarker(markerPath).count;
        }
    }

    // REMEMBERED EVEN WHEN DISABLED, and NOT created: a session that starts
    // with diagnostics switched off must leave no directory behind, but the
    // Settings toggle has to have somewhere to put a report if the user turns
    // it on mid-session. The path is a string; the directory is what "off
    // means off" is about.
    g_crashDir[0] = '\0';
    if (!cfg.crashDir.empty()) {
        std::size_t n = cfg.crashDir.size();
        if (n > kPathBytes - 1) { n = kPathBytes - 1; }
        std::memcpy(g_crashDir, cfg.crashDir.data(), n);
        g_crashDir[n] = '\0';
    }
    if (cfg.enabled && g_crashDir[0] != '\0') {
        // CREATED HERE, on the healthy path, so no fault path ever has to.
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(cfg.crashDir), ec);
        if (ec && !std::filesystem::is_directory(std::filesystem::path(cfg.crashDir))) {
            // Nowhere to write means capture is OFF, not attempted-and-failed
            // from inside a broken process.
            g_enabled = false;
            g_crashDir[0] = '\0';
        }
    } else {
        g_enabled = false;
    }
    // The NT path the fault path opens the report on, without the heap - see
    // prepareNtCrashDir. Built whether or not capture is on, because the
    // Settings toggle can turn it on mid-session (setCrashCaptureEnabled
    // builds it again then).
    prepareNtCrashDir();
    // The parent's line (faultLineToStdout). The handle as it is NOW: the
    // enumeration child's stdout is the pipe its parent reads.
    g_faultLine = INVALID_HANDLE_VALUE;
    if (cfg.faultLineToStdout) {
        const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (out != nullptr) { g_faultLine = out; }
    }

    // The stack-headroom API the frame capture consults, resolved HERE because
    // GetProcAddress from a fault handler is a call into the loader the
    // handler's own contract forbids. See stackHeadroomIsSafe().
    resolveStackLimitsApi();

    // The module snapshot the fault path searches. Refreshed again by the
    // application after anything that loads code; this is just the floor.
    if (moduleCount() == 0) { refreshModuleTable(); }
    // The one ntdll entry point the fault path needs to NAME a module mapped
    // after that snapshot (adoptModuleContaining), looked up here because
    // GetProcAddress from a handler is a call into the loader.
    prepareModuleAdoption();
    // Our own image, for the process block's fault-thread-own line. A module
    // handle IS its base address; read here on the healthy path.
    g_selfBase = reinterpret_cast<std::uintptr_t>(::GetModuleHandleW(nullptr));

    if (g_minidump && g_miniDumpWriteDump == nullptr) {
        // Resolved NOW. LoadLibrary from a fault handler takes the loader lock.
        HMODULE dbghelp = ::LoadLibraryA("dbghelp.dll");
        if (dbghelp != nullptr) {
            g_miniDumpWriteDump = reinterpret_cast<MiniDumpWriteDumpFn>(
                reinterpret_cast<void*>(::GetProcAddress(dbghelp, "MiniDumpWriteDump")));
        }
    }

    // Four separate registrations, because they are four separate failure
    // paths and any one of them can be missing without the others noticing.
    const LPTOP_LEVEL_EXCEPTION_FILTER prev = ::SetUnhandledExceptionFilter(&sehFilter);
    if (prev != &sehFilter) { g_prevSehFilter = prev; }
    const std::terminate_handler prevT = std::set_terminate(&onTerminate);
    if (prevT != &onTerminate) { g_prevTerminate = prevT; }
    ::_set_invalid_parameter_handler(&onInvalidParameter);
    ::_set_purecall_handler(&onPureCall);
    // The net under the per-thread terminate handler. See onAbortSignal.
    std::signal(SIGABRT, &onAbortSignal);
#elif defined(__linux__)
    posix_detail::install(cfg);
#else
    (void)cfg;
#endif
}

void setCrashCaptureEnabled(bool enabled, bool minidump) {
#if defined(_WIN32)
    g_enabled = enabled && g_crashDir[0] != '\0';
    // Switched ON mid-session: the directory was deliberately not created at
    // install time, so create it now, on this healthy path, rather than
    // discovering from inside a broken process that there is nowhere to write.
    if (g_enabled) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(g_crashDir), ec);
        if (ec && !std::filesystem::is_directory(std::filesystem::path(g_crashDir))) {
            g_enabled = false;
        }
    }
    prepareNtCrashDir();
    g_minidump = minidump;
    if (g_minidump && g_miniDumpWriteDump == nullptr) {
        HMODULE dbghelp = ::LoadLibraryA("dbghelp.dll");
        if (dbghelp != nullptr) {
            g_miniDumpWriteDump = reinterpret_cast<MiniDumpWriteDumpFn>(
                reinterpret_cast<void*>(::GetProcAddress(dbghelp, "MiniDumpWriteDump")));
        }
    }
#elif defined(__linux__)
    posix_detail::setEnabled(enabled, minidump);
#else
    (void)enabled;
    (void)minidump;
#endif
}

std::string lastCrashReportPath() {
#if defined(_WIN32)
    return std::string(g_lastPath);
#elif defined(__linux__)
    return posix_detail::lastReportPath();
#else
    return std::string();
#endif
}

std::string activeCrashDir() {
#if defined(_WIN32)
    // BOTH questions in one answer, on purpose - see the header. An armed
    // directory is a directory AND the switch being on; either half alone is
    // not consent to write there.
    if (!g_enabled) { return std::string(); }
    return std::string(g_crashDir);
#elif defined(__linux__)
    return posix_detail::activeDir();
#else
    return std::string();
#endif
}

namespace {

// The process-id field of "crash-<stamp>-<pid>-<seq>.txt", or false when `name`
// is not shaped like a crash report's. Read from the RIGHT, because the stamp
// in front of it is two fields on Windows (YYYYMMDD-HHMMSS) and one on Linux
// (epoch seconds) while the last two fields mean the same on both.
bool reportNamePid(const std::string& name, unsigned long long& pid) {
    static const std::string kHead = "crash-";
    static const std::string kTail = ".txt";
    if (name.size() <= kHead.size() + kTail.size()) { return false; }
    if (name.compare(0, kHead.size(), kHead) != 0) { return false; }
    if (name.compare(name.size() - kTail.size(), kTail.size(), kTail) != 0) { return false; }
    const std::string stem = name.substr(0, name.size() - kTail.size());
    const std::size_t seqDash = stem.rfind('-');
    if (seqDash == std::string::npos || seqDash + 1 >= stem.size()) { return false; }
    const std::size_t pidDash = stem.rfind('-', seqDash - 1);
    if (pidDash == std::string::npos || pidDash + 1 >= seqDash) { return false; }
    // Digits and nothing else in either field, or this is somebody's file.
    for (std::size_t i = pidDash + 1; i < stem.size(); ++i) {
        if (i == seqDash) { continue; }
        if (stem[i] < '0' || stem[i] > '9') { return false; }
    }
    pid = std::strtoull(stem.substr(pidDash + 1, seqDash - pidDash - 1).c_str(), nullptr, 10);
    return true;
}

// Is the head of this report a whole crash report that is NOT an absorbed
// vendor fault? Only the header is read: kind, reason and signature are the
// first lines the writer emits, and the first thing the writer emits before it
// does anything that could stop it.
bool isWholeFatalReportHead(const std::string& head) {
    bool sawKind = false;
    bool sawSignature = false;
    bool absorbed = false;
    std::size_t pos = 0;
    while (pos < head.size()) {
        std::size_t eol = head.find('\n', pos);
        const bool complete = eol != std::string::npos;
        if (!complete) { eol = head.size(); }
        std::string line = head.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r') { line.pop_back(); }
        pos = eol + 1;
        if (line.rfind("--- ", 0) == 0) { break; }
        if (line == "kind: crash") {
            sawKind = true;
        } else if (line.rfind("reason: ", 0) == 0) {
            const std::string reason = line.substr(8);
            // A fault the process SURVIVED is not the report of a death: an
            // absorbed vendor fault, or its report of a child process's death.
            absorbed = reasonStartsWith(reason.c_str(), kAbsorbedFaultReasonPrefix) ||
                       reasonStartsWith(reason.c_str(), kAbsorbedPluginFaultReasonPrefix) ||
                       reasonStartsWith(reason.c_str(), kChildDeathReasonPrefix) ||
                       reasonStartsWith(reason.c_str(), "child process fault (contained)");
        } else if (complete && line.rfind("signature: ", 0) == 0) {
            const std::string sig = line.substr(11);
            bool hex = sig.size() == 16;
            for (const char c : sig) {
                const bool digit = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') ||
                                   (c >= 'a' && c <= 'f');
                if (!digit) { hex = false; }
            }
            sawSignature = hex;
        }
    }
    return sawKind && sawSignature && !absorbed;
}

}  // namespace

bool crashReportWrittenByProcess(const std::string& crashDir, unsigned long pid,
                                 std::chrono::system_clock::time_point notBefore) {
    if (crashDir.empty() || pid == 0) { return false; }
    namespace fs = std::filesystem;
    std::error_code ec;
    // File times are on their own clock; this is the portable way to put one
    // on the system clock (C++20's clock_cast is not in every standard library
    // this builds against yet).
    const auto fileNow = fs::file_time_type::clock::now();
    const auto sysNow = std::chrono::system_clock::now();
    // Slack for file systems that keep coarse timestamps (FAT: two seconds).
    constexpr auto kSlack = std::chrono::seconds(2);

    fs::directory_iterator it(fs::path(crashDir), ec);
    const fs::directory_iterator end;
    for (; !ec && it != end; it.increment(ec)) {
        unsigned long long namePid = 0;
        if (!reportNamePid(it->path().filename().string(), namePid)) { continue; }
        if (namePid != static_cast<unsigned long long>(pid)) { continue; }

        std::error_code tec;
        const auto written = it->last_write_time(tec);
        if (tec) { continue; }
        const auto writtenSys =
            sysNow + std::chrono::duration_cast<std::chrono::system_clock::duration>(
                         written - fileNow);
        if (writtenSys + kSlack < notBefore) { continue; }

        std::ifstream in(it->path(), std::ios::binary);
        if (!in) { continue; }
        char buf[4096];
        in.read(buf, sizeof(buf));
        const std::string head(buf, static_cast<std::size_t>(in.gcount()));
        if (isWholeFatalReportHead(head)) { return true; }
    }
    return false;
}

void reportAbsorbedFault(const char* reason, unsigned long code, const void* faultAddress,
                         void* exceptionPointers) {
#if defined(_WIN32)
    // THE SAME FAULT PATH AS THE FATAL HANDLERS (F204602B5329B268): it writes
    // into the same static buffers, so it must hold the same writer. A fatal
    // fault on ANOTHER thread while this report is written waits for it and
    // then reports its own; one on THIS thread is a fault inside the report
    // writer and is named as that. Before, this path had a latch of its own,
    // so an absorbed report and a fatal one could build their paths in the
    // same g_reportPath at once. A report already being written on this
    // thread, or one that never finished on another, means this one is not
    // written - the old latch's answer, kept.
    if (acquireFaultPath(kOtherThreadWaitMs) != FaultPathEntry::Acquired) { return; }
    writeReport(reason != nullptr ? reason : "absorbed fault", code,
                reinterpret_cast<std::uintptr_t>(faultAddress),
                static_cast<EXCEPTION_POINTERS*>(exceptionPointers));
    releaseFaultPath();
#elif defined(__linux__)
    // No POSIX equivalent of EXCEPTION_POINTERS: every absorbed-fault caller
    // on this platform reports the calling thread's own stack, exactly as
    // reportAbsorbedFault(..., exceptionPointers=nullptr) already does on
    // Windows.
    (void)exceptionPointers;
    posix_detail::reportAbsorbed(reason, code, faultAddress);
#else
    (void)reason;
    (void)code;
    (void)faultAddress;
    (void)exceptionPointers;
#endif
}

void reportAbsorbedChildFault(const char* reason, unsigned long childExitCode, int attempt,
                              const char* signatureTag) {
#if defined(_WIN32)
    // The same writer as every other report - see reportAbsorbedFault.
    if (acquireFaultPath(kOtherThreadWaitMs) != FaultPathEntry::Acquired) { return; }
    ChildFault child;
    child.exitCode = childExitCode;
    child.attempt = attempt;
    child.signatureTag = signatureTag;
    // faultAddr 0 and ep nullptr, deliberately: the address that faulted is in
    // another process's address space and means nothing in this one. The
    // signature therefore groups on the reason and the code, which is what
    // distinguishes one child death from another.
    writeReport(reason != nullptr ? reason : "child process fault (contained)", childExitCode,
                0u, nullptr, &child);
    releaseFaultPath();
#elif defined(__linux__)
    posix_detail::reportAbsorbedChild(reason, childExitCode, attempt, signatureTag);
#else
    (void)reason;
    (void)childExitCode;
    (void)attempt;
    (void)signatureTag;
#endif
}

int captureFramesForTest(void* exceptionPointers, bool mayWalkCurrentThread) {
#if defined(_WIN32)
    return captureFramesGuarded(static_cast<EXCEPTION_POINTERS*>(exceptionPointers),
                                mayWalkCurrentThread);
#elif defined(__linux__)
    // exceptionPointers has no POSIX meaning (see reportAbsorbedFault above);
    // the only property this hook can exercise here is the
    // mayWalkCurrentThread half of the Windows contract.
    (void)exceptionPointers;
    return posix_detail::captureFramesForTest(mayWalkCurrentThread);
#else
    (void)exceptionPointers;
    (void)mayWalkCurrentThread;
    return 0;
#endif
}

void holdFaultPathForTest() {
#if defined(_WIN32)
    (void)acquireFaultPath(0);
#elif defined(__linux__)
    posix_detail::holdFaultPathForTest();
#endif
}

// ---------------------------------------------------------------------------
// The test hook. Four real faults, one per registration.
// ---------------------------------------------------------------------------
namespace {

struct PureBase;
void pokePureVirtual(PureBase* b);

struct PureBase {
    PureBase() { pokePureVirtual(this); }
    virtual ~PureBase() = default;
    virtual void nowhere() = 0;
};
struct PureDerived : PureBase {
    void nowhere() override {}
};

// Out of line and un-optimised so the compiler cannot devirtualise the call
// away: during PureBase's constructor the dynamic type IS PureBase, and
// PureBase::nowhere has no body, so this reaches _purecall.
//
// GCC NEEDS THIS TOO, not just MSVC - found the hard way porting this test to
// Linux. At -O3, GCC proves that calling a pure virtual during PureBase's own
// construction is guaranteed undefined behaviour and replaces the ENTIRE
// virtual dispatch with a direct call to abort() in a ".cold" clone -
// skipping the vtable indirection and __cxa_pure_virtual entirely. A debugger
// backtrace at the resulting abort() showed `raiseTestFault(...) [clone
// .cold]` calling `abort()` directly, with no frame for pokePureVirtual, the
// vtable, or __cxa_pure_virtual anywhere in it - proof the call itself was
// deleted, not merely inlined. That devirtualisation is exactly what this
// out-of-line function exists to prevent, and only the MSVC half of the
// guard was ever applied.
#if defined(_MSC_VER)
#pragma optimize("", off)
#elif defined(__clang__)
#pragma clang optimize off
#elif defined(__GNUC__)
__attribute__((optimize("O0")))
#endif
void pokePureVirtual(PureBase* b) { b->nowhere(); }
#if defined(_MSC_VER)
#pragma optimize("", on)
#elif defined(__clang__)
#pragma clang optimize on
#endif

}  // namespace

// CASCADE_UBSAN_EXEMPT: the access violation below IS undefined behaviour, raised
// on purpose to prove the handler writes its report. UndefinedBehaviorSanitizer's
// null check would report it first and end the process before the fault happens
// (core/ubsan_exempt.hpp). Nothing else in this file is exempt.
CASCADE_UBSAN_EXEMPT void raiseTestFault(TestFaultKind kind) {
    switch (kind) {
        case TestFaultKind::AccessViolation: {
            // volatile so the store is really emitted rather than folded into
            // a compile-time trap the handler would never see.
            volatile int* p = reinterpret_cast<volatile int*>(0);
            *p = 1;
            break;
        }
        case TestFaultKind::Terminate: {
            // An exception ESCAPING A THREAD - the path a vendor SDR driver
            // takes when it throws out of a stream read.
            std::thread t([] { throw std::runtime_error("deliberate test fault"); });
            t.join();
            break;
        }
        case TestFaultKind::PureCall: {
            PureDerived d;
            (void)d;
            break;
        }
        case TestFaultKind::InvalidParameter: {
#if defined(_WIN32)
            // _get_osfhandle with an out-of-range descriptor invokes the CRT's
            // invalid-parameter handler, which by default kills the process
            // without ever raising an exception the SEH filter could see.
            volatile int fd = 12345;
            (void)::_get_osfhandle(fd);
#elif defined(__linux__)
            // glibc has no CRT invalid-parameter fail-fast to invoke; see
            // crash_handler_posix.hpp for the closest honest equivalent this
            // exercises instead. [[noreturn]], so nothing here falls through.
            posix_detail::raiseInvalidParameterTestFault();
#endif
            break;
        }
    }
    std::abort();  // reached only if the fault above failed to happen
}

}  // namespace cascade::core
