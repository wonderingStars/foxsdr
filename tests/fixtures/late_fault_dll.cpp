// A DLL THAT IS NOT MAPPED UNTIL SOMETHING ASKS FOR IT, and that faults when
// called - for tests/test_crash_late_module.cpp and the "late" stage of
// tests/fixtures/soapy_fault_module.cpp.
//
// WHY IT EXISTS. The crash handler searches a table of the modules that were
// mapped when it was last refreshed (core/diag_report.cpp), and the field has
// shown twice that a fault can land in code mapped AFTER that: a vendor's
// libusb behind a SoapySDR module (the table built at start-up could not name
// it), and, on 2026-10-01, a Native Instruments ASIO driver that RtAudio maps
// in the middle of SoapyAudio's probe - after the enumeration child had
// already refreshed its table for the vendor modules, so its report listed the
// faulting frames as nine bare addresses. A DLL loaded with LoadLibrary at the
// moment of the call is that shape in miniature. It is never linked against,
// and never put in a directory SoapySDR's loader or the test's own search path
// would map it from - that would load it BEFORE the table is refreshed and
// test nothing.
//
// IT ALSO WAITS (tests/test_crash_late_module.cpp, the freeze half). A freeze
// report is written by the hang watchdog, which resolves each frame against the
// same snapshot, so a GUI thread that is stuck INSIDE late-mapped code - a
// driver's wait, a plugin's join - showed bare addresses there too.
// lateFixtureBlock parks the calling thread in a wait the fixture's own frame
// sits above, which is what a thread blocked in a vendor DLL looks like.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifdef _WIN32
#include <windows.h>
#include <intrin.h>

extern "C" __declspec(dllexport) __declspec(noinline) void lateFixtureFault() {
    volatile int* p = nullptr;
    *p = 1;
}

// Blocks until `event` is signalled (or `ms` passes). The result is written
// through a volatile so the call cannot be folded into a tail jump: the frame
// of this function has to be on the stack for the report to name it.
extern "C" __declspec(dllexport) __declspec(noinline) unsigned long lateFixtureBlock(
    void* event, unsigned long ms) {
    volatile unsigned long r = ::WaitForSingleObject(static_cast<HANDLE>(event), ms);
    return r;
}

// BUSY inside this DLL until *release is non-zero (tests/test_gfx_freeze_marker.cpp): unlike the wait above, the thread's instruction pointer stays in
// this module - a driver spinning, the top frame of the field's driver freezes. No call leaves the loop (_mm_pause is an instruction).
extern "C" __declspec(dllexport) __declspec(noinline) unsigned long lateFixtureSpin(const volatile long* release) {
    unsigned long turns = 0;
    while (*release == 0) {
        _mm_pause();
        ++turns;
    }
    return turns;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
#endif
