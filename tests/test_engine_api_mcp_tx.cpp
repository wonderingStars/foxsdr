// test_engine_api_mcp_tx.cpp - THE MCP SERVER CANNOT CHANGE WHAT, WHERE OR WHETHER FOXSDR TRANSMITS (lane E20, 2026-11-30).
//
// THE GAP THIS HOLDS SHUT (v0.99.117, lane P11's finding): the MCP server's tune ran the ordinary set-frequency command with no transmit check, and with SPLIT off
// (the default) the transmitter follows the receiver's dial until key-down. A program could not key, but it could choose the frequency of the next transmission.
//
// THE RULE (core/tx_program_guard.hpp): while the TRANSMIT page is open, a transmit radio is open or opening, an arming window or the remote consent is given, or
// anything is keyed, every MCP tool that changes something is refused with a plain sentence and nothing changes. Unknown is refused too.
//
//   A  the sweep, in every state: every tool, every argument shape, over HTTP against the real engine's real MCP server; the transmitter and the receiver are the
//      same bit for bit. Page only; remote consent only; a radio still opening; a radio open (SPLIT off and on); keyed by the local latch, the local PTT, a remote
//      session's PTT and the web remote's PTT. (The plugin's arming window and key: test_engine_api_txplugin, which has the module.)
//   B  closed again, the assistant tunes again (the sweep proves nothing if nothing could ever change).
//   C  a request accepted while closed and applied after transmit opened: refused where it is applied.
//   D  fail closed: a server with no way to ask, and a server just started that has not been told yet.
//   E  a frequency the assistant set within the last minute before transmit opened is named (fact.tx.assistant.hz); nothing else is.
//
// THE RADIO IS A LEDGER (LedgerRadio): nothing here keys a real transmitter or opens any device.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "mcp_tx_sweep.hpp"   // first: it brings in httplib, which has to come before windows.h

#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/s4b_servers.hpp"
#include "engine_api_test_env.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "net/net_sock.hpp"
#include "net_test_support.hpp"
#include "source/tx_sink.hpp"
#include "web_seat.hpp"

namespace fs = std::filesystem;
using cascade::engine::Engine;
using testing::cmd;
using testing::kAllGrants;
namespace s4b = cascade::engine::s4b;

namespace {

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
bool sameHz(double a, double b) { return std::fabs(a - b) < 1.0; }

constexpr double kDialHz = 145.5e6;
constexpr double kAssistantHz = 435.0e6;

// A transmit radio that takes any frequency in its range and counts what it is asked.
class LedgerRadio final : public cascade::source::IqSink {
public:
    bool start() override { ++starts; running_ = true; return true; }
    void stop() override { running_ = false; }
    void finish() override { stop(); }
    bool running() const override { return running_.load(); }
    double sampleRateHz() const override { return 480000.0; }
    bool setSampleRateHz(double) override { return true; }
    double centerFrequencyHz() const override { return hz_.load(); }
    bool setCenterFrequencyHz(double hz) override { ++retunes; hz_.store(hz); return true; }
    bool frequencyRangeHz(double& lo, double& hi) const override { lo = 1000.0; hi = 7.2e9; return true; }
    bool sampleRateRangeHz(double& lo, double& hi) const override { lo = 2.083e6; hi = 61.44e6; return true; }
    bool gainRangeDb(double& lo, double& hi) const override { lo = -89.75; hi = 0.0; return true; }
    double gainDb() const override { return gain_.load(); }
    bool setGainDb(double g) override { gain_.store(g); return true; }
    std::size_t write(const std::complex<float>*, std::size_t n) override { return running_.load() ? n : 0; }
    bool faulted() const override { return false; }
    const char* name() const override { return "ledger transmit radio"; }
    const char* lastError() const override { return ""; }

