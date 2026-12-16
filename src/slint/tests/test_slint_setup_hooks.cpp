// Tests for the first-run setup's REAL listen (src/slint/setup_win_hooks.cpp listenWith, 0.99.121, lane SW1) joined to lane NS1's any-signal judge, over a STAND-IN ENGINE: a made-up radio that
// retunes when told, serves spectrum frames on a clock the test moves, and has the artefacts a real RTL-SDR has (a fixed-offset hump). No real radio, no window, no sound, no network.
//
//   L1  noise and the radio's own hump, nothing else: NOT heard, and not "undecided" either (a whole look was taken): the check may say "nothing heard"
//   L2  a station on the air: heard (Weak or Strong), on the first look and on the second
//   L3  the look is cut short (frames stop): UNDECIDED - never heard, never "no signal"; samples did arrive
//   L4  a radio that sends no frames at all: no samples, not undecided (the check's own "no samples" rule handles it)
//   L5  a radio that will not retune (clamped): too few centres judged: undecided, not "no signal"
//   L6  the commands: only SET_CENTRE (receive only), six centres, the second look half a step along
//   O1  the chosen sound output is applied through the engine's own AUDIO_DEVICE command, by the engine's own number for the device with that name (0.99.121 join, hand change e)
//   O2  no name (the Windows default), a name the engine does not list, or an engine with no list: nothing is sent and the answer says so
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/engine_vocab.hpp"   // kNativeRowBase
#include "setup_win_hooks.hpp"
#include "test_check.hpp"

using foxsdr::setupwin::EngineIo;
using foxsdr::setupwin::listenWith;
using foxsdr::setupwin::selectOutputByName;
namespace sc = cascade::core::setupcheck;

namespace {

struct FakeRadio {
    std::int64_t now = 0;
    double base = 100.0e6;
    double span = 2.4e6;
    double centre = 100.0e6;
    double target = 100.0e6;
    std::int64_t retuneDoneAt = 0;
    bool retunes = true;                // false: clamped, never leaves its centre
    std::int64_t framesUntil = INT64_MAX;   // frames stop arriving after this time
    bool silent = false;                // no frames at all
    double stationHz = 0.0;             // 0: none
    double stationDb = 22.0;
    double stationWidthHz = 150e3;
    std::vector<double> commanded;
    std::vector<std::uint32_t> ops;

    std::uint32_t lcg = 12345u;
    float noise() {
        lcg = lcg * 1664525u + 1013904223u;
        return static_cast<float>((lcg >> 16) & 0xFF) / 255.0f - 0.5f;   // +-0.5 dB
    }

    EngineIo io() {
        EngineIo e;
        e.nowMs = [this] { return now; };
        e.sleepMs = [this](int ms) { now += ms; };
        e.submit = [this](const FoxCommand& c) {
            ops.push_back(c.op);
            if (c.op == FOXAPI_OP_SET_CENTRE) {
                commanded.push_back(c.num[0]);
                if (retunes) {
                    target = c.num[0];
                    retuneDoneAt = now + 120;
                }
            }
        };
        e.spectrum = [this](std::uint64_t since, FoxSpectrumInfo& info, float* bins, std::uint32_t cap) -> std::int32_t {
            if (silent || now > framesUntil) { return FOXAPI_NO_CHANGE; }
            now += 5;   // reading takes a moment, so a loop that spins still moves the clock
            const std::uint64_t seq = static_cast<std::uint64_t>(now / 33) + 1;
            if (seq <= since) { return FOXAPI_NO_CHANGE; }
            centre = now >= retuneDoneAt ? target : centre;
            const std::uint32_t n = cap < 4096u ? cap : 4096u;
            for (std::uint32_t i = 0; i < n; ++i) {
                const double off = (static_cast<double>(i) / n - 0.5) * span;
                double db = -80.0 + noise();
                if (std::fabs(off - 404e3) < 20e3) { db += 12.0; }                     // the radio's own hump, fixed OFFSET from its centre
                if (stationHz > 0.0 && std::fabs(centre + off - stationHz) < stationWidthHz / 2) { db += stationDb; }   // a station, fixed FREQUENCY
                bins[i] = static_cast<float>(db);
            }
            info = FoxSpectrumInfo{};
            info.structSize = sizeof(info);
            info.binCount = n;
            info.seq = seq;
            info.centreHz = centre;
            info.spanHz = span;
            info.copied = n;
            return FOXAPI_OK;
        };
        return e;
    }
};

void testNothingOnTheAir() {
    FakeRadio r;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples);
    CHECK(l.level == sc::Level::None);
    CHECK(!l.undecided);                                  // six centres were judged: this is a real "heard nothing"
    CHECK(l.detail.find("6 of 6") != std::string::npos);
    const sc::ListenResult l2 = listenWith(e, 1);
    CHECK(l2.level == sc::Level::None && !l2.undecided);
}

