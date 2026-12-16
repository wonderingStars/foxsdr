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
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/app_commands.hpp"
#include "core/config.hpp"
#include "core/engine_vocab.hpp"   // kNativeRowBase
#include "core/radio_setup.hpp"
#include "core/setup_host.hpp"
#include "core/setup_radio_check.hpp"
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

// ---- THE ROW A PERSON PICKS OPENS THAT STICK (0.99.122) ---------------------------------------------------------------------------------------------------
// The setup's rows come from the bus walk; the program's list from its own walk, in another order. Candidates here are made by the real radio check from devnodes,
// and opened by the real h.open against a stand-in engine that lists its rows in whatever order the test says.
namespace rs = cascade::core::radiosetup;

void node(rs::Inventory& inv, std::uint16_t vid, std::uint16_t pid, const std::string& id, const std::string& parent, const std::string& service) {
    rs::BusDevnode d;
    d.vid = vid;
    d.pid = pid;
    d.instanceId = id;
    d.parentInstanceId = parent;
    d.service = service;
    rs::UsbNode n;
    if (rs::busNodeFrom(d, n)) { inv.usb.push_back(n); }
}
const std::string kA = "USB\\VID_0BDA&PID_2838\\00000001";        // the one Windows gave the stick's own serial
const std::string kB = "USB\\VID_0BDA&PID_2838\\6&2C1A9F0&0&2";   // a second stick with the same serial gets an id of Windows's own
void rtl(rs::Inventory& inv, const std::string& unit, bool winusb) {
    node(inv, 0x0bda, 0x2838, unit, "", "usbccgp");
    node(inv, 0x0bda, 0x2838, "USB\\VID_0BDA&PID_2838&MI_00\\7&" + unit.substr(unit.rfind('\\') + 1), unit, winusb ? "WinUSB" : "");
}
void hackrf(rs::Inventory& inv) { node(inv, 0x1d50, 0x6089, "USB\\VID_1D50&PID_6089\\0000H", "", "WinUSB"); }

std::vector<sc::Candidate> candidatesOf(rs::Inventory inv) {
    inv.probed = true;
    inv.usbListed = true;
    sc::Hooks h;
    h.platform = sc::Platform::Windows;
    h.nowMs = [] { return std::int64_t{0}; };
    h.inventory = [inv] { return inv; };
    h.open = [](const sc::Candidate&) { return sc::OpenResult{}; };
    h.release = [](const sc::Candidate&) {};
    sc::RadioCheck check(h, sc::RadioCheck::Mode::Setup);
    check.start();
    check.step();
    std::vector<sc::Candidate> out;
    for (const sc::RadioEntry& e : check.snapshot().radios) { out.push_back(e.radio); }
    return out;
}

struct ListEngine {
    std::vector<std::string> ids;          // the program's native rows, in its own order
    std::vector<std::string> afterScan;    // what a second scan finds ("" = the same)
    std::vector<std::string> selected;
    int scans = 0;
    std::int64_t now = 0;
    std::shared_ptr<EngineIo> io() {
        auto e = std::make_shared<EngineIo>();
        const std::uint32_t first = static_cast<std::uint32_t>(cascade::core::kNativeRowBase);
        e->nowMs = [this] { return now; };
        e->sleepMs = [this](int ms) { now += ms; };
        e->readList = [this, first](std::uint32_t list, std::uint32_t index, FoxListItem* out) -> std::int32_t {
            if (list != FOXAPI_LIST_DEVICES) { return 0; }
            const std::int32_t count = static_cast<std::int32_t>(first + ids.size());
            if (out != nullptr && index >= first && index < first + ids.size()) {
                out->id = 70 + (index - first);
                std::snprintf(out->detail, sizeof(out->detail), "%s", ids[index - first].c_str());
            }
            return count;
        };
        e->fact = [this](const std::string& key, std::string& out) {
            for (std::size_t i = 0; i < ids.size(); ++i) {
                if (key == "fact.source.id." + std::to_string(70 + i)) { out = ids[i]; return true; }
            }
            return false;
        };
        e->state = [](FoxReceiverState& st) { st.flags = FOXAPI_RX_DEVICE_OPEN; return true; };
        e->submit = [this](const FoxCommand& c) {
            if (c.op == FOXAPI_OP_SELECT_SOURCE) { selected.push_back(c.text); }
            if (c.op == FOXAPP_OP_SCAN_NATIVE_ONLY && ++scans > 1 && !afterScan.empty()) { ids = afterScan; }
        };
        return e;
    }
};

using foxsdr::setupwin::StickRow;
using Sticks = std::optional<std::vector<StickRow>>;

sc::Hooks hooksOver(std::shared_ptr<EngineIo> io, Sticks sticks) {
    foxsdr::setupwin::EngineHookOptions o;
    o.nowMs = [io] { return io->nowMs(); };
    o.stickRows = [sticks](const std::string& family) { return family == "rtlsdr" ? sticks : Sticks(); };
    return foxsdr::setupwin::makeEngineHooks(io, o);
}

