// test_engine_api_net_radios.cpp - THE SEARCH FOR openHPSDR RADIOS ON THE LOCAL NETWORK AS PART OF THE ENGINE'S RADIO SEARCH (lane F2 of 0.99.118; src/engine/engine_net_radios.cpp),
// held against the real engine through the C table, with STAND-IN radios on loopback (tests/hpsdr_netsim.hpp). UNVERIFIED on a real Hermes-Lite 2.
//
//   N1  at start, and on the key (SCAN_DEVICES), the engine looks; a radio that answers becomes a row of the Source list, named from its reply with its address
//   N2  THE OFF SWITCH: with net.hpsdr_search off the stand-in sees NO datagram - not at start, not on the key, not on the Source list opening - and the process's
//       datagram counter does not move; the switch is saved, and a new engine on the same folder starts with it off. The typed-address route still opens the radio.
//   N3  a host that has not allowed the search (every test, every bounded run) sends nothing even with the switch at its default (on)
//   N4  no answer adds nothing and the key returns at once (the search is on a worker thread); two radios are two rows; a radio that stops answering leaves the list at
//       the next search; an unknown board id is listed ("openHPSDR radio (board id N)") and opens with the generic profile; an in-use radio is listed
//   N5  a radio found, opened from its row, runs through the existing hpsdr1 source (the stand-in sees Start; receive only: no MOX); a radio already open is not listed twice,
//       even when it was opened by a typed address
//   N6  a found radio is no radio report: the label never leaks its address into a model name (core::modelFromNativeLabel)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/receiver_tables.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/net_radio_rows.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "hpsdr_netsim.hpp"

namespace {
std::vector<cascade::source::NativeDeviceInfo> noNativeRadios() { return {}; }
std::vector<cascade::source::SoapyDeviceInfo> noSoapyRadios() { return {}; }
}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    using Engine = cascade::engine::Engine;
    static void installHooks() {
        Engine::testHooks_.nativeScan = &noNativeRadios;
        Engine::testHooks_.soapyScan = &noSoapyRadios;
    }
    static void useFolder(Engine& e, const std::string& path) { e.wireCFolderForTest_ = path; }
    static bool searchInFlight(Engine& e) { return e.netRadioPending_; }
    static std::size_t nativeRows(Engine& e) { return e.nativeDevices_.size(); }
    static std::string rowArgs(Engine& e, std::size_t i) { return e.nativeDevices_[i].args; }
    static std::string rowLabel(Engine& e, std::size_t i) { return e.nativeDevices_[i].label; }
    static std::string rowDriver(Engine& e, std::size_t i) { return e.nativeDevices_[i].driver; }
    static void keepSavedKind(Engine& e, const std::string& kind) { e.rx().restoreKeep_.kind = kind; }   // a radio of this kind saved from an earlier run
    static void wake(Engine& e) { e.wireCResumeAction(); }
    static std::string slotArgs(Engine& e, std::size_t slot) { return e.receivers_[slot] ? e.receivers_[slot]->deviceArgs_ : std::string(); }
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;
using netsim::NetSim;
using netsim::SimConfig;
namespace fs = std::filesystem;
namespace hp = cascade::source::hpsdr;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

