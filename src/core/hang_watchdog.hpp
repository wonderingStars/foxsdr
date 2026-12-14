// hang_watchdog.hpp - the half a crash handler never catches.
//
// WHY THIS EXISTS AT ALL. Every fault this product has actually shipped was a
// hang, not a crash: a 120 s freeze while a CAT client was shut down, a map
// window that could not be closed, an audio stream that had died while every
// number on screen still read healthy. A crash handler would have caught none
// of them - the process was alive and, from its own point of view, fine. The
// only observable that distinguishes "busy" from "wedged" is whether the GUI
// thread comes back round its loop, so that is what is measured.
//
// WHY EVERY THREAD, NOT JUST THE STUCK ONE. A deadlock is only legible as a
// pair. "GUI thread is blocked in WaitForSingleObject" says nothing; "GUI
// thread waits on the CAT server's mutex while the CAT thread waits inside a
// socket close" is the bug, and it is only visible if both stacks are in the
// same report. So the watchdog suspends every thread in the process in turn,
// unwinds it, and resumes it.
//
// WHY IT IS SAFE TO USE MORE MACHINERY HERE THAN IN THE CRASH HANDLER. A hung
// process is not a corrupted one: the heap is intact, the loader is intact,
// nothing has faulted. The watchdog runs on its own thread and may allocate.
// The one thing it must not do is take a lock the hung threads might hold,
// which is why it never logs through the file path while capturing and never
// calls back into the application.
//
// AND THE LOCK THAT IS EASY TO MISS. Unwinding an x64 stack calls
// RtlLookupFunctionEntry, which reads the loader's inverted function table
// under an SRW lock LoadLibrary holds EXCLUSIVELY while inserting a module.
// Doing that with a thread SUSPENDED can wedge the process permanently - the
// diagnostic becoming the fault it was describing. So no thread is ever
// suspended across an unwind: the suspend window contains GetThreadContext and
// nothing else, and the walk happens afterwards. The report is also written
// incrementally, identifying half first, the same discipline
// crash_handler.cpp applies. See the phase-1 note in hang_watchdog.cpp.
//
// THE THRESHOLD, AND WHY 5 SECONDS.
//
//   - The GUI paces itself off vsync (glfwSwapInterval(1)), so the normal
//     interval between heartbeats is one display frame - 16.7 ms at 60 Hz.
//     5 s is 300 consecutive missed frames. Nothing that is merely slow gets
//     anywhere near it.
//   - The largest legitimate gap in a real run is start-up (GL context, font
//     atlas upload, first plugin scan), and it is MEASURED rather than
//     asserted from memory: `cascade --frames N` prints the worst heartbeat
//     gap it observed, and tests/test_diag_hang.cpp runs exactly that and
//     requires the measured worst gap to be under half this threshold. If a
//     future change makes a frame legitimately slow, that test goes red
//     before a user gets a false report.
//   - The real hangs above were 120 s and permanent. A threshold of 5 s
//     reports all of them, and reports them while the user is still looking
//     at the frozen window rather than after they have killed it.
//
// THE SHUTDOWN BUDGET, AND WHY THE TEARDOWN DOES NOT USE THOSE 5 SECONDS.
//
// The teardown deliberately runs UN-HEARTBEATEN, so a shutdown that wedges is
// reported like any other hang. That is not an oversight: the worst freeze
// this product ever shipped was 120 s inside a CAT client shutdown, and a
// watchdog stopped before the teardown would make that exact bug invisible.
//
// But the teardown is also where the deliberate bounded waits of 0.68.0 and
// after are spent. SoapySource::stop() will wait up to kControlLockWait
// (1.5 s) for the driver lock and then up to kVendorCallWait (1.5 s) for the
// one vendor call it makes with that lock held, and Pipeline::stop() up to
// kSourceJoinWait (3 s) for a source thread parked in a vendor read() - 6 s
// against a 5 s threshold, with nothing left at all for the DSP join, the
// config write, both ImGui shutdowns and GLFW. Even the first two of those,
// at 4.5 s, left only about 500 ms for the rest, and a field report proves
// that was already not enough: the threshold was crossed
// 478 ms after the second guard returned, and the watchdog filed a hang
// report against its OWN clean shutdown, naming the main thread as stuck in
// HangWatchdog::stop() - the join that was waiting for the capture being
// written. The application had already exited normally. Making every driver
// wait bounded made that false report near-certain on exactly the sessions
// the guards exist for.
//
// So the teardown gets its own, longer budget rather than being excused.
// AppWindow::run() calls beginShutdown() the instant the frame loop ends: it
// restarts the stall clock, so the teardown is measured from its own start
// rather than from the tail of the last frame, and raises the threshold to
// kShutdownThresholdMs. Nothing is paused, nothing is disarmed and the report
// path is untouched - a shutdown that genuinely wedges still crosses that
// budget and is still captured with every thread's stack, and threshold-ms in
// the report says which budget was in force. tests/test_shutdown_budget.cpp
// holds the arithmetic to every bounded wait it can FIND in the shipping
// source - not to a list of names it was given, which is how the third of
// them went uncounted the day it was added - and runs the shipped binary
// through both halves: a teardown longer than the frame threshold that must
// NOT report, and one longer than the shutdown budget that must.
//
// FALSE POSITIVES, and the three separate things that cause them:
//
//   1. A DEBUGGER at a breakpoint stops the GUI thread for as long as the
//      developer is reading. IsDebuggerPresent() suppresses reporting
//      outright - a break is not a hang.
//   2. A MODAL WINDOWS LOOP. Dragging or resizing the window, or holding a
//      system menu open, runs a nested message loop inside Windows and the
//      application's own loop does not turn over at all. This can legitimately
//      last minutes. GetGUIThreadInfo reports exactly this state
//      (GUI_INMOVESIZE / GUI_INMENUMODE / GUI_POPUPMENUMODE) and it is
//      suppressed.
//   2c. A NESTED LOOP THAT SETS NONE OF THOSE FLAGS. Pressing and holding a
//      caption button, or resting the pointer on the maximise button long
//      enough for Windows 11 to offer its snap layouts, parks the GUI thread
//      inside uxtheme's own tracking loop - reached through DefWindowProc,
//      which GLFW falls through to for every non-client message it does not
//      handle - and GUITHREADINFO has no bit for that state; its five flags
//      date from Windows 2000. One such stall of 5.4 s was reported and
//      uploaded as a hang on 2026-09-04, from a 0.75.0 build idling on the
//      signal generator, with the thread blocked in win32u.dll's message wait
//      the whole time. So the thread's own instruction pointer is consulted:
//      the application's frame loop only ever calls the NON-blocking
//      PeekMessage, and the only way its GUI thread can sit inside win32u's
//      wait syscalls for seconds is for a loop Windows owns to have taken the
//      thread over and gone idle in it. A stalled thread whose Rip is inside
//      win32u.dll is pumping, not hung, whatever the flags say - FOR AT MOST
//      kExcuseCapMs. The premise holds for message waits and fails for the rest
//      of win32u.dll, which is the user-mode end of every graphics-kernel call
//      (a driver's present and fence waits) and of SendMessage to another
//      thread's window; a freeze there was excused for as long as it lasted,
//      so the excuse is capped (see setExcuseCapMs, tests/test_excuse_cap.cpp).
//   2b. BLOCKING WORK THE APPLICATION ENTERS KNOWINGLY, which is WatchdogPause.
//      The paths that take it are named rather than described in the abstract,
//      because a mitigation nobody calls is not a mitigation. The first was
//      AppWindow::rescanPlugins(), which unloads and then LoadLibrary-s every
//      installed plugin on the GUI thread: twelve modules off a cold disk is a
//      legitimate multi-second gap. Five call sites take one today: that
//      rescan, the audio and microphone opens in gui/audio_open.hpp, shell
//      calls in gui/shell_open.hpp, and the display/minimise pause in
//      gui/present_grace.hpp. Anything added later that blocks the GUI thread
//      MUST take one too. `cascade --frames N` prints how many pauses the run
//      took and tests/test_diag_hang.cpp requires at least one, so this stops
//      being true loudly rather than quietly.
//      THERE ARE TWO KINDS, by who sets the pace of what is waited for. A pause
//      the APPLICATION paces - the rescan, the audio and microphone opens, the
//      display grace: code that is expected to finish - excuses a stall for at
//      most kExcuseCapMs, because the code that ends it runs on the GUI thread
//      and a freeze inside it would otherwise never be reported. A pause a
//      PERSON paces - the shell-open bracket, where the wait is somebody reading
//      an elevation or SmartScreen prompt - is pauseUser()/resumeUser() and is
//      NOT capped: a cap there would file the very false report (the field
//      report "hang ntdll.dll @ cascade::gui::AppWindow::launchInstaller") that
//      the bracket exists to stop. That bracket is the only user of the
//      uncapped kind, and tests/test_excuse_cap.cpp holds it to that. What it
//      leaves unreported, by design, is a shell call that never returns and shows
//      no dialog. See setExcuseCapMs().
//   2d. THE DISPLAY ITSELF STOPPING, which is not the application stopping.
//      A monitor switched off, a resolution change, a GPU driver reset, an
//      adapter switch or a remote session taking the desktop over all stall
//      PRESENTATION: glfwSwapBuffers does not return until the driver has
//      somewhere to present to, and on an AMD stack that wait has been measured
//      at over five seconds. Field report "hang ntdll.dll @
//      cascade::gui::AppWindow::run" (0.96.3, Windows 11 26200, atio6axx.dll,
//      1177 s uptime) is exactly that, and its log carries "GLFW error 65544:
//      Win32: Failed to query display settings" - GLFW's own account of the
//      display changing underneath it - immediately before the stall.
//
//      THE FIX IS NOT "IGNORE SwapBuffers", and that matters: an earlier
//      0.96.2 report also showed SwapBuffers on top and was a dead SDRplay
//      service, a real fault in this application's own dependency. What
//      distinguishes them is what is BENEATH the wait - a display driver or
//      OPENGL32 under the present call, or this application's own code - which
//      is what isDisplayPresentationStall() below decides, from the frames and
//      nothing else.
//
//      Three mitigations, in the order they should catch it. The application
//      takes a bounded WatchdogPause when it learns the display changed and
//      while its window is iconified (AppWindow::run), because a window that is
//      not being shown is not expected to present; and if a stall gets past
//      both, this classifies the report as kind "stall" rather than "hang" so
//      it does not group with, or be counted among, faults in this program.
//
//   3. THE WHOLE MACHINE STOPPING. Sleep, hibernate, or a VM being paused
//      freezes the watchdog thread too. The watchdog therefore checks its OWN
//      overshoot: if its 500 ms poll took longer than the threshold, the
//      process was not running and nothing is reported.
//   4. THE APPLICATION'S OWN TEARDOWN, which is the shutdown budget above -
//      and, at the very end of it, stop() itself. Once stop() has been asked
//      for, the GUI thread is inside it joining this thread; it is not
//      stalled, and a capture begun after that point can only describe the
//      watchdog. So the poll loop leaves rather than starting one. Nothing is
//      lost by that: a shutdown that really wedges never reaches stop() at
//      all, and is reported against the budget while it is still stuck.
//
// AND THE WORKERS (6.27). The same poll that watches the frame loop reads core/thread_beats.hpp's registry - a heartbeat for
// every long-lived worker thread - and a worker that misses its kind's budget gets a report of its own: the same file family
// (`hang-<pid>-w<N>.txt`, the `w` keeping it out of the sentinel's "a freeze report covers this ending" match, which is about
// the frame loop), the same every-thread capture with the WEDGED thread first, a header that names it (`thread:`,
// `thread-phase:`, `thread-wait:`, and `transmitting:` so a DSP wedge in the middle of a transmission says so), and a count in
// the health ledger (Recovered::ThreadWedge). Nothing is killed, nothing is restarted, nothing is paused: the debugger rule
// and the machine-asleep rule apply to the workers as they do to the frame loop; the pauses and the window's modal loops do
// not, because they are about the GUI thread. Several watchdogs in one process (the window's, the engine's control thread's,
// the headless stop's) all poll the registry and the registry's latch makes each wedge reported by exactly one of them.
//
// RECOVERY. A hang is reported once, and the watchdog then stays quiet until
// the heartbeat resumes. If the application comes back - and the 120 s CAT
// freeze did come back - the recovery is logged with the stall duration and
// the watchdog re-arms. The app is never killed; a diagnostic that terminated
// the user's session would be worse than the hang.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_HANG_WATCHDOG_HPP
#define CASCADE_CORE_HANG_WATCHDOG_HPP

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "core/relaunch_marker.hpp"
#include "core/thread_beats.hpp"

