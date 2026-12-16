// converter_view.hpp - the radio as the rest of the application sees it when
// an up- or down-converter sits in front of it: an IqSource that speaks AIR
// frequencies and tells the radio underneath the converted ones.
//
// THE TRANSLATION LAYER. core/freq_converter.hpp holds the arithmetic; this is
// where it is applied, and there are exactly two owners of one:
//   - core::Pipeline, whose activeSource() IS this view over whatever source
//     feeds the receiver (so the counter, the spectrum axis, click-to-tune, the
//     band plan, bookmarks, the scanner, presets, the plugin API, the web
//     remote, CAT and the saved centre all read and write air without knowing
//     a converter exists), and
//   - core::patch::PatchRadio, for the patch page's own radios.
// Everything else in the application goes through one of those two.
//
// WHAT IT CHANGES, and all it changes:
//   centerFrequencyHz()      the radio's readback, as the air frequency
//   setCenterFrequencyHz(a)  tells the radio radioFromAir(a) - or refuses,
//                            with a reason in lastError(), when the converter
//                            cannot deliver `a` at all (the radio would have to
//                            tune to 0 Hz or below)
//   read()                   the samples, mirrored when the converter inverts
// Every other call is the radio's own, unchanged: the rate, the name, start,
// stop, faults.
//
// AND THE CRYSTAL CORRECTION BY RETUNING (0.99.56, core/ppm_correction.hpp),
// for a radio that cannot correct its own crystal. It sits BETWEEN the
// converter and the radio, because it is the radio's crystal that is out:
//   air -> radioFromAir -> the radio frequency wanted -> ppmRequestHz -> told
//   readback -> ppmReadbackHz -> the radio frequency it is on -> airFromRadio
// With setPpm(0) - every install starts there, and it is all a radio that
// corrects itself ever gets - both steps are the identity.
//
// THREADING. The same contract as IqSource: GUI/control thread for the
// setters and readbacks. mirrors() is the one thing a source thread may ask,
// and it is an atomic for that reason - the pipeline's source thread reads
// the RAW source (see Pipeline::sourceThreadBody for why it must never read
// through a view that a swap can re-point) and asks mirrors() whether to
// conjugate what it read.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/freq_converter.hpp"
#include "core/ppm_correction.hpp"
#include "source/iq_source.hpp"

namespace cascade::source {

class ConverterView final : public IqSource {
public:
    // The source underneath. Non-owning; the owner re-binds on every swap.
    void bind(IqSource* inner) {
        inner_ = inner;
        error_.clear();
        memo_ = cascade::core::PpmMemo{};
        known_ = false;   // a new radio: wherever it is now is its starting point (read on the first look, not here)
        strayed_ = false;
        awaiting_ = false;
        lane_.clear();
        ++binds_;
    }
    IqSource* inner() const { return inner_; }

    void setConverter(const cascade::core::ConverterSetting& s) {
        conv_ = s;
        mirror_.store(cascade::core::converterMirrors(s), std::memory_order_relaxed);
        error_.clear();
    }
    const cascade::core::ConverterSetting& converter() const { return conv_; }
    bool mirrors() const { return mirror_.load(std::memory_order_relaxed); }

    // The correction applied by retuning, in ppm; 0 = none. Does not retune:
    // the readback is simply read through the new value, and the caller
    // retunes to keep the station (AppWindow::changePpm). `memo` is the tune
    // already made for this radio at this correction by someone else (the
    // patch page's worker, which tunes the radio before this view exists);
    // with none, the next readback is read through ppmTrueHz until a tune
    // through this view leaves a memo of its own.
    void setPpm(double ppm, const cascade::core::PpmMemo& memo = {}) {
        ppm_ = ppm;
        memo_ = ppm == 0.0 ? cascade::core::PpmMemo{} : memo;
    }
    double ppm() const { return ppm_; }