void testAStationIsHeard() {
    for (int look = 0; look < 2; ++look) {
        FakeRadio r;
        r.stationHz = r.base + 0.3 * r.span;              // inside the usable middle of some centres
        EngineIo e = r.io();
        const sc::ListenResult l = listenWith(e, look);
        CHECK(l.gotSamples && l.level != sc::Level::None && !l.undecided);
    }
    FakeRadio loud;
    loud.stationHz = loud.base + 0.25 * loud.span;
    loud.stationDb = 35.0;
    EngineIo e = loud.io();
    CHECK(listenWith(e, 0).level == sc::Level::Strong);
}

void testALookCutShortIsUndecided() {
    FakeRadio r;
    r.framesUntil = 1200;                                 // the frames stop about two steps in
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples);
    CHECK(l.level == sc::Level::None);
    CHECK(l.undecided);                                   // NOT "no signal": too little of the band was looked at to say
    CHECK(l.detail.find("of 6 steps judged") != std::string::npos && l.detail.find("6 of 6") == std::string::npos);
}

void testNoFramesAtAll() {
    FakeRadio r;
    r.silent = true;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(!l.gotSamples && l.level == sc::Level::None && !l.undecided);
    CHECK(r.ops.empty());                                 // nothing to retune: no command was sent
}

void testARadioThatWillNotRetuneIsUndecided() {
    FakeRadio r;
    r.retunes = false;
    EngineIo e = r.io();
    const sc::ListenResult l = listenWith(e, 0);
    CHECK(l.gotSamples && l.level == sc::Level::None && l.undecided);
}

void testTheCommandsAreReceiveOnlyAndSpreadTheCentres() {
    FakeRadio r;
    EngineIo e = r.io();
    (void)listenWith(e, 0);
    for (const std::uint32_t op : r.ops) { CHECK(op == FOXAPI_OP_SET_CENTRE); }    // retune and nothing else: no transmit, no mode, no gain
    CHECK(r.commanded.size() == 6);
    std::set<long long> distinct;
    for (const double c : r.commanded) { distinct.insert(static_cast<long long>(c)); }
    CHECK(distinct.size() == 6);
    CHECK(!r.commanded.empty() && std::fabs(r.commanded.front() - (r.base - 2.0 * 0.8 * r.span)) < 1.0);
    FakeRadio r2;
    EngineIo e2 = r2.io();
    (void)listenWith(e2, 1);
    CHECK(!r2.commanded.empty() && std::fabs(r2.commanded.front() - (r2.base + (0.0 - 2.0 + 0.5) * 0.8 * r2.span)) < 1.0);   // the second look starts half a step along
}

// THE ENGINE'S SINKS LIST: names and the numbers AUDIO_DEVICE takes (value[0]).
EngineIo outputsEngine(const std::vector<std::pair<std::string, long long>>& devices, std::vector<FoxCommand>& sent) {
    EngineIo e;
    e.readList = [devices](std::uint32_t list, std::uint32_t index, FoxListItem* out) -> std::int32_t {
        if (list != FOXAPI_LIST_AUDIO_DEVICES) { return 0; }
        if (index < devices.size()) {
            *out = FoxListItem{};
            out->structSize = sizeof(*out);
            std::snprintf(out->name, sizeof(out->name), "%s", devices[index].first.c_str());
            out->value[0] = static_cast<double>(devices[index].second);
        }
        return static_cast<std::int32_t>(devices.size());
    };
    e.submit = [&sent](const FoxCommand& c) { sent.push_back(c); };
    return e;
}

void testTheChosenOutputIsApplied() {
    std::vector<FoxCommand> sent;
    EngineIo e = outputsEngine({{"Speakers (Realtek)", 3}, {"Headphones (USB)", 7}, {"Monitor (HDMI)", 9}}, sent);
    CHECK(selectOutputByName(e, "Headphones (USB)"));
    CHECK(sent.size() == 1 && sent[0].op == FOXAPI_OP_AUDIO_DEVICE && sent[0].ival[0] == 7);   // the engine's number (not the position in the list)
    sent.clear();
    CHECK(selectOutputByName(e, "Speakers (Realtek)"));
    CHECK(sent.size() == 1 && sent[0].ival[0] == 3);
}