// Opens `c` and says which row was selected ("" = none, and the open failed).
std::string opened(const sc::Hooks& h, ListEngine& e, const sc::Candidate& c, const std::string& mustNotSay = std::string()) {
    const std::size_t before = e.selected.size();
    const sc::OpenResult r = h.open(c);
    if (!mustNotSay.empty()) { CHECK(r.detail.find(mustNotSay) == std::string::npos); }
    if (e.selected.size() == before) {
        CHECK(r.status == sc::OpenStatus::Failed && !r.detail.empty());
        return std::string();
    }
    return e.selected.back();
}

const char* const kRowA = "rtlsdr:serial=00000001";
const char* const kRowB = "rtlsdr:index=1";

void testTheStickPickedIsTheStickOpened() {
    rs::Inventory inv;
    rtl(inv, kA, true);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    CHECK(c.size() == 2);
    if (c.size() != 2) { return; }
    CHECK(c[0].unit == kA && c[1].unit == kB);
    ListEngine e;
    e.ids = {kRowB, kRowA};                                                  // the program lists them the other way round
    const sc::Hooks h = hooksOver(e.io(), Sticks({{kB, kRowB}, {kA, kRowA}}));
    CHECK(opened(h, e, c[1]) == kRowB);                                      // the second picked first
    CHECK(opened(h, e, c[0]) == kRowA);
}

void testAStickWithoutADriverDoesNotShiftTheCount() {
    rs::Inventory inv;
    rtl(inv, "USB\\VID_0BDA&PID_2838\\NODRIVER", false);
    rtl(inv, kA, true);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    CHECK(c.size() == 3);
    if (c.size() != 3) { return; }
    CHECK(c[1].place == 0 && c[2].place == 1);
    ListEngine e;                                                            // no unit information: the place among those that can be opened
    e.ids = {kRowA, kRowB};
    const sc::Hooks h = hooksOver(e.io(), Sticks());
    CHECK(opened(h, e, c[2]) == kRowB);                                      // whichever is opened first
    CHECK(opened(h, e, c[1]) == kRowA);
}

void testAnotherFamilyBetweenTwoSticks() {
    rs::Inventory inv;
    rtl(inv, kA, true);
    hackrf(inv);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    CHECK(c.size() == 3);
    if (c.size() != 3) { return; }
    ListEngine e;
    e.ids = {"hackrf:serial=0000H", kRowA, kRowB};
    const sc::Hooks h = hooksOver(e.io(), Sticks());
    CHECK(opened(h, e, c[0]) == kRowA);
    CHECK(opened(h, e, c[2]) == kRowB);
    CHECK(opened(h, e, c[1]) == "hackrf:serial=0000H");
}

void testAStickThatHasGoneIsNotReplacedByAnother() {
    rs::Inventory inv;
    rtl(inv, kA, true);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    CHECK(c.size() == 2);
    if (c.size() != 2) { return; }
    ListEngine e;
    e.ids = {kRowA, kRowB};                                                  // the program's list is from before
    const sc::Hooks h = hooksOver(e.io(), Sticks({{kA, kRowA}}));            // the bus: the second has been pulled out
    CHECK(opened(h, e, c[1], "2C1A9F0").empty());
    CHECK(opened(h, e, c[0]) == kRowA);
}

void testAStickTheListDoesNotHoldYetIsLookedForAgain() {
    rs::Inventory inv;
    rtl(inv, kA, true);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    if (c.size() != 2) { CHECK(c.size() == 2); return; }
    ListEngine e;
    e.ids = {kRowA};
    e.afterScan = {kRowA, kRowB};
    const sc::Hooks h = hooksOver(e.io(), Sticks({{kA, kRowA}, {kB, kRowB}}));
    CHECK(opened(h, e, c[1]) == kRowB);
    CHECK(e.scans == 2);
    ListEngine never;                                                        // and one the list never holds is said to be missing
    never.ids = {kRowA};
    const sc::Hooks h2 = hooksOver(never.io(), Sticks({{kA, kRowA}, {kB, kRowB}}));
    CHECK(opened(h2, never, c[1], "2C1A9F0").empty());
}

// ---- AND THE ONE PICKED AT THE END OF SETUP IS THAT STICK ---------------------------------------------------------------------------------------------------
using foxsdr::setupwin::rowForRadioId;

std::vector<std::string> radioIds(const std::vector<sc::Candidate>& candidates) {
    std::vector<sc::RadioEntry> entries;
    for (const sc::Candidate& c : candidates) {
        sc::RadioEntry e;
        e.radio = c;
        entries.push_back(e);
    }
    return cascade::core::setup::radioIdsFor(entries);
}