fs::path scratch(const char* tag) {
    fs::path p = fs::temp_directory_path() / (std::string("foxsdr_netradios_") + tag);
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

std::string targets(std::initializer_list<const NetSim*> sims) {
    std::string t;
    for (const NetSim* s : sims) { t += (t.empty() ? "" : ",") + std::string("127.0.0.1:") + std::to_string(s->port()); }
    return t;
}

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    // `allow`: the host lets the search run (a real session does); `target`: where its datagrams go.
    // `savedRadio`: a radio of the openHPSDR kind is saved from an earlier run (lane KM1, row 120: only then does the program look at start by itself).
    Rig(const fs::path& folder, bool allow, const std::string& target, bool savedRadio = false) {
        Access::useFolder(eng, folder.string());
        eng.setNetworkRadioSearchAllowed(allow, target);
        eng.configureApi(kHooks);
        eng.initialise();
        if (savedRadio) { Access::keepSavedKind(eng, "hpsdr1"); }
        eng.controlPass();
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(s->ok());
    }
    template <class F>
    bool until(F done, int timeoutMs = 10000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < end) {
            eng.controlPass();
            if (done()) { return true; }
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return false;
    }
    void pass(int n) { for (int i = 0; i < n; ++i) { eng.controlPass(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); } }
    // WAITS ARE BY THE CLOCK OR BY THE SEARCH ITSELF, never by a count of passes: how long a pass sleeps depends on the timer resolution of the computer, a search lasts
    // kNetSearchWindowMs, and a request made while one is in flight is merged into it.
    bool collected() { return until([this] { return !Access::searchInFlight(eng); }); }   // the search in flight has ended and its answer is in the list
    void passPastASearch() {   // for "nothing happens": longer than a search would have taken
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(hp::kNetSearchWindowMs + 200);
        while (std::chrono::steady_clock::now() < end) { pass(1); }
    }
    std::int32_t send(const FoxCommand& c) {
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(s->raw(), &c, 1, &sr);
        if (n < 0) { return n; }
        if (sr.status != FOXAPI_OK) { return sr.status; }
        for (int pass = 0; pass < 60; ++pass) {
            eng.controlPass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(s->raw(), r, 16);
            for (int32_t i = 0; i < got; ++i) {
                if (r[i].ticket == sr.ticket) { return r[i].status; }
            }
        }
        return -9999;
    }
    std::string fact(const std::string& key) {
        char buf[16384];
        const int32_t n = api()->get_setting(s->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string("<absent>");
    }
    std::int32_t setSwitch(bool on) {
        const std::string text = std::string("net.hpsdr_search") + "\x1F" + (on ? "1" : "0");
        return send(testing::cmd(FOXAPP_OP_WIREC_SETTING, 0.0, 0, text.c_str()));
    }
    std::int32_t scan() { return send(testing::cmd(FOXAPI_OP_SCAN_DEVICES, 0.0, 0)); }
    // The Source list's items whose id says hpsdr1: label, id.
    std::vector<std::pair<std::string, std::string>> netRows() {
        std::vector<std::pair<std::string, std::string>> out;
        pass(5);   // the lists are published by the next pass
        const int32_t n = api()->read_list(s->raw(), FOXAPI_LIST_DEVICES, 0, nullptr);
        for (int32_t i = 0; i < n; ++i) {
            FoxListItem it{};
            it.structSize = sizeof(it);
            api()->read_list(s->raw(), FOXAPI_LIST_DEVICES, static_cast<uint32_t>(i), &it);
            const std::string label = it.name;
            std::printf("    [list %d] '%s' | '%s'\n", static_cast<int>(i), it.name, it.detail);
            if (label.find(" (at ") != std::string::npos) { out.emplace_back(label, it.detail); }
        }
        return out;
    }
    std::size_t netRowCount() {
        std::size_t n = 0;
        for (std::size_t i = 0; i < Access::nativeRows(eng); ++i) { if (Access::rowDriver(eng, i) == "hpsdr1") { ++n; } }
        return n;
    }
};

// N1
void testFoundAtStartAndOnKey() {
    std::printf("N1: found at start and on the key\n");
    NetSim sim;
    CHECK(sim.start());
    Rig r(scratch("n1"), true, targets({&sim}), true);
    // AT START: the first passes send the one datagram; the answer lands as a row
    CHECK(r.until([&] { return r.netRowCount() == 1; }));
    CHECK(sim.discoveries() == 1);
    const auto rows = r.netRows();
    CHECK(rows.size() == 1);
    if (!rows.empty()) {
        CHECK(rows[0].first == "Hermes Lite 2 (at 127.0.0.1)");
        std::printf("  row: %s | id %s\n", rows[0].first.c_str(), rows[0].second.c_str());
    }
    CHECK(Access::rowArgs(r.eng, 0).find("mac=00:1c:c0:a2:13:77") != std::string::npos && Access::rowArgs(r.eng, 0).find("profile=hl2") != std::string::npos);
    // ON THE KEY: another datagram, the same single row (no duplicate)
    CHECK(r.scan() == FOXAPI_OK);
    CHECK(r.until([&] { return sim.discoveries() == 2; }));
    CHECK(r.collected());
    CHECK(r.netRowCount() == 1);
    // the Source list's opening looks too
    CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_DEVICES_ON_OPEN, 0.0, 0)) == FOXAPI_OK);
    CHECK(r.until([&] { return sim.discoveries() == 3; }));
    // N6: the model of the row, never its address
    CHECK(cascade::gui::modelFromNativeLabel("Hermes Lite 2 (at 192.168.1.20)") == "Hermes Lite 2");
    CHECK(cascade::gui::modelFromNativeLabel("RTL-SDR Blog V4 (serial 00000001)") == "RTL-SDR Blog V4");
    // (lane HF1) a radio opened by its address has no model: a sentence on screen names it by the source's own name, never "other", never its address or hardware number
    CHECK_EQ(cascade::gui::shownRadioName("other", "HPSDR: Hermes_Lite (02:00:00:00:00:01, version 73)"), std::string("HPSDR: Hermes Lite"));
    CHECK_EQ(cascade::gui::shownRadioName("Hermes Lite 2", "HPSDR: Hermes_Lite (02:00:00:00:00:01, version 73)"), std::string("Hermes Lite 2"));
    CHECK_EQ(cascade::gui::shownRadioName("other", ""), std::string("other"));
    CHECK(cascade::engine::isNetworkRadioRow({"hpsdr1", "x", "y"}) && !cascade::engine::isNetworkRadioRow({"rtlsdr", "x", "y"}));
}

