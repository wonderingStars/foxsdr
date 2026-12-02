// engine_retune_offer.cpp - "RETUNED FOR X, GO BACK" (lane E18; testers on 0.99.117: an automatic retune moved their frequency, mode and passband, with no way back).
//
// WHAT COUNTS AS AN AUTOMATIC RETUNE: a decoder's preset (its key, one of the user's own, or the one a START applies: Engine::applyPluginPreset), a mode key (the mode
// takes its own passband with it), and the band plan's mode following a retune into another band (Engine::followBandModeOnTune). Each calls noteAutoRetune with where
// the radio was BEFORE it. One that moved nothing is not noted, so pressing a preset twice does not lose the way back.
//
// WHAT IS KEPT: ONE step. The frequency (the radio's centre and the VFO offset, so the view comes back as well as the tune), the mode and the passband. Not the sample
// rate, the de-emphasis or the plugin's run state: GO BACK is about the tune.
//
// WHEN IT IS LET GO: a hand on the tune (the commands isHandTuneCommand names, aimed at the same radio), and - for every other way a radio moves: the scanner, a plugin's
// own tune request, a bookmark, a step through the history - the first pass on which the radio is no longer where the retune left it. A retune the pacing held back
// (core/retune_coalescer.hpp) is waited for before "where it left it" is read.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

#include <algorithm>
#include <cmath>
#include <string>

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/receiver_tables.hpp"
#include "engine/wire_a.hpp"   // the recording lock

namespace cascade::engine {

bool Engine::sameTune(const TunedState& a, const TunedState& b) {
    return std::fabs(a.centreHz - b.centreHz) < 1.0 && std::fabs(a.offsetHz - b.offsetHz) < 1.0 && a.mode == b.mode && std::fabs(a.bandwidthHz - b.bandwidthHz) < 0.5;
}

Engine::TunedState Engine::tunedStateNow() {
    TunedState s;
    // A tune the pacing is still holding back is where the radio IS GOING, which is what the user asked for. So is one still with the radio's lane (an RTL-SDR's or an
    // SDRplay's: the control thread waits only RadioOpLane::kInlineBudget for it): the readback is the OLD centre until the radio answers, which is what askedCentreHz()
    // is for (review of 0.99.118, engine finding 8).
    const std::optional<double> held = rx().retuneCoalescer_.pending();
    s.centreHz = held ? *held : askedCentreHz();
    s.offsetHz = rx().pipeline_.vfoOffsetHz();
    s.mode = rx().modeIndex_;
    s.bandwidthHz = rx().vfoBandwidthHz_;
    return s;
}

void Engine::noteAutoRetune(const TunedState& before, const std::string& what) {
    if (sameTune(before, tunedStateNow())) { return; }   // it moved nothing: whatever is offered stands
    retuneOffer_ = RetuneOffer{};
    retuneOffer_.have = true;
    retuneOffer_.slot = scopedSlot();
    retuneOffer_.before = before;
    retuneOffer_.what = what;
    ++retuneOfferVersion_;
    // No frequency in the log, here or anywhere (core::scrubUploadLine).
    cascade::core::diagLogf("retune: retuned for %s - the way back is kept", what.c_str());
}

void Engine::forgetRetuneOffer() {
    if (!retuneOffer_.have) { return; }
    retuneOffer_ = RetuneOffer{};
    ++retuneOfferVersion_;
}

bool Engine::isHandTuneCommand(const FoxCommand& c) {
    switch (c.op) {
        // A preset notes its own offer (and one that moves nothing keeps the last), so it is not a hand on the tune.
        case FOXAPI_OP_PLUGIN_PRESET:
        case FOXAPP_OP_USER_PRESET_APPLY: return false;
        case FOXAPI_OP_SET_BANDWIDTH:
        case FOXAPP_OP_SET_BANDWIDTH_STEP:
        case FOXAPP_OP_SET_BANDWIDTH_DRAG:
        case FOXAPP_OP_SET_FM_WIDTH: return true;
        default: return isTuningCommandOfLock(c);
    }
}

void Engine::pollRetuneOffer() {
    if (!retuneOffer_.have) { return; }
    if (!receiverLive(static_cast<std::uint32_t>(retuneOffer_.slot) + 1u)) {
        forgetRetuneOffer();
        return;
    }
    const RadioWork work(*this, retuneOffer_.slot);
    if (!retuneOffer_.settled) {
        if (rx().retuneCoalescer_.hasPending() || rx().radioOps_.holds("frequency")) { return; }   // (a tune still with the radio's lane is waited for as well)
        retuneOffer_.after = tunedStateNow();
        retuneOffer_.settled = true;
        if (sameTune(retuneOffer_.before, retuneOffer_.after)) { forgetRetuneOffer(); }   // (a tune the radio refused: nothing to go back from)
        return;
    }
    if (!sameTune(tunedStateNow(), retuneOffer_.after)) { forgetRetuneOffer(); }
}

FoxCommandResult Engine::retuneUndoOp(FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    if (!retuneOffer_.have || !receiverLive(static_cast<std::uint32_t>(retuneOffer_.slot) + 1u)) { return refuse(FOXAPI_NO_CHANGE, "there is no retune to go back from"); }
    const RadioWork work(*this, retuneOffer_.slot);
    if (rx().tuneLocked_) { return refuse(FOXAPI_DENIED, "this radio's frequency is locked"); }
    const TunedState to = retuneOffer_.before;
    // AN OPEN RECORDING'S LOCK holds this as it holds the commands it is made of: the centre, the mode and the passband are asked of it one at a time (it allows
    // a value that is not a change). Nothing has moved yet, so a refusal leaves everything, and the offer, as it was.
    {
        FoxCommand parts[3] = {};
        parts[0].op = FOXAPI_OP_SET_CENTRE;
        parts[0].num[0] = to.centreHz;
        parts[1].op = FOXAPI_OP_SET_MODE;
        parts[1].ival[0] = to.mode + 1;
        parts[2].op = FOXAPI_OP_SET_BANDWIDTH;
        parts[2].num[0] = to.bandwidthHz;
        std::string why;
        for (const FoxCommand& part : parts) {
            if (WireA::of(*this).recordGuard(part, why)) { return refuse(FOXAPI_DENIED, why.c_str()); }
        }
    }
    forgetRetuneOffer();
    // The mode, then the passband it had (not the mode's own), then the tune - the VFO first, as a device-centre preset sets it.
    commitModeIndex(to.mode);
    const double bwHi = cascade::gui::kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
    rx().vfoBandwidthHz_ = std::max(cascade::gui::kVfoBwMinHz, std::min(to.bandwidthHz, bwHi));
    applyChannelBandwidth();
    rx().bandwidthIndex_ = cascade::gui::bandwidthStepIndex(rx().vfoBandwidthHz_);
    const double offset = radioIsKiwi() ? 0.0 : to.offsetHz;
    rx().pipeline_.setVfoOffsetHz(offset);
    rx().vfoOffsetKhz_ = static_cast<float>(offset / 1000.0);
    retuneSourceHz(to.centreHz);
    presetNote_.clear();   // "Tuned to ... for ..." is no longer so
    cascade::core::diagLogf("retune: went back to the frequency, mode and passband from before");
    res.applied[0] = currentAbsoluteHz();
    res.applied[1] = rx().vfoBandwidthHz_;
    return res;
}

}  // namespace cascade::engine