void testThePickAtTheEndIsTheStickThatWasTested() {
    rs::Inventory inv;
    rtl(inv, kA, true);
    rtl(inv, kB, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    if (c.size() != 2) { CHECK(c.size() == 2); return; }
    const std::vector<std::string> ids = radioIds(c);
    ListEngine e;
    e.ids = {kRowB, kRowA};
    auto present = std::make_shared<std::vector<StickRow>>(std::vector<StickRow>{{kB, kRowB}, {kA, kRowA}});
    foxsdr::setupwin::EngineHookOptions o;
    const std::shared_ptr<EngineIo> io = e.io();
    o.nowMs = [io] { return io->nowMs(); };
    o.stickRows = [present](const std::string&) { return Sticks(*present); };
    const sc::Hooks h = foxsdr::setupwin::makeEngineHooks(io, o);
    CHECK(opened(h, e, c[1]) == kRowB);
    CHECK(opened(h, e, c[0]) == kRowA);
    CHECK(rowForRadioId(*e.io(), ids[1]) == kRowB);   // (another EngineIo, as the end of setup uses)
    CHECK(rowForRadioId(*e.io(), ids[0]) == kRowA);
    present->erase(present->begin());                  // the second is pulled out before setup is finished
    CHECK(rowForRadioId(*e.io(), ids[1]).empty());
}

void testTwoModelsOfOneFamilyAtTheEnd() {
    const std::string other = "USB\\VID_0BDA&PID_2832\\77";
    rs::Inventory inv;
    node(inv, 0x0bda, 0x2832, other, "", "WinUSB");
    rtl(inv, kA, true);
    const std::vector<sc::Candidate> c = candidatesOf(inv);
    if (c.size() != 2) { CHECK(c.size() == 2); return; }
    const std::vector<std::string> ids = radioIds(c);
    CHECK(ids[0] != ids[1]);
    ListEngine e;
    e.ids = {"rtlsdr:serial=77", kRowA};
    const sc::Hooks h = hooksOver(e.io(), Sticks({{other, "rtlsdr:serial=77"}, {kA, kRowA}}));
    CHECK(opened(h, e, c[0]) == "rtlsdr:serial=77");
    CHECK(opened(h, e, c[1]) == kRowA);
    CHECK(rowForRadioId(*e.io(), ids[1]) == kRowA);
    CHECK(rowForRadioId(*e.io(), ids[0]) == "rtlsdr:serial=77");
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

// BEFORE THE WINDOW HANDS OVER, the radio the setup picked has to be open, or the next program finds nothing saved
void testTheHandOverWaitsForTheRadio() {
    std::int64_t now = 0;
    int slept = 0;
    foxsdr::setupwin::EngineIo io;
    io.nowMs = [&] { return now; };
    io.sleepMs = [&](int ms) { now += ms; ++slept; };
    io.state = [&](FoxReceiverState& s) {
        s = FoxReceiverState{};
        s.flags = now < 1500 ? FOXAPI_RX_DEVICE_OPENING : FOXAPI_RX_DEVICE_OPEN;
        return true;
    };
    foxsdr::setupwin::waitForTheRadio(io, 9000);
    CHECK(now >= 1500 && now < 2000);
    now = 0;
    io.state = [&](FoxReceiverState& s) { s = FoxReceiverState{}; s.flags = FOXAPI_RX_DEVICE_OPENING; return true; };
    foxsdr::setupwin::waitForTheRadio(io, 9000);
    CHECK(now >= 9000 && now < 9500);   // never open: bounded
    now = 0;
    io.state = [&](FoxReceiverState& s) { s = FoxReceiverState{}; return true; };
    foxsdr::setupwin::waitForTheRadio(io, 9000);
    CHECK(now >= 600 && now < 1000);    // nothing opening at all: not waited for
}

int main() {
    testTheHandOverWaitsForTheRadio();
    testTheStreetMapsAreAskedFor();
    testTheSavedRadioIsPutBack();
    testARadioThatDoesNotComeBackIsNotWaitedForLong();
    testEverySourceKindAndNone();
    testTheChosenOutputIsApplied();
    testNoOutputToApply();
    testTheSecondOfTwoRadiosIsTheOnePicked();
    testTheStickPickedIsTheStickOpened();
    testAStickWithoutADriverDoesNotShiftTheCount();
    testAnotherFamilyBetweenTwoSticks();
    testAStickThatHasGoneIsNotReplacedByAnother();
    testAStickTheListDoesNotHoldYetIsLookedForAgain();
    testThePickAtTheEndIsTheStickThatWasTested();
    testTwoModelsOfOneFamilyAtTheEnd();
    testNothingOnTheAir();
    testAStationIsHeard();
    testALookCutShortIsUndecided();
    testNoFramesAtAll();
    testARadioThatWillNotRetuneIsUndecided();
    testTheCommandsAreReceiveOnlyAndSpreadTheCentres();
    return testSummary("test_slint_setup_hooks");
}