    std::atomic<int> starts{0};
    std::atomic<int> retunes{0};

private:
    std::atomic<bool> running_{false};
    std::atomic<double> hz_{100.0e6};
    std::atomic<double> gain_{-89.75};
};

LedgerRadio* g_radio = nullptr;
std::unique_ptr<cascade::source::IqSink> makeRadio() {
    auto r = std::make_unique<LedgerRadio>();
    g_radio = r.get();
    return r;
}
std::atomic<bool> g_connectRelease{false};
// A network radio's connect that does not come back until the test says so.
std::unique_ptr<cascade::source::IqSink> slowConnect(const std::string&, std::string&) {
    for (int i = 0; i < 6000 && !g_connectRelease.load(); ++i) { sleepMs(10); }
    return makeRadio();
}

}  // namespace

namespace cascade::gui {
struct AppWindowTestAccess {
    static void useFolder(Engine& e, const std::string& path) { e.wireCFolderForTest_ = path; }
    static void useRadio(Engine& e) { e.txSinkForTest_ = &makeRadio; }
    static void useSlowConnect(Engine& e) { e.txOpenForTest_ = &slowConnect; }
    static bool pending(Engine& e) { return e.txOpenPending_; }
    static bool haveSink(Engine& e) { return e.transmitter_.haveSink(); }
    static cascade::core::Transmitter& tx(Engine& e) { return e.transmitter_; }
    static std::string args(Engine& e) { return e.transmitArgs_; }
    static std::size_t slot(Engine& e) { return e.transmitRadioSlot(); }
    static bool pageOpen(Engine& e) { return e.transmitOpen_; }
    static bool armed(Engine& e) { return e.txArming_.armed(); }
    static void ageAssistantTune(Engine& e, std::int64_t ms) { e.assistantTune_.atMs -= ms; }
};
}  // namespace cascade::gui
using Access = cascade::gui::AppWindowTestAccess;

namespace {

const FoxEngineApi* api() { return cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR); }

int freePort() {
    std::string err;
    std::uint32_t ip = 0;
    cascade::net::sock::parseIpv4("127.0.0.1", ip);
    const cascade::net::sock::Handle h = cascade::net::sock::listenTcp(ip, 0, 1, err);
    const int p = h == cascade::net::sock::kInvalid ? 0 : cascade::net::sock::boundPort(h);
    cascade::net::sock::closeHandle(h);
    return p;
}

struct Rig {
    Engine eng;
    std::unique_ptr<testing::Session> s;
    std::function<void(int)> alsoEachPass;   // keeps another session answering, or a key held (the argument counts the passes)
    int passes_ = 0;
    int mcpPort = 0;
    std::unique_ptr<mcp_sweep::Client> client;

    Rig() {
        const fs::path folder = fs::temp_directory_path() / ("foxsdr_mcptx_" + std::to_string(freePort()));
        fs::create_directories(folder);
        Access::useFolder(eng, folder.string());
        g_radio = nullptr;
        eng.configureApi("testHooks=1;token=s3cret");
        eng.initialise();
        eng.controlPass();
        Access::useRadio(eng);
        s = std::make_unique<testing::Session>(api(), eng.apiHandle(), FOXAPI_SESSION_LOCAL, kAllGrants);
        CHECK(s->ok());
        pass(2);
        CHECK_EQ(status(cmd(FOXAPI_OP_SET_FREQUENCY, kDialHz)), FOXAPI_OK);   // the DIAL
        mcpPort = freePort();
        CHECK_EQ(setting("srv.mcp.port", std::to_string(mcpPort)), FOXAPI_OK);
        CHECK_EQ(setting("srv.mcp.enabled", "1"), FOXAPI_OK);
        pass(5);
        CHECK(fact("srv.mcp.running") == "1");
        client = std::make_unique<mcp_sweep::Client>(mcpPort);
    }
    ~Rig() { alsoEachPass = {}; }

