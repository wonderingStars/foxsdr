// user_wait.hpp - a wait on a PERSON, made on the new window's thread, is not a freeze of that thread.
//
// A file or folder dialog, and a link or folder handed to the system (a SmartScreen or elevation question may sit in front of it), keep the window thread
// for as long as somebody takes to answer. The classic window brackets each in a user-paced watchdog pause (gui/shell_open.hpp); these are the same two
// brackets for this window. The hooks are the window watchdog's (window_watch.cpp sets them at start and clears them at stop); empty in a test or a tool
// that has no watchdog, and the calls then simply run.
//
//   shellOpen - for ShellExecute: made on a worker thread while this thread goes on taking the messages sent to it, so Windows never calls the window
//               hung while the person is still reading the question.
//   dialog    - for a dialog that runs its own message loop on this thread.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef FOXSDR_SLINT_USER_WAIT_HPP
#define FOXSDR_SLINT_USER_WAIT_HPP

#include <functional>
#include <string>

#include "gui/shell_open.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace foxsdr::slintwait {

inline cascade::gui::ShellPauseHooks& hooks() {
    static cascade::gui::ShellPauseHooks h;
    return h;
}

inline bool shellOpen(const std::function<bool()>& call) { return cascade::gui::runShellOpenResponsive(hooks(), call); }

inline bool dialog(const std::function<bool()>& call) { return cascade::gui::runShellOpen(hooks(), call); }

#if defined(_WIN32)
// "open" this file, folder or address with the system's own program, inside shellOpen. NOASYNC as the classic window passes it: the thread the call is made on
// ends when the call returns.
inline bool openWithShell(const std::wstring& target) {
    return shellOpen([&target] {
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOASYNC;
        sei.lpVerb = L"open";
        sei.lpFile = target.c_str();
        sei.nShow = SW_SHOWNORMAL;
        return ::ShellExecuteExW(&sei) != FALSE;
    });
}
#endif

}  // namespace foxsdr::slintwait

#endif  // FOXSDR_SLINT_USER_WAIT_HPP
