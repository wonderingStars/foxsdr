// A DLL THAT ENDS THE PROCESS IT IS LOADED INTO, for tests/test_win_exit_record.cpp and the end-to-end run of the
// Windows exit record (0.99.119): what a prebuilt library inside a plugin does when it calls exit() or ExitProcess().
//
// IT IS BUILT TWICE (tests/CMakeLists.txt). `exit_probe_mt` links the C runtime STATICALLY, as every published plugin
// does (the plugins' CMakeLists sets CMAKE_MSVC_RUNTIME_LIBRARY to MultiThreaded): its exit() is its OWN copy of the
// C runtime's, which runs nothing the application registered. `exit_probe_md` shares ucrtbase with the application,
// which is what a vendor DLL built the ordinary way does.
//
// BUILT WITH CASCADE_EXIT_PROBE_PLUGIN it is also a real plugin: it exports cascade_plugin_query, so FoxSDR's own
// loader takes it, and it calls exit(0) from a thread of its own a while after the application has started drawing.
// Only the end-to-end run uses that.
//
// The calls go through a volatile function pointer and are followed by a volatile write, so that neither can become a
// tail jump: the frame of the DLL's own function has to be on the stack for the report to name this module.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifdef _WIN32
#include <windows.h>

#include <cstdlib>

namespace {
volatile int g_after = 0;
}

extern "C" __declspec(dllexport) __declspec(noinline) void exitProbeExit(int code) {
    void (*volatile leave)(int) = &std::exit;
    leave(code);
    g_after = code;
}

extern "C" __declspec(dllexport) __declspec(noinline) void exitProbeExitProcess(int code) {
    void(WINAPI * volatile leave)(UINT) = &::ExitProcess;
    leave(static_cast<UINT>(code));
    g_after = code;
}

#if defined(CASCADE_EXIT_PROBE_PLUGIN)
#include "plugin_abi.h"

namespace {

DWORD WINAPI leaveLater(LPVOID) {
    char text[16] = {};
    DWORD ms = 20000;
    if (::GetEnvironmentVariableA("FOXSDR_EXIT_PROBE_MS", text, sizeof(text)) != 0) {
        ms = static_cast<DWORD>(std::strtoul(text, nullptr, 10));
    }
    ::Sleep(ms);
    exitProbeExit(0);
    return 0;
}

// A decoder that does nothing: the plugin is here to be LOADED, and to leave.
int g_instance = 0;
void* decoderCreate(uint32_t) { return &g_instance; }
void decoderProcess(void*, const float*, size_t) {}
int32_t decoderPollText(void*, char*, size_t) { return 0; }
void decoderDestroy(void*) {}

const CascadeDecoderApi kDecoder = {
    static_cast<uint32_t>(sizeof(CascadeDecoderApi)), 0u, &decoderCreate, &decoderProcess, &decoderPollText, &decoderDestroy,
};
const CascadeCapabilityEntry kCapabilities[] = {
    {CASCADE_CAP_DECODER, static_cast<uint32_t>(sizeof(CascadeDecoderApi)), &kDecoder},
};
const CascadePluginDesc kDesc = {
    static_cast<uint32_t>(sizeof(CascadePluginDesc)), CASCADE_PLUGIN_ABI_VERSION, "Exit Probe", "1.0.0", "FoxSDR tests",
    "PolyForm-Noncommercial-1.0.0", CASCADE_CAP_DECODER, 1u, kCapabilities,
};

}  // namespace

extern "C" CASCADE_PLUGIN_EXPORT const CascadePluginDesc* cascade_plugin_query(uint32_t hostAbiVersion) {
    if (hostAbiVersion != CASCADE_PLUGIN_ABI_VERSION) { return nullptr; }
    // The thread is started from the query the host makes while loading, never from DllMain.
    static const HANDLE leaver = ::CreateThread(nullptr, 0, &leaveLater, nullptr, 0, nullptr);
    (void)leaver;
    return &kDesc;
}
#endif  // CASCADE_EXIT_PROBE_PLUGIN
#endif  // _WIN32
