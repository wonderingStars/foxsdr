// engine_radio_ops.cpp - A RADIO'S SETTINGS, OFF THE ENGINE CONTROL THREAD (CF3, 0.99.118).
//
// Every setting a client sends to the open radio goes through radioCall: the driver call runs on the radio's lane (core/radio_op_lane.hpp), this thread
// waits for it no longer than RadioOpLane::kInlineBudget, and everything the engine does with the answer runs here, in `done` - at once for a healthy
// radio, on a later pass for a slow one (pollRadioOps).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "engine/engine.hpp"

#include <memory>
#include <string>
#include <utility>

#include "core/diag_log.hpp"
#include "core/radio_events.hpp"
#include "source/device_source.hpp"
#include "source/sdrplay_source.hpp"

namespace cascade::engine {

namespace rre = cascade::core::radioreport;

bool Engine::radioCall(RadioCall c) {
    cascade::source::DeviceSource* const dev = rx().device_;
    if (dev == nullptr) { return false; }
    auto* const sdrplay = dynamic_cast<cascade::source::SdrPlaySource*>(dev);
    // What the worker saw, for `done`. Written by the worker before it says it has returned, read here only after that.
    struct Answer {
        std::string error;
        bool driverSaid = false;
    };
    auto answer = std::make_shared<Answer>();

    cascade::core::RadioOpLane::Op op;
    op.key = std::move(c.key);
    op.what = c.what;
    op.limit = sdrplay != nullptr ? cascade::core::RadioOpLane::kSdrPlaySettingLimit : cascade::core::RadioOpLane::kDefaultSettingLimit;
    op.work = [dev, sdrplay, answer, call = std::move(c.call), control = c.control, kind = rx().sourceKind_]() {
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
        if (!ok && !(sdrplay != nullptr && sdrplay->controlPending())) {
            if (answer->error.empty()) { answer->error = dev->lastError(); }
            if (control >= 0) { watch.noteRefusalIfSilent(dev, kind.c_str(), static_cast<rre::Control>(control), answer->error); }
        }
        answer->driverSaid = rre::refusalSequence() != before;
        return ok;
    };
    op.done = [dev, answer, done = std::move(c.done)](bool ok) {
        std::string error;
        if (!ok) { error = answer->error.empty() ? std::string(dev->lastError()) : answer->error; }
        if (done) { done(ok, error, answer->driverSaid); }
    };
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

void Engine::showDeviceGain(const std::string& stage) {
    if (rx().device_ == nullptr) { return; }
    for (std::size_t i = 0; i < rx().deviceGainNames_.size() && i < rx().deviceGainsDb_.size(); ++i) {
        if (rx().deviceGainNames_[i] == stage) { rx().deviceGainsDb_[i] = static_cast<float>(rx().device_->gainDb(stage)); }
    }
}

void Engine::pollRadioOps() {
    rx().radioOps_.poll();
}

}  // namespace cascade::engine