namespace cascade::core {

class HangWatchdog {
public:
    // See the header comment for the derivation. Milliseconds.
    static constexpr unsigned kDefaultThresholdMs = 5000;

    // How often the watchdog looks. Short enough that the reported stall
    // duration is meaningful, long enough to cost nothing. The wait is
    // INTERRUPTIBLE (see threadMain), so this is a polling interval and not a
    // floor on how long stop() takes.
    static constexpr unsigned kPollMs = 500;

    // The workers' monitor (thread_beats.hpp): if a poll arrives later than the poll interval by more than this, the process
    // lost time (a machine asleep, a paused VM) and every registration is re-armed instead of read. Smaller than the
    // smallest budget by a wide margin (10 s), larger than any scheduling hiccup a loaded machine produces.
    static constexpr unsigned kBeatsOvershootMs = 2000;

    // At most this many worker-wedge FILES are written per process, however many threads wedge (a stuck machine can wedge
    // all of them at once). Every wedge past it is still logged and still counted in the ledger.
    static constexpr unsigned kMaxWedgeReports = 8;

    // THE SHUTDOWN BUDGET. See the header comment for the field report that
    // forced it; the three numbers are the arithmetic that report exposed.
    //
    // The bounded waits on the shutdown path, in milliseconds. Traced
    // through gpsReader_.stop() and then pipeline_.stop(), each spent at
    // most once because the first abandonment condemns the device and every
    // later call on that path is skipped rather than attempted:
    //
    //   kOpenAbandonWait (1000, src/core/gps_reader.hpp) - a GPS worker
    //     still inside the port driver's open, waited for by
    //     GpsReader::stop() at the top of the teardown and then abandoned;
    //   kControlLockWait (1500, src/source/soapy_source.cpp) - the driver
    //     lock, waited for by SoapySource::stop() on the GUI thread;
    //   kVendorCallWait  (1500, src/source/soapy_source.cpp) - the
    //     abandonable deactivateStream inside stopLocked(), once that lock
    //     is held;
    //   kSourceJoinWait  (3000, src/core/pipeline.cpp) - the source thread,
    //     after both of the above.
    //
    // Copied rather than included, because all four are constants of
    // modules this one must not depend on - so
    // tests/test_shutdown_budget.cpp DISCOVERS every bounded wait declared
    // under src/ and goes red both when this number stops matching their sum
    // and when a wait appears that it has never been introduced to. That
    // second half is not hypothetical: the test's first version scanned for
    // the first and third of the three by name, the same change-set added
    // kVendorCallWait, and the sum still came out at the 4500 this constant
    // then held - green, and wrong, on the very first drift. The teardown's
    // cost and the threshold it had to fit inside had already drifted apart
    // over three releases because nothing related the two. (The GPS wait
    // was added the way the scan demands: found by name, classified here.)
    //
    // THE EIGHT NATIVE DRIVERS ADD NOTHING TO THIS NUMBER, and the
    // arithmetic is in tests/test_shutdown_budget.cpp beside their rows.
    // Exactly one source is installed in the pipeline at a time, so a
    // teardown spends ONE of these columns and never two: SoapySDR 3000 ms,
    // a native RTL-SDR 2000, a native HackRF 1350, a native Airspy R2/Mini
    // 1750, a native Airspy HF+ 1750, an SDRplay RSP 250, a native Mirics
    // 1750, a native RX888 2750, an ADALM-Pluto 2500 and an rtl_tcp client
    // 2500 (0.99.70: the same one bounded join). The worst is the one
    // charged above; the others are covered by it rather than added to it.
    // Re-derived when the Airspys were wired in (0.92.0) and again when the
    // last four were (0.93.0), and unchanged both times: every native column
    // is still inside SoapySDR's 3000.
    //
    // THE PLUTO IS THE ONE THAT NEARLY MOVED IT. Its column was 4500 while
    // its driver sent a CLOSE on the stream connection at teardown - past
    // Soapy's 3000, which would have taken this constant to 8500. The CLOSE
    // was dropped instead, because dropping the socket closes the capture
    // device anyway; the composition note in that test file carries the whole
    // argument and is the place to start if it ever has to come back.
    //
    // AND THE TRANSMITTER IS THE FIRST COLUMN THAT ADDS RATHER THAN REPLACES
    // (0.95.0), which is why this number moved for the first time since it
    // was derived. Exactly one SOURCE is installed at a time, so the native
    // columns above are mutually exclusive; a transmit sink is not one of
    // them. A Pluto transmitting while a SoapySDR receiver runs is two
    // devices across one teardown - Transmitter::kThreadJoinWait 500 plus
    // PlutoTx::kWriterJoinWait 1500 = 2000 ms, spent AS WELL AS the source
    // column's 3000. 7000 -> 9000, and kShutdownThresholdMs with it.
    //
    // AND THE CONFIG SAVE IS THE SECOND (0.97.2). Field report "hang
    // ntdll.dll @ cascade::core::ConfigStore::save" (0.96.3): the periodic
    // debounced save used to write the file synchronously ON the GUI thread,
    // which is also true of the two saves the teardown always performs (the
    // final-state save and the clean-exit marker, see AppWindow::run()) -
    // they simply never showed up here because "milliseconds in a healthy
    // run" was true until a slow or cloud-synced %APPDATA%, or an antivirus
    // holding the file, made it false. core/config_writer.hpp moves all three
    // off the GUI thread and gives the LAST one a single bounded, charged
    // wait at the very end of the teardown (ConfigWriter::kSaveBound, spent
    // once no matter how many saves were requested during the teardown,
    // because they coalesce to the last content - see that file). 9000 ->
    // 10500, and kShutdownThresholdMs with it.
    //
    // AND THE ENGINE'S CONTROL THREAD IS THE THIRD (the pump move's step P5, which starts it from AppWindow::run()):
    // shutdownQuiesce() stops it first, and stopControlThread() waits for the pass it is in - Engine::kControlJoinWait,
    // 3000 ms, the longest bound anything a pass can wait on has - before it joins. Spent once, at the top of the
    // teardown. 10500 -> 13500, and kShutdownThresholdMs with it.
    //
    // AND THE ENGINE'S WEB SERVER IS THE FOURTH (stage 5b, which moved it into the engine): shutdownQuiesce() stops the servers before it
    // stops the control thread, and WebServer::stop() waits for the handlers httplib cannot interrupt - a browser holding a request open
    // costs the whole of net::kClientIoTimeout, 10 s (measured on the application: teardown 9.8 s with a half-sent request held, 16 ms
    // without; docs/engine-stage4.md 6.10). The window used to stop the server in its destructor, AFTER watchdog_.stop(), where the same
    // wait cost the process its exit and nobody's budget. CAT's stop is bounded by its poll interval, a fraction of a second. Spent once.
    // 13500 -> 23500, and kShutdownThresholdMs with it.
    //
    // AND THE SOAPY STALL RESTART'S GIVE-BACK IS THE FIFTH: SoapySource::stop() and closeDevice() (lockForEscape) wait kControlLockWait for the
    // device lock and, when a stall restart is in flight and still holds it, kRestartGiveBack more (1500 ms: one of the restart's bounded
    // steps) for the restart to hand it back instead of condemning a healthy radio. Spent once, on the teardown thread, and only while a restart
    // really is in flight. 23500 -> 25000, and kShutdownThresholdMs with it.
    //
    // AND THE ISSUE REPORTS' BOUNDED FLUSH IS THE SIXTH (review of fix/freezes, finding 3b): the teardown itself raises issues (CatStop, CloseLeak, ReaderLeak), each filed by
    // a writer thread, and Engine::shutdownDrain() waits for writers in flight at most issue::kShutdownFlushWait, 250 ms, spent ONCE per process however many places
    // ask (the engine's destructor asks again; it finds the bound spent). Only while a write really is out. 25000 -> 25250, and kShutdownThresholdMs with it.
    //
    // AND THE I/Q DECODERS' THREADS ARE THE SEVENTH (0.99.119 lane J1B made them; 0.99.120 lane DT2 charges them): detachAndUnloadPlugins() asks every
    // plugin runner to end its decoder threads and then waits ONE window for all of them, PluginRunner::kIqStopWait, 3000 ms, for a thread that does not end;
    // and, only while the PC is keeping threads of the decoders' priority from running at all, PluginRunner::kIqStopStarvedExtra, 2000 ms more (a thread
    // that was not scheduled is not stuck, and its plugin is not switched off for that). Spent once, on the teardown thread, and only while a decoder
    // really is inside a call that does not return. 25250 -> 30250, and kShutdownThresholdMs with it.
    static constexpr unsigned kShutdownBoundedWaitsMs = 30250;

