// test_engine_api_hpsdr_open.cpp - WHAT A PERSON IS TOLD WHEN AN HPSDR PROTOCOL 1 RADIO IS ASKED FOR (lane HL1 of 0.99.119). In 0.99.118 a person could press
// "Use for the selected radio" with the address left empty, be told "done" and keep the signal generator. Held against the real engine through the C table with
// STAND-IN radios on loopback (tests/hpsdr_netsim.hpp; UNVERIFIED on a real Hermes-Lite 2).
//
//   H1  a free radio: the attempt ends, with no failure, samples arrive, nothing is transmitted
//   H2  another program holds it the Hermes-Lite 2 way (it does not answer us): the attempt ends with the reason, the generator stands in, nothing is sent to the radio
//   H3  its reply says "sending": it is named, with its address, as in use; no Start, no Stop, no settings; takeover=1 typed after the address takes it
//   H4  no radio at all; H5 two radios: the reason says so
//   H6  it answers and never sends: a fault that says it answered and that no data came
//   H7  it streams and stops: a fault that says it stopped; closing the faulted radio sends no Stop (another program may have it now)
//   H8  a typed address that nothing answers; arguments refused before anything is closed still end the attempt with the reason
//   H9  boards built after the Hermes-Lite 2: SQUARE SDR 2 gateware 75.52 opens as a Hermes-Lite 2; a plain board with a short reply opens;
//       a board 6 with a short reply opens with the address empty, and with profile=hl2 (which the found-radios list adds) says which board and what to type
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "check.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "hpsdr_netsim.hpp"
#include "source/hpsdr_netsearch.hpp"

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
};
}  // namespace cascade::gui

using Access = cascade::gui::AppWindowTestAccess;
using Engine = cascade::engine::Engine;
using netsim::Hold;
using netsim::NetSim;
using netsim::SimConfig;
namespace fs = std::filesystem;
namespace hp = cascade::source::hpsdr;

namespace {

constexpr const char* kHooks = "testHooks=1;token=s3cret";
const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

// The search an empty address makes goes to these stand-ins, never to a network.
struct Targets {
    std::vector<hp::SearchTarget> list;
    explicit Targets(std::initializer_list<std::uint16_t> ports) {
        for (const std::uint16_t p : ports) { list.push_back({"127.0.0.1", "127.0.0.1", p}); }
        hp::setTypedSearchTargetsForTest(&list);
    }
    ~Targets() { hp::setTypedSearchTargetsForTest(nullptr); }
};

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    explicit Rig(const char* tag) {
        fs::path p = fs::temp_directory_path() / (std::string("foxsdr_hpsdropen_") + tag);
        std::error_code ec;
        fs::remove_all(p, ec);
        fs::create_directories(p, ec);
        Access::useFolder(eng, p.string());
        eng.configureApi(kHooks);
        eng.initialise();
        eng.controlPass();
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, testing::kAllGrants);
        CHECK(s->ok());
        CHECK(send(testing::cmd(FOXAPI_OP_RUN, 0.0, 1)) >= 0);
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
    void pass(int ms) { until([] { return false; }, ms); }
    std::int32_t send(const FoxCommand& c) {
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(s->raw(), &c, 1, &sr);
        if (n < 0) { return n; }
        if (sr.status != FOXAPI_OK) { return sr.status; }
        for (int i = 0; i < 60; ++i) {
            eng.controlPass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(s->raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) { return r[k].status; }
            }
        }
        return -9999;
    }
    std::string fact(const std::string& key) {
        char buf[16384];
        const int32_t n = api()->get_setting(s->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string("<absent>");
    }
    // The key "Use for the selected radio" with `typed` in the address box, to the end of the attempt (radio.1.openSeq moves).
    bool use(const std::string& typed) {
        const std::string before = fact("radio.1.openSeq");
        const std::string id = "open-hpsdr1:" + typed;
        CHECK(send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, id.c_str())) == FOXAPI_OK);
        const bool ended = until([&] { return fact("radio.1.openSeq") != before; }, 8000);
        pass(150);   // the lists and facts of the pass after
        return ended;
    }
    void print() {
        for (const char* k : {"radio.1.source", "radio.1.state", "radio.1.openSeq", "radio.1.openError", "radio.1.data", "radio.1.fault", "source.standin", "status.sourceError", "status.deviceFault"}) {
            std::printf("    %s = %s\n", k, fact(k).c_str());
        }
    }
};

bool has(const std::string& text, const char* piece) { return text.find(piece) != std::string::npos; }
std::string at(const NetSim& s) { return "127.0.0.1:" + std::to_string(s.port()); }