    bool start() override { return inner_ != nullptr && inner_->start(); }
    void stop() override {
        if (inner_ != nullptr) { inner_->stop(); }
    }
    bool running() const override { return inner_ != nullptr && inner_->running(); }
    bool selfPaced() const override { return inner_ != nullptr && inner_->selfPaced(); }
    RateSupply rateSupply() const override { return inner_ != nullptr ? inner_->rateSupply() : RateSupply::NotARadio; }
    double sampleRateHz() const override {
        return inner_ != nullptr ? inner_->sampleRateHz() : 0.0;
    }
    bool setSampleRateHz(double hz) override {
        return inner_ != nullptr && inner_->setSampleRateHz(hz);
    }

    double centerFrequencyHz() const override {
        if (inner_ == nullptr) { return 0.0; }
        return airOf(inner_->centerFrequencyHz());
    }

    // A TUNE IN TWO HALVES, around the one call the radio itself is given. setCenterFrequencyHz is both with that call between them; the engine takes them apart
    // for an SDRplay radio, whose call is made on a worker that must not touch this view (a source swap re-binds it while that worker may not have run).
    struct TunePlan {
        bool reachable = false;  // false: the converter cannot deliver it, and the radio is not to be asked
        bool corrected = false;  // told through the crystal correction
        double radioHz = 0.0;    // the radio frequency wanted
        double toldHz = 0.0;     // what the radio is to be told
        double wasHz = 0.0;      // what the radio read when this was planned (lane E20B: the judgement of whether it was on a frequency asked for)
        bool wasOn = true;       // ...and whether that was a frequency asked for AT THAT MOMENT (lane E44: judged when it is planned, not when its answer is collected - by then an
                                 // earlier tune of the same radio may have landed and the figure the radio read when this was planned is no longer the one on record)
        std::uint64_t binds = 0; // the radio this view was over then: a plan made for another radio records nothing here
    };
    TunePlan planTune(double airHz) const {
        TunePlan plan;
        plan.binds = binds_;
        plan.reachable = cascade::core::airReachable(conv_, airHz);
        if (!plan.reachable) { return plan; }
        plan.wasHz = inner_ != nullptr ? inner_->centerFrequencyHz() : 0.0;
        plan.wasOn = !known_ || onAsked(plan.wasHz);
        plan.radioHz = cascade::core::radioFromAir(conv_, airHz);
        plan.corrected = ppm_ != 0.0;
        plan.toldHz = plan.corrected ? cascade::core::ppmRequestHz(plan.radioHz, ppm_) : plan.radioHz;
        return plan;
    }
    // What this view records of a planned tune: the reason for one that cannot be made, and the memo of a corrected one the radio took.
    void finishTune(const TunePlan& plan, bool ok) {
        if (!plan.reachable) {
            // The radio is not asked at all: the frequency it would need is
            // 0 Hz or below, which no radio tunes. The application states the
            // reason in the user's terms (AppWindow::noteTuneRefused); this is
            // the source's own line for the log and the web remote.
            error_ = "the converter cannot reach that frequency (the radio would have to "
                     "tune to 0 Hz or below)";
            return;
        }
        error_.clear();
        // WHAT THE RADIO WAS ASKED TO BE ON (lane E20B, below): recorded here, after the call, for the tune made through this view and for the one made on an SDRplay
        // radio's worker alike - one place, so that a tune of the person's own is never mistaken for the radio moving by itself.
        if (inner_ != nullptr && plan.binds == binds_) { noteTold(plan.toldHz, plan.wasHz, ok, plan.wasOn); }
        // A REFUSED tune leaves the radio where the last one put it, and the
        // memo of that one still describes it.
        if (ok && plan.corrected) { memo_ = cascade::core::PpmMemo{true, plan.radioHz, plan.toldHz}; }
    }