    void pass(int n = 1) {
        for (int i = 0; i < n; ++i) {
            s->beat();
            if (alsoEachPass) { alsoEachPass(passes_); }
            ++passes_;
            eng.controlPass();
            sleepMs(3);
        }
    }
    // Passes for at least `ms` (two of these go round every call of the sweep, so the server's ten calls a second are never why one is turned down).
    void passFor(int ms) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        int n = 0;
        while (n < 3 || std::chrono::steady_clock::now() < end) {
            pass();
            ++n;
        }
    }
    testing::Outcome run(const FoxCommand& c, testing::Session* as = nullptr) {
        testing::Session& who = as != nullptr ? *as : *s;
        testing::Outcome o;
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const int32_t n = api()->submit(who.raw(), &c, 1, &sr);
        o.submitStatus = n < 0 ? n : sr.status;
        if (o.submitStatus != FOXAPI_OK) { return o; }
        for (int i = 0; i < 40 && !o.landed; ++i) {
            pass();
            FoxCommandResult r[16];
            for (auto& x : r) { x.structSize = sizeof(x); }
            const int32_t got = api()->poll_results(who.raw(), r, 16);
            for (int32_t k = 0; k < got; ++k) {
                if (r[k].ticket == sr.ticket) {
                    o.landed = true;
                    o.result = r[k];
                }
            }
        }
        return o;
    }
    std::int32_t status(const FoxCommand& c) {
        const testing::Outcome o = run(c);
        if (o.submitStatus != FOXAPI_OK) { return o.submitStatus; }
        return o.landed ? o.result.status : -9999;
    }
    std::int32_t setting(const std::string& key, const std::string& value) {
        const std::string kv = key + "\x1F" + value;
        return status(cmd(FOXAPP_OP_WIREC_SETTING, 0.0, 0, kv.c_str()));
    }
    std::string fact(const std::string& key) {
        char buf[16384];
        const int32_t n = api()->get_setting(s->raw(), ("fact." + key).c_str(), buf, sizeof(buf));
        return n >= 0 ? std::string(buf) : std::string();
    }
    double dial() { return s->state().tunedHz; }
    bool keyed() { return (s->state().flags & FOXAPI_RX_TX_KEYED) != 0u; }
    void openRadio() {
        CHECK_EQ(status(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")), FOXAPI_OK);
        pass(4);
        CHECK(Access::haveSink(eng) && g_radio != nullptr);
    }
    // EVERYTHING about the transmitter, and the receiver's tuning and mode, in one line. Doubles are written in hexadecimal: bit for bit.
    std::string picture() {
        const FoxReceiverState st = s->state();
        cascade::core::Transmitter& t = Access::tx(eng);
        const bool sink = Access::haveSink(eng);
        char b[1400];
        std::snprintf(b, sizeof(b),
                      "page=%d pending=%d sink=%p args=%s slot=%zu | radio hz=%a gain=%a starts=%d retunes=%d | tx hz=%a mode=%d input=%d power=%a tone=%a transmitting=%d "
                      "held=%d ptt=%d latch=%d remote=%d plugin=%d armed=%d | state hz=%a split=%a mode=%u input=%u power=%a tone=%a txflags=%08x keyflags=%08x | "
                      "rx dial=%a centre=%a mode=%u bw=%a",
                      Access::pageOpen(eng) ? 1 : 0, Access::pending(eng) ? 1 : 0, static_cast<const void*>(sink ? t.sink() : nullptr), Access::args(eng).c_str(),
                      Access::slot(eng), sink ? g_radio->centerFrequencyHz() : 0.0, sink ? g_radio->gainDb() : 0.0, sink ? g_radio->starts.load() : 0,
                      sink ? g_radio->retunes.load() : 0, t.frequencyHz(), static_cast<int>(t.mode()), static_cast<int>(t.input()), t.powerDb(), t.toneHz(),
                      t.transmitting() ? 1 : 0, t.frequencyHeld() ? 1 : 0, t.pttHeld() ? 1 : 0, t.latched() ? 1 : 0, t.remoteKeyed() ? 1 : 0, t.pluginKeyed() ? 1 : 0,
                      Access::armed(eng) ? 1 : 0, st.txFrequencyHz, st.txSplitHz, static_cast<unsigned>(st.txMode), static_cast<unsigned>(st.txInput), st.txPowerDb,
                      st.txToneHz, static_cast<unsigned>(st.txFlags),
                      static_cast<unsigned>(st.flags & (FOXAPI_RX_TX_AVAILABLE | FOXAPI_RX_TX_KEYED | FOXAPI_RX_TX_LATCHED | FOXAPI_RX_TX_KEY_MINE |
                                                        FOXAPI_RX_TX_REMOTE_ARMED)),
                      st.tunedHz, st.centreHz, static_cast<unsigned>(st.demodMode), st.bandwidthHz);
        return b;
    }
    void sweep(const char* state) {
        std::printf("  A: %s\n", state);
        pass(10);
        const std::string before = picture();
        int moved = 0;
        mcp_sweep::run(state, *client, dial(), [this] { passFor(55); },
                       [&](const std::string& what) {
                           const std::string now = picture();
                           if (now != before && moved++ == 0) {
                               std::printf("    FAIL [%s] after %s the engine is not as it was:\n      before %s\n      after  %s\n", state, what.c_str(), before.c_str(),
                                           now.c_str());
                           }
                           CHECK(now == before);
                       });
    }
};

// ---- A: the sweep in every state ------------------------------------------------------------------------------------------------------
void testPageOnly() {
    Rig r;
    CHECK_EQ(r.status(cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 1)), FOXAPI_OK);
    CHECK(Access::pageOpen(r.eng));
    r.sweep("the TRANSMIT page open, no radio");
}

