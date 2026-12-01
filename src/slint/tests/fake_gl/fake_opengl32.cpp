// fake_opengl32.cpp - A GRAPHICS DRIVER THAT CANNOT START, for tests only (drive_gfx_fallback_run.cpp).
//
// foxsdr-slint.exe and slint_cpp.dll import opengl32.dll by name, and opengl32.dll is not one of Windows' KnownDLLs, so a copy of the
// program in a scratch folder with THIS file beside it, named opengl32.dll, loads this one instead of the system's. No graphics driver
// is touched: pixel formats and the plain (dummy) context are answered here, and the one thing that fails is what failed on the
// field PC (report 6A57922110FDDF3D, 28 November 2026): creating the real context. No line of the program is changed to inject this.
//
// FOXSDR_FAKE_GL, read at each call:
//   refuse         wglCreateContextAttribsARB answers NULL with the field PC's error, 0xC0072095: Slint's OpenGL renderer panics with
//                  "Cannot create OpenGL context" and the process ends with a fast-fail (0xC0000409) - the field trace
//   crash          the same call jumps to address 0 instead: an access violation under slint_cpp.dll, the shape of "crash @ main"
//   (unset)        refuse
// A "+die-in-fallback" suffix also ends a process that carries the fallback mark (FOXSDR_GFX_FALLBACK) with an access violation a moment
// after it loads: the second fault, on the software renderer, which no OpenGL call could inject (that renderer makes none).
// FOXSDR_FAKE_GL_DIE_WHEN=<file>: the program (never its start-up guard) is ended with an access violation as soon as that file exists -
// the test makes it when the window has said it started, so a crash AFTER the start needs no timing.
//
// It is built into its own folder and is never beside any other executable of the build, and no packaging step can see it.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#define _GDI32_   // this file DEFINES the wgl functions wingdi.h would otherwise declare as imports
#include <windows.h>

#include <cstdio>
#include <cstring>

namespace {

bool modeHas(const char* word) {
    char v[128] = {0};
    const DWORD n = ::GetEnvironmentVariableA("FOXSDR_FAKE_GL", v, sizeof(v));
    return n > 0 && n < sizeof(v) && std::strstr(v, word) != nullptr;
}

void say(const char* text) {
    const HANDLE h = ::GetStdHandle(STD_ERROR_HANDLE);
    if (h == nullptr || h == INVALID_HANDLE_VALUE) { return; }
    DWORD wrote = 0;
    ::WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &wrote, nullptr);
}

void jumpToNothing() {
    using Nothing = void (*)();
    volatile Nothing nothing = nullptr;
    nothing();
}

// The one plausible pixel format: 32-bit RGBA, double buffered, drawn to a window, with depth and stencil.
void fillFormat(PIXELFORMATDESCRIPTOR* p) {
    std::memset(p, 0, sizeof(*p));
    p->nSize = sizeof(*p);
    p->nVersion = 1;
    p->dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER | PFD_SUPPORT_COMPOSITION;
    p->iPixelType = PFD_TYPE_RGBA;
    p->cColorBits = 32;
    p->cRedBits = 8;
    p->cGreenBits = 8;
    p->cBlueBits = 8;
    p->cAlphaBits = 8;
    p->cDepthBits = 24;
    p->cStencilBits = 8;
}

HGLRC g_current = nullptr;
HDC g_currentDc = nullptr;

HGLRC WINAPI refusedCreateContextAttribs(HDC, HGLRC, const int*) {
    if (modeHas("crash")) {
        say("fake opengl32: wglCreateContextAttribsARB - jumping to address 0\n");
        jumpToNothing();
    }
    say("fake opengl32: wglCreateContextAttribsARB - refused (0xC0072095)\n");
    ::SetLastError(0xC0072095u);
    return nullptr;
}

const char* WINAPI extensionsString(HDC) { return "WGL_ARB_create_context WGL_ARB_create_context_profile WGL_ARB_extensions_string"; }

void WINAPI anyOtherProc() {}

DWORD WINAPI dieSoon(LPVOID) {
    // Two seconds after the load: long enough for the restarted program to have booted and reached its window's creation (where a restarted
    // program that wrongly started a guard of its own would have done so), and always before its window has "started", which takes three
    // seconds of the event loop after all of that.
    ::Sleep(2000);
    say("fake opengl32: the process that carries the fallback mark is ended with an access violation\n");
    jumpToNothing();
    return 0;
}