    // A tune whose driver call is made somewhere else (an SDRplay radio's worker, CF3) is noted as ASKED the moment it is handed over, not when its answer is
    // collected a pass later: the radio's own readback may show the new figure before that, and a figure asked for is never "the radio moving by itself".
    // Control thread only (the view is not locked); the answer is recorded by finishTune.
    void noteAsking(const TunePlan& plan) {
        if (inner_ == nullptr || !plan.reachable || plan.binds != binds_) { return; }
        if (!known_) { accept(plan.wasHz); }
        tried_ = plan.toldHz;   // (whether the radio had strayed before this tune is judged with its answer, in noteTold, from the same plan)
        // EVERY TUNE STILL ON THE LANE COUNTS AS ASKED (lane E44), not only the last: a second tune queued behind a slow first one replaced `tried_`, and the radio then
        // showing the first frequency was on nothing asked - read as the radio moving by itself, which holds the transmitter. Each is dropped when its own answer is
        // recorded (finishTune), and all of them when the lane has nothing left (forgetLane: a tune the lane merged away is never answered).
        if (lane_.size() >= kLaneMax) { lane_.erase(lane_.begin()); }
        lane_.push_back(plan.toldHz);
    }
    void forgetLane() { lane_.clear(); }   // the radio's lane is empty: no tune is still on its way

    bool setCenterFrequencyHz(double airHz) override {
        if (inner_ == nullptr) { return false; }
        const TunePlan plan = planTune(airHz);
        const bool ok = plan.reachable && inner_->setCenterFrequencyHz(plan.toldHz);
        finishTune(plan, ok);
        return ok;
    }

    // WHAT THE RADIO WAS ASKED TO BE ON, AND WHETHER IT STILL IS (lane E20B). A radio's centre can change with no call here at all: a SpyServer's
    // synchronisation message carries it, an Aaronia server's stream packets carry it, SDRconnect pushes it, and a driver may settle somewhere late. The
    // transmitter follows the receiver's dial, so while transmit is open the engine has to tell the two apart (Engine::watchTransmitDial). All of this is in
    // the RADIO's own frequency, under any converter and correction: changing those moves the dial but not what the radio was told.
    //
    // lookAtCentre(): `onAsked` is true while the radio is on a frequency asked for through this view - the one last asked, what the radio answered that with
    // (within its tuning step: kSettleHz), one asked for and refused (it may land late), or, only until the new one is seen, the one before it (a radio that
    // answers late). A radio seen anywhere else - here, or on the way into a later tune - is remembered as STRAYED until it is taken: writing back what was
    // just read does not make it asked for.
    // A RADIO THAT ANSWERS A TUNE LATE reads as before for a while: the first NEW figure after such a tune is its answer if it is within the tuning step of what
    // was asked, whenever it comes.
    // ONE LOOK IS ONE READING. A server's message arrives on another thread and can land between any two reads, so whoever acts on a look uses the figures it
    // returned - to judge, to follow and to accept - and does not read the radio again.
    struct CentreLook {
        double radioHz = 0.0;   // what the radio said
        double airHz = 0.0;     // the same, as the dial letters it
        bool onAsked = true;
    };
    CentreLook lookAtCentre() {
        CentreLook look;
        if (inner_ == nullptr) { return look; }
        look.radioHz = inner_->centerFrequencyHz();
        look.airHz = airOf(look.radioHz);
        if (!known_) {
            accept(look.radioHz);
            return look;
        }
        if (awaiting_ && !same(look.radioHz, from_)) {   // the first new figure since that tune
            awaiting_ = false;
            if (std::fabs(look.radioHz - asked_) <= kSettleHz) { answered_ = look.radioHz; }
        }
        if (!onAsked(look.radioHz)) {
            stray();
            look.onAsked = false;
        } else if (same(look.radioHz, asked_) || same(look.radioHz, answered_)) {
            before_ = answered_;   // the new one has landed
        }
        return look;
    }
    bool awaitingAnswer() const { return awaiting_; }   // a tune the radio has taken and not yet shown
    // Was it seen anywhere else since the last take? `from` is what had been asked of it at that moment.
    bool takeStray(double& from) {
        const bool was = strayed_;
        strayed_ = false;
        from = strayedFrom_;
        return was;
    }
    void acceptCentre(double radioHz) { accept(radioHz); }   // that figure, from a look, counts as asked for
    static bool sameCentre(double a, double b) { return same(a, b); }
    std::uint64_t centreSets() const { return sets_; }   // tunes the radio took through this view
    std::uint64_t binds() const { return binds_; }       // radios this view has been put over