    // What the REST of the teardown gets: the DSP join, the crash-upload
    // cancel, queuing the teardown's two config saves (the WRITE is
    // ConfigWriter::kSaveBound above; requesting it is a string copy), both
    // ImGui shutdowns, glfwDestroyWindow and glfwTerminate. None of them has
    // a named bound and all of them together are milliseconds in a healthy
    // run - the field log that produced the false report crossed the old
    // threshold 478 ms after the last bounded guard returned. Three seconds
    // is six times that.
    static constexpr unsigned kShutdownReserveMs = 3000;

    // The threshold in force from beginShutdown() until stop(). At least
    // twice the worst LEGITIMATE shutdown (bounded waits plus reserve), so a
    // report written against it means something really did wedge rather than
    // that a guard was slow; and short enough that the report is written
    // while the user is still looking at a window that will not close.
    // tests/test_shutdown_budget.cpp pins the "at least twice". 24000 ->
    // 27000 with kShutdownBoundedWaitsMs's 9000 -> 10500 above (0.97.2).
    // (27000 -> 33000 with the control thread's join above: twice (13500 + kShutdownReserveMs 3000).)
    // (33000 -> 53000 with the web server's stop above: twice (23500 + kShutdownReserveMs 3000). THE COST, said plainly: a shutdown that
    // really wedges is reported 20 s later than it was. The alternative - leaving the threshold and counting 10 s the budget cannot see -
    // is the drift this test exists to stop; a stop that does not wait for a held request is the better cure and is not done.)
    // (53000 -> 56000 with the Soapy restart's give-back above: twice (25000 + kShutdownReserveMs 3000). THE COST, said plainly: a shutdown that
    // really wedges is reported 3 s later than it was.)
    // (56000 -> 56500 with the issue reports' flush above: twice (25250 + kShutdownReserveMs 3000).)
    // (56500 -> 66500 with the decoder threads' stop above: twice (30250 + kShutdownReserveMs 3000). THE COST, said plainly: a shutdown that really
    // wedges is reported 10 s later than it was.)
    static constexpr unsigned kShutdownThresholdMs = 66500;

