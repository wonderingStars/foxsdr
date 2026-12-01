// stall_watch.hpp - A TEST'S OWN WATCHDOG (CF3, 0.99.118).
//
// Hangs of the slow-radio tests were seen on a loaded PC and not explained,
// because nothing said where the threads were. While a Watch is alive, a step
// that outlives its limit has EVERY OTHER THREAD'S STACK printed, once, with
// names from the PDB; the same print can be asked for at the moment a wait gives
// up (dumpAllThreads). Each thread is suspended only while its frames are walked,
// and nothing is allocated or printed while it is. Windows x64 only; elsewhere a
// slow step is still said, without stacks. Test code.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
// (windows.h first)
#include <dbghelp.h>
#include <tlhelp32.h>
#pragma comment(lib, "dbghelp.lib")
#endif

namespace stallwatch {

inline void dumpAllThreads(const char* why) {
    static std::mutex one;
    std::lock_guard<std::mutex> only(one);
    std::printf("---- STALL DUMP: %s ----\n", why);
#if defined(_WIN32) && defined(_M_X64)
    const HANDLE self = ::GetCurrentProcess();
    static const bool symbols = [] {
        ::SymSetOptions(SYMOPT_UNDNAME | SYMOPT_LOAD_LINES | SYMOPT_DEFERRED_LOADS);
        return ::SymInitialize(::GetCurrentProcess(), nullptr, TRUE) != FALSE;
    }();
    if (symbols) { (void)::SymRefreshModuleList(self); }
    std::vector<DWORD> ids;
    const HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry)) {
            if (entry.th32OwnerProcessID == ::GetCurrentProcessId() && entry.th32ThreadID != ::GetCurrentThreadId()) { ids.push_back(entry.th32ThreadID); }
        }
        ::CloseHandle(snapshot);
    }
    // EVERY THREAD IS WALKED FIRST, NAMES COME AFTER: reading the PDB's names takes seconds on a loaded PC, and the stacks wanted are those of the stall.
    struct Walked {
        DWORD id = 0;
        int count = 0;
        DWORD64 frames[40] = {};
    };
    std::vector<Walked> walked(ids.size());  // (made before any thread is suspended: nothing is allocated while one is)
    for (std::size_t t = 0; t < ids.size(); ++t) {
        const DWORD id = ids[t];
        walked[t].id = id;
        const HANDLE thread = ::OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
        if (thread == nullptr) { continue; }
        DWORD64* const frames = walked[t].frames;
        int& count = walked[t].count;
        if (::SuspendThread(thread) != static_cast<DWORD>(-1)) {
            CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (::GetThreadContext(thread, &context)) {
                while (count < 40 && context.Rip != 0) {
                    frames[count++] = context.Rip;
                    DWORD64 base = 0;
                    const PRUNTIME_FUNCTION function = ::RtlLookupFunctionEntry(context.Rip, &base, nullptr);
                    if (function == nullptr) {  // a leaf: the return address is at the top of the stack
                        DWORD64 next = 0;
                        SIZE_T got = 0;
                        if (!::ReadProcessMemory(self, reinterpret_cast<const void*>(context.Rsp), &next, sizeof(next), &got) || got != sizeof(next)) { break; }
                        context.Rip = next;
                        context.Rsp += 8;
                        continue;
                    }
                    PVOID handlerData = nullptr;
                    DWORD64 establisher = 0;
                    (void)::RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &handlerData, &establisher, nullptr);
                }
            }
            (void)::ResumeThread(thread);
        }
        ::CloseHandle(thread);
    }
    for (const Walked& one : walked) {
        const DWORD64* const frames = one.frames;
        std::printf("  thread %lu:\n", static_cast<unsigned long>(one.id));
        for (int i = 0; i < one.count; ++i) {
            char storage[sizeof(SYMBOL_INFO) + 512] = {};
            SYMBOL_INFO* const symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 511;
            DWORD64 offset = 0;
            IMAGEHLP_MODULE64 module{};
            module.SizeOfStruct = sizeof(module);
            const bool haveModule = symbols && ::SymGetModuleInfo64(self, frames[i], &module);
            const bool haveName = symbols && ::SymFromAddr(self, frames[i], &offset, symbol);
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD column = 0;
            const bool haveLine = symbols && ::SymGetLineFromAddr64(self, frames[i], &column, &line);
            const char* file = haveLine ? line.FileName : "";
            if (const char* slash = std::strrchr(file, '\\')) { file = slash + 1; }
            std::printf("    %s!%s  %s:%lu\n", haveModule ? module.ModuleName : "?", haveName ? symbol->Name : "?", file,
                        haveLine ? static_cast<unsigned long>(line.LineNumber) : 0ul);
        }
    }
#else
    std::printf("  (no stacks on this platform)\n");
#endif
    std::printf("---- END OF STALL DUMP ----\n");
}

namespace detail {

struct Entry {
    std::string what;
    std::chrono::steady_clock::time_point deadline;
    unsigned long long id = 0;
    bool dumped = false;
};

struct State {
    std::mutex mutex;
    std::vector<Entry> active;
    unsigned long long next = 0;
    int dumping = 0;                  // dumps the watcher has begun and not finished
    std::condition_variable dumped;   // ...told here
};

// Never destroyed: the watcher thread outlives main's statics.
inline State& state() {
    static State* const s = [] {
        State* const made = new State;
        std::thread([made] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                std::string due;
                {
                    std::lock_guard<std::mutex> lk(made->mutex);
                    const auto now = std::chrono::steady_clock::now();
                    for (Entry& e : made->active) {
                        if (!e.dumped && now >= e.deadline) {
                            e.dumped = true;
                            due = e.what;
                            ++made->dumping;
                            break;
                        }
                    }
                }
                if (!due.empty()) {
                    dumpAllThreads(due.c_str());
                    {
                        std::lock_guard<std::mutex> lk(made->mutex);
                        --made->dumping;
                    }
                    made->dumped.notify_all();
                }
            }
        }).detach();
        return made;
    }();
    return *s;
}

}  // namespace detail

class Watch {
public:
    Watch(const char* what, long long limitMs) : what_(what), limitMs_(limitMs), began_(std::chrono::steady_clock::now()) {
        detail::State& s = detail::state();
        std::lock_guard<std::mutex> lk(s.mutex);
        id_ = ++s.next;
        s.active.push_back(detail::Entry{std::string(what) + " outlived " + std::to_string(limitMs) + " ms", began_ + std::chrono::milliseconds(limitMs), id_, false});
    }
    ~Watch() {
        detail::State& s = detail::state();
        {
            // A dump begun is finished before the test goes on: a program that ends straight after the slow step would cut it off.
            std::unique_lock<std::mutex> lk(s.mutex);
            s.active.erase(std::remove_if(s.active.begin(), s.active.end(), [this](const detail::Entry& e) { return e.id == id_; }), s.active.end());
            s.dumped.wait(lk, [&s] { return s.dumping == 0; });
        }
        const long long took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began_).count();
        if (took >= limitMs_) { std::printf("    SLOW STEP: %s took %lld ms (watched for %lld ms)\n", what_, took, limitMs_); }
    }
    Watch(const Watch&) = delete;
    Watch& operator=(const Watch&) = delete;

private:
    const char* what_;
    long long limitMs_;
    std::chrono::steady_clock::time_point began_;
    unsigned long long id_ = 0;
};

}  // namespace stallwatch
