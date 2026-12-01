// See session_end_watch.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/session_end_watch.hpp"

#include "core/breadcrumb.hpp"
#include "core/run_mark.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

namespace cascade::core {

void noteWindowsSessionEnding() {
    breadcrumb::noteSessionEnding();
    (void)runmark::Writer::global().note(runmark::Word::SessionEnding);
}

#if defined(_WIN32)

namespace {

// A SENT message, seen before the window's own procedure gets it. Nothing is changed and nothing swallowed: the next hook always runs.
LRESULT CALLBACK sessionEndHook(int code, WPARAM wParam, LPARAM lParam) {
    if (code >= 0 && lParam != 0) {
        const auto* m = reinterpret_cast<const CWPSTRUCT*>(lParam);
        // wParam FALSE is a shutdown somebody called off: it ends nothing.
        if (m->message == WM_ENDSESSION && m->wParam != 0) { noteWindowsSessionEnding(); }
    }
    return ::CallNextHookEx(nullptr, code, wParam, lParam);
}

}  // namespace

bool SessionEndWatch::install() {
    if (hook_ != nullptr) { return true; }
    hook_ = ::SetWindowsHookExW(WH_CALLWNDPROC, &sessionEndHook, nullptr, ::GetCurrentThreadId());
    return hook_ != nullptr;
}

void SessionEndWatch::remove() {
    if (hook_ == nullptr) { return; }
    (void)::UnhookWindowsHookEx(static_cast<HHOOK>(hook_));
    hook_ = nullptr;
}

#else

bool SessionEndWatch::install() { return false; }
void SessionEndWatch::remove() {}

#endif

}  // namespace cascade::core