void testConsentOnly() {
    Rig r;
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.sweep("remote transmit allowed, no radio");
}

void testOpening() {
    g_connectRelease = false;
    {
        Rig r;
        Access::useSlowConnect(r.eng);
        (void)r.run(cmd(FOXAPI_OP_TX_OPEN, 0, 0, "ip:192.0.2.77"));   // a documentation address: nothing is dialled, the connect is the fake
        CHECK(Access::pending(r.eng));
        r.sweep("a transmit radio still opening");
        CHECK(Access::pending(r.eng));   // (the premise held to the end)
        g_connectRelease = true;
        for (int i = 0; i < 200 && Access::pending(r.eng); ++i) { r.pass(2); }
    }
}

void testOpenIdle() {
    Rig r;
    r.openRadio();
    CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz));   // the premise: SPLIT off, the transmitter is on the dial
    r.sweep("a transmit radio open, SPLIT off, not keyed");
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, 146.1e6, 1)), FOXAPI_OK);
    r.sweep("a transmit radio open, SPLIT on, not keyed");
    // B: closed again, the assistant changes the receiver again
    std::printf("  B: closed again, the assistant tunes\n");
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_CLOSE)), FOXAPI_OK);
    r.pass(30);
    CHECK(mcp_sweep::isToolOk(r.client->call("tune", {{"frequency_hz", kAssistantHz}})));
    r.pass(5);
    CHECK(sameHz(r.dial(), kAssistantHz));
    r.pass(30);
    CHECK(mcp_sweep::isToolOk(r.client->call("set_mode", {{"mode", "AM"}})));
    r.pass(5);
    CHECK(r.s->state().demodMode == FOXAPI_DEMOD_AM);
}

void testLatchKeyed() {
    Rig r;
    r.openRadio();
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 1)), FOXAPI_OK);
    r.pass(6);
    CHECK(r.keyed() && Access::tx(r.eng).transmitting());
    r.sweep("keyed by the local LATCH");
    CHECK(r.keyed());   // still: the sweep neither keyed nor unkeyed
    (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
}