    HangWatchdog() = default;
    ~HangWatchdog();

    HangWatchdog(const HangWatchdog&) = delete;
    HangWatchdog& operator=(const HangWatchdog&) = delete;

    // `reportDir` empty DISABLES on-disk capture: the watchdog still runs and
    // still logs a recovered stall to the ring, but writes no file. Starting
    // twice is a no-op; the first configuration wins until stop().
    void start(const std::string& reportDir, unsigned thresholdMs = kDefaultThresholdMs);

    // THE TEARDOWN'S OWN BUDGET, and the answer to a false report the product
    // filed against its own clean shutdown. Called once, from the GUI thread,
    // the instant the frame loop ends and before any teardown work runs.
    //
    // Two effects, and both are needed. The stall clock restarts, so the
    // teardown is measured from its own beginning rather than from whatever
    // was left of the last frame's interval; and the threshold becomes
    // `thresholdMs`, which is sized against the bounded waits the shutdown
    // path actually contains (kShutdownBoundedWaitsMs above).
    //
    // WHAT IT DELIBERATELY DOES NOT DO is pause or disarm anything. The
    // teardown still runs un-heartbeaten and still reports, because a
    // shutdown that wedges is the fault class this product ships most; it
    // simply gets judged against a budget it can meet. Idempotent, and safe
    // to call whether or not the watchdog is running.
    void beginShutdown(unsigned thresholdMs = kShutdownThresholdMs);

    // THE START-UP BUDGET, the mirror of the teardown's. The 5 s threshold was
    // justified against the worst start-up gap measured on the DEVELOPMENT
    // desktop (about 11 ms). Two field reports (0.99.42 and 0.99.43, one
    // Windows 10 laptop on an older Intel GPU, an RTL-SDR open) froze for more
    // than 5 s in the first frames - one inside the Intel GL driver - on a
    // machine whose start-up before the first frame already took 8-10 s. So
    // the first kStartupFrames frames are judged against kStartupThresholdMs,
    // after which the threshold drops to what start() was given. A start-up
    // that wedges for longer is still reported, with threshold-ms saying which
    // budget was in force. Call once, right after start(); the drop is a
    // compare-and-swap, so a beginShutdown() inside those frames wins.
    static constexpr unsigned kStartupThresholdMs = 30000;
    static constexpr unsigned kStartupFrames = 30;
    void beginStartup(unsigned thresholdMs = kStartupThresholdMs,
                      unsigned frames = kStartupFrames);

    // THE SAME BUDGET FOR A WATCHDOG THAT IS NOT BEATEN ONCE A FRAME, BY TIME AND PASSES (review of fix/freezes, finding 5). The engine's control thread beats twice a pass
    // (and many times a second even when idle), so "30 beats" ended the budget after about 14 passes - a quarter of a second - and a wedge from pass 15 on was judged at 5 s.
    // This budget is `thresholdMs` until `passes` complete passes have been counted (notePassCompleted(), called by the pass's loop once a pass has run) or `maxMs` has
    // passed since this call, whichever comes first; the beats are not counted at all. The drop is made by whichever notices first (the pass, or the watchdog's own poll, so
    // it ends on time even when no pass completes); a beginShutdown() inside the budget wins, as for beginStartup().
    static constexpr unsigned kStartupPasses = 30;
    static constexpr unsigned kStartupMaxMs = 30000;
    void beginStartupByTime(unsigned thresholdMs = kStartupThresholdMs, unsigned passes = kStartupPasses, unsigned maxMs = kStartupMaxMs);
    void notePassCompleted();

    // Stops the watchdog thread and joins it. The poll wait is interruptible,
    // so this returns in about as long as an in-flight capture takes rather
    // than in the rest of a poll interval.
    void stop();

    // The threshold currently in force: what start() was given until
    // beginShutdown() is called, kShutdownThresholdMs after it. This is the
    // number a report writes as threshold-ms, so a reader can tell a stall in
    // the frame loop from one in the teardown.
    unsigned thresholdMs() const;

    // THE USER'S SWITCH, APPLIED TO A WATCHDOG THAT IS ALREADY RUNNING.
    //
    // start() is called once, before the frame loop, and is a no-op afterwards
    // - so for the whole life of a session the constructor argument above was
    // the only thing that ever decided whether a hang report reaches the disk.
    // Unticking Settings > Diagnostics disarmed the crash handler and the log
    // and left the watchdog writing hang-<pid>-N.txt on the next stall, which
    // is exactly what PRIVACY.md, README.md and docs/DIAGNOSTICS.md promise
    // does not happen ("off means off: no directory, no log file, no report").
    // The mirror image was equally wrong: switching diagnostics ON mid-session
    // armed everything except the one component that catches the fault this
    // product actually ships.
    //
    // Empty disables on-disk capture with immediate effect; a non-empty
    // directory re-arms it. The watchdog keeps running either way - a
    // recovered stall is still logged to the ring, which costs nothing and
    // leaves no file. Called from the GUI thread while the watchdog thread is
    // reading, hence the lock.
    void setReportDir(const std::string& reportDir);
    std::string reportDir() const;

    // Called once per rendered frame from the GUI thread. One relaxed store;
    // it must stay cheap enough that nobody is tempted to call it less often.
    //
    // `recordGap` false marks the thread alive WITHOUT folding the elapsed
    // interval into worstGapMs(). Exactly one caller passes false: the
    // --diag-stall test hook, whose deliberate multi-second stall would
    // otherwise become "the worst frame gap this build measured" and destroy
    // the measurement the threshold is justified against.
    void heartbeat(bool recordGap = true);

    // WHETHER THIS WATCHDOG'S HEARTBEAT IS THE SENTINEL'S (core/breadcrumb.hpp), on by default. The watcher outside the process judges ONE loop - the
    // host's frame loop - and heartbeat() has always passed each beat on to it, which was right while the window's watchdog was the only HangWatchdog
    // that beat. Since the shell retirement (6.25) the engine's control thread runs one of its own, and a second watchdog that beats is not a second
    // frame loop: through the window's life it kept the watcher's silence clock at zero while the window was wedged (the ending was filed Outside, not
    // Frozen), cleared the "somebody is holding the window" bit within 16 ms of a drag beginning, and ended AwaitingFirstFrame on its own two beats
    // before the window had drawn one. So a watchdog that is not the process's frame loop says so, once, before it starts: the window's keeps the
    // default; the engine's control thread is told (Engine::startControlThread) and is the sentinel's heartbeat only when no window follows - a
    // headless service has no frame loop, and the pass is the loop whose liveness the watcher should judge. The watchdog's OWN stall rules read
    // lastBeatMs_ and are untouched by this. docs/engine-stage4.md 6.31.
    void setSentinelHeartbeat(bool on) { sentinelBeat_.store(on, std::memory_order_relaxed); }
    bool sentinelHeartbeat() const { return sentinelBeat_.load(std::memory_order_relaxed); }