// N2
void testSwitchOff() {
    std::printf("N2: the off switch sends nothing\n");
    const fs::path dir = scratch("n2");
    NetSim sim;
    CHECK(sim.start());
    const std::uint64_t before = hp::networkDatagramsSent();
    {
        Rig r(dir, true, targets({&sim}), true);
        CHECK(r.until([&] { return r.netRowCount() == 1; }));  // on: found
        CHECK(sim.discoveries() == 1);
        CHECK(r.setSwitch(false) == FOXAPI_OK);
        CHECK(r.fact("wirec.net.hpsdr_search") == "0");
        const int seen = sim.discoveries();
        const std::uint64_t counted = hp::networkDatagramsSent();
        CHECK(r.scan() == FOXAPI_OK);
        CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_DEVICES_ON_OPEN, 0.0, 0)) == FOXAPI_OK);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen);                       // NO DATAGRAM on the key or on the list opening
        CHECK(hp::networkDatagramsSent() == counted);
    }
    // a NEW engine on the same folder: the switch was saved; at start it sends nothing
    {
        const int seen = sim.discoveries();
        const std::uint64_t counted = hp::networkDatagramsSent();
        Rig r(dir, true, targets({&sim}));
        CHECK(r.fact("wirec.net.hpsdr_search") == "0");
        r.passPastASearch();
        CHECK(r.scan() == FOXAPI_OK);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen && hp::networkDatagramsSent() == counted && r.netRowCount() == 0);
        // the typed-address route still works with the switch off
        const std::string id = "open-hpsdr1:127.0.0.1:" + std::to_string(sim.port());
        FoxCommand c = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 2, id.c_str());
        c.ival[1] = 1;
        CHECK(r.send(c) == FOXAPI_OK);
        CHECK(r.until([&] { return r.fact("radio.2.source") == "hpsdr1"; }, 30000));
        CHECK(r.until([&] { return sim.starts() >= 1; }, 20000));
        CHECK(sim.moxFrames() == 0);
    }
    (void)before;
}

// N3
void testHostNotAllowed() {
    std::printf("N3: a host that has not allowed it sends nothing\n");
    NetSim sim;
    CHECK(sim.start());
    const std::uint64_t counted = hp::networkDatagramsSent();
    Rig r(scratch("n3"), false, targets({&sim}));
    CHECK(r.fact("wirec.net.hpsdr_search") == "1");  // the switch is at its default: ON
    CHECK(r.scan() == FOXAPI_OK);
    r.passPastASearch();
    CHECK(sim.discoveries() == 0 && hp::networkDatagramsSent() == counted && r.netRowCount() == 0);
}