// A held PTT is re-asserted as an interface does it, every few passes.
void holdPtt(testing::Session& who) {
    const FoxCommand down = cmd(FOXAPI_OP_TX_PTT, 0, 1);
    (void)api()->submit(who.raw(), &down, 1, nullptr);
    FoxCommandResult res[16];
    for (auto& x : res) { x.structSize = sizeof(x); }
    (void)api()->poll_results(who.raw(), res, 16);
}

void testLocalPttKeyed() {
    Rig r;
    r.openRadio();
    r.alsoEachPass = [&r](int n) {
        if (n % 5 == 0) { holdPtt(*r.s); }
    };
    r.pass(20);
    CHECK(r.keyed() && Access::tx(r.eng).transmitting());
    r.sweep("keyed by the local PTT");
    CHECK(r.keyed());
    r.alsoEachPass = {};
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0));
}

void testRemotePttKeyed() {
    Rig r;
    testing::Session remote(api(), r.eng.apiHandle(), FOXAPI_SESSION_REMOTE, kAllGrants, "s3cret");
    CHECK(remote.ok());
    r.openRadio();
    r.alsoEachPass = [&remote](int) { remote.beat(); };
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.alsoEachPass = [&remote](int n) {
        remote.beat();
        if (n % 5 == 0) { holdPtt(remote); }
    };
    r.pass(20);
    CHECK(r.keyed() && Access::tx(r.eng).remoteKeyed());
    r.sweep("keyed by a remote session's PTT");
    CHECK(r.keyed());
    r.alsoEachPass = {};
    (void)r.run(cmd(FOXAPI_OP_TX_PTT, 0, 0), &remote);
}

void testWebPttKeyed() {
    Rig r;
    web_test::WebSeat web;
    CHECK(web.open(r.eng));
    r.openRadio();
    r.alsoEachPass = [&web](int) { web.beat(); };
    CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)), FOXAPI_OK);
    r.alsoEachPass = [&web](int n) {
        web.beat();
        if (n % 5 == 0) {
            cascade::net::ControlRequest press;
            press.transmitPtt = true;
            (void)web.pushPolled(press);
            (void)web.take();
        }
    };
    r.pass(30);
    CHECK(r.keyed() && Access::tx(r.eng).remoteKeyed());
    r.sweep("keyed by the web remote's PTT");
    CHECK(r.keyed());
    r.alsoEachPass = {};
}

// ---- C: accepted while closed, applied after transmit opened -----------------------------------------------------------------------
void testQueuedThenOpened() {
    std::printf("  C: a request queued while transmit was closed is not applied once it is open\n");
    struct Opening {
        const char* name;
        FoxCommand command;
    };
    const Opening openings[] = {
        {"a transmit radio opened", cmd(FOXAPI_OP_TX_OPEN, 0, 0, "test:tx:dummy")},
        {"the TRANSMIT page opened", cmd(FOXAPP_OP_SET_TRANSMIT_PAGE_OPEN, 0, 1)},
        {"remote transmit allowed", cmd(FOXAPI_OP_TX_REMOTE_ARM, 0, 1)},
    };
    for (const Opening& o : openings) {
        for (const bool mode : {false, true}) {
            Rig r;
            r.pass(5);
            const std::uint32_t modeBefore = r.s->state().demodMode;
            // no pass between the answer and the open: the request is waiting in the hub when the open is applied, in the same pass
            const nlohmann::json answer = mode ? r.client->call("set_mode", {{"mode", "RAW"}}) : r.client->call("tune", {{"frequency_hz", kAssistantHz}});
            CHECK(mcp_sweep::isToolOk(answer));   // the premise: it was accepted, transmit was closed
            CHECK_EQ(r.status(o.command), FOXAPI_OK);
            r.pass(8);
            const bool unmoved = mode ? r.s->state().demodMode == modeBefore : sameHz(r.dial(), kDialHz);
            if (!unmoved) { std::printf("    FAIL %s: the queued %s was applied (dial %.1f Hz, mode %u)\n", o.name, mode ? "set_mode" : "tune", r.dial(), r.s->state().demodMode); }
            CHECK(unmoved);
            if (Access::haveSink(r.eng)) { CHECK(sameHz(g_radio->centerFrequencyHz(), kDialHz)); }
            CHECK(r.fact("tx.assistant.hz").empty());
        }
    }
}