    // WHICH WATCHDOG THIS IS, for the report (freeze diagnosis section 7). Every HangWatchdog used to write "thread: gui", the window's frame scope and "the gui thread
    // did not complete a frame", whichever thread it watched: the engine's control thread's reports named where the WINDOW was. The role is set once, before start(),
    // where each is started: the window's (the default), the engine's control thread, the teardown's (engine/shutdown_guard). It selects the `watchdog:` word, whether
    // the frame scope or the control pass's phase is written, the note's sentence and the recovery line. A closed list: nothing else can be written.
    enum class Role : std::uint8_t { Window = 0, Control, Shutdown };
    void setRole(Role r) { role_.store(static_cast<std::uint8_t>(r), std::memory_order_relaxed); }
    Role role() const { return static_cast<Role>(role_.load(std::memory_order_relaxed)); }
    static const char* roleWord(Role r);   // "window" | "control" | "shutdown"

    // A FREEZE IN THE GRAPHICS DRIVER IS REMEMBERED, as a crash in it is (core/relaunch_marker.hpp, the graphics-fault marker): `path` is the marker
    // file; empty (the default) means none is ever written. Only the window's watchdog writes it (Role::Window), when the stalled thread's top frame is
    // in a graphics-card vendor's driver (isGraphicsDriverModule; a WAIT with the driver beneath it is a display stall and not this), with diagnostics
    // on or off. A freeze that ENDS is not proof against the driver (a starved PC looks the same), and the watchdog cannot know at the time whether it
    // will: so the file is written at once - a kill or a death leaves it - and put back as it was if the window comes back, except from the second such
    // freeze of the session on, which stays. Set before start(), on the thread that calls it.
    void setGraphicsFaultMarkerPath(const std::string& path) { gfxMarkerPath_ = path; }

    bool running() const;

    // Bracket blocking work the application enters deliberately. Nested calls
    // are counted, so an inner pause cannot un-pause an outer one.
    //
    // TWO KINDS, by who sets the pace of what is being waited for:
    //   pause()/resume() - the APPLICATION's own code paces it (a plugin rescan,
    //     an audio or microphone open, the display-change grace). That code is
    //     expected to finish, so the pause excuses a stall for at most the cap -
    //     see setExcuseCapMs().
    //   pauseUser()/resumeUser() - a PERSON paces it. Today that is exactly one
    //     thing: the bracket gui::runShellOpen() puts around ShellExecute, where
    //     the wait is somebody reading an elevation or SmartScreen prompt. No cap
    //     is the right cap for that, and one would file again the false report
    //     that bracket exists to prevent. There is deliberately no scope guard for
    //     it (WatchdogPause is the guard for the capped kind): the product
    //     reaches it through gui::ShellPauseHooks only, and tests/test_excuse_cap.cpp
    //     scans src/ to keep it that way. Both kinds are counted by pausesTaken()
    //     and held in the same count, so the clock is re-armed when the last pause
    //     of either kind is released.
    void pause();
    void resume();
    void pauseUser();
    void resumeUser();

    // HOW LONG AN EXCUSE MAY LAST, in milliseconds - two of the watchdog's
    // excuses had no end of their own, and a freeze inside either was never
    // reported however long the window sat not responding.
    //
    // AN APPLICATION-PACED PAUSE (pause()/resume()) is ended by the code that
    // took it, and in every case that matters that code runs on the GUI thread:
    // the plugin rescan holds one across every plugin's destroy() (a worker
    // join), the audio and microphone opens hold one across a driver call, and
    // the display-change grace in gui/present_grace.hpp is released by the frame
    // loop's next update(). If the GUI thread stops inside any of them nothing
    // releases the pause - the "bounded" ten-second display grace included, since
    // the frame that would notice it has expired is the frame that is not
    // running. All of that is code that is expected to finish, which is what
    // makes a cap right for it.
    //
    // A USER-PACED PAUSE (pauseUser()/resumeUser()) is NOT capped. It is the shell
    // call's bracket, and what it waits for is a person: ShellExecute does not
    // return until an elevation or SmartScreen prompt has been answered, and a
    // prompt left open while its reader is away from the desk is not a hang -
    // docs/DIAGNOSTICS.md, "Shell calls are made under a watchdog pause", is the
    // report this product shipped before it had the bracket. While at least one
    // is held a stall is excused without limit, whether or not capped pauses are
    // held with it. When the last one is released the ordinary rules apply
    // again, and a capped pause still held at that moment is measured from that
    // moment - its cap starts afresh then, so a rescan nested inside a long shell
    // call is not reported the instant the prompt closes.
    //
    // WHAT THAT USED TO LEAVE UNREPORTED: a ShellExecute (or a file dialog) that
    // never returns. The wait was excused because it looked, from here, like a
    // prompt nobody had answered yet, and the only watch on it was the person,
    // who saw the window not responding - field signature 35ED0AF291113FC8, two
    // windows closed from Windows' "not responding" dialog (exit code 0xCFFFFFFF)
    // with no report but the sentinel's, which has no stack. Since 0.99.87 the
    // excuse lasts only while Windows does not call the GUI thread's window hung
    // (guiWindowHung): waiting for a person is done in a loop that takes
    // messages, and Windows never calls such a thread hung. Past the verdict the
    // stall is measured like any other, from the first poll that saw it.
    // The same verdict ends rule 2's modal-loop excuse.
    //
    // THAT PREMISE WAS FALSE FOR ShellExecute (0.99.89 field report, "freeze: the
    // frame was in user-wait" in AppWindow::launchInstaller): it waits for
    // SmartScreen or an elevation prompt in a plain kernel wait, taking no
    // messages, so Windows called a healthy window hung and this rule reported
    // it. Since 0.99.91 every ShellExecute is made on a worker thread while the
    // GUI thread waits taking sent messages (gui::runShellOpenResponsive,
    // gui/shell_open.cpp), which makes the premise true by construction; the
    // file dialog, which runs its own message loop, needed nothing.
    //
    // RULE 2c (a stalled thread inside win32u.dll "is pumping") is excused for
    // as long as the thread stays there, and win32u.dll is the user-mode end of
    // every win32k and graphics-kernel system call, not only of the message
    // waits the rule was written for: a GPU driver's present and fence waits
    // (NtGdiDdDDI*), a SendMessage to another thread's window (NtUserMessageCall)
    // and a clipboard owner that never answers all park a thread there.
    //
    // So those two excuses are capped. A continuous application-paced pause, or a
    // continuous stretch of stall inside win32u, excuses at most this long; past
    // it the excuse is no longer granted (a pause is still counted - nothing is
    // leaked or double-released) and the ordinary threshold applies from the
    // moment it ran out, so the report is written about 5 s later with the frames
    // that show where the thread really is. Each continuous pause gets its own
    // cap (the clock starts when the count goes 0 -> 1, or when the last
    // user-paced pause is released over a capped one). It bounds what is EXCUSED,
    // never what is beating: a window minimised for an hour whose loop keeps
    // turning is still never reported. NOT capped: the debugger and the
    // modal-loop flags, which are exact (a person is dragging the window, or a
    // debugger is attached), and a user-paced pause (above), whose wait is a
    // person's. 30 s covers a plugin rescan off a cold disk many times over; a
    // capped stall that outlives it was not a short blocking call.
    static constexpr unsigned kExcuseCapMs = 30000;
    void setExcuseCapMs(unsigned ms);