// N4
void testNoAnswerTwoRadiosGoneUnknownInUse() {
    std::printf("N4: no answer, two radios, one leaves, unknown board, in use\n");
    // no answer: nothing added, and the key returns at once
    {
        SimConfig c;
        c.answers = false;
        NetSim silent(c);
        CHECK(silent.start());
        Rig r(scratch("n4a"), true, targets({&silent}));
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(r.scan() == FOXAPI_OK);
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(took < 400);   // the search is on a worker thread: the key is not held for the reply bound
        CHECK(r.collected());   // the search has ended, with nothing heard
        CHECK(r.netRowCount() == 0 && r.fact("radio.1.source") == "siggen");
        CHECK(silent.discoveries() >= 1);
    }
    // two radios; one is in use by another program; one has a board id we do not know
    {
        SimConfig a, b;
        a.macLast = 0x11;
        b.macLast = 0x22;
        b.board = 0x0A;
        NetSim s1(a), s2(b);
        CHECK(s1.start() && s2.start());
        s2.setStatus(3);
        Rig r(scratch("n4b"), true, targets({&s1, &s2}), true);
        CHECK(r.until([&] { return r.netRowCount() == 2; }));
        bool hl2 = false, unknown = false;
        for (std::size_t i = 0; i < Access::nativeRows(r.eng); ++i) {
            if (Access::rowDriver(r.eng, i) != "hpsdr1") { continue; }
            const std::string l = Access::rowLabel(r.eng, i), a2 = Access::rowArgs(r.eng, i);
            if (l.rfind("Hermes Lite 2 (at ", 0) == 0) { hl2 = a2.find("profile=hl2") != std::string::npos; }
            if (l.rfind("openHPSDR radio (board id 10) (at ", 0) == 0) { unknown = a2.find("profile") == std::string::npos; }   // LISTED, generic profile
        }
        CHECK(hl2 && unknown);
        // the setup screen reads what each radio said, from the fact
        {
            CHECK(r.until([&] { const nlohmann::json g = nlohmann::json::parse(r.fact("net.radios"), nullptr, false); return g.is_array() && g.size() == 2; }));
            const std::string factText = r.fact("net.radios");
            std::printf("    fact net.radios: %s\n", factText.c_str());
            const nlohmann::json f = nlohmann::json::parse(factText, nullptr, false);
            CHECK(f.is_array() && f.size() == 2);
            bool sawHl2 = false, sawOdd = false;
            if (f.is_array()) {
                for (const nlohmann::json& o : f) {
                    if (o.value("board", -1) == 6) { sawHl2 = o.value("hl2", false) && !o.value("inUse", true) && o.value("family", "") == "Hermes Lite 2" && o.value("mac", "").find(":11") != std::string::npos && !o.value("fw", "").empty(); }
                    if (o.value("board", -1) == 10) { sawOdd = !o.value("hl2", true) && o.value("inUse", false) && o.value("family", "") == "openHPSDR radio (board id 10)" && o.value("ip", "") == "127.0.0.1"; }
                }
            }
            CHECK(sawHl2 && sawOdd);
        }
        // the second radio stops answering: it leaves the list at the next search; the first stays
        s2.setAnswers(false);
        CHECK(r.scan() == FOXAPI_OK);
        CHECK(r.until([&] { return r.netRowCount() == 1; }));
        CHECK(Access::rowLabel(r.eng, 0).rfind("Hermes Lite 2", 0) == 0);
    }
}

// N5
void testOpenFromRowAndNoDuplicate() {
    std::printf("N5: open from the row; an open radio is not listed twice\n");
    NetSim sim;
    CHECK(sim.start());
    Rig r(scratch("n5"), true, targets({&sim}), true);
    CHECK(r.until([&] { return r.netRowCount() == 1; }));
    // open it from the row's own id, as the screen does
    const auto rows = r.netRows();
    CHECK(rows.size() == 1);
    if (rows.empty()) { return; }
    FoxCommand c = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 2, rows[0].second.c_str());
    c.ival[1] = 1;
    const std::int32_t st = r.send(c);
    std::printf("  RADIO_ADD from the row id -> %d\n", st);
    CHECK(st == FOXAPI_OK);
    CHECK(r.until([&] { return r.fact("radio.2.source") == "hpsdr1"; }, 30000));
    CHECK(r.until([&] { return sim.starts() >= 1; }, 20000));
    CHECK(sim.moxFrames() == 0);   // RECEIVE ONLY
    // a search again: a Hermes-Lite 2 that is streaming to us answers the stream's address, so the search hears nothing from it (lane HL1; the stand-in now does the
    // same). Still ONE row, the open radio's, read after that search has ended.
    const int asked = sim.discoveries();
    CHECK(r.scan() == FOXAPI_OK);
    CHECK(r.until([&] { return sim.discoveries() > asked; }));
    CHECK(r.collected());
    CHECK(r.netRowCount() == 1);
}

