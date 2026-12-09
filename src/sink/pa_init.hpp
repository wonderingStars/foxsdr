// pa_init.hpp - the ONE place the process initialises and terminates PortAudio,
// and the one lock that keeps PortAudio's list of open streams in one piece.
//
// WHY ONE PLACE. PortAudio counts Pa_Initialize/Pa_Terminate pairs in a plain
// int (pa_front.c, initializationCount_), with no lock of its own, and the
// first Pa_Initialize also builds every host API's device list. The audio
// output, the audio input and every sound card source initialise it, from the
// GUI thread and from workers alike; two of those at once is a race on that
// count. So every one of them goes through here, and here takes one lock.
//
// WHAT THE LOCK IS NOT. It is held for Pa_Initialize and Pa_Terminate and for
// nothing else - never across an open, a close, an abort or an enumeration.
// That is deliberate: a sound card that has been pulled out can make a close
// or an abort sit inside the host API indefinitely, and a lock such a call
// could be holding is a lock the GUI thread must never wait on (the fault
// found in review of the sound card source, where one lock covered both).
// A Pa_Terminate that is not the last one only decrements the count; the last
// one closes every stream still open, which is why a sound card's closer
// thread keeps its own initialisation until its close has returned - a close
// that never returns keeps PortAudio initialised, rather than having the
// stream torn down under it.
//
// THE STREAM-LIST LOCK. PortAudio also keeps every open stream in a plain
// linked list (pa_front.c, firstOpenStream_), with no lock: Pa_OpenStream adds
// to it as its LAST act, after the host API has opened the device, and
// Pa_CloseStream removes from it as its FIRST act, before the host API closes
// anything (RemoveOpenStream, "be sure to call this _before_ closing the
// stream"). A sound card is closed on a thread of its own, so a close can now
// run while an open does - two unlocked writers on one list. PaStreamListGuard
// is held around every Pa_OpenStream and every Pa_CloseStream in the product
// (a sound card's on its closer thread, or on the worker whose open failed;
// the audio output's and the microphone's wherever they run), so those list
// changes happen one at a time.
//
// THE COUNT'S READERS (the pump move's P6). The same int is READ by every other Pa_ call (each begins "is PortAudio initialised?"), and
// the engine's pass makes one of them every pass: AudioOut::streamAlive -> Pa_IsStreamActive, to publish whether the sink is alive.
// A second sound user initialising while a pass asks was a data race on that int (ThreadSanitizer, test_engine_api_conformance: a
// second engine's AudioOut against the first engine's pass). The count only ever moves between values the reader's own
// initialisation keeps above zero, so the race was benign in effect - but it is ours to close, not to list, and the close costs one
// try-lock: the init lock is a shared mutex, Pa_Initialize and Pa_Terminate take it exclusively, and PaCountReadGuard takes it shared
// WITHOUT WAITING. A pass that finds an initialisation in progress reports the stream alive (the rule streamAlive already has for an
// open in progress) and asks again next pass: it never waits behind a device enumeration.
//
// AND WHY IT CANNOT HANG ANYBODY. A close that has stopped answering holds the
// guard for as long as it hangs - but by then it is inside the host API's own
// close, which comes AFTER its list bookkeeping. So the guard is a TIMED one:
// a sound card open or close goes ahead without it (logged, and counted by
// paStreamListWaitsAbandoned) once the CURRENT HOLDER has kept it for
// kStreamListWaitMs. A holder that has kept it that long is past the list, so
// going ahead is safe, and nothing waits on a hung close for longer than that.
// It is the holder's age that counts, not the waiter's wait: a waiter behind
// several healthy holders in turn waits its turn, because each of them is
// still inside its list change (tests/test_pa_stream_list_guard.cpp) - up to
// kStreamListStarveMs in all, after which it goes ahead anyway. Those waits
// are all on workers and closer threads.
//
// THE GUI THREAD NEVER WAITS FOR IT. The audio output's open is not always on
// a worker - the patch page's speaker opens its device from the frame loop,
// and the Pipeline constructor opens the default output on the thread that
// builds it - so AudioOut and AudioIn take the guard with NoWait: they hold it
// if it is free (and a sound card open or close that comes along meanwhile
// waits its turn), and go ahead at once if it is not. Their CLOSES take it the
// same way, NoWait (~AudioOut can run on the GUI thread at exit): a close
// changes the list exactly as an open does, and a close that finds the lock
// held goes ahead rather than make the GUI thread wait.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <cstdint>
#include <mutex>