    // The radio's own correction, passed through (a caller holding the view
    // asks the radio, not the view, which corrects nothing of its own).
    bool hasFrequencyCorrection() const override {
        return inner_ != nullptr && inner_->hasFrequencyCorrection();
    }
    bool setFrequencyCorrectionPpm(double ppm) override {
        return inner_ != nullptr && inner_->setFrequencyCorrectionPpm(ppm);
    }

    std::size_t read(std::complex<float>* dst, std::size_t n) override {
        if (inner_ == nullptr) { return 0; }
        const std::size_t got = inner_->read(dst, n);
        if (mirrors()) { cascade::core::conjugateInPlace(dst, got); }
        return got;
    }

    bool faulted() const override { return inner_ != nullptr && inner_->faulted(); }
    const char* name() const override { return inner_ != nullptr ? inner_->name() : ""; }
    const char* lastError() const override {
        if (!error_.empty()) { return error_.c_str(); }
        return inner_ != nullptr ? inner_->lastError() : "";
    }

private:
    double airOf(double radioHz) const { return cascade::core::airFromRadio(conv_, cascade::core::ppmReadbackHz(radioHz, ppm_, memo_)); }
    // How far from the figure asked a radio's own answer to a tune may be and still be that tune's (its tuning step). Further off, nobody asked for it -
    // it may be another message that arrived while the tune was being made.
    static constexpr double kSettleHz = 10.0e3;
    // (a radio that answers in whole hertz is where it was asked to be)
    static bool same(double a, double b) { return std::fabs(a - b) < 1.0; }
    bool onAsked(double hz) const {
        if (same(hz, asked_) || same(hz, answered_) || same(hz, tried_) || same(hz, before_)) { return true; }
        for (const double t : lane_) {
            if (same(hz, t)) { return true; }
        }
        return false;
    }
    void accept(double hz) {
        asked_ = answered_ = tried_ = before_ = hz;
        known_ = true;
        strayed_ = false;
        awaiting_ = false;
    }
    void stray() {
        if (!strayed_) { strayedFrom_ = asked_; }
        strayed_ = true;
    }
    // The radio was told `radioHz` (it read `was` just before): what that makes of the record. (Was `tell`, around the call; the call is now the plan's own.)
    void noteTold(double radioHz, double was, bool ok, bool wasOn) {
        if (!known_) { accept(was); }
        for (auto it = lane_.begin(); it != lane_.end(); ++it) {   // (this tune's own answer is in: it is no longer on the lane)
            if (same(*it, radioHz)) {
                lane_.erase(it);
                break;
            }
        }
        if (!wasOn) { stray(); }
        tried_ = radioHz;
        if (ok) {
            const double now = inner_->centerFrequencyHz();
            const bool moved = !same(now, was);
            asked_ = radioHz;
            answered_ = moved && std::fabs(now - radioHz) <= kSettleHz ? now : radioHz;
            before_ = (!moved && wasOn) ? was : answered_;   // (a radio not there yet may still read where it was)
            awaiting_ = !moved && !same(was, radioHz);
            from_ = was;
            ++sets_;
        }
    }

    bool known_ = false, strayed_ = false, awaiting_ = false;
    static constexpr std::size_t kLaneMax = 16;
    std::vector<double> lane_;   // what was handed to the radio's lane and not yet answered (noteAsking)
    double asked_ = 0.0, answered_ = 0.0, tried_ = 0.0, before_ = 0.0, from_ = 0.0, strayedFrom_ = 0.0;
    std::uint64_t sets_ = 0, binds_ = 0;
    IqSource* inner_ = nullptr;
    cascade::core::ConverterSetting conv_{};
    std::atomic<bool> mirror_{false};
    std::string error_;
    double ppm_ = 0.0;
    cascade::core::PpmMemo memo_{};
};

}  // namespace cascade::source