// H1
void testFreeRadio() {
    std::printf("H1: a free radio\n");
    NetSim sim;
    CHECK(sim.start());
    Targets t({sim.port()});
    Rig r("h1");
    CHECK(r.use(""));
    CHECK(r.until([&] { return r.fact("radio.1.data") == "1"; }, 8000));
    r.print();
    CHECK(r.fact("radio.1.source") == "hpsdr1");
    CHECK(r.fact("radio.1.openError").empty());
    CHECK(r.fact("radio.1.fault").empty());
    CHECK(r.fact("source.standin") != "1");
    CHECK(sim.starts() == 1 && sim.moxFrames() == 0);
    r.pass(3000);   // longer than the silence limit: a stream that goes on is never a fault
    CHECK(r.fact("radio.1.fault").empty() && r.fact("radio.1.state") == "running");
}

// H2
void testHeldSilently() {
    std::printf("H2: another program holds it and it does not answer\n");
    NetSim sim;
    CHECK(sim.start());
    sim.setHold(Hold::Silent);
    Targets t({sim.port()});
    Rig r("h2");
    CHECK(r.use(""));
    r.print();
    const std::string e = r.fact("radio.1.openError");
    CHECK(r.fact("radio.1.source") == "siggen" && r.fact("source.standin") == "1");
    CHECK(has(e, "no HPSDR radio answered on this network."));
    CHECK(has(e, "another program is using (Thetis or SparkSDR, for example) does not answer"));
    CHECK(has(r.fact("status.sourceError"), "The HPSDR radio did not open: no HPSDR radio answered"));
    CHECK(has(r.fact("status.sourceError"), "The receiver is running on the signal generator."));
    CHECK(r.fact("radio.1.data") != "1" || r.fact("radio.1.source") == "siggen");
    CHECK(sim.starts() == 0 && sim.stops() == 0 && sim.settingsFrames() == 0);
    r.pass(2500);   // the reason stays until the next attempt
    CHECK(has(r.fact("status.sourceError"), "no HPSDR radio answered"));
}

// H3
void testSaysInUse() {
    std::printf("H3: the radio says it is sending to someone else\n");
    NetSim sim;
    CHECK(sim.start());
    sim.setHold(Hold::SaysSending);
    Targets t({sim.port()});
    Rig r("h3");
    CHECK(r.use(""));
    r.print();
    const std::string e = r.fact("radio.1.openError");
    CHECK(has(e, "Hermes Lite 2 at 127.0.0.1 is being used by another program on this network (Thetis or SparkSDR, for example). Close that program, then press the key again"));
    CHECK(r.fact("source.standin") == "1");
    CHECK(sim.starts() == 0 && sim.stops() == 0 && sim.settingsFrames() == 0);   // never taken over by default
    // typed after the address, takeover=1 stops the other stream and takes the radio
    CHECK(r.use(at(sim) + ",takeover=1"));
    CHECK(r.until([&] { return r.fact("radio.1.data") == "1"; }, 8000));
    r.print();
    CHECK(r.fact("radio.1.source") == "hpsdr1" && r.fact("radio.1.openError").empty());
    CHECK(sim.stops() >= 1 && sim.starts() == 1 && sim.moxFrames() == 0);
}

// H4, H5
void testNoRadioAndTwoRadios() {
    std::printf("H4: no radio at all\n");
    {
        Targets t({static_cast<std::uint16_t>(9)});
        Rig r("h4");
        CHECK(r.use(""));
        r.print();
        CHECK(has(r.fact("radio.1.openError"), "no HPSDR radio answered on this network."));
        CHECK(r.fact("source.standin") == "1");
    }
    std::printf("H5: two radios answer\n");
    SimConfig a, b;
    a.macLast = 0x11;
    b.macLast = 0x22;
    NetSim s1(a), s2(b);
    CHECK(s1.start() && s2.start());
    Targets t({s1.port(), s2.port()});
    Rig r("h5");
    CHECK(r.use(""));
    r.print();
    CHECK(has(r.fact("radio.1.openError"), "2 HPSDR radios answered: "));
    CHECK(has(r.fact("radio.1.openError"), "Type the address of the one you want"));
    CHECK(s1.starts() == 0 && s2.starts() == 0);
}

// H6
void testAnswersNeverSends() {
    std::printf("H6: answers, never sends\n");
    NetSim sim;
    CHECK(sim.start());
    sim.setMute(true);
    Targets t({sim.port()});
    Rig r("h6");
    CHECK(r.use(""));
    CHECK(r.fact("radio.1.openError").empty());
    CHECK(r.fact("radio.1.data") != "1");
    CHECK(r.until([&] { return r.fact("radio.1.state") == "faulted"; }, 10000));
    r.pass(200);
    r.print();
    CHECK(r.fact("radio.1.data") != "1");
    const std::string f = r.fact("radio.1.fault");
    CHECK(f.rfind("Hermes Lite 2 at 127.0.0.1 answered, but no signal data arrived within 2 seconds. ", 0) == 0);
    CHECK(has(f, "firewall") && has(f, "another program may have started using the radio"));
    CHECK(r.fact("status.deviceFault") == f);   // whole, and with no programmer's words in front
    CHECK(has(r.fact("status.sourceError"), "it is on 7.100000 MHz"));   // a new radio asked for a frequency it cannot reach is not left at 0 Hz
}

