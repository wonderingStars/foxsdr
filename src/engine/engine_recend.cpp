// engine_recend.cpp - "A RECORDING ENDED WITHOUT YOUR PRESSING STOP": the engine's ledger of endings (0.99.114, core/recording_end.hpp, design NL-10).
//
// Engine::endTakes numbers each ending it makes (a fault, a source change, a rate change, a radio removed, a plugin gone, another session's Stop); this file numbers the two that happen on
// the DSP thread and are noticed here, on their edges: the disk refusing a write (the take stays open, nothing more is kept) and the 4 GB ceiling of a WAV file (the take has already ended
// itself). The newest ending is published as fact.recorder.ended; the window shows it. A line is written to the log with words and numbers only: never a file name, never a folder.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

namespace cascade::engine {

void Engine::noteRecordingEnd(cascade::core::recend::Cause cause, unsigned kinds, std::size_t slot, bool audioGoesOn) {
    namespace re = cascade::core::recend;
    if (cause == re::Cause::None) { return; }
    const re::Event before = recEnd_.last();
    const re::Event e = recEnd_.note(cause, kinds, static_cast<unsigned>(slot) + 1u, audioGoesOn, clockS());
    if (e.seq == before.seq) { return; }   // the same ending said twice within a second: one event
    cascade::core::diagLogf("recorder: ending %llu: %s, %s, radio %u%s", static_cast<unsigned long long>(e.seq), re::causeWord(e.cause),
                            (e.kinds & re::kIq) && (e.kinds & re::kAudio) ? "I/Q and audio" : (e.kinds & re::kIq) ? "I/Q" : "audio", e.radio,
                            e.audioGoesOn ? ", the audio take goes on" : "");
}

void Engine::pollRecordingEnds() {
    namespace re = cascade::core::recend;    for (int k = 0; k < 2; ++k) {
        const cascade::core::Recorder& rec = k == 0 ? rx().iqRecorder_ : rx().audioRecorder_;
        const unsigned kind = k == 0 ? re::kIq : re::kAudio;
        const bool size = rec.sizeLimitReached();
        const bool disk = rec.writeFailed() && !size;   // the ceiling sets both flags; the ceiling is not a refused write
        if (!size && !disk && !rec.recording()) {
            rx().recSizeSeen_[k] = false;               // idle again: the next take clears its own flags, and its endings are new
            rx().recDiskSeen_[k] = false;
            continue;
        }
        if (size && !rx().recSizeSeen_[k]) {
            rx().recSizeSeen_[k] = true;
            noteRecordingEnd(re::Cause::SizeLimit, kind, scopedSlot(), false);
        }
        if (disk && !rx().recDiskSeen_[k]) {
            rx().recDiskSeen_[k] = true;
            noteRecordingEnd(re::Cause::DiskRefused, kind, scopedSlot(), false);
        }
    }
}

}  // namespace cascade::engine
