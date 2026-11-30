// first_sound_host.cpp - see first_sound_host.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "first_sound_host.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>

#include "core/diag_log.hpp"
#include "core/engine_vocab.hpp"

namespace foxsdr::slintfirst {

namespace fsn = cascade::core::firstsound;

FirstSoundHost::FirstSoundHost(Io io, fsn::Band band) : io_(std::move(io)), controller_(band), bins_(4096) {}

// The first listed radio that hears FM, an RTL-SDR before the others. The whole SELECT_SOURCE text is the row's fact (the list's detail is cut at 159 bytes).
std::string FirstSoundHost::firstRadioId() {
    std::string chosen;
    for (std::uint32_t i = static_cast<std::uint32_t>(cascade::core::kNativeRowBase);; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        if (io_.table->readList(FOXAPI_LIST_DEVICES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
        const char* colon = std::strchr(item.detail, ':');
        if (colon == nullptr) { continue; }
        const std::string driver(item.detail, static_cast<std::size_t>(colon - item.detail));
        if (!fsn::hearsFmBroadcast(driver)) { continue; }
        std::string id;
        if (!io_.table->fact("fact.source.id." + std::to_string(item.id), id) || id.empty()) { continue; }
        if (driver == "rtlsdr") { return id; }
        if (chosen.empty()) { chosen = id; }
    }
    return chosen;
}

void FirstSoundHost::send(const fsn::Action& a) {
    FoxCommand c{};
    c.structSize = sizeof(c);
    switch (a.op) {
        case fsn::Op::ScanDevices: c.op = FOXAPI_OP_SCAN_DEVICES; break;
        case fsn::Op::OpenRadio:
            c.op = FOXAPI_OP_SELECT_SOURCE;
            std::snprintf(c.text, sizeof(c.text), "%s", a.text.c_str());
            break;
        case fsn::Op::SetRate:
            c.op = FOXAPI_OP_SET_SAMPLE_RATE;
            c.num[0] = a.hz;
            break;
        case fsn::Op::Run:
            c.op = FOXAPI_OP_RUN;
            c.ival[0] = 1;
            break;
        case fsn::Op::SetModeWfm:
            c.op = FOXAPI_OP_SET_MODE;
            c.ival[0] = FOXAPI_DEMOD_WFM;
            break;
        case fsn::Op::SetCentre:
            c.op = FOXAPI_OP_SET_CENTRE;
            c.num[0] = a.hz;
            break;
        case fsn::Op::Tune:
            c.op = FOXAPI_OP_SET_FREQUENCY;
            c.num[0] = a.hz;
            break;
    }
    io_.submit(c);
}

void FirstSoundHost::tick(const FoxReceiverState& st, double nowS) {
    if (ended_) {
        // THE LINE GOES when the person tunes somewhere else ("tune anywhere" has been done), or after a while. It first waits for the dial to arrive.
        if (!line_.empty()) {
            const double target = controller_.station().found ? controller_.station().hz : st.tunedHz;
            if (settledHz_ == 0.0 && (std::fabs(st.tunedHz - target) < 2000.0 || nowS - endedS_ > 3.0)) { settledHz_ = st.tunedHz; }
            if ((settledHz_ != 0.0 && std::fabs(st.tunedHz - settledHz_) > 2000.0) || nowS - endedS_ > kLineS) { line_.clear(); }
        }
        return;
    }
    fsn::View v;
    v.nowS = nowS;
    v.deviceOpen = (st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u;
    v.opening = (st.flags & FOXAPI_RX_DEVICE_OPENING) != 0u;
    v.running = (st.flags & FOXAPI_RX_RUNNING) != 0u;
    v.wfm = st.demodMode == FOXAPI_DEMOD_WFM;
    v.sampleRateHz = st.sampleRateHz;
    v.centreHz = st.centreHz;
    if (!v.deviceOpen && !v.opening) {
        if (radioId_.empty() && nowS - radioLookS_ > 0.2) {   // the list is walked five times a second at most
            radioLookS_ = nowS;
            radioId_ = firstRadioId();
        }
    }
    v.radioId = radioId_;
    if (v.deviceOpen) {
        for (std::uint32_t i = 0;; ++i) {
            FoxListItem item{};
            item.structSize = sizeof(item);
            if (io_.table->readList(FOXAPI_LIST_SAMPLE_RATES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
            v.rates.push_back(item.value[0]);
        }
        FoxSpectrumInfo info{};
        info.structSize = sizeof(info);
        if (io_.spectrum && io_.spectrum(seq_, info, bins_.data(), static_cast<std::uint32_t>(bins_.size())) == FOXAPI_OK && info.copied > 1) {
            seq_ = info.seq;
            v.frameSeq = info.seq;
            v.frameCentreHz = info.centreHz;
            v.frameSpanHz = info.spanHz;
            v.bins = bins_.data();
            v.binCount = info.copied;
        }
    }
    for (const fsn::Action& a : controller_.tick(v)) { send(a); }
    if (controller_.finished()) {
        ended_ = true;
        endedS_ = nowS;
        line_ = controller_.line();
        cascade::core::diagLogf("first sound: %s after %.1f s", fsn::resultName(controller_.result()), controller_.elapsedS());
    }
}

}  // namespace foxsdr::slintfirst
