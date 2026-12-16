// engine_retune_offer.cpp - "RETUNED FOR X, GO BACK" (lane E18; testers on 0.99.117: an automatic retune moved their frequency, mode and passband, with no way back).
//
// WHAT COUNTS AS AN AUTOMATIC RETUNE: a decoder's preset (its key, one of the user's own, or the one a START applies: Engine::applyPluginPreset), a mode key (the mode
// takes its own passband with it), and the band plan's mode following a retune into another band (Engine::followBandModeOnTune). Each calls noteAutoRetune with where
// the radio was BEFORE it. One that moved nothing is not noted, so pressing a preset twice does not lose the way back.
//
// WHAT IS KEPT: ONE step. The frequency (the radio's centre and the VFO offset, so the view comes back as well as the tune), the mode and the passband, and the
// sample rate WHERE THE RETUNE ITSELF CHANGED IT (0.99.122: a preset's 0.25 MS/s stayed, the station lay outside it and nothing was heard). A rate chosen by hand
// since stays. Not the de-emphasis or the plugin's run state: GO BACK is about the tune. A preset that changed only the rate offers nothing.
//
// WHEN IT IS LET GO: a hand on the tune (the commands isHandTuneCommand names, aimed at the same radio), and - for every other way a radio moves: the scanner, a plugin's
// own tune request, a bookmark, a step through the history - the first pass on which the radio is no longer where the retune left it. A retune the pacing held back
// (core/retune_coalescer.hpp) is waited for before "where it left it" is read.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/airspy_panel.hpp"   // asAirspy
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
    s.rateHz = rx().pipeline_.inputRateHz();   // the pipeline's figure: no call to a radio that may be busy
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
    if (retuneOffer_.returning) {   // GO BACK is waiting for the radio to answer the old rate: taken, refused or given up, the tune follows
        if (rx().radioOps_.holds("rate")) { return; }
        const TunedState to = retuneOffer_.before;
        forgetRetuneOffer();
        putTuneBack(to);
        return;
    }
    if (!retuneOffer_.settled) {
        // (a tune or a rate still with the radio's lane is waited for as well)
        if (rx().retuneCoalescer_.hasPending() || rx().radioOps_.holds("frequency") || rx().radioOps_.holds("rate")) { return; }
        retuneOffer_.after = tunedStateNow();
        retuneOffer_.settled = true;
        if (sameTune(retuneOffer_.before, retuneOffer_.after)) { forgetRetuneOffer(); }   // (a tune the radio refused: nothing to go back from)
        return;
    }
    const TunedState now = tunedStateNow();
    if (sameTune(now, retuneOffer_.after)) { return; }
    // ANOTHER RATE CAN MOVE THE CENTRE UNDER THE SAME STATION (0.99.122, fix122/rate-keeps-station). The radio has not gone anywhere else: the way back stays, and
    // "where the retune left it" is read again - but for the rate, which stays the retune's, so that the hand's choice is known.
    const TunedState& was = retuneOffer_.after;
    if (std::fabs(now.rateHz - was.rateHz) >= 1.0 && std::fabs((now.centreHz + now.offsetHz) - (was.centreHz + was.offsetHz)) < 1.0 && now.mode == was.mode &&
        std::fabs(now.bandwidthHz - was.bandwidthHz) < 0.5) {
        retuneOffer_.after.centreHz = now.centreHz;
        retuneOffer_.after.offsetHz = now.offsetHz;
        return;
    }
    forgetRetuneOffer();
}