char g_dieWhen[MAX_PATH] = {0};

DWORD WINAPI dieWhenTheFileExists(LPVOID) {
    while (::GetFileAttributesA(g_dieWhen) == INVALID_FILE_ATTRIBUTES) { ::Sleep(50); }
    say("fake opengl32: the program is ended with an access violation, as asked\n");
    jumpToNothing();
    return 0;
}

}  // namespace

extern "C" {

// ---- what slint_cpp.dll imports ------------------------------------------------------------------------------------------------------
PROC WINAPI wglGetProcAddress(LPCSTR name) {
    if (name == nullptr) { return nullptr; }
    if (std::strcmp(name, "wglCreateContextAttribsARB") == 0) { return reinterpret_cast<PROC>(&refusedCreateContextAttribs); }
    if (std::strcmp(name, "wglGetExtensionsStringARB") == 0) { return reinterpret_cast<PROC>(&extensionsString); }
    if (std::strncmp(name, "wgl", 3) == 0) { return nullptr; }
    return reinterpret_cast<PROC>(&anyOtherProc);   // (the probe asks for glCreateShader only to see that there is one)
}
HGLRC WINAPI wglCreateContext(HDC) { return reinterpret_cast<HGLRC>(static_cast<INT_PTR>(1)); }
BOOL WINAPI wglDeleteContext(HGLRC) { return TRUE; }
BOOL WINAPI wglMakeCurrent(HDC dc, HGLRC ctx) {
    g_currentDc = dc;
    g_current = ctx;
    return TRUE;
}
HGLRC WINAPI wglGetCurrentContext() { return g_current; }
HDC WINAPI wglGetCurrentDC() { return g_currentDc; }
BOOL WINAPI wglShareLists(HGLRC, HGLRC) { return TRUE; }

// ---- what gdi32 calls for ChoosePixelFormat, DescribePixelFormat, SetPixelFormat, GetPixelFormat and SwapBuffers ------------------------
int WINAPI wglChoosePixelFormat(HDC, const PIXELFORMATDESCRIPTOR*) { return 1; }
int WINAPI wglDescribePixelFormat(HDC, int index, UINT bytes, PIXELFORMATDESCRIPTOR* out) {
    if (out != nullptr) {
        if (index != 1 || bytes < sizeof(PIXELFORMATDESCRIPTOR)) { return 0; }
        fillFormat(out);
    }
    return 1;   // the number of formats
}
BOOL WINAPI wglSetPixelFormat(HDC, int, const PIXELFORMATDESCRIPTOR*) { return TRUE; }
int WINAPI wglGetPixelFormat(HDC) { return 1; }
BOOL WINAPI wglSwapBuffers(HDC) { return TRUE; }

// ---- what foxsdr-slint.exe itself imports (the photo cache's texture hooks; none runs in a test) --------------------------------------
void WINAPI glTexImage2D(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) {}
void WINAPI glPixelStorei(unsigned, int) {}
void WINAPI glGenTextures(int n, unsigned* out) {
    for (int i = 0; i < n && out != nullptr; ++i) { out[i] = 0; }
}
void WINAPI glDeleteTextures(int, const unsigned*) {}
void WINAPI glBindTexture(unsigned, unsigned) {}
void WINAPI glTexParameteri(unsigned, unsigned, int) {}

}  // extern "C"

BOOL WINAPI DllMain(HINSTANCE self, DWORD why, LPVOID) {
    if (why != DLL_PROCESS_ATTACH) { return TRUE; }
    ::DisableThreadLibraryCalls(self);
    if (modeHas("die-in-fallback") && ::GetEnvironmentVariableA("FOXSDR_GFX_FALLBACK", nullptr, 0) != 0) {
        const HANDLE t = ::CreateThread(nullptr, 0, &dieSoon, nullptr, 0, nullptr);
        if (t != nullptr) { ::CloseHandle(t); }
    }
    const DWORD n = ::GetEnvironmentVariableA("FOXSDR_FAKE_GL_DIE_WHEN", g_dieWhen, sizeof(g_dieWhen));
    if (n > 0 && n < sizeof(g_dieWhen) && std::strstr(::GetCommandLineA(), "--first-frame-guard") == nullptr) {
        const HANDLE t = ::CreateThread(nullptr, 0, &dieWhenTheFileExists, nullptr, 0, nullptr);
        if (t != nullptr) { ::CloseHandle(t); }
    }
    return TRUE;
}
