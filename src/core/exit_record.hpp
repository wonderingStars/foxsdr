// exit_record.hpp - the application writes down how it ended (0.99.78, Linux; 0.99.119, Windows).
//
// WINDOWS (0.99.119). The watcher is told the exit code by the system, and field reports of 0.99.117 and 0.99.118 were exit code 0 from a program that was
// drawing: nothing said whether it had called exit(), had called ExitProcess(), or had been ended with TerminateProcess. So it records that an exit call of
// its own ran and who asked (core/breadcrumb.hpp, ExitCaller): an atexit hook for exit() and a return from main, and a TLS callback in the executable for
// ExitProcess, which includes the exit() of a module with its own copy of the C runtime. Nothing is recorded for TerminateProcess, with Diagnostics off, or
// once the shutdown has reached its last stage (the ordinary quit). The watcher words it (core/sentinel.hpp, sentinelExitRecordLine).
//
// LINUX. WHY. A Linux sentinel is its application's CHILD (core/sentinel_host_posix.cpp), and the
// kernel gives a process's exit status to its parent only: waitid(2) answers ECHILD for any
// other process. Field report A0E0967441A8E6B4 (0.99.75, Ubuntu 24.04, an AppImage) ended in
// the phase "creating the window" and could say only `code: unknown`. So the application says
// how it ended itself, into the one place the watcher can read after it has gone - the shared
// page (core/breadcrumb.hpp, `noteExit`):
//
//   - exit() and return from main: an on_exit hook records the STATUS (glibc; on another C
//     library nothing is registered and the report says no record was found);
//   - a signal that would end the process with nothing in the way (SIGHUP, SIGINT, SIGQUIT,
//     SIGTERM, SIGPIPE): a handler records the number, restores the default disposition and
//     raises the signal again, so the process ends exactly as it would have, with the exit
//     status the shell and the kernel see unchanged. A signal somebody had chosen to ignore
//     or handle (a disposition other than the default) is left alone;
//   - the fault signals are recorded by the crash handler (crash_handler_posix.cpp), which
//     already catches them.
//
// WHAT NO RECORD MEANS: SIGKILL (the out-of-memory killer, `kill -9`), which cannot be caught,
// or an _exit() from a place that does not record. The report says that nothing was found and
// which sources were asked; it does not guess.
//
// The writes are one relaxed store into a page that already exists, so they are safe in a
// signal handler. The hook and the handlers are installed only where a watcher can exist
// (main.cpp, with the sentinel). A no-op on every platform but Linux and Windows.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_EXIT_RECORD_HPP
#define CASCADE_CORE_EXIT_RECORD_HPP

namespace cascade::core {

// Idempotent. Call once, from the main thread, before the sentinel is started.
void installExitRecording();

}  // namespace cascade::core

#endif  // CASCADE_CORE_EXIT_RECORD_HPP
