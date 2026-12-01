// session_end_watch.hpp - Windows saying it is ending the session, heard by a window that has no message handler of its own (lane E26).
//
// The classic window subclasses its window and sees WM_ENDSESSION there (gui/win_frame.cpp). The new window is Slint's, whose own message handler
// does not act on it: Windows then ends the process from outside, with no teardown, and only the sentinel - which Windows may end first - can say
// why. This installs a WH_CALLWNDPROC hook on the CALLING thread (the one that owns the windows), which sees the message without changing what
// anything does with it, and calls noteWindowsSessionEnding() for a WM_ENDSESSION whose wParam says the session really is ending.
//
// Windows only; elsewhere install() does nothing and answers false (a Linux session end arrives as a signal, which the programs handle).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SESSION_END_WATCH_HPP
#define CASCADE_CORE_SESSION_END_WATCH_HPP

namespace cascade::core {

// What both windows do when Windows says the session is ending: the sentinel is told (breadcrumb::noteSessionEnding) and the run's own record gets
// its `session-ending` line (core/run_mark.hpp), waited for at most runmark::Writer::kMarkBound - Windows may end the process any time after the
// message returns, and nothing after that is certain to run.
void noteWindowsSessionEnding();

class SessionEndWatch {
public:
    SessionEndWatch() = default;
    ~SessionEndWatch() { remove(); }
    SessionEndWatch(const SessionEndWatch&) = delete;
    SessionEndWatch& operator=(const SessionEndWatch&) = delete;

    bool install();   // on the calling thread; true when the hook is in
    void remove();
    bool installed() const { return hook_ != nullptr; }

private:
    void* hook_ = nullptr;
};

}  // namespace cascade::core

#endif  // CASCADE_CORE_SESSION_END_WATCH_HPP
