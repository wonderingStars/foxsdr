// update_setup_fixture - a stand-in for a running FoxSDR update setup, for tests/test_fetch_place.cpp and tests/test_update_setup.cpp.
//
//   update_setup_fixture <milliseconds> [<window title>]
//
// It stays running for that long and exits 0. With a title it also shows one top-level window of that title (on whatever desktop it was started on:
// the tests run on the hidden one) and pumps its messages. A test copies it to a name such as foxsdr-setup-9.9.9.exe, because what is being proven is
// what Windows says about a RUNNING program of that name: it is listed, its file cannot be replaced, and its window can be found.
//
// IT LINKS NOTHING OF FOXSDR'S, so a copy of it in an empty folder starts without a DLL beside it (a missing DLL would be a Windows dialog). It asks
// for no elevation (MSVC's default asInvoker manifest, 64-bit, so Windows' "this looks like an installer" rule does not apply), and the tests start it
// with CreateProcess, which never shows a prompt.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdlib>
#include <string>

int wmain(int argc, wchar_t** argv) {
    const DWORD total = argc > 1 ? static_cast<DWORD>(_wtoi(argv[1])) : 1000;
    HWND window = nullptr;
    if (argc > 2) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = ::GetModuleHandleW(nullptr);
        wc.lpszClassName = L"FoxSdrUpdateSetupFixture";
        ::RegisterClassW(&wc);
        window = ::CreateWindowExW(0, wc.lpszClassName, argv[2], WS_OVERLAPPEDWINDOW, 10, 10, 320, 200, nullptr, nullptr, wc.hInstance, nullptr);
        if (window == nullptr) { return 2; }
        ::ShowWindow(window, SW_SHOWNOACTIVATE);
    }
    const ULONGLONG until = ::GetTickCount64() + total;
    for (;;) {
        const ULONGLONG now = ::GetTickCount64();
        if (now >= until) { break; }
        const DWORD left = static_cast<DWORD>(until - now);
        (void)::MsgWaitForMultipleObjects(0, nullptr, FALSE, left < 20 ? left : 20, QS_ALLINPUT);
        MSG msg;
        while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }
    if (window != nullptr) { ::DestroyWindow(window); }
    return 0;
}
#else
int main() { return 0; }
#endif