void testNoOutputToApply() {
    std::vector<FoxCommand> sent;
    EngineIo e = outputsEngine({{"Speakers (Realtek)", 3}}, sent);
    CHECK(!selectOutputByName(e, ""));                       // the Windows default: the engine's own choice stands
    CHECK(!selectOutputByName(e, "Headphones (USB)"));       // not in the engine's list (unplugged since): nothing guessed
    CHECK(sent.empty());
    EngineIo none;
    CHECK(!selectOutputByName(none, "Speakers (Realtek)"));  // no list, no submit: no crash
    std::vector<FoxCommand> sent2;
    EngineIo emptyList = outputsEngine({}, sent2);
    CHECK(!selectOutputByName(emptyList, "Speakers (Realtek)") && sent2.empty());
}

// ---- two radios of one kind: the one the person chose is the one selected (0.99.122) --------------------------------------------------------------------------
void testTheSecondOfTwoRadiosIsTheOnePicked() {
    EngineIo e;
    e.readList = [](std::uint32_t list, std::uint32_t index, FoxListItem* out) -> std::int32_t {
        if (list != FOXAPI_LIST_DEVICES) { return 0; }
        const std::uint32_t first = static_cast<std::uint32_t>(cascade::core::kNativeRowBase);
        if (index < first || index >= first + 2) { return static_cast<std::int32_t>(index); }
        if (out) {
            out->id = 70 + (index - first);
            std::snprintf(out->detail, sizeof(out->detail), "rtlsdr:serial=%u", index - first + 1);
        }
        return static_cast<std::int32_t>(index) + 1;
    };
    e.fact = [](const std::string& key, std::string& out) {
        if (key == "fact.source.id.70") { out = "rtlsdr:serial=1"; return true; }
        if (key == "fact.source.id.71") { out = "rtlsdr:serial=2"; return true; }
        return false;
    };
    CHECK(rowFor(e, "rtlsdr", 0) == "rtlsdr:serial=1");
    CHECK(rowFor(e, "rtlsdr", 1) == "rtlsdr:serial=2");   // "rtlsdr:0bda:2838:1", the second one chosen
    CHECK(rowFor(e, "rtlsdr", 2).empty());
}

// ---- the radio an existing person has, put back after a check (0.99.122) ---------------------------------------------------------------------------------------------------------
struct SourceEngine {
    std::int64_t now = 0;
    std::int64_t opensAt = -1;          // the KEEP_SAVED_RADIO's open is pending until then
    bool deviceOpen = false;
    bool comesUp = true;                // false: the saved radio does not open (unplugged)
    bool running = true;
    double centre = 89.1e6;
    struct Sent { std::uint32_t op; std::string text; double num; long long ival; std::int64_t at; };
    std::vector<Sent> sent;
    EngineIo io() {
        EngineIo e;
        e.nowMs = [this] { return now; };
        e.sleepMs = [this](int ms) { now += ms; };
        e.readList = [](std::uint32_t list, std::uint32_t index, FoxListItem* out) -> std::int32_t {
            if (list != FOXAPI_LIST_DEVICES) { return 0; }
            if (out && index == 0) { out->id = 77; }
            return 1;
        };
        e.fact = [](const std::string& key, std::string& out) {
            if (key != "fact.source.id.77") { return false; }
            out = "siggen";
            return true;
        };
        e.submit = [this](const FoxCommand& c) {
            sent.push_back({c.op, c.text, c.num[0], c.ival[0], now});
            if (c.op == FOXAPI_OP_SELECT_SOURCE && std::string(c.text) == "siggen") { deviceOpen = false; }
            if (c.op == FOXAPP_OP_KEEP_SAVED_RADIO && std::string(c.text).rfind("file:", 0) != 0 && std::string(c.text).rfind("soundcard:", 0) != 0) { opensAt = now + 1500; }
        };
        e.state = [this](FoxReceiverState& s) {
            if (opensAt >= 0 && now >= opensAt) {
                opensAt = -1;
                deviceOpen = comesUp;
            }
            s.flags = (running ? FOXAPI_RX_RUNNING : 0u) | (deviceOpen ? FOXAPI_RX_DEVICE_OPEN : 0u) | (opensAt >= 0 ? FOXAPI_RX_DEVICE_OPENING : 0u);
            s.centreHz = centre;
            return true;
        };
        return e;
    }
    std::string line() const {   // what was sent, in order
        std::string out;
        for (const Sent& s : sent) {
            if (s.op == FOXAPI_OP_SELECT_SOURCE) { out += "select " + s.text + "; "; }
            else if (s.op == FOXAPP_OP_KEEP_SAVED_RADIO) { out += "keep " + s.text + " " + std::to_string(static_cast<long long>(s.num)) + "; "; }
            else if (s.op == FOXAPI_OP_SET_CENTRE) { out += "centre " + std::to_string(static_cast<long long>(s.num)) + "; "; }
            else if (s.op == FOXAPI_OP_RUN) { out += std::string("run ") + (s.ival ? "1" : "0") + "; "; }
            else { out += "OTHER; "; }
        }
        return out;
    }
};