// ---- D: fail closed -----------------------------------------------------------------------------------------------------------------
void testFailClosed() {
    std::printf("  D: a server that cannot tell whether transmit is open refuses the changing tools\n");
    int tunes = 0, modes = 0;
    s4b::Hooks h;
    h.tune = [&tunes](int, double) { ++tunes; return std::string(); };
    h.setMode = [&modes](int, const std::string&) { ++modes; return std::string(); };
    s4b::Config c;
    c.mcp = true;
    c.mcpPort = freePort();
    {
        s4b::ServerSet set;   // NO assistantRefusal hook
        set.setHooks(h);
        set.configure(c);
        set.pass();
        mcp_sweep::Client client(c.mcpPort);
        const auto r1 = client.call("tune", {{"frequency_hz", kAssistantHz}});
        const auto r2 = client.call("set_mode", {{"mode", "AM"}});
        set.pass();
        CHECK(mcp_sweep::isToolError(r1) && mcp_sweep::toolText(r1).find(cascade::core::kTxProgramUnknownRefusal) != std::string::npos);
        CHECK(mcp_sweep::isToolError(r2) && mcp_sweep::toolText(r2).find(cascade::core::kTxProgramUnknownRefusal) != std::string::npos);
        CHECK(tunes == 0 && modes == 0);
        CHECK(mcp_sweep::isToolOk(client.call("get_status", nlohmann::json::object())));
    }
    {
        // told "closed": the same server applies them (the control)
        s4b::Hooks open = h;
        open.assistantRefusal = [] { return std::string(); };
        s4b::ServerSet set;
        set.setHooks(open);
        set.configure(c);
        set.pass();
        mcp_sweep::Client client(c.mcpPort);
        CHECK(mcp_sweep::isToolOk(client.call("tune", {{"frequency_hz", kAssistantHz}})));
        set.pass();
        CHECK(tunes == 1);
        // switched off and on again: what was said before the switch is forgotten, so until the next pass has asked, the answer is no
        s4b::Config off = c;
        off.mcp = false;
        set.configure(off);
        set.pass();
        set.configure(c);
        mcp_sweep::Client again(c.mcpPort);
        const auto early = again.call("tune", {{"frequency_hz", kAssistantHz}});
        CHECK(mcp_sweep::isToolError(early) && mcp_sweep::toolText(early).find(cascade::core::kTxProgramUnknownRefusal) != std::string::npos);
        set.pass();
        CHECK(mcp_sweep::isToolOk(again.call("tune", {{"frequency_hz", kAssistantHz}})));
    }
}

// ---- E: where the transmit frequency came from ------------------------------------------------------------------------------------
void assistantTunes(Rig& r, double hz) {
    r.pass(5);
    CHECK(mcp_sweep::isToolOk(r.client->call("tune", {{"frequency_hz", hz}})));
    r.pass(5);
    CHECK(sameHz(r.dial(), hz));
}

std::string wsTextFrame(const std::string& payload) {
    std::string f;
    f.push_back(static_cast<char>(0x81));
    f.push_back(static_cast<char>(0x80 | payload.size()));   // (under 126 bytes)
    const std::uint8_t key[4] = {1, 2, 3, 4};
    f.append(reinterpret_cast<const char*>(key), 4);
    for (std::size_t i = 0; i < payload.size(); ++i) { f.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ key[i % 4])); }
    return f;
}