    // Hang reports written this session, and the newest one's path.
    unsigned reportsWritten() const;
    std::string lastReportPath() const;

    // COUNTING A DISPLAY STALL, which the report alone does not let anyone do:
    // a `kind: stall` report stays on the user's machine, so how OFTEN it
    // happens was invisible. The capture calls recordFreezeKind() once it has
    // decided a freeze's kind (isDisplayPresentationStall, on both platforms);
    // for a stall it bumps displayStallsRecorded() and calls the sink, and for
    // a hang it does nothing at all - a hang is a fault in this program and is
    // reported, not counted away.
    //
    // THE SINK RUNS ON THE WATCHDOG'S THREAD and only there. That is the
    // point: the user ending a frozen window from the taskbar is
    // TerminateProcess, nothing on the GUI thread runs again, and this thread
    // is the one that is alive at the moment of the stall. It is called with no
    // thread suspended and none of this class's locks held. It takes the
    // application's side of the count (core/telemetry.hpp StallLedger) and
    // must not call back into anything the GUI thread may hold.
    //
    // PUBLIC because it is the decision-to-count glue and tests drive it with
    // the REAL classifier's answer; the capture is the only production caller.
    void recordFreezeKind(bool displayStall);
    void setDisplayStallSink(std::function<void()> sink);
    // Stalls recorded since start(), for this watchdog only.
    unsigned displayStallsRecorded() const;

    // TEST HOOK. A display driver's frames cannot be staged from ctest - there
    // is no monitor to switch off - so the capture's own wiring (classify,
    // write `kind: stall`, count, call the sink on the watchdog thread) would
    // otherwise be reachable only by reading it. With this set the next capture
    // treats the freeze as a display stall whatever its frames say; everything
    // after the classification is the real code.
    void setForceDisplayStallForTest(bool on);

    // Worst heartbeat interval observed, in milliseconds. This is the number
    // the threshold is justified against, and `cascade --frames N` prints it
    // so a test can hold the justification to a real measurement.
    double worstGapMs() const;

    // TEST HOOK. The three suppression rules above are single API calls
    // whose OUTCOME cannot be staged in a test - there is no way to attach a
    // debugger or start a window drag from ctest - but their WIRING can be,
    // and the wiring is the part that silently rots. NeverSuppress proves a
    // stall is reported; AlwaysSuppress proves the same stall is not.
    enum class SuppressionForTest { Normal, NeverSuppress, AlwaysSuppress };
    void setSuppressionForTest(SuppressionForTest mode);

    // TEST HOOK for rule 2c. Where a stalled GUI thread's instruction pointer
    // happens to be cannot be staged from ctest either - a test cannot park
    // its thread inside Windows' caption-button loop on demand - so this
    // names the module the peek would have found, and the rule is judged on
    // that name. It is consulted in every suppression mode, NeverSuppress
    // included, because that mode exists to switch off the two rules a test
    // cannot control (the debugger, the modal flags) and this one is the
    // rule under test. An empty name (the default) means "peek for real".
    void setStalledModuleForTest(const char* moduleName);

    // TEST HOOK, for the stalled thread's stack (lane E6). A thread that wakes WHILE its report is being written cannot be staged by timing: this is called on the
    // watchdog's thread just before any thread's registers are read, and again once every thread has been read and let go but nothing has been unwound yet, so a
    // test can make the stalled thread move exactly there. Windows only (Linux unwinds each thread on itself). Set before start(); never set in the product.
    enum class CaptureStageForTest { BeforeRegisters, AfterRegisters };
    void setCaptureHookForTest(std::function<void(CaptureStageForTest)> hook) { captureHookForTest_ = std::move(hook); }

    // TEST HOOK, for the incremental-write discipline. A wedged unwinder
    // cannot be staged from ctest - it needs another thread to be inside the
    // loader at the instant of capture - but the property the incremental
    // write exists for can be: stop the capture where a wedge would stop it,
    // and the file already on disk must still name the bug.
    enum class CaptureAbortForTest { None, AfterHeader };
    void setCaptureAbortForTest(CaptureAbortForTest mode);

    // HOW LONG A DISPLAY CHANGE IS ALLOWED TO STALL PRESENTATION, in
    // milliseconds, and it is the application that spends it (AppWindow::run
    // takes a pause for this long when it learns the display changed). Twice
    // the frame threshold: the measured stall in the 0.96.3 report was just
    // over five seconds, a monitor re-negotiating a mode takes a few, and a
    // remote session reconnecting takes longer than either. Bounded rather
    // than open-ended because a pause that never expires is the watchdog
    // switched off, and a display that never comes back IS worth a report.
    static constexpr unsigned kDisplayGraceMs = 10000;

    // HOW MANY FRAMES DEEP THE DISPLAY CHECK LOOKS. The present call sits a
    // handful of frames under the top of a stalled presentation - the wait
    // itself, one or two syscall thunks, the vendor driver, opengl32, the
    // backend - and looking further would start finding the frame loop, which
    // is under EVERY stall this application can have.
    static constexpr int kDisplayStallScanFrames = 12;

    // THE PURE DECISION, over module names alone, top frame first.
    //
    // True when the stalled thread is parked in a kernel wait (ntdll and
    // friends on Windows, the C library on Linux) AND a display driver,
    // OpenGL, Direct3D/DXGI, EGL or Wayland/X11 client module appears within the first
    // kDisplayStallScanFrames - i.e. the application is waiting for the
    // graphics stack to present, not for anything of its own. False for a stall
    // whose frames are this program's code, however close to SwapBuffers the
    // top of it looks: the 0.96.2 SDRplay report is exactly that case and must
    // stay a hang.
    //
    // A pure function over a frame list because it is the only part of this
    // that a test can reach - a ctest cannot switch a monitor off - and because
    // it is the part that would otherwise silently rot as vendors rename their
    // drivers. `frameModules` entries may be null; they are skipped.
    static bool isDisplayPresentationStall(const char* const* frameModules, int count);

    // A DISPLAY WAKE (freeze diagnosis P5, report 1338E56F): the display came back after being off and the window thread then sat in the system's own window
    // and message code (win32u.dll, user32.dll) for 35 to 65 s with nothing of FoxSDR's above the message pump. The program's own pause had done its job while
    // the display was off, and the present grace (kDisplayGraceMs) covers the first seconds after it comes back; what this covers is the system taking longer
    // than that to give the thread back, which is the system's stall and not this program's.
    //
    // NARROWED BY THE REVIEW OF fix/freezes, part 3 (F4). A stall is a display wake ONLY when ALL of these hold:
    //   (a) the walk has at least kDisplayWakeMinFrames frames (a one-frame walk never qualifies: it proves nothing about what is above it);
    //   (b) frame 0 is win32u.dll or user32.dll and every one of the first kDisplayStallScanFrames frames is one of win32u, user32, ntdll, kernel32, kernelbase,
    //       imm32, msctf (combase and rpcrt4 are NOT on the list: a cross-process call blocked on a hung server has a dozen of them under the wait);
    //   (c) the stall BEGAN (judged by when it started, not when it was captured) less than kDisplayGraceMs + kDisplayWakeCapMs after the display-on edge, and no
    //       frame has been presented since that edge (notePresented), so the window thread's first present after the wake is the one that is stuck;
    //   (d) the stall ENDS: one that has not ended kDisplayWakeCapMs after it began is filed as a freeze after all, with the note saying it began at a display
    //       wake. A window that never comes back is therefore always reported.
    // The cap is a judgement and not a measurement: the report that motivated the rule stalled for 35 to 65 s, so 90 s covers it with margin and a stall that
    // outlives it is not that report.
    static constexpr unsigned kDisplayWakeCapMs = 90000;
    // The shortest walk that can show "nothing of FoxSDR's above the pump".
    static constexpr int kDisplayWakeMinFrames = 4;