void testTheSavedRadioIsPutBack() {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "rtlsdr";
    cfg.nativeArgs = "serial=1";
    cfg.soapyArgs = "driver=old";
    cfg.sampleRateHz = 2.4e6;
    SourceEngine r;
    EngineIo e = r.io();
    const foxsdr::setupwin::SavedSource s = foxsdr::setupwin::savedSourceFrom(cfg, e);
    CHECK(s.id == "rtlsdr:serial=1" && s.sampleRateHz == 2.4e6 && s.centreHz == 89.1e6 && s.running);
    r.centre = 101.7e6;   // the check tuned about
    foxsdr::setupwin::restoreSavedSource(e, s, 9000);
    CHECK(r.line() == "select siggen; centre 89100000; keep rtlsdr:serial=1 2400000; run 1; ");
    CHECK(!r.sent.empty() && r.sent.back().at >= 1500);   // run only once the radio is open
}

void testARadioThatDoesNotComeBackIsNotWaitedForLong() {
    cascade::core::AppConfig cfg;
    cfg.sourceKind = "soapy";
    cfg.soapyArgs = "driver=lime";
    cfg.nativeArgs = "serial=9";
    SourceEngine r;
    r.running = false;
    r.comesUp = false;
    EngineIo e = r.io();
    const foxsdr::setupwin::SavedSource s = foxsdr::setupwin::savedSourceFrom(cfg, e);
    foxsdr::setupwin::restoreSavedSource(e, s, 9000);
    CHECK(r.line() == "select siggen; centre 89100000; keep soapy:driver=lime 2000000; run 0; ");
    CHECK(r.now < 3000);
}

void testEverySourceKindAndNone() {
    SourceEngine r;
    EngineIo e = r.io();
    cascade::core::AppConfig cfg;
    CHECK(foxsdr::setupwin::savedSourceFrom(cfg, e).id.empty());              // the signal generator
    cfg.sourceKind = "rtlsdr";
    CHECK(foxsdr::setupwin::savedSourceFrom(cfg, e).id.empty());              // a kind with no arguments names no radio
    cfg.sourceKind = "soundcard";
    CHECK(foxsdr::setupwin::savedSourceFrom(cfg, e).id == "soundcard:open");
    cfg.sourceKind = "file";
    cfg.iqFilePath = "C:/recordings/one.wav";
    CHECK(foxsdr::setupwin::savedSourceFrom(cfg, e).id == "file:C:/recordings/one.wav");
    foxsdr::setupwin::restoreSavedSource(e, foxsdr::setupwin::savedSourceFrom(cfg, e), 9000);
    CHECK(r.line() == "select siggen; centre 89100000; select file:C:/recordings/one.wav; keep file:C:/recordings/one.wav 2000000; run 1; ");
    SourceEngine none;
    EngineIo n = none.io();
    cascade::core::AppConfig gen;
    foxsdr::setupwin::restoreSavedSource(n, foxsdr::setupwin::savedSourceFrom(gen, n), 9000);
    CHECK(none.line() == "select siggen; centre 89100000; run 1; ");
}

}  // namespace

// A setup finished in a running program: the engine is told to look at the note the setup wrote (core/street_maps.hpp). One command, nothing else.
void testTheStreetMapsAreAskedFor() {
    std::vector<FoxCommand> sent;
    EngineIo e;
    e.submit = [&sent](const FoxCommand& c) { sent.push_back(c); };
    foxsdr::setupwin::askForStreetMaps(e);
    CHECK(sent.size() == 1u && sent[0].op == FOXAPP_OP_STREET_MAPS && sent[0].structSize == sizeof(FoxCommand));
    EngineIo none;
    foxsdr::setupwin::askForStreetMaps(none);   // no engine to tell: the next start reads the note
}

int main() {
    testTheStreetMapsAreAskedFor();
    testTheSavedRadioIsPutBack();
    testARadioThatDoesNotComeBackIsNotWaitedForLong();
    testEverySourceKindAndNone();
    testTheChosenOutputIsApplied();
    testNoOutputToApply();
    testTheSecondOfTwoRadiosIsTheOnePicked();
    testNothingOnTheAir();
    testAStationIsHeard();
    testALookCutShortIsUndecided();
    testNoFramesAtAll();
    testARadioThatWillNotRetuneIsUndecided();
    testTheCommandsAreReceiveOnlyAndSpreadTheCentres();
    return testSummary("test_slint_setup_hooks");
}