void testTypedAddressIsTheSameRow() {
    std::printf("N5b: a radio opened by a typed address is the same row, listed once\n");
    NetSim sim;
    CHECK(sim.start());
    Rig r(scratch("n5b"), true, targets({&sim}), true);
    CHECK(r.until([&] { return r.netRowCount() == 1; }));
    const std::string id = "open-hpsdr1:127.0.0.1:" + std::to_string(sim.port());   // typed: no MAC, no profile
    FoxCommand c = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 2, id.c_str());
    c.ival[1] = 1;
    CHECK(r.send(c) == FOXAPI_OK);
    CHECK(r.until([&] { return r.fact("radio.2.source") == "hpsdr1"; }, 30000));
    CHECK(r.until([&] { return sim.starts() >= 1; }, 20000));
    CHECK(r.scan() == FOXAPI_OK);
    CHECK(r.collected());
    CHECK(r.netRowCount() == 1);   // still ONE row: the open radio's
    std::size_t row = 0;
    for (std::size_t i = 0; i < Access::nativeRows(r.eng); ++i) { if (Access::rowDriver(r.eng, i) == "hpsdr1") { row = i; } }
    CHECK(Access::rowArgs(r.eng, row) == Access::slotArgs(r.eng, 1));   // carrying the args it was opened with, so the selection stays on it
}

void testSetupScreenIdCarriesTheRate() {
    std::printf("N5c: the id the setup screen sends (typed form with the rate and the profile) opens the radio at that rate and is still one row\n");
    NetSim sim;
    CHECK(sim.start());
    Rig r(scratch("n5c"), true, targets({&sim}), true);
    CHECK(r.until([&] { return r.netRowCount() == 1; }));
    const auto rows = r.netRows();
    CHECK(rows.size() == 1);
    if (rows.empty()) { return; }
    const std::string id = "open-" + rows[0].second + ",rate=96000";   // "open-hpsdr1:hpsdr1=<ip>:<port>,mac=..,profile=hl2,rate=96000"
    FoxCommand c = testing::cmd(FOXAPI_OP_RADIO_ADD, 0.0, 2, id.c_str());
    c.ival[1] = 1;
    CHECK(r.send(c) == FOXAPI_OK);
    CHECK(r.until([&] { return r.fact("radio.2.source") == "hpsdr1"; }, 30000));
    CHECK(r.until([&] { return sim.starts() >= 1; }, 20000));
    CHECK(r.until([&] { return sim.speedBits() == 1; }, 10000));   // 96 kHz reached the radio: the table's 192000 default did not override it
    CHECK(r.scan() == FOXAPI_OK);
    CHECK(r.collected());
    CHECK(r.netRowCount() == 1);
}

// N6 (lane KM1, 0.99.121, to-fix row 120)
void testNoBroadcastWithoutASavedRadio() {
    std::printf("N6: a fresh profile sends nothing at start or after a wake; the key, the list opening and a saved radio still look\n");
    NetSim sim;
    CHECK(sim.start());
    const std::uint64_t counted0 = hp::networkDatagramsSent();
    {
        Rig r(scratch("n6a"), true, targets({&sim}));   // the switch is ON (its default), the host allows it, NO radio of this kind is saved
        CHECK(r.fact("wirec.net.hpsdr_search") == "1");
        r.passPastASearch();
        CHECK(sim.discoveries() == 0 && hp::networkDatagramsSent() == counted0 && r.netRowCount() == 0);   // NOTHING at start
        Access::wake(r.eng);                                                                                  // nor after the PC wakes
        r.passPastASearch();
        CHECK(sim.discoveries() == 0 && hp::networkDatagramsSent() == counted0 && r.netRowCount() == 0);
        CHECK(r.scan() == FOXAPI_OK);                                                                         // the person asks: it looks
        CHECK(r.until([&] { return sim.discoveries() == 1; }));
        CHECK(r.collected());
        CHECK(r.netRowCount() == 1);
    }
    {
        Rig r(scratch("n6b"), true, targets({&sim}));
        r.passPastASearch();
        const int seen = sim.discoveries();
        CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_DEVICES_ON_OPEN, 0.0, 0)) == FOXAPI_OK);   // the Source list opening is the person looking
        CHECK(r.until([&] { return sim.discoveries() == seen + 1; }));
        CHECK(r.collected());
    }
    {
        // a saved radio of another kind does not make the program look
        Rig r(scratch("n6c"), true, targets({&sim}));
        Access::keepSavedKind(r.eng, "rtlsdr");
        const int seen = sim.discoveries();
        r.passPastASearch();
        Access::wake(r.eng);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen);
    }
    {
        // a saved openHPSDR radio: it looks at start, and after a wake
        Rig r(scratch("n6d"), true, targets({&sim}), true);
        const int seen = sim.discoveries();
        CHECK(r.until([&] { return sim.discoveries() == seen + 1; }));
        CHECK(r.collected());
        Access::wake(r.eng);
        CHECK(r.until([&] { return sim.discoveries() == seen + 2; }));
        CHECK(r.collected());
    }
    {
        // the switch off still wins over a saved radio: nothing is sent
        const fs::path dir = scratch("n6e");
        { Rig r(dir, true, targets({&sim})); CHECK(r.setSwitch(false) == FOXAPI_OK); }
        const int seen = sim.discoveries();
        const std::uint64_t counted = hp::networkDatagramsSent();
        Rig r(dir, true, targets({&sim}), true);
        r.passPastASearch();
        Access::wake(r.eng);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen && hp::networkDatagramsSent() == counted);
    }
}