FoxCommandResult Engine::retuneUndoOp(FoxCommandResult res) {
    const auto refuse = [&res](std::int32_t status, const char* why) {
        res.status = status;
        res.flags |= FOXAPI_RESULT_REFUSED;
        std::snprintf(res.message, sizeof(res.message), "%s", why);
        return res;
    };
    if (!retuneOffer_.have || retuneOffer_.returning || !receiverLive(static_cast<std::uint32_t>(retuneOffer_.slot) + 1u)) {
        return refuse(FOXAPI_NO_CHANGE, "there is no retune to go back from");
    }
    const RadioWork work(*this, retuneOffer_.slot);
    if (rx().tuneLocked_) { return refuse(FOXAPI_DENIED, "this radio's frequency is locked"); }
    const TunedState to = retuneOffer_.before;
    // THE RATE goes back where the retune changed it and nobody has chosen another since. Before it has been read (the radio has not answered yet) the change is
    // the retune's own.
    bool putRate = false;
    if (rx().device_ != nullptr && to.rateHz > 0.0) {
        const double now = rx().pipeline_.inputRateHz();
        putRate = retuneOffer_.settled ? std::fabs(to.rateHz - retuneOffer_.after.rateHz) >= 1.0 && std::fabs(now - retuneOffer_.after.rateHz) < 1.0
                                       : rx().radioOps_.holds("rate") || std::fabs(now - to.rateHz) >= 1.0;
    }
    // AN OPEN RECORDING'S LOCK holds this as it holds the commands it is made of: the rate, the centre, the mode and the passband are asked of it one at a time (it
    // allows a value that is not a change). Nothing has moved yet, so a refusal leaves everything, and the offer, as it was.
    {
        FoxCommand parts[4] = {};
        parts[0].op = FOXAPI_OP_SET_CENTRE;
        parts[0].num[0] = to.centreHz;
        parts[1].op = FOXAPI_OP_SET_MODE;
        parts[1].ival[0] = to.mode + 1;
        parts[2].op = FOXAPI_OP_SET_BANDWIDTH;
        parts[2].num[0] = to.bandwidthHz;
        parts[3].op = FOXAPI_OP_SET_SAMPLE_RATE;
        parts[3].num[0] = to.rateHz;
        std::string why;
        for (const FoxCommand& part : parts) {
            if (part.op == FOXAPI_OP_SET_SAMPLE_RATE && !putRate) { continue; }
            if (WireA::of(*this).recordGuard(part, why)) { return refuse(FOXAPI_DENIED, why.c_str()); }
        }
    }
    // THE RATE FIRST: how wide the passband may be, and whether the station is inside what is sampled, both depend on it.
    if (putRate) {
        (void)radioSetRate(to.rateHz, /*explicitRequest=*/true, [this](bool ok, const std::string& note) {
            rx().sourceError_ = note;   // (a refusal's reason: the tune still comes back, inside the span there is)
            if (!ok) { return; }
            if (cascade::source::AirspySource* air = cascade::gui::asAirspy(rx().device_)) {
                adoptAirspyRateList(*air);
                followInputRate();
            } else {
                showDeviceRate();
            }
        });
        if (rx().radioOps_.holds("rate")) {   // not answered: pollRetuneOffer tunes when it is, and the line goes now
            retuneOffer_.returning = true;
            retuneOffer_.what.clear();
            ++retuneOfferVersion_;
            res.applied[0] = to.centreHz + to.offsetHz;
            res.applied[1] = to.bandwidthHz;
            return res;
        }
    }
    forgetRetuneOffer();
    putTuneBack(to);
    cascade::core::diagLogf("retune: went back to the frequency, mode and passband from before");
    res.applied[0] = currentAbsoluteHz();
    res.applied[1] = rx().vfoBandwidthHz_;
    return res;
}

void Engine::putTuneBack(const TunedState& to) {
    // The mode, then the passband it had (not the mode's own), then the tune - the VFO first, as a device-centre preset sets it.
    commitModeIndex(to.mode);
    const double bwHi = cascade::gui::kVfoBwMaxChanFrac * rx().pipeline_.channelRateHz();
    rx().vfoBandwidthHz_ = std::max(cascade::gui::kVfoBwMinHz, std::min(to.bandwidthHz, bwHi));
    applyChannelBandwidth();
    rx().bandwidthIndex_ = cascade::gui::bandwidthStepIndex(rx().vfoBandwidthHz_);
    const double offset = radioIsKiwi() ? 0.0 : to.offsetHz;
    const double rate = rx().pipeline_.inputRateHz();
    // At another rate than the one it had (chosen by hand since, or the old one refused) the station may not fit where it was: then the centre moves, as an
    // ordinary tune places it (the same edge as centre tuning's, tuneAbsoluteHz).
    const auto fits = [this, rate](double off) { return std::fabs(off) + 0.5 * rx().vfoBandwidthHz_ <= 0.45 * rate; };
    if (std::fabs(rate - to.rateHz) >= 1.0 && rate > 0.0 && !fits(offset)) {
        if (!fits(rx().pipeline_.vfoOffsetHz())) {
            rx().pipeline_.setVfoOffsetHz(0.0);
            rx().vfoOffsetKhz_ = 0.0f;
        }
        tuneAbsoluteHz(to.centreHz + offset);
    } else {
        rx().pipeline_.setVfoOffsetHz(offset);
        rx().vfoOffsetKhz_ = static_cast<float>(offset / 1000.0);
        retuneSourceHz(to.centreHz);
    }
    presetNote_.clear();   // "Tuned to ... for ..." is no longer so
}

}  // namespace cascade::engine