    // THE PURE DECISION, over module names (top frame first), the age of the last display-on edge at the capture in milliseconds (negative: there has been none),
    // how long the stall had lasted at the capture, and the frames presented since the edge. True only when (a), (b) and (c) above all hold. A frame of the
    // program's own image, of a plugin, of a driver, of an OpenGL stack (that is the older display-stall rule's), or a frame the module table cannot name, means
    // the stall is NOT excused here and is filed as before. (d) is the watchdog's own loop, not this function.
    static bool isDisplayWakeStall(const char* const* frameModules, int count, long long edgeAgeMs, long long stalledMs, unsigned framesPresentedSinceEdge);

    // The window's loop calls this when the display comes back on (the off-to-on edge, the code that already notes it); the age is read at the capture. It also
    // zeroes the count of frames presented since.
    void noteDisplayEdge();
    // The window's loop calls this after each frame it really presented (the swap returned).
    void notePresented();
    // Milliseconds since the last noteDisplayEdge(), or -1 when there has been none.
    long long displayEdgeAgeMs() const;
    // Stalls recorded as a display wake since start(), for this watchdog only.
    unsigned displayWakesRecorded() const;
    // TESTS ONLY: pretend the last edge was `ageMs` ago (negative: never).
    void setDisplayEdgeAgeForTest(long long ageMs);
    // TESTS ONLY: the next capture treats the stall as a display wake whatever its frames say (the frames cannot be staged from ctest); the rest is the real code.
    void setForceDisplayWakeForTest(bool on) { forceDisplayWake_.store(on, std::memory_order_relaxed); }
    // TESTS ONLY: how long a wake-excused stall may last before it is filed as a freeze (default kDisplayWakeCapMs).
    void setDisplayWakeCapMsForTest(unsigned ms) { wakeCapMs_.store(ms > 0 ? ms : kDisplayWakeCapMs, std::memory_order_relaxed); }
    // Freezes filed after a display wake outlived the cap, since start().
    unsigned displayWakesRefiled() const { return wakesRefiled_.load(std::memory_order_acquire); }

    // Pauses taken by this PROCESS, counted from process start rather than
    // from start(): the first blocking work in a session - the plugin scan -
    // happens while the window is still being built, before the frame loop and
    // therefore before the watchdog is running. `cascade --frames N` prints
    // this, so a test can hold "WatchdogPause is wired into the product" to an
    // observation instead of to a sentence in a header.
    unsigned pausesTaken() const;

    // TESTS ONLY (tests/test_hang_capture_concurrent.cpp): one thread's stack,
    // taken exactly as captureAllThreads takes each thread's - on Linux by
    // signalling the thread and waiting (bounded) for its answer. Returns the
    // number of frames written to `out` (at most `max`); 0 when the thread
    // did not answer in time, or on a platform without this path. Static,
    // because the capture machinery it exercises is the process's, shared by
    // every watchdog: two watchdogs capturing at once (the GUI's and the
    // engine control thread's) are exactly the case it is there to test.
    static int captureThreadStackForTest(unsigned long tid, std::uintptr_t* out, int max);
    // The calling thread's kernel id, as captureThreadStackForTest takes it.
    static unsigned long currentThreadIdForTest();
    // TESTS ONLY: how late a poll may be before it counts as lost time (kBeatsOvershootMs). With 0 every poll is late, so the
    // registry is re-armed on every wake and no worker can be found - which is how a test shows that the rule is wired.
    void setBeatsOvershootMsForTest(unsigned ms);
    // TESTS ONLY: how long a worker-wedge report's capture takes, as a sleep before it (a diagnostics folder on the same stalled profile as the wedge,
    // or under an antivirus scan, takes seconds). The poll interval must not count it as lost time (threadMain).
    void setWedgeCaptureDelayForTest(unsigned ms) { wedgeCaptureDelayMs_.store(ms, std::memory_order_relaxed); }
    // TESTS ONLY: the process-wide count of worker-wedge files (capped at kMaxWedgeReports) back to zero, so one test
    // process can run more cases than the cap allows. Nothing under src/ calls it (tests/test_thread_beats.cpp scans).
    static void resetWedgeFileCountForTest();
    // The signal a Linux capture is asked with (0 elsewhere), so a test can
    // block it on a thread and make that thread answer late.
    static int captureSignalForTest();

private:
    void threadMain();
    // `wedge` null: the GUI thread stalled (the frame loop's report). Non-null: the worker it names did, and the report puts
    // that thread first, labels it, and names it in the header.
    void captureAllThreads(const std::string& path, double stalledMs, const beats::Finding* wedge = nullptr);
    // One look at the worker registry (called from threadMain on every wake), and the report/ledger/log for what it finds.
    void pollThreadBeats(double pollIntervalMs);
    void reportThreadWedge(const beats::Finding& f);

    // The three false-positive rules of the header comment, in one place, so
    // the wiring a test CAN reach is the same wiring the debugger and modal
    // checks a test CANNOT reach go through.
    //
    // Standing: excused for as long as it lasts (a debugger, a modal loop, a
    // test's AlwaysSuppress). Pumping: rule 2c, excused for at most the cap -
    // see setExcuseCapMs().
    enum class Excuse { None, Standing, Pumping };
    Excuse excuse() const;
    // Rule 2c: whether the stalled GUI thread is parked in the window
    // manager's own message wait. Answers from the injected module name when
    // one is set, otherwise from one register read of the GUI thread.
    bool guiThreadIsPumping() const;
    // Whether Windows calls any top-level window of the GUI thread hung
    // (IsHungAppWindow: no messages taken for about 5 s). False elsewhere, and
    // for a GUI thread that owns no window. Ends the user-paced and modal-loop
    // excuses, which are for a person holding a loop that is still turning.
    bool guiWindowHung() const;
    // Where the GUI thread is executing now: one register, read with it suspended. False elsewhere than Windows x64.
    bool guiThreadInstruction(std::uintptr_t& out) const;
    // setGraphicsFaultMarkerPath(): the stall now being reported began at the beat `beatJudged` (written if it is in a graphics driver), and the stall
    // has ended (a first one is put back). The watchdog thread's, and stop()'s after the join.
    void noteDriverFreeze(double beatJudged);
    void settleDriverFreeze();

    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};