// H7
void testStopsSending() {
    std::printf("H7: streams, then stops\n");
    NetSim sim;
    CHECK(sim.start());
    sim.setStopAfterMs(1500);
    Targets t({sim.port()});
    Rig r("h7");
    CHECK(r.use(""));
    CHECK(r.until([&] { return r.fact("radio.1.data") == "1"; }, 8000));
    CHECK(r.until([&] { return r.fact("radio.1.state") == "faulted"; }, 12000));
    r.pass(200);
    r.print();
    const std::string f = r.fact("radio.1.fault");
    CHECK(f.rfind("Hermes Lite 2 at 127.0.0.1 stopped sending: no signal data for 2 seconds. ", 0) == 0);
    CHECK(r.fact("status.deviceFault") == f);
    const int stops = sim.stops();
    CHECK(r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, "siggen")) == FOXAPI_OK);
    r.pass(500);
    r.print();
    CHECK(sim.stops() == stops);   // a radio we no longer hear is not ours to stop: its own watchdog ends our stream, and another program may hold it now
    // "choose the radio again" does what it says: it runs, with no fault left over
    sim.setStopAfterMs(0);
    CHECK(r.use(""));
    CHECK(r.until([&] { return r.fact("radio.1.data") == "1" && r.fact("radio.1.state") == "running"; }, 8000));
    r.print();
    CHECK(r.fact("radio.1.source") == "hpsdr1" && r.fact("radio.1.fault").empty() && r.fact("status.deviceFault").empty());
    CHECK(sim.moxFrames() == 0);
}

// H8
void testTypedAddressAndRefusedArguments() {
    std::printf("H8: a typed address nobody answers; arguments refused before anything is closed\n");
    Rig r("h8");
    CHECK(r.use("127.0.0.1:9,timeout=500"));
    r.print();
    CHECK(has(r.fact("radio.1.openError"), "no HPSDR radio answered at 127.0.0.1."));
    CHECK(has(r.fact("radio.1.openError"), "another program is using"));
    CHECK(r.use("bad address with spaces"));
    r.print();
    CHECK(!r.fact("radio.1.openError").empty());
}

// H9
void testDerivatives() {
    struct Case { const char* tag; std::uint8_t board, major, minor; std::size_t bytes; };
    for (const Case c : {Case{"h9a", 0x06, 75, 52, 60}, Case{"h9b", 0x01, 32, 0, 24}, Case{"h9c", 0x06, 75, 52, 24}}) {
        std::printf("H9: board %d, gateware %d.%d, a reply of %d bytes\n", c.board, c.major, c.minor, static_cast<int>(c.bytes));
        SimConfig cfg;
        cfg.board = c.board;
        cfg.gatewareMajor = c.major;
        cfg.gatewareMinor = c.minor;
        cfg.replyBytes = c.bytes;
        NetSim sim(cfg);
        CHECK(sim.start());
        Targets t({sim.port()});
        Rig r(c.tag);
        CHECK(r.use(""));
        CHECK(r.until([&] { return r.fact("radio.1.data") == "1"; }, 8000));
        r.print();
        CHECK(r.fact("radio.1.source") == "hpsdr1" && r.fact("radio.1.openError").empty() && sim.moxFrames() == 0);
        if (c.board == 0x06 && c.bytes < 60) {
            CHECK(r.send(testing::cmd(FOXAPI_OP_SELECT_SOURCE, 0.0, 0, "siggen")) == FOXAPI_OK);
            r.pass(300);
            CHECK(r.use(at(sim) + ",profile=hl2"));
            r.print();
            const std::string e = r.fact("radio.1.openError");
            CHECK(has(e, "board id 6") && has(e, "too short") && has(e, "profile=generic"));
            CHECK(r.use(at(sim) + ",profile=generic"));
            CHECK(r.until([&] { return r.fact("radio.1.data") == "1"; }, 8000));
            CHECK(r.fact("radio.1.openError").empty());
        }
    }
    std::printf("H9: a plain board asked for as a Hermes-Lite 2\n");
    SimConfig cfg;
    cfg.board = 0x01;
    NetSim sim(cfg);
    CHECK(sim.start());
    Rig r("h9d");
    CHECK(r.use(at(sim) + ",profile=hl2"));
    r.print();
    const std::string e = r.fact("radio.1.openError");
    CHECK(has(e, "not a Hermes-Lite 2") && has(e, "Hermes") && has(e, "profile=generic"));
    CHECK(sim.starts() == 0);
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_hpsdr_open\n");
    engine_api_test::hermetic("hpsdropen");
    Access::installHooks();
    testFreeRadio();
    testHeldSilently();
    testSaysInUse();
    testNoRadioAndTwoRadios();
    testAnswersNeverSends();
    testStopsSending();
    testTypedAddressAndRefusedArguments();
    testDerivatives();
    return check::finish("test_engine_api_hpsdr_open");
}
