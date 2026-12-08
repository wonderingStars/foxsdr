// engine_mpx.cpp - THE FM MULTIPLEX TAKE (engine serial lane A, row D4): FOXAPP_OP_MPX_RECORD. The tap is Pipeline::setMpxRecorder (the composite, resampled to 192 kHz, handed to a Recorder); this file ends
// the take: the tap is taken out first (after the setter returns no write against the recorder is in flight), then the recorder finalises its file.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

namespace cascade::engine {

namespace {
// THE DISK IS NOT TOUCHED ON THE PASS: the file is detached here and flushed, its sizes patched and closed on a worker, as the I/Q and audio takes' are (core/record_finish.hpp).
// The ticket says when, and whether the header reached the file (pollRecordFinishes). A take that ended itself at the size limit has no file left, and nothing is submitted.
bool handToFinisher(cascade::core::Recorder& rec, std::shared_ptr<cascade::core::RecordFinisher::Ticket>& ticket) {
    if (!rec.recording()) { return false; }
    cascade::core::Recorder::FinishRequest req;
    if (rec.stopForFinish(req)) { ticket = cascade::core::RecordFinisher::submit(std::move(req)); }
    return true;
}
}  // namespace

void Engine::stopMpxRecording() {
    rx().pipeline_.setMpxRecorder(nullptr);
    if (handToFinisher(rx().mpxRecorder_, rx().mpxFinish_)) { ++mpxVersion_; }
}

void Engine::stopIfRecording() {
    rx().pipeline_.setIfRecorder(nullptr);
    if (handToFinisher(rx().ifRecorder_, rx().ifFinish_)) { ++mpxVersion_; }
}

void Engine::pumpPpmAuto() {
    for (std::size_t slot = 0; slot < kMaxReceivers; ++slot) {
        if (!receiverLive(static_cast<std::uint32_t>(slot) + 1u)) { continue; }
        SlotScope scope(this, slot);
        Receiver& r = rx();
        if (!r.ppmAuto_.active()) { continue; }
        const double now = clockS();
        if (r.ppmAutoLastReadS_ >= 0.0 && now - r.ppmAutoLastReadS_ < 0.1) { continue; }
        r.ppmAutoLastReadS_ = now;
        const bool wfm = r.modeIndex_ == 1;
        r.ppmAuto_.add(now, wfm && r.pipeline_.pilotLocked(), wfm ? static_cast<double>(r.pipeline_.pilotLevel()) : 0.0, r.pipeline_.pilotOffsetHz());
        ++ppmAutoVersion_;
    }
}

cascade::core::Pipeline::ZoomFrameInfo Engine::zoomFrame(std::uint32_t radio, float* out, std::size_t cap) {
    if (!receiverLive(radio)) { return {}; }
    return receivers_[radio - 1u]->pipeline_.zoomFrame(out, cap);
}

}  // namespace cascade::engine