void testArmTimeNaming() {
    std::printf("  E: a frequency the assistant set in the minute before transmit opened is named, and no other\n");
    const std::string want = "435000000";
    {
        Rig r;
        assistantTunes(r, kAssistantHz);
        CHECK(r.fact("tx.assistant.hz").empty());   // nothing of transmit is open: nothing to say
        r.openRadio();
        r.pass(4);
        CHECK(sameHz(g_radio->centerFrequencyHz(), kAssistantHz));
        CHECK(r.fact("tx.assistant.hz") == want);
        CHECK(sameHz(r.s->state().txFrequencyHz, kAssistantHz));
        // keyed and still: it stays named
        CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_LATCH, 0, 1)), FOXAPI_OK);
        r.pass(6);
        CHECK(r.keyed() && r.fact("tx.assistant.hz") == want);
        (void)r.run(cmd(FOXAPI_OP_TX_LATCH, 0, 0));
        r.pass(30);
        // SPLIT on at the same frequency (the page sends the dial): it is still the assistant's figure; moved by hand, it is not
        CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_SPLIT, kAssistantHz, 1)), FOXAPI_OK);
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz") == want);
        CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_SET_FREQUENCY, 433.0e6)), FOXAPI_OK);
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
        CHECK_EQ(r.status(cmd(FOXAPI_OP_TX_CLOSE)), FOXAPI_OK);
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
    {
        // the hand tunes after the assistant - even back to the very same frequency: it is the hand's now
        Rig r;
        assistantTunes(r, kAssistantHz);
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, kAssistantHz)), FOXAPI_OK);
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
    {
        // the hand moves the dial while the radio is open: the name goes with the frequency
        Rig r;
        assistantTunes(r, kAssistantHz);
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz") == want);
        CHECK_EQ(r.status(cmd(FOXAPI_OP_SET_FREQUENCY, 436.0e6)), FOXAPI_OK);
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
    {
        // older than a minute when transmit opens: not named
        Rig r;
        assistantTunes(r, kAssistantHz);
        Access::ageAssistantTune(r.eng, 61000);
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
    {
        // just inside the minute: named; and it is judged at the moment transmit opened, so waiting afterwards does not drop it
        Rig r;
        assistantTunes(r, kAssistantHz);
        Access::ageAssistantTune(r.eng, 55000);
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz") == want);
        Access::ageAssistantTune(r.eng, 0);
        r.pass(10);
        CHECK(r.fact("tx.assistant.hz") == want);
    }
    {
        // no assistant at all
        Rig r;
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
    {
        // ANOTHER PROGRAM's tune (the WebSocket interface) is not the assistant's: not named
        Rig r;
        const int apiPort = freePort();
        CHECK_EQ(r.setting("srv.api.port", std::to_string(apiPort)), FOXAPI_OK);
        CHECK_EQ(r.setting("srv.api.enabled", "1"), FOXAPI_OK);
        r.pass(10);
        nettest::Client ws;
        CHECK(ws.connect(static_cast<std::uint16_t>(apiPort)));
        const char* hello = "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        ws.sendBytes(hello, std::strlen(hello));
        for (int i = 0; i < 20; ++i) { r.pass(2); ws.pump(20); }
        const std::string t = wsTextFrame(R"({"op":"tune","hz":435000000})");
        ws.sendBytes(t.data(), t.size());
        for (int i = 0; i < 100 && !sameHz(r.dial(), kAssistantHz); ++i) { r.pass(2); ws.pump(20); }
        CHECK(sameHz(r.dial(), kAssistantHz));
        ws.close();
        r.openRadio();
        r.pass(4);
        CHECK(r.fact("tx.assistant.hz").empty());
    }
}

}  // namespace

int main() {
    engine_api_test::hermetic("mcp_tx");
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("test_engine_api_mcp_tx\n");
    testPageOnly();
    testConsentOnly();
    testOpening();
    testOpenIdle();
    testLatchKeyed();
    testLocalPttKeyed();
    testRemotePttKeyed();
    testWebPttKeyed();
    testQueuedThenOpened();
    testFailClosed();
    testArmTimeNaming();
    return check::finish("test_engine_api_mcp_tx");
}
