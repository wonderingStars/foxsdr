// first_sound_host.cpp - see first_sound_host.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "core/setup_flow.hpp"
#include "core/first_sound_host.hpp"

#include <filesystem>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "core/app_commands.hpp"
#include "core/diag_log.hpp"
#include "core/engine_vocab.hpp"
#include "core/report_send_guard.hpp"

namespace cascade::core::firstsound {

FirstSoundHost::FirstSoundHost(Io io, Band band, std::vector<std::string> allowedDrivers, std::string traceDir)
    : io_(std::move(io)), controller_(band), bins_(4096), allowedDrivers_(std::move(allowedDrivers)), traceDir_(std::move(traceDir)) {
    if (!traceDir_.empty()) {
        traceTxt_ = std::fopen((traceDir_ + "/trace.txt").c_str(), "w");
        traceBin_ = std::fopen((traceDir_ + "/trace.bin").c_str(), "wb");
        controller_.setTrace([this](const Controller::FrameTrace& t) {
            if (traceTxt_ != nullptr) {
                std::fprintf(traceTxt_, "look %d step %zu t=%.3f sinceCmd=%.3f sinceReached=%.3f frameCentreOffKHz=%.1f bins=%zu span=%.0f accept=%d\n", t.look, t.step, t.sinceScanS,
                             t.sinceCommandS, t.sinceReachedS, (t.frameCentreHz - t.targetHz) / 1e3, t.binCount, t.spanHz, t.accepted ? 1 : 0);
                std::fflush(traceTxt_);
            }
            if (t.accepted && traceBin_ != nullptr) {
                const std::int32_t hdr[3] = {t.look, static_cast<std::int32_t>(t.step), static_cast<std::int32_t>(t.binCount)};
                const double d[3] = {t.frameCentreHz, t.spanHz, t.sinceScanS};
                std::fwrite(hdr, sizeof(hdr), 1, traceBin_);
                std::fwrite(d, sizeof(d), 1, traceBin_);
                std::fwrite(t.bins, sizeof(float), t.binCount, traceBin_);
                std::fflush(traceBin_);
            }
        });
    }
}

FirstSoundHost::~FirstSoundHost() {
    if (traceTxt_ != nullptr) { std::fclose(traceTxt_); }
    if (traceBin_ != nullptr) { std::fclose(traceBin_); }
}

bool FirstSoundHost::allowed(const std::string& key) const {
    return allowedDrivers_.empty() || std::find(allowedDrivers_.begin(), allowedDrivers_.end(), key) != allowedDrivers_.end();
}

// The first listed radio that hears FM, an RTL-SDR before the others, and apart from it the first SoapySDR radio of a family that can (a USRP B200). The whole SELECT_SOURCE
// text is the row's fact (the list's detail is cut at 159 bytes). A SoapySDR row is only ever one the person's own scan listed; first sound asks for that scan itself
// only when no native radio is there (the controller says when).
FirstSoundHost::Radios FirstSoundHost::firstRadios() {
    Radios out;
    for (std::uint32_t i = static_cast<std::uint32_t>(cascade::core::kNativeRowBase);; ++i) {
        FoxListItem item{};
        item.structSize = sizeof(item);
        if (io_.readList(FOXAPI_LIST_DEVICES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
        const char* colon = std::strchr(item.detail, ':');
        if (colon == nullptr) { continue; }
        const std::string driver(item.detail, static_cast<std::size_t>(colon - item.detail));
        std::string id;
        if (driver == "soapy") {
            if (!out.soapy.empty()) { continue; }
            if (!io_.fact("fact.source.id." + std::to_string(item.id), id) || id.empty()) { continue; }
            const std::string key = soapyDriverKey(std::string_view(id).substr(id.find(':') + 1));
            if (!soapyHearsFm(std::string_view(id).substr(id.find(':') + 1)) || !allowed(key)) { continue; }
            out.soapy = id;
            continue;
        }
        if (!hearsFmBroadcast(driver) || !allowed(driver)) { continue; }
        if (!io_.fact("fact.source.id." + std::to_string(item.id), id) || id.empty()) { continue; }
        if (driver == "rtlsdr") {
            out.native = id;
            continue;
        }
        if (out.native.empty()) { out.native = id; }
    }
    return out;
}

// fact.radio.1.range: "<lowest>,<highest>" centre frequency in Hz of the open radio (absent: the radio does not say).
void FirstSoundHost::readRange(View& v) {
    std::string text;
    if (!io_.fact("fact.radio.1.range", text)) { return; }
    const std::size_t comma = text.find(',');
    if (comma == std::string::npos) { return; }
    char* end = nullptr;
    const double lo = std::strtod(text.c_str(), &end);
    const double hi = std::strtod(text.c_str() + comma + 1, nullptr);
    if (!(hi > lo)) { return; }
    v.rangeKnown = true;
    v.rangeLoHz = lo;
    v.rangeHiHz = hi;
}

void FirstSoundHost::send(const Action& a) {
    FoxCommand c{};
    c.structSize = sizeof(c);
    switch (a.op) {
        // THE NATIVE WALK ONLY: it opens nothing and never runs the SoapySDR vendor search, and only a native radio is ever chosen here.
        case Op::ScanDevices: c.op = FOXAPP_OP_SCAN_NATIVE_ONLY; break;
        // THE WHOLE SEARCH (FOXAPI_OP_SCAN_DEVICES, ival[0] 0: not the Source panel's own Refresh): asked once, and only when no native radio that hears FM is listed, so the
        // SoapySDR radios (a USRP) are found. It is the search the Source list's own opening runs; nothing is opened by it.
        case Op::ScanAll: c.op = FOXAPI_OP_SCAN_DEVICES; c.ival[0] = 0; break;
        case Op::OpenRadio:
            c.op = FOXAPI_OP_SELECT_SOURCE;
            std::snprintf(c.text, sizeof(c.text), "%s", a.text.c_str());
            break;
        case Op::SetRate:
            c.op = FOXAPI_OP_SET_SAMPLE_RATE;
            c.num[0] = a.hz;
            break;
        case Op::Run:
            c.op = FOXAPI_OP_RUN;
            c.ival[0] = 1;
            break;
        case Op::SetModeWfm:
            c.op = FOXAPI_OP_SET_MODE;
            c.ival[0] = FOXAPI_DEMOD_WFM;
            break;
        case Op::SetCentre:
            c.op = FOXAPI_OP_SET_CENTRE;
            c.num[0] = a.hz;
            break;
        case Op::Tune:
            c.op = FOXAPI_OP_SET_FREQUENCY;
            c.num[0] = a.hz;
            break;
    }
    io_.submit(c);
}

// ANSWERED: a station tuned, "no station", or the person's own hand. Anything else (no radio, it did not open, cut short) leaves the search owed.
void FirstSoundHost::answered() {
    watching_ = false;
    if (!answerDir_.empty()) { (void)cascade::core::setup::markFirstSoundAnswered(std::filesystem::path(answerDir_)); }
}

void FirstSoundHost::tick(const FoxReceiverState& st, double nowS) {
    if (ended_) {
        if (watching_) {   // it ended with no answer: the person's hand still counts, for good
            std::string now;
            const std::uint64_t picks = io_.fact("fact.source.picks", now) ? std::strtoull(now.c_str(), nullptr, 10) : picks_;
            const std::uint32_t device = st.flags & (FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_DEVICE_OPENING);
            if (picks > picks_ || (device == device_ && std::fabs(st.tunedHz - leftHz_) > 2000.0)) { answered(); }
            if (device != device_) { device_ = device; leftHz_ = st.tunedHz; }   // a radio opening or closing moves the dial by itself
        }
        // THE LINE GOES when the person tunes somewhere else ("tune anywhere" has been done), or after a while. It first waits for the dial to arrive.
        if (!line_.empty()) {
            const double target = controller_.tunedHz() > 0.0 ? controller_.tunedHz() : st.tunedHz;
            if (settledHz_ == 0.0 && (std::fabs(st.tunedHz - target) < 2000.0 || nowS - endedS_ > 3.0)) { settledHz_ = st.tunedHz; }
            if ((settledHz_ != 0.0 && std::fabs(st.tunedHz - settledHz_) > 2000.0) || nowS - endedS_ > kLineS) { line_.clear(); }
        }
        return;
    }
    View v;
    v.nowS = nowS;
    v.deviceOpen = (st.flags & FOXAPI_RX_DEVICE_OPEN) != 0u;
    v.opening = (st.flags & FOXAPI_RX_DEVICE_OPENING) != 0u;
    v.running = (st.flags & FOXAPI_RX_RUNNING) != 0u;
    v.wfm = st.demodMode == FOXAPI_DEMOD_WFM;
    v.sampleRateHz = st.sampleRateHz;
    v.centreHz = st.centreHz;
    v.tunedHz = st.tunedHz;
    std::string picks;
    if (io_.fact("fact.source.picks", picks)) { v.sourcePicks = std::strtoull(picks.c_str(), nullptr, 10); }
    if (!v.deviceOpen && !v.opening) {
        if ((radioId_.empty() || soapyId_.empty()) && nowS - radioLookS_ > 0.2) {   // the list is walked five times a second at most
            radioLookS_ = nowS;
            const Radios found = firstRadios();
            radioId_ = found.native;
            soapyId_ = found.soapy;
        }
    }
    v.radioId = radioId_;
    v.soapyId = soapyId_;
    if (v.deviceOpen) {
        std::string kind;   // a radio the program opened itself: a SoapySDR one gets the same rate limit as one first sound opens
        v.openIsSoapy = io_.fact("fact.radio.1.source", kind) && kind == "soapy";
        readRange(v);
        for (std::uint32_t i = 0;; ++i) {
            FoxListItem item{};
            item.structSize = sizeof(item);
            if (io_.readList(FOXAPI_LIST_SAMPLE_RATES, i, &item) <= static_cast<std::int32_t>(i)) { break; }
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
    picks_ = v.sourcePicks;
    for (const Action& a : controller_.tick(v)) { send(a); }
    if (controller_.finished()) {
        ended_ = true;
        endedS_ = nowS;
        line_ = controller_.line();
        const Result r = controller_.result();
        if (r == Result::Playing || r == Result::WeakSignal || r == Result::NoStation || r == Result::UserTookOver) {
            answered();
        } else {
            watching_ = true;
            device_ = st.flags & (FOXAPI_RX_DEVICE_OPEN | FOXAPI_RX_DEVICE_OPENING);
            leftHz_ = st.tunedHz;
        }
        // (no frequency: this log travels in problem reports) how it ended, how long it took, how many looks, and what the signal judge heard
        const cascade::core::signal::Finding& f = controller_.signal();
        cascade::core::diagLogf("first sound: %s after %.1f s (%d look%s, signal %s%s)", controller_.logText(), controller_.elapsedS(), controller_.looksTaken(),
                                controller_.looksTaken() == 1 ? "" : "s", f.heard ? "heard" : "not heard", f.backgroundKnown ? "" : ", no background");
    }
}

std::int32_t keptFrameSpectrum(const std::vector<float>& frame, std::uint64_t seq, double centreHz, double spanHz, std::uint64_t sinceSeq, FoxSpectrumInfo& info,
                               float* bins, std::uint32_t cap) {
    if (seq == 0 || seq <= sinceSeq || frame.empty() || bins == nullptr || cap == 0) { return FOXAPI_NO_CHANGE; }
    const std::uint32_t n = static_cast<std::uint32_t>(frame.size());
    const std::uint32_t out = std::min(cap, n);
    if (out == n) {
        std::copy(frame.begin(), frame.end(), bins);
    } else {
        for (std::uint32_t i = 0; i < out; ++i) {
            const std::uint32_t a = static_cast<std::uint32_t>(std::uint64_t(i) * n / out);
            const std::uint32_t b = std::max(static_cast<std::uint32_t>(std::uint64_t(i + 1) * n / out), a + 1);
            bins[i] = *std::max_element(frame.begin() + a, frame.begin() + b);
        }
    }
    info.seq = seq;
    info.centreHz = centreHz;
    info.spanHz = spanHz;
    info.binCount = n;
    info.copied = out;
    return FOXAPI_OK;
}

std::unique_ptr<FirstSoundHost> startFirstSound(Startup start, const std::string& configPath, FirstSoundHost::Io io) {
    const std::size_t cut = configPath.find_last_of("/\\");
    const std::string folder = cut == std::string::npos ? std::string() : configPath.substr(0, cut);
    // (the address is only what the guard asks about: nothing is sent from here)
    start.testRun = !cascade::core::radioreport::outsideSendRefusal("https://foxsdr.com/", folder).empty();
    start.optIn = std::getenv("FOXSDR_FIRST_SOUND");
    start.owed = !folder.empty() && cascade::core::setup::firstSoundOwed(std::filesystem::path(folder));
    if (!runsHere(start)) { return nullptr; }
    cascade::core::diagLogf(start.newProfile ? "first sound: a new profile - looking for a radio and an FM station" : "first sound: still owed to a new profile - looking for an FM station");
    // THE TWO TEST SEAMS, a bounded or test run only: which radios may be used, and where to write what the scan saw.
    std::vector<std::string> allowedDrivers;
    std::string traceDir;
    if (start.bounded || start.testRun) {
        if (const char* only = std::getenv("FOXSDR_FIRST_SOUND_DRIVERS"); only != nullptr) {
            std::string list = only;
            std::size_t from = 0;
            while (from <= list.size()) {
                std::size_t comma = list.find(',', from);
                if (comma == std::string::npos) { comma = list.size(); }
                if (comma > from) { allowedDrivers.push_back(list.substr(from, comma - from)); }
                from = comma + 1;
            }
        }
        if (const char* dir = std::getenv("FOXSDR_FIRST_SOUND_TRACE"); dir != nullptr) { traceDir = dir; }
    }
    auto host = std::make_unique<FirstSoundHost>(std::move(io), fmBandFor(systemCountry()), std::move(allowedDrivers), std::move(traceDir));
    if (playsTheRadioThereIs(start)) { host->playTheOpenRadio(); }
    if (start.setupRan || (start.owed && !start.newProfile)) { host->countPicksFromNow(); }   // what the program restored or the setup picked is not the person's hand
    if (!folder.empty()) { host->rememberAnswerIn(folder); }
    return host;
}

}  // namespace cascade::core::firstsound