namespace cascade::sink {

// Pa_Initialize() under the process-wide PortAudio init lock. True when it
// succeeded; every true must be paired with exactly one paTerminateShared().
bool paInitializeShared();

// Pa_Terminate() under the same lock. Call only after a successful
// paInitializeShared().
void paTerminateShared();

// Held (shared, never waited for) around a PortAudio call that only READS the library's state and is made from a thread that is not
// the one initialising - see "THE COUNT'S READERS" in the file header. held() is false while a Pa_Initialize or Pa_Terminate is in
// progress: the caller then answers from what it already knows and does not make the call.
class PaCountReadGuard {
public:
    PaCountReadGuard();
    ~PaCountReadGuard();
    PaCountReadGuard(const PaCountReadGuard&) = delete;
    PaCountReadGuard& operator=(const PaCountReadGuard&) = delete;
    bool held() const { return held_; }

private:
    bool held_ = false;
};

// The most anyone waits for the stream-list lock before going ahead without
// it. Far longer than any list change takes (microseconds), far shorter than
// a sound card's kCloseWaitMs, so a healthy close still finishes inside the
// wait its caller gives it even while another card's close is hung.
constexpr std::chrono::milliseconds kStreamListWaitMs{250};

// The most a waiter waits IN ALL, behind holders that keep coming (each of
// them inside kStreamListWaitMs), before it goes ahead anyway - so a worker is
// never kept waiting without end. Reached only by contention nothing in the
// product produces; counted and logged like the other.
constexpr std::chrono::milliseconds kStreamListStarveMs{2000};

// Held for its lifetime around one Pa_OpenStream or one Pa_CloseStream. See
// the file header.
class PaStreamListGuard {
public:
    enum Mode {
        Wait,    // up to kStreamListWaitMs, then without it (workers, closer threads)
        NoWait,  // only if it is free right now (anything that may be the GUI thread)
    };
    explicit PaStreamListGuard(Mode mode = Wait);
    ~PaStreamListGuard();
    PaStreamListGuard(const PaStreamListGuard&) = delete;
    PaStreamListGuard& operator=(const PaStreamListGuard&) = delete;
    // False when the wait ran out and the caller went ahead without it.
    bool held() const { return held_; }

private:
    bool held_ = false;
};

// ONE WORKER'S OPEN AT A TIME, for the opens that nothing waits for (the added radios' outputs): a start-up adds up to seven at once, and PortAudio is
// not made for that many opens beside each other. Taken only on a worker thread, never by a thread a screen or a watchdog waits on. Never destroyed: an
// abandoned worker can still be waiting for it while the process exits.
// A TURN IS WAITED FOR ONLY SO LONG (std::unique_lock with kWorkerOpenTurnWait): an open that never returns must not take the sound of every radio
// added after it. One that has held the turn that long goes on holding it, and the next opens beside it, as radio 1's own opens already do.
constexpr std::chrono::milliseconds kWorkerOpenTurnWait{5000};
inline std::timed_mutex& paWorkerOpenTurn() {
    static std::timed_mutex* const turn = new std::timed_mutex;
    return *turn;
}

// Waits for the stream-list lock that ran out, process-wide. Monotonic.
std::uint64_t paStreamListWaitsAbandoned();

}  // namespace cascade::sink