// N7 (lane KM2, 0.99.121, row 120 for the NEW window): the window's own search for radios, 1.5 s after it starts, is not the person looking
void testTheWindowsOwnScanIsNotThePersonLooking() {
    std::printf("N7: the window's own scan at start lists the radios but sends no search; the person's scan still does\n");
    NetSim sim;
    CHECK(sim.start());
    const FoxCommand own = cascade::core::cmd::makeScanOnStart();   // what the Slint window sends by itself (the same op as the Source list opening, marked)
    {
        // no radio of this kind saved: the window's own scan sends nothing, however often it is sent
        Rig r(scratch("n7a"), true, targets({&sim}));
        const std::uint64_t counted = hp::networkDatagramsSent();
        CHECK(r.send(own) == FOXAPI_OK);
        r.passPastASearch();
        CHECK(sim.discoveries() == 0 && hp::networkDatagramsSent() == counted && r.netRowCount() == 0);
        // and a person's request, in the same run, still looks (the Source list opening of the Classic window sends the unmarked form)
        CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_DEVICES_ON_OPEN, 0.0, 0)) == FOXAPI_OK);
        CHECK(r.until([&] { return sim.discoveries() == 1; }));
        CHECK(r.collected());
        CHECK(r.netRowCount() == 1);
        // the key "Look for radios again" and the Refresh key (FOXAPI_OP_SCAN_DEVICES) still look
        CHECK(r.scan() == FOXAPI_OK);
        CHECK(r.until([&] { return sim.discoveries() == 2; }));
        CHECK(r.collected());
    }
    {
        // a saved openHPSDR radio: the engine looks at start by itself (row 120's own condition); the window's scan adds nothing and takes nothing away
        Rig r(scratch("n7b"), true, targets({&sim}), true);
        const int seen = sim.discoveries();
        CHECK(r.until([&] { return sim.discoveries() == seen + 1; }));
        CHECK(r.collected());
        CHECK(r.send(own) == FOXAPI_OK);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen + 2 || sim.discoveries() == seen + 1);   // a saved radio may be looked for again; never more than one datagram for it
    }
    {
        // the off switch wins over everything, the window's scan and the person's alike
        const fs::path dir = scratch("n7c");
        { Rig r(dir, true, targets({&sim})); CHECK(r.setSwitch(false) == FOXAPI_OK); }
        const int seen = sim.discoveries();
        const std::uint64_t counted = hp::networkDatagramsSent();
        Rig r(dir, true, targets({&sim}), true);
        CHECK(r.send(own) == FOXAPI_OK);
        CHECK(r.send(testing::cmd(FOXAPP_OP_SCAN_DEVICES_ON_OPEN, 0.0, 0)) == FOXAPI_OK);
        r.passPastASearch();
        CHECK(sim.discoveries() == seen && hp::networkDatagramsSent() == counted);
    }
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_net_radios\n");
    engine_api_test::hermetic("netradios");
    Access::installHooks();
    testFoundAtStartAndOnKey();
    testSwitchOff();
    testHostNotAllowed();
    testNoAnswerTwoRadiosGoneUnknownInUse();
    testOpenFromRowAndNoDuplicate();
    testTypedAddressIsTheSameRow();
    testSetupScreenIdCarriesTheRate();
    testNoBroadcastWithoutASavedRadio();
    testTheWindowsOwnScanIsNotThePersonLooking();
    return check::finish("test_engine_api_net_radios");
}
