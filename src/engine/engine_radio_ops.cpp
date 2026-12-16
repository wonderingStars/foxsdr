// engine_radio_ops.cpp - A RADIO'S SETTINGS, OFF THE ENGINE CONTROL THREAD (CF3, 0.99.118).
//
// Every setting a client sends to the open radio goes through radioCall: the driver call runs on the radio's lane (core/radio_op_lane.hpp), this thread
// waits for it no longer than RadioOpLane::kInlineBudget, and everything the engine does with the answer runs here, in `done` - at once for a healthy
// radio, on a later pass for a slow one (pollRadioOps).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <string>
#include <utility>

#include "core/diag_log.hpp"
#include "core/preset_rate.hpp"
#include "core/radio_events.hpp"
#include "core/stall_context.hpp"
#include "core/rate_follow_status.hpp"
#include "source/airspy_source.hpp"
#include "source/device_source.hpp"
#include "source/sdrplay_source.hpp"

namespace cascade::engine {

namespace rre = cascade::core::radioreport;

bool Engine::settingsMayRunOffControlThread(const std::string& sourceKind) {
    if (testHooks_.alsoOffControlThread != nullptr && sourceKind == testHooks_.alsoOffControlThread) { return true; }
    // "rtlsdr" (E43): a hung USB transfer to the dongle held the control thread for seconds in a gain write (field freeze, 0.99.117). Its driver serialises every
    // call under one device lock and keeps its own wanted-state, so its setters were already safe to call from a thread other than the reader's.
    // "soapy" (0.99.118, field report 0E98DE15: a MSi2500 through SoapyMiri, a burst of gain commands froze the pass for 5 s on Linux): SoapySource serialises every call under
    // its own device lock and answers its readbacks from caches under another mutex, so its setters are safe to call from a thread other than the control thread.
    return sourceKind == "sdrplay" || sourceKind == "rtlsdr" || sourceKind == "soapy";
}

bool Engine::radioCall(RadioCall c) {
    cascade::source::DeviceSource* const dev = rx().device_;
    if (dev == nullptr) { return false; }
    if (!radioLeavesControlThread()) {
        // ON THIS THREAD, AS AT 0.99.117: the driver call, the refusal it did not say, and what the engine does with the answer. No worker, nothing queued, nothing caught.
        const std::uint64_t before = rre::refusalSequence();
        rre::RefusalWatch watch;
        const bool ok = c.call(*dev);
        std::string error;
        if (!ok) {
            error = dev->lastError();
            if (c.control >= 0) { watch.noteRefusalIfSilent(dev, rx().sourceKind_.c_str(), static_cast<rre::Control>(c.control), error); }
        }
        if (ok) {
            for (const auto& step : c.then) { (void)step(*dev); }
        }
        if (c.done) { c.done(ok, error, rre::refusalSequence() != before); }
        return true;
    }
    auto* const sdrplay = dynamic_cast<cascade::source::SdrPlaySource*>(dev);
    // What the worker saw, for `done`. Written by the worker before it says it has returned, read here only after that.
    struct Answer {
        std::string error;
        bool driverSaid = false;
        bool unanswered = false;  // SDRplay has not said yet: not a refusal
    };
    auto answer = std::make_shared<Answer>();

    cascade::core::RadioOpLane::Op op;
    op.key = std::move(c.key);
    op.what = c.what;
    op.tag = rx().sourceKind_;
    op.limit = sdrplay != nullptr ? cascade::core::RadioOpLane::kSdrPlaySettingLimit : cascade::core::RadioOpLane::kDefaultSettingLimit;
    op.work = [dev, sdrplay, answer, call = std::move(c.call), control = c.control, kind = rx().sourceKind_]() {
        if (testHooks_.radioWorkStarting != nullptr) { testHooks_.radioWorkStarting(); }
        // THE REFUSAL IS SAID ON THE THREAD THE DRIVER SPEAKS ON: "did the driver already report it" is counted per thread (core/radio_events.hpp).
        const std::uint64_t before = rre::refusalSequence();
        rre::RefusalWatch watch;
        bool ok = false;
        try {
            ok = call(*dev);
        } catch (const std::exception& e) {
            answer->error = e.what();
        } catch (...) {
            answer->error = "the driver threw";
        }
        // (A change the SDRplay service has not answered yet is not a refusal.)
        answer->unanswered = !ok && sdrplay != nullptr && sdrplay->controlPending();
        if (!ok && !answer->unanswered) {
            if (answer->error.empty()) { answer->error = dev->lastError(); }
            if (control >= 0) { watch.noteRefusalIfSilent(dev, kind.c_str(), static_cast<rre::Control>(control), answer->error); }
        }
        answer->driverSaid = rre::refusalSequence() != before;
        return ok;
    };
    for (auto& step : c.then) {
        op.then.push_back([dev, step = std::move(step)]() { return step(*dev); });
    }
    op.done = [dev, answer, done = std::move(c.done)](bool ok) {
        std::string error;
        if (!ok) { error = answer->error.empty() ? std::string(dev->lastError()) : answer->error; }
        if (done) { done(ok, error, answer->driverSaid); }
    };
    if (c.orphanedRefusal) {
        op.orphaned = [answer, say = std::move(c.orphanedRefusal)](bool ok) {
            if (!ok && !answer->driverSaid && !answer->unanswered) { say(); }
        };
    }
    if (c.remember) {
        op.remember = [dev, remember = std::move(c.remember)]() { remember(*dev); };
    }
    if (c.undo) {
        op.undo = [dev, undo = std::move(c.undo)]() { undo(*dev); };
    }
    op.undone = std::move(c.undone);
    if (sdrplay != nullptr) {
        // The SDRplay driver returns at kControlWait and listens for the service's answer itself (kControlGrace): the call is not over until it has one,
        // and what is sent meanwhile waits here and is sent afterwards instead of being refused.
        op.pending = [sdrplay]() { return sdrplay->controlPending(); };
        op.lateResult = [sdrplay]() { return sdrplay->lateControlSucceeded(); };
        op.extend = [sdrplay](std::chrono::milliseconds by) { sdrplay->extendControlGrace(by); };
    }
    return rx().radioOps_.submit(std::move(op));
}

void Engine::refuseResult(FoxCommandResult& r, std::int32_t status, const char* why) {
    r.status = status;
    r.flags |= FOXAPI_RESULT_REFUSED;
    std::snprintf(r.message, sizeof(r.message), "%s", why);
}

namespace {

// The rate to hand the driver: `hz` itself, or for a decoder that needs `needHz` the listed rate that reaches it. Only the radios whose lists are FIXED are
// asked (the others take any rate, or their lists were not checked). An Airspy lists the current decimation's rates only, but answers a deliberate request over
// every decimation, so all of them are considered. Called where a driver may be called.
double rateToAsk(cascade::source::DeviceSource& d, double hz, double needHz) {
    if (!(needHz > 0.0)) { return hz; }
    const std::string key = d.driverKey();
    if (key != "rtlsdr" && key != "sdrplay" && key != "airspy" && key != "airspyhf") { return hz; }
    std::vector<double> rates = d.supportedSampleRatesHz();
    if (auto* airspy = dynamic_cast<cascade::source::AirspySource*>(&d)) {
        rates = cascade::core::everyDecimatedRateHz(rates, airspy->decimation(), airspy->decimationChoices());
    }
    return cascade::core::presetDeviceRateHz(hz, needHz, rates);
}

}  // namespace

bool Engine::radioSetRate(double hz, bool explicitRequest, std::function<void(bool ok, const std::string& note)> then, double needHz) {
    if (rx().device_ == nullptr) { return false; }
    if (!radioLeavesControlThread()) {
        // ON THIS THREAD, AS AT 0.99.117. A RATE CHANGE ON A LIVE STREAM stops and restarts it (bounded driver steps: the lock wait and the vendor calls of
        // kStopWaits), so it is judged in the Stop phase (must-fix 4b).
        rre::RefusalWatch rateWatch;
        const cascade::gui::RateSetOutcome now = [&] {
            const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
            cascade::gui::RateSetOutcome o = cascade::gui::applySourceRate(*rx().device_, rateToAsk(*rx().device_, hz, needHz), rx().sourceError_,
                                                                           explicitRequest, nullptr, hz);
            controlWatchdog_.heartbeat();
            return o;
        }();
        // A refusal the driver did not say itself is filed for the rate command; a plugin preset's (explicitRequest) filed none at 0.99.117.
        if (!explicitRequest) { rateWatch.noteRefusalIf(!now.ok, rx().device_, rx().sourceKind_.c_str(), rre::Control::Rate, now.sourceError); }
        then(now.ok, now.sourceError);
        return true;
    }
    const cascade::core::stall::PassPhaseScope inStop(cascade::core::stall::PassPhase::Stop);
    auto set = std::make_shared<cascade::gui::RateSetOutcome>();
    const double before = rx().device_->sampleRateHz();
    RadioCall rc;
    rc.key = "rate";
    rc.what = "sample rate change";
    rc.call = [set, hz, needHz, explicitRequest, was = rx().sourceError_, kind = rx().sourceKind_](cascade::source::DeviceSource& d) {
        rre::RefusalWatch rateWatch;
        *set = cascade::gui::applySourceRate(d, rateToAsk(d, hz, needHz), was, explicitRequest, nullptr, hz);
        auto* sp = dynamic_cast<cascade::source::SdrPlaySource*>(&d);
        // a refusal the driver did not say itself
        rateWatch.noteRefusalIf(!set->ok && !(sp != nullptr && sp->controlPending()), &d, kind.c_str(), rre::Control::Rate, set->sourceError);
        return set->ok;
    };
    rc.done = [set, then = std::move(then)](bool ok, const std::string&, bool) {
        then(ok, (ok && !set->ok) ? std::string() : set->sourceError);  // (applied late: nothing to say)
    };
    rc.undo = [before](cascade::source::DeviceSource& d) { (void)d.setSampleRateHz(before); };
    rc.undone = [this]() { showDeviceRate(); };
    const bool answered = radioCall(std::move(rc));
    controlWatchdog_.heartbeat();
    return answered;
}

// ---- the SDRplay half of a native listing -------------------------------------------------------------------------------------------------------------
std::vector<cascade::source::NativeDeviceInfo> Engine::sdrPlayRowsForScan(bool waitForAnswer) {
    bool started = false;
    if (sdrPlayListing_ == nullptr) {
        sdrPlayListing_ = std::make_shared<SdrPlayListing>();
        started = true;
        const auto list = testHooks_.sdrPlayList != nullptr ? testHooks_.sdrPlayList : &cascade::source::enumerateSdrPlay;
        // The worker owns the listing: it may outlive the engine (the driver bounds its own wait, and abandons a call that never returns).
        std::thread([job = sdrPlayListing_, list]() {
            std::vector<cascade::source::NativeDeviceInfo> rows;
            try {
                rows = list();
            } catch (...) {
                cascade::core::diagWarnf("source: the SDRplay listing threw");
                rre::noteServiceFault("sdrplay", "listing", "the SDRplay listing threw", false);
            }
            {
                std::lock_guard<std::mutex> lk(job->mutex);
                job->rows = std::move(rows);
                job->done = true;
            }
            job->cv.notify_all();
        }).detach();
    }
    {
        std::unique_lock<std::mutex> lk(sdrPlayListing_->mutex);
        const auto answered = [this]() { return sdrPlayListing_->done; };
        if (waitForAnswer) {
            sdrPlayListing_->cv.wait(lk, answered);  // (the driver's own limit ends it)
        } else if (started) {
            sdrPlayListing_->cv.wait_for(lk, kSdrPlayListingWait, answered);
        }
        if (!sdrPlayListing_->done) { return sdrPlayLastListed_; }  // what the last answer showed; pumpSdrPlayListing lists again when this one lands
        sdrPlayLastListed_ = sdrPlayListing_->rows;
    }
    sdrPlayListing_.reset();
    return sdrPlayLastListed_;
}

void Engine::pumpSdrPlayListing() {
    if (sdrPlayListing_ == nullptr) { return; }
    {
        std::lock_guard<std::mutex> lk(sdrPlayListing_->mutex);
        if (!sdrPlayListing_->done) { return; }
    }
    scanNative();  // takes the answer (sdrPlayRowsForScan finds it there) and composes the list with it
}

void Engine::pumpLateUsbWalk() {
    const std::uint64_t landed = cascade::usb::lateEnumerationsLanded();
    if (landed == lateUsbLandedSeen_) { return; }
    lateUsbLandedSeen_ = landed;
    cascade::core::diagLogf("source: the USB listing that was late has answered; listing the radios again");
    scanNative();   // the walks answer from what has just landed
}

void Engine::showDeviceGain(const std::string& stage) {
    if (rx().device_ == nullptr) { return; }
    for (std::size_t i = 0; i < rx().deviceGainNames_.size() && i < rx().deviceGainsDb_.size(); ++i) {
        if (rx().deviceGainNames_[i] == stage) { rx().deviceGainsDb_[i] = static_cast<float>(rx().device_->gainDb(stage)); }
    }
}

// ---- THE BANNER: "The <radio> is slow to respond." (CF3) --------------------------------------------------------------------------------------------
// Two things can be slow: a setting on the radio's lane, and an open on its worker. Either way the radio's state says so past the limit, and the user answers
// with FOXAPP_OP_RADIO_SLOW: keep waiting, cancel, or (SDRplay) restart the service.

namespace {

// A slow open's serial is told apart from a slow setting's (the lane counts its own from 1).
constexpr std::uint64_t kOpenSerialBase = 1000000000ull;

const char* slowChoiceWords(cascade::core::RadioOpLane::Choice c) {
    using Choice = cascade::core::RadioOpLane::Choice;
    switch (c) {
        case Choice::KeptWaiting: return "the user kept waiting";
        case Choice::Cancelled: return "the user cancelled";
        case Choice::Restarted: return "the user restarted the service";
        case Choice::None: break;
    }
    return "the user did not choose";
}

}  // namespace

std::chrono::milliseconds Engine::slowOpenLimit() {
    return testHooks_.openSlowLimitMs > 0 ? std::chrono::milliseconds(testHooks_.openSlowLimitMs) : cascade::core::RadioOpLane::kOpenLimit;
}

bool Engine::slowRadioOf(std::size_t slot, SlowRadio& out) const {
    if (slot >= kMaxReceivers || !receivers_[slot]) { return false; }
    const Receiver& r = *receivers_[slot];
    cascade::core::RadioOpLane::Slow s;
    if (r.radioOps_.slow(s)) {
        out.open = false;
        out.serial = s.serial;
        out.sdrplay = dynamic_cast<cascade::source::SdrPlaySource*>(r.device_) != nullptr;
        out.name = r.deviceModel_;
        out.what = s.what;
        return true;
    }
    if (r.deviceOpenPending_ && std::chrono::steady_clock::now() >= r.openDeadline_) {
        out.open = true;
        out.serial = kOpenSerialBase + r.openSlowSerial_;
        out.sdrplay = r.openKind_ == "sdrplay";
        out.name = r.deviceBusyLabel_;
        out.what = "open";
        return true;
    }
    return false;
}

std::uint64_t Engine::slowSerialOf(std::size_t slot) const {
    if (slot >= kMaxReceivers || !receivers_[slot]) { return 0; }
    const Receiver& r = *receivers_[slot];
    // (Looked at without building the banner: the lists' fingerprint is taken every pass.)
    unsigned long long serial = 0;
    if (r.radioOps_.slowSerial(serial)) { return serial; }
    if (r.deviceOpenPending_ && std::chrono::steady_clock::now() >= r.openDeadline_) { return kOpenSerialBase + r.openSlowSerial_; }
    return 0;
}

void Engine::beginSlowOpenClock(const std::string& kind) {
    rx().openKind_ = kind;
    rx().openBegan_ = std::chrono::steady_clock::now();
    // (A source whose calls stay on the control thread has no slow banner, for its open either: its deadline never comes, so nothing is shown or filed.)
    rx().openDeadline_ = settingsMayRunOffControlThread(kind) ? rx().openBegan_ + slowOpenLimit() : std::chrono::steady_clock::time_point::max();
    rx().openWentSlow_ = false;
    rx().openChoice_ = cascade::core::RadioOpLane::Choice::None;
    ++rx().openSlowSerial_;
}

void Engine::pollRadioOps() {
    rx().radioOps_.poll();
    cascade::core::RadioOpLane::Report done;
    while (rx().radioOps_.takeReport(done)) { fileSlowReport(done.tag, done.what, done.waitedMs, done.choice); }
    const auto now = std::chrono::steady_clock::now();
    if (rx().deviceOpenPending_) {
        if (now >= rx().openDeadline_) { rx().openWentSlow_ = true; }
    } else if (rx().openWentSlow_) {
        rx().openWentSlow_ = false;
        fileSlowReport(rx().openKind_, "open", std::chrono::duration_cast<std::chrono::milliseconds>(now - rx().openBegan_).count(), rx().openChoice_);
    }
}

// THE REPORT (an existing kind, no new data): a `radio_settings` event whose reason says which operation was slow, for how long and what the user chose. It goes
// through the radio reporter like every other, so with usage reporting off nothing at all is kept or sent.
void Engine::fileSlowReport(const std::string& driverKey, const std::string& what, long long waitedMs, cascade::core::RadioOpLane::Choice choice) {
    const std::string text = "slow to answer: " + what + ", waited " + std::to_string(waitedMs) + " ms, " + slowChoiceWords(choice);
    cascade::core::diagLogf("source: %s %s", driverKey.c_str(), text.c_str());
    const void* const source = (rx().device_ != nullptr && driverKey == rx().sourceKind_) ? static_cast<const void*>(rx().device_) : nullptr;
    rre::noteControlRefused(source, driverKey.c_str(), rre::Control::Other, text);
}

// Opens a radio the engine remembers (the one an open the user cancelled had closed; the one whose service the user restarted).
void Engine::reopenRemembered(const cascade::gui::RememberedSource& m, const std::string& label, std::optional<double> keepCenterHz) {
    if (!m.valid() || m.kind == "file" || m.kind == "soundcard" || m.kind == "siggen") { return; }
    DeviceOpenResult req;
    req.kind = m.kind;
    req.args = (req.kind == "soapy") ? m.soapyArgs : m.nativeArgs;
    req.requestRateHz = m.sampleRateHz > 0.0 ? m.sampleRateHz : 2.0e6;  // (the panel's default rate)
    req.rateUnchosen = !(m.sampleRateHz > 0.0);
    req.row = -1;
    if (req.kind != "soapy") {
        for (std::size_t i = 0; i < nativeDevices_.size(); ++i) {
            if (nativeDevices_[i].args == req.args) { req.row = kNativeRowBase + static_cast<int>(i); }
        }
    }
    // THE FREQUENCY IT HAD, read by the caller before the radio was closed (here the generator is what answers), and the radio itself as the one the next start remembers if
    // this reopen fails too (review of 0.99.118, engine finding 6): otherwise restoreKeep_ stays empty and the exit save names the generator.
    req.keepCenterHz = keepCenterHz;
    req.closedRadio = m;
    req.closedLabel = label;
    launchDeviceOpen(std::move(req), label);
}

std::int32_t Engine::radioSlowChoice(int choice, std::uint64_t serial) {
    if (choice == FOXAPP_RADIO_SLOW_SERVICE_RESTARTED) {
        // THE SERVICE WAS RESTARTED: the radio it was restarted for is opened again.
        if (!rx().slowRestartRadio_.valid()) { return FOXAPI_NO_CHANGE; }
        const cascade::gui::RememberedSource again = rx().slowRestartRadio_;
        const std::string label = rx().slowRestartLabel_;
        rx().slowRestartRadio_ = cascade::gui::RememberedSource{};
        const std::optional<double> keepCenterHz = rx().deviceOpenPending_ ? rx().pendingKeepCenterHz_ : carriedAirCentre();   // (before the close below)
        if (rx().deviceOpenPending_) { retirePendingOpen(); }
        if (rx().device_ != nullptr) {
            cascade::core::diagLogf("source: closing %s to open it again after the service restart", rx().deviceModel_.c_str());
            rx().device_ = nullptr;
            rx().soapyView_ = nullptr;
            rx().deviceArgs_.clear();
            rx().deviceModel_.clear();
            ++rx().sourceGen_;
            installSource(nullptr);
            rx().sourceKind_ = "siggen";
            applyConverterForSource();
            followInputRate();
        }
        reopenRemembered(again, label, keepCenterHz);
        return FOXAPI_OK;
    }
    SlowRadio s;
    if (!slowRadioOf(scopedSlot(), s) || s.serial != serial) { return FOXAPI_NO_CHANGE; }  // the banner this answers has gone
    using Choice = cascade::core::RadioOpLane::Choice;
    switch (choice) {
        case FOXAPP_RADIO_SLOW_KEEP_WAITING:
            if (s.open) {
                rx().openChoice_ = Choice::KeptWaiting;
                rx().openDeadline_ = std::chrono::steady_clock::now() + slowOpenLimit();
            } else {
                rx().radioOps_.keepWaiting();
            }
            return FOXAPI_OK;
        case FOXAPP_RADIO_SLOW_CANCEL:
            if (!s.open) {
                rx().radioOps_.cancel();
                return FOXAPI_OK;
            }
            {
                rx().openChoice_ = Choice::Cancelled;
                const cascade::gui::RememberedSource before = rx().pendingClosedRadio_;
                const std::string label = rx().pendingClosedLabel_;
                const std::optional<double> keepCenterHz = rx().pendingKeepCenterHz_;   // what the cancelled open was carrying: the radio before it was on this
                cascade::core::diagLogf("source: the open the user cancelled is set aside");
                retirePendingOpen();
                pollRadioOps();  // (the cancelled open's report, before the clock is used again)
                // THE LAST GOOD SETTING of an open is the radio that was open before it.
                reopenRemembered(before, label, keepCenterHz);
            }
            return FOXAPI_OK;
        case FOXAPP_RADIO_SLOW_RESTART_SERVICE: {
            if (!s.sdrplay) { return FOXAPI_UNSUPPORTED; }
            // The radio stays as it is while Windows restarts the service (closing it here, with a call inside, would cost this process its SDRplay session);
            // what to open again afterwards is remembered now. The restart itself is the interface's (it may raise a Windows prompt).
            cascade::gui::RememberedSource m;
            m.kind = "sdrplay";
            m.nativeArgs = s.open ? rx().openArgs_ : rx().deviceArgs_;
            m.sampleRateHz = rx().pipeline_.activeSource().sampleRateHz();
            rx().slowRestartRadio_ = m;
            rx().slowRestartLabel_ = s.name;
            if (s.open) {
                rx().openChoice_ = Choice::Restarted;
                rx().openDeadline_ = std::chrono::steady_clock::now() + cascade::core::RadioOpLane::kRestartAllowance;
            } else {
                rx().radioOps_.noteRestart();
            }
            return FOXAPI_OK;
        }
        default: break;
    }
    return FOXAPI_OUT_OF_RANGE;
}

}  // namespace cascade::engine