    // Milliseconds from a steady clock, stored as a double so the watchdog
    // never has to reason about a wrapping tick count.
    std::atomic<double> lastBeatMs_{0.0};
    std::atomic<double> worstGapMs_{0.0};
    // Every pause held, of either kind (see pause() and pauseUser()).
    std::atomic<int> paused_{0};
    // How many of those are USER-paced: a subset of paused_ (raised just before
    // it and dropped just before it, so the watchdog thread never sees a user-
    // paced pause as a capped one). While it is above zero the cap does not run.
    std::atomic<int> userPaused_{0};
    // See setExcuseCapMs(): when the cap on the CURRENT application-paced
    // stretch began - the count going 0 -> 1, or the release of the last
    // user-paced pause over a capped one - and how long one may excuse a stall.
    std::atomic<double> pausedSinceMs_{0.0};
    std::atomic<unsigned> excuseCapMs_{kExcuseCapMs};
    std::atomic<bool> reported_{false};
    std::atomic<unsigned> reports_{0};
    std::atomic<unsigned> displayStalls_{0};
    std::atomic<unsigned> displayWakes_{0};
    std::atomic<double> displayEdgeAtMs_{-1.0};        // steady-clock ms of the last display-on edge, or -1
    std::atomic<long long> displayEdgeAgeForTest_{-2}; // -2: not set; otherwise the age the test wants
    std::atomic<bool> forceDisplayStall_{false};  // setForceDisplayStallForTest
    std::atomic<unsigned> presentedSinceEdge_{0};      // notePresented(), zeroed by noteDisplayEdge()
    std::atomic<bool> forceDisplayWake_{false};        // setForceDisplayWakeForTest
    std::atomic<unsigned> wakeCapMs_{kDisplayWakeCapMs};
    std::atomic<bool> wakePending_{false};             // the open report was excused as a display wake and has not yet ended: it is filed as a freeze if it outlives the cap
    std::atomic<unsigned> wakesRefiled_{0};
    bool captureAfterWake_ = false;                    // watchdog thread only: this capture is the freeze filed after a wake outlived the cap
    double captureBeatMs_ = 0.0;                       // watchdog thread only: the heartbeat the check judged stale (lastBeatMs_ as it read it)
    double captureCheckWaitMs_ = 0.0;                  // watchdog thread only: how long that check had itself waited (asked: kPollMs)
    // Guards the sink's pointer only; the sink itself is called outside it.
    mutable std::mutex sinkMutex_;
    std::function<void()> displayStallSink_;
    std::atomic<int> suppression_{0};   // SuppressionForTest, as an int
    std::atomic<int> captureAbort_{0};  // CaptureAbortForTest, as an int
    std::atomic<unsigned> beatsOvershootMs_{kBeatsOvershootMs};  // setBeatsOvershootMsForTest
    std::atomic<unsigned> wedgeCaptureDelayMs_{0};               // setWedgeCaptureDelayForTest
    std::function<void(CaptureStageForTest)> captureHookForTest_; // setCaptureHookForTest: written before start() only
    // setSentinelHeartbeat: whether heartbeat() is also the breadcrumb's. Set by the owner before start(), and not reset by it.
    std::atomic<bool> sentinelBeat_{true};
    std::atomic<std::uint8_t> role_{0};
    std::string gfxMarkerPath_;          // setGraphicsFaultMarkerPath: written before start() only
    unsigned gfxFreezes_ = 0;            // driver freezes seen since start()
    bool gfxProvisional_ = false;        // the marker on disk is the first one's, to be put back if that stall ends
    GraphicsFaultMarker gfxBefore_;      // what was there before it
    // When the stall that was reported began (steady-clock milliseconds), so that the recovery can write how long it lasted into the file that was written for it.
    std::atomic<double> reportedStallStartMs_{0.0};
    // NOT reset by start(), unlike everything above it: see pausesTaken().
    std::atomic<unsigned> pauses_{0};

    // Set when the clock is restarted deliberately (start, and the release of
    // the last WatchdogPause), so the first frame afterwards is not counted as
    // a multi-second frame gap. Without it a device open would become "the
    // worst frame gap this build measured" and the threshold's justification
    // would be measured against the wrong thing.
    std::atomic<bool> skipGap_{true};

    // ATOMIC because beginShutdown() raises it from the GUI thread while the
    // watchdog thread is reading it every poll and writing it into a report.
    // It decides whether a report is written at all, so a torn read here
    // would be the false positive it exists to prevent, wearing a different
    // hat.
    std::atomic<unsigned> thresholdMs_{kDefaultThresholdMs};

    // beginStartup(): frames still to be judged against the start-up budget,
    // and the two thresholds the drop swaps between. Only the GUI thread
    // writes them; the watchdog thread only ever reads thresholdMs_.
    std::atomic<unsigned> startupFramesLeft_{0};
    std::atomic<unsigned> startupThresholdMs_{0};   // (atomic: beginStartupByTime's drop is also made by the watchdog's own thread)
    std::atomic<unsigned> steadyThresholdMs_{kDefaultThresholdMs};
    // beginStartupByTime(): passes still to be counted, and the instant (nowMs()) the budget ends at the latest; 0 = none.
    std::atomic<unsigned> startupPassesLeft_{0};
    std::atomic<double> startupDeadlineMs_{0.0};
    void dropStartupBudget();

    // THE POLL WAIT, MADE INTERRUPTIBLE. stop() used to set a flag that was
    // only read at the top of the loop while the loop slept in a plain
    // sleep_for, so asking the watchdog to stop cost the rest of a poll -
    // half a second of a shutdown, on average, for nothing. The flag is now
    // set under this mutex and the sleep is a wait_for on this variable, so
    // the notify cannot be missed by a thread that has just checked the flag
    // and not yet begun to wait.
    mutable std::mutex stopMutex_;
    std::condition_variable stopCv_;
    // Guarded because setReportDir() is the Settings checkbox on the GUI
    // thread and threadMain() reads it on the watchdog thread. It decides
    // whether a file is written at all, so a torn read here is a privacy bug
    // rather than a cosmetic one.
    mutable std::mutex dirMutex_;
    std::string reportDir_;
    // ATOMIC because heartbeat() (the GUI thread) writes it and the watchdog
    // thread reads it for the modal-loop check. A plain unsigned long here
    // would be a data race, and the value it feeds decides whether a report is
    // written at all.
    std::atomic<unsigned long> guiThreadId_{0};

    mutable std::mutex pathMutex_;
    std::string lastPath_;
    // The file written for the stall now reported, so that its recovery can say how long it lasted (guarded by pathMutex_); empty when no file was written.
    std::string outcomePath_;

    // Rule 2c's test injection. Guarded for the same reason reportDir_ is: a
    // test sets it on its own thread and the watchdog thread reads it.
    mutable std::mutex stalledModuleMutex_;
    std::string stalledModuleForTest_;
};

// Scope guard for blocking work the APPLICATION paces: pauses on construction,
// resumes on destruction, including on the exception path. Capped - see
// HangWatchdog::setExcuseCapMs(). There is no guard for the uncapped, user-paced
// kind (pauseUser/resumeUser); that is on purpose.
class WatchdogPause {
public:
    explicit WatchdogPause(HangWatchdog& w) : w_(w) { w_.pause(); }
    ~WatchdogPause() { w_.resume(); }
    WatchdogPause(const WatchdogPause&) = delete;
    WatchdogPause& operator=(const WatchdogPause&) = delete;

private:
    HangWatchdog& w_;
};

// Is `name` (a module's file name) a graphics-card vendor's own driver: the display-stack list the freeze classifier uses (isDisplayPresentationStall),
// less the Windows-owned names (opengl32, gdi32, dxgi, d3d*) and Mesa's software renderer. The crash handler asks it of a faulting module, and the
// window's watchdog of a frozen thread's top frame (both are remembered: core/relaunch_marker.hpp, graphics-fault marker). Pure byte compares: no
// allocation, no lock, callable from a fault handler.
bool isGraphicsDriverModule(const char* name);

}  // namespace cascade::core

#endif  // CASCADE_CORE_HANG_WATCHDOG_HPP
