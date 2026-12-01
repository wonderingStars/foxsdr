// remote_tx_sweep.hpp - EVERY ROUTE BY WHICH ANOTHER PROGRAM CAN CHANGE THE RADIO, DRIVEN WHILE TRANSMIT IS OPEN (lane E20B, 2026-12-01).
//
// Lane E20's sweep (mcp_tx_sweep.hpp) held the MCP server. This one holds every other route, each over its REAL transport on 127.0.0.1 against the REAL engine:
//   the WebSocket program interface, the rtl_tcp server, the rigctl server, the TS-480 emulation over TCP, the CAT link (the emulation on a serial port and the
//   rig it follows), the TCI server, the web remote's session, a REMOTE session on the engine's table that may not transmit, the raw command profiles of the
//   engine's own server sessions (every op a profile holds), a plugin that holds the tune and settings grants (both of its calls), and another FoxSDR window
//   asking for the radio.
// After EVERY attempt the transmitter and the receiver are compared bit for bit with what they were before the sweep, and each route's own answer is checked:
// a refusal in that route's own words (rtl_tcp has no reply at all: its counter is read).
//
// THE SERIAL PORTS ARE STAND-INS (CatLinkSeams) and the rig is a few lines here: nothing opens a COM port, and NOTHING HERE KEYS A REAL TRANSMITTER.
//
// Include this FIRST (it brings in the sockets before windows.h).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "net_test_support.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "check.hpp"
#include "core/app_commands.hpp"
#include "core/plugin_api.hpp"
#include "engine/cat_link.hpp"
#include "engine/engine.hpp"
#include "engine/fox_engine_api.hpp"
#include "engine/server_host.hpp"
#include "engine/wire_c.hpp"
#include "engine_client.hpp"
#include "foxsdr_api.h"
#include "net/web_control.hpp"
#include "web_seat.hpp"

namespace remote_sweep {

namespace rc = cascade::source::rigcat;

inline constexpr double kOutsideHz = 435.0e6;   // what every route asks for
inline constexpr const char* kPluginKey = "remote-tx-sweep.dll";
inline constexpr const char* kPluginName = "Sweep tuner";

// THE ALLOW-LIST, PINNED HERE INDEPENDENTLY OF THE CODE (core/tx_program_guard.hpp must agree with it: test_tx_outside_routes): the only commands an outside
// program's session may still have applied while transmit is open. None can change what, where or whether FoxSDR transmits: listening only (volume, mute, the
// audio processing, the display's range), the bookmark list, a recording, the session's own radio focus - and the commands that only make transmit safer
// (a key released, the receiver stopped). The PTT is left to the key rules, which already refuse a remote one without the desk's consent.
inline bool allowedWhileOpen(const FoxCommand& c) {
    switch (c.op) {
        case FOXAPI_OP_RADIO_FOCUS:
        case FOXAPI_OP_TX_PTT:
        case FOXAPI_OP_SET_VOLUME:
        case FOXAPI_OP_SET_MUTED:
        case FOXAPI_OP_SET_DISPLAY_RANGE:
        case FOXAPP_OP_SET_DISPLAY_MIN:
        case FOXAPP_OP_SET_DISPLAY_MAX:
        case FOXAPI_OP_SET_DEEMPHASIS:
        case FOXAPI_OP_SET_STEREO:
        case FOXAPI_OP_SET_NR:
        case FOXAPP_OP_SET_NR_STRENGTH:
        case FOXAPI_OP_SET_NOTCH:
        case FOXAPP_OP_SET_NOTCH_FREQUENCY:
        case FOXAPP_OP_SET_NOTCH_Q:
        case FOXAPI_OP_SET_AUTO_NOTCH:
        case FOXAPI_OP_RECORD_IQ:
        case FOXAPI_OP_RECORD_AUDIO:
        case FOXAPI_OP_BOOKMARK_ADD:
        case FOXAPI_OP_BOOKMARK_REMOVE:
            return true;
        case FOXAPI_OP_RUN:
            return c.ival[0] == 0;
        default:
            return false;
    }
}

// A command that asks for a change, for any op: far from where the receiver is, so that applying it would show.
inline FoxCommand changing(std::uint32_t op) {
    FoxCommand c = cascade::core::cmd::make(op);
    const auto text = [&c](const char* t) { std::snprintf(c.text, sizeof(c.text), "%s", t); };
    switch (op) {
        case FOXAPI_OP_RUN: c.ival[0] = 1; break;
        case FOXAPI_OP_SET_CENTRE:
        case FOXAPI_OP_SET_FREQUENCY: c.num[0] = kOutsideHz; break;
        case FOXAPI_OP_SET_VFO_OFFSET: c.num[0] = 12500.0; break;
        case FOXAPI_OP_STEP_TUNE: c.num[0] = 100000.0; c.ival[0] = 3; break;
        case FOXAPI_OP_SET_MODE: c.ival[0] = FOXAPI_DEMOD_USB; break;
        case FOXAPI_OP_SET_BANDWIDTH: c.num[0] = 4000.0; break;
        case FOXAPI_OP_SET_SQUELCH: c.num[0] = -47.0; break;
        case FOXAPI_OP_SET_SAMPLE_RATE: c.num[0] = 1024000.0; break;
        case FOXAPI_OP_SET_GAIN: c.num[0] = 33.8; text("TUNER"); break;
        case FOXAPI_OP_SET_DEVICE_AGC: c.ival[0] = 1; break;
        case FOXAPI_OP_SET_ANTENNA: text("RX"); break;
        case FOXAPI_OP_SELECT_SOURCE: text("siggen"); break;
        case FOXAPI_OP_BOOKMARK_TUNE: c.ival[0] = 1; break;
        case FOXAPI_OP_BOOKMARK_REMOVE: c.ival[0] = 1; break;
        case FOXAPI_OP_BOOKMARK_ADD: text("sweep"); break;
        case FOXAPI_OP_PLUGIN_GRANT: text(kPluginKey); c.ival[0] = 0; c.ival[1] = 1; break;
        case FOXAPI_OP_PLUGIN_PRESET: text(kPluginKey); c.ival[0] = 0; break;
        case FOXAPI_OP_SCANNER_RUN: c.ival[0] = 1; break;
        case FOXAPI_OP_STORE_INSTALL:
        case FOXAPI_OP_STORE_REMOVE: text("no-such-plugin"); break;
        case FOXAPP_OP_SCANNER_RANGE: c.num[0] = 430.0e6; c.num[1] = 440.0e6; c.num[2] = 12500.0; break;
        default: c.ival[0] = 1; c.num[0] = 1.0; break;
    }
    return c;
}

// ---------------------------------------------------------------------------------------------------------------- stand-ins

// A serial port with the test on the far end: `in` is what the far end sends FoxSDR, `out` everything FoxSDR wrote. As a rig it answers FA; and MD;.
struct FakeSerial {
    std::mutex m;
    std::string in, out;
    bool asRig = false;
    double hz = 100.0e6;
    char modeCode = '4';   // Kenwood: 4 = FM
    void feed(const std::string& s) { std::lock_guard<std::mutex> lk(m); in += s; }
    std::string takeOut() {
        std::lock_guard<std::mutex> lk(m);
        std::string o;
        o.swap(out);
        return o;
    }
    void rig(double f, char mode) {
        std::lock_guard<std::mutex> lk(m);
        asRig = true;
        hz = f;
        modeCode = mode;
    }
    void quiet() {
        std::lock_guard<std::mutex> lk(m);
        asRig = false;
        in.clear();
        out.clear();
    }
};

struct SerialStream final : rc::ByteStream {
    std::shared_ptr<FakeSerial> p;
    explicit SerialStream(std::shared_ptr<FakeSerial> port) : p(std::move(port)) {}
    bool write(const void* data, std::size_t n) override {
        std::lock_guard<std::mutex> lk(p->m);
        const std::string s(static_cast<const char*>(data), n);
        p->out += s;
        if (p->asRig) {
            if (s.find("FA;") != std::string::npos) {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "FA%011.0f;", p->hz);
                p->in += buf;
            }
            if (s.find("MD;") != std::string::npos) { p->in += std::string("MD") + p->modeCode + ";"; }
        }
        return true;
    }
    bool read(void* data, std::size_t max, std::size_t& got, std::chrono::milliseconds timeout) override {
        const auto end = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            {
                std::lock_guard<std::mutex> lk(p->m);
                if (!p->in.empty()) {
                    got = std::min(max, p->in.size());
                    std::memcpy(data, p->in.data(), got);
                    p->in.erase(0, got);
                    return true;
                }
            }
            if (std::chrono::steady_clock::now() >= end) {
                got = 0;
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    void close() override {}
    const char* lastError() const override { return ""; }
};

// A WebSocket client over nettest::Client: masked text frames out, the server's unmasked frames in.
struct Ws {
    nettest::Client c;
    std::size_t eaten = 0;
    bool open(int port, const char* path) {
        if (!c.connect(static_cast<std::uint16_t>(port))) { return false; }
        const std::string req = std::string("GET ") + path +
                                " HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        c.sendBytes(req.data(), req.size());
        return true;
    }
    // True once the HTTP answer has been read off the front (call with passes in between).
    bool upgraded() {
        c.pump(5);
        const std::string s(c.got.begin(), c.got.end());
        const std::size_t at = s.find("\r\n\r\n");
        if (at == std::string::npos) { return false; }
        c.got.erase(c.got.begin(), c.got.begin() + static_cast<std::ptrdiff_t>(at + 4));
        return s.rfind("HTTP/1.1 101", 0) == 0;
    }
    void send(const std::string& payload) {
        std::string f;
        f.push_back(static_cast<char>(0x81));
        if (payload.size() < 126) {
            f.push_back(static_cast<char>(0x80 | payload.size()));
        } else {
            f.push_back(static_cast<char>(0x80 | 126));
            f.push_back(static_cast<char>(payload.size() >> 8));
            f.push_back(static_cast<char>(payload.size() & 0xFF));
        }
        const std::uint8_t key[4] = {1, 2, 3, 4};
        f.append(reinterpret_cast<const char*>(key), 4);
        for (std::size_t i = 0; i < payload.size(); ++i) { f.push_back(static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ key[i % 4])); }
        c.sendBytes(f.data(), f.size());
    }
    // Every whole TEXT message that has arrived (binary and control frames are dropped).
    std::vector<std::string> texts() {
        c.pump(5);
        std::vector<std::string> out;
        for (;;) {
            if (c.got.size() < 2) { break; }
            std::uint64_t len = c.got[1] & 0x7Fu;
            std::size_t hdr = 2;
            if (len == 126) {
                if (c.got.size() < 4) { break; }
                len = (static_cast<std::uint64_t>(c.got[2]) << 8) | c.got[3];
                hdr = 4;
            } else if (len == 127) {
                if (c.got.size() < 10) { break; }
                len = 0;
                for (int i = 0; i < 8; ++i) { len = (len << 8) | c.got[2 + i]; }
                hdr = 10;
            }
            if (c.got.size() < hdr + len) { break; }
            if ((c.got[0] & 0x0F) == 1) { out.emplace_back(c.got.begin() + static_cast<std::ptrdiff_t>(hdr), c.got.begin() + static_cast<std::ptrdiff_t>(hdr + len)); }
            c.got.erase(c.got.begin(), c.got.begin() + static_cast<std::ptrdiff_t>(hdr + len));
        }
        return out;
    }
};

// ---------------------------------------------------------------------------------------------------------------- the host

// What a test's rig gives the sweep. `pass` is ONE pass of the engine that also keeps whatever the transmit state under test needs (heartbeats, a held PTT).
struct Host {
    cascade::engine::Engine* eng = nullptr;
    cascade::core::PluginApiCore* plugins = nullptr;
    cascade::engine::wirec::State* wirec = nullptr;
    std::function<void()> pass;
    std::function<std::int32_t(const FoxCommand&)> local;    // from the window's own session, passes included: the status
    std::function<std::string(const std::string&)> fact;     // "srv.rtltcp.tunes_refused" (no "fact." prefix)
    std::function<std::string()> picture;                    // everything of the transmitter and the receiver, bit for bit
    std::function<void()> serversIdle;                       // waits for the server host's worker (SERVER_CONFIG)
    std::function<std::string(const std::string&)> handoffRelease;   // empty: this rig has no receive radio another window could ask for
};

inline int freeTcpPort() {
    std::string err;
    std::uint32_t ip = 0;
    cascade::net::sock::parseIpv4("127.0.0.1", ip);
    const cascade::net::sock::Handle h = cascade::net::sock::listenTcp(ip, 0, 1, err);
    const int p = h == cascade::net::sock::kInvalid ? 0 : cascade::net::sock::boundPort(h);
    cascade::net::sock::closeHandle(h);
    return p;
}

class Routes {
public:
    explicit Routes(Host h) : h_(std::move(h)) {}
    ~Routes() { tearDown(); }

    // Every server on, every client connected. The engine has to be hosting its servers ("servers=1").
    void setUp() {
        const FoxEngineApi* t = cascade::engine::engineApi(FOXAPI_VERSION_MAJOR, FOXAPI_VERSION_MINOR);
        t_ = t;
        serial_ = std::make_shared<FakeSerial>();
        {
            std::shared_ptr<FakeSerial> serial = serial_;
            h_.wirec->catLinkSeams.pollEvery = std::chrono::milliseconds(15);
            h_.wirec->catLinkSeams.openSerial = [serial](const std::string&, const rc::SerialSettings&, std::string&) -> std::unique_ptr<rc::ByteStream> {
                return std::make_unique<SerialStream>(serial);
            };
        }
        apiPort_ = freeTcpPort();
        setting("srv.api.port", std::to_string(apiPort_));
        setting("srv.api.enabled", "1");
        rtlPort_ = freeTcpPort();
        setting("srv.rtltcp.port", std::to_string(rtlPort_));
        setting("srv.rtltcp.enabled", "1");
        catPort_ = freeTcpPort();
        tciPort_ = freeTcpPort();
        const std::string json = "{\"cat\":{\"enabled\":true,\"bindAll\":false,\"port\":" + std::to_string(catPort_) +
                                 "},\"tci\":{\"enabled\":true,\"bindAll\":false,\"port\":" + std::to_string(tciPort_) + "}}";
        FoxCommand cfg = cascade::core::cmd::make(FOXAPI_OP_SERVER_CONFIG);
        std::snprintf(cfg.text, sizeof(cfg.text), "%s", json.c_str());
        const std::int32_t cs = h_.local(cfg);
        CHECK(cs == FOXAPI_OK || cs == FOXAPI_NO_CHANGE);
        h_.serversIdle();
        emuPort_ = freeTcpPort();
        setting("cat.emulation.port", std::to_string(emuPort_));
        setting("cat.emulation.enabled", "1");
        setting("cat.link.port", "COM7");
        setting("cat.link.baud", "9600");
        setting("cat.link.mode", "emulate");
        passes(10);

        CHECK(ws_.open(apiPort_, "/ws"));
        CHECK(until([this] { return ws_.upgraded(); }));
        CHECK(rtl_.connect(static_cast<std::uint16_t>(rtlPort_)));
        CHECK(until([this] { rtl_.pump(5); return rtl_.got.size() >= 12; }));   // the "RTL0" header: reading stays
        CHECK(rigctl_.connect(static_cast<std::uint16_t>(catPort_)));
        CHECK(emu_.connect(static_cast<std::uint16_t>(emuPort_)));
        CHECK(tci_.open(tciPort_, "/"));
        CHECK(until([this] { return tci_.upgraded(); }));
        CHECK(until([this] {
            for (const std::string& m : tci_.texts()) {
                if (m == "READY;") { return true; }
            }
            return false;
        }));
        CHECK(web_.open(*h_.eng));
        remote_ = std::make_unique<testing::Session>(t, h_.eng->apiHandle(), FOXAPI_SESSION_REMOTE,
                                                     FOXAPI_GRANT_VIEW | FOXAPI_GRANT_TUNE | FOXAPI_GRANT_SETTINGS | FOXAPI_GRANT_AUDIO, "s3cret");
        CHECK(remote_->ok());
        for (const cascade::engine::InternalKind k : {cascade::engine::InternalKind::Cat, cascade::engine::InternalKind::Tci, cascade::engine::InternalKind::Web}) {
            std::int32_t st = 0;
            FoxSession* s = h_.eng->api().openInternalSession(k, std::string("sweep-") + cascade::engine::internalKindName(k), &st);
            CHECK(s != nullptr);
            raw_.push_back({k, s});
        }
        plugin_ = &h_.plugins->client(kPluginKey, kPluginName);
        grantPlugin();
        passes(20);
    }

    void tearDown() {
        if (t_ == nullptr) { return; }
        setting("cat.link.mode", "off");   // nothing of the sweep stays saved: an engine started later must not open the stand-in's "COM7" for real
        passes(3);
        for (auto& r : raw_) {
            if (r.second != nullptr) { t_->close_session(r.second); }
        }
        raw_.clear();
        remote_.reset();
        web_.close();
        ws_.c.close();
        rtl_.close();
        rigctl_.close();
        emu_.close();
        tci_.c.close();
        t_ = nullptr;
    }

    void grantPlugin() {
        h_.plugins->setTuneGranted(kPluginKey, true);
        h_.plugins->setSettingsGranted(kPluginKey, true);
        h_.plugins->setLive(kPluginKey, true);
    }

    web_test::WebSeat& web() { return web_; }
    testing::Session& remote() { return *remote_; }

    // ------------------------------------------------------------------------------------------------------------- one tune by one route
    // Every route that can name a frequency, and who the TRANSMIT page calls it (fact.tx.outside.by).
    static std::vector<std::pair<std::string, std::string>> tuningRoutes() {
        return {{"websocket", "WebSocket"},  {"rtl_tcp", "rtl_tcp"},        {"rigctl", "CAT"},           {"CAT emulation", "CAT"},
                {"CAT link", "CAT"},         {"TCI", "TCI"},                {"web remote", "web"},       {"remote session", "remote"},
                {"plugin", std::string("plugin:") + kPluginName},           {"request_tune", std::string("plugin:") + kPluginName}};
    }
    // Asks for `hz` by `route` and returns once the request has reached the engine's side - WITHOUT an engine pass, so what is asked is waiting for the next one.
    void deliver(const std::string& route, double hz) {
        char b[128];
        if (route == "websocket") {
            std::snprintf(b, sizeof(b), "{\"op\":\"tune\",\"hz\":%.0f}", hz);
            ws_.send(b);
        } else if (route == "rtl_tcp") {
            const std::uint32_t v = static_cast<std::uint32_t>(hz);
            const unsigned char c[5] = {1, static_cast<unsigned char>(v >> 24), static_cast<unsigned char>(v >> 16), static_cast<unsigned char>(v >> 8), static_cast<unsigned char>(v)};
            rtl_.sendBytes(c, 5);
        } else if (route == "rigctl") {
            std::snprintf(b, sizeof(b), "F %.0f\n", hz);
            rigctl_.got.clear();
            rigctl_.sendBytes(b, std::strlen(b));
        } else if (route == "CAT emulation") {
            std::snprintf(b, sizeof(b), "FA%011.0f;", hz);
            emu_.sendBytes(b, std::strlen(b));
        } else if (route == "CAT link") {
            std::snprintf(b, sizeof(b), "FA%011.0f;", hz);
            serial_->feed(b);
        } else if (route == "TCI") {
            std::snprintf(b, sizeof(b), "dds:0,%.0f;", hz);
            tci_.send(b);
        } else if (route == "web remote") {
            cascade::net::ControlRequest r;
            r.centerHz = hz;
            web_.beat();
            CHECK(web_.push(r));
        } else if (route == "remote session") {
            const FoxCommand c = testing::cmd(FOXAPI_OP_SET_FREQUENCY, hz);
            CHECK_EQ(t_->submit(remote_->raw(), &c, 1, nullptr), 1);
        } else if (route == "plugin") {
            grantPlugin();
            cascade::core::PluginControl req;
            req.kind = cascade::core::PluginControl::Kind::Frequency;
            req.value = hz;
            CHECK_EQ(h_.plugins->requestControl(*plugin_, req), CASCADE_API_OK);
        } else if (route == "request_tune") {
            grantPlugin();
            CHECK_EQ(h_.plugins->queueCentreRetune(kPluginKey, hz), CASCADE_TUNE_OK);
        } else {
            CHECK(false);
        }
        // (a socket's reader and the CAT link's thread need a moment of their own: no pass is run)
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        rigctl_.pump(5);
    }
    // The CAT link following a rig that moves to `hz` (a way of its own: it needs the link switched to follow, which takes passes).
    void followRigTo(double hz, char mode) {
        setting("cat.link.mode", "off");
        passes(5);
        serial_->quiet();
        serial_->rig(hz, mode);
        setting("cat.link.mode", "follow");
    }
    void linkBackToEmulating() {
        setting("cat.link.mode", "off");
        passes(5);
        serial_->quiet();
        setting("cat.link.mode", "emulate");
        passes(5);
    }
    // Whatever the clients have been sent and not yet read is dropped.
    void drainClients() {
        (void)ws_.texts();
        (void)tci_.texts();
        rtl_.pump(2);
        rtl_.got.clear();
        emu_.pump(2);
        emu_.got.clear();
        rigctl_.pump(2);
        rigctl_.got.clear();
        (void)serial_->takeOut();
        (void)web_.take();
    }

    // ------------------------------------------------------------------------------------------------------------- the sweep
    // `webConsented`: the desk allows remote transmit and no other hand holds the key, so the web remote is the transmit operator's own session and is left as it
    // always was (it is not swept in such a state).
    void sweep(const char* state, bool webConsented) {
        state_ = state;
        moved_ = 0;
        refused_ = 0;
        premise_ = true;
        lastAttempt_ = "the start of the sweep";
        passes(15);
        before_ = h_.picture();
        websocket();
        rtltcp();
        rigctld();
        emulation();
        linkEmulate();
        linkFollow();
        tci();
        if (!webConsented) { webRemote(); }
        rawProfiles(webConsented);
        remoteSession();
        pluginCalls();
        handoff();
        std::printf("    [%s] %d attempts by outside programs, each checked against the transmitter\n", state, refused_);
    }

    // ------------------------------------------------------------------------------------------------------------- the routes
    void websocket() {
        const char* asks[] = {R"({"op":"tune","hz":435000000})", R"({"op":"tune","hz":1000})", R"({"op":"set_mode","mode":"USB"})", R"({"op":"set_mode","mode":"RAW"})"};
        for (const char* ask : asks) {
            (void)ws_.texts();
            ws_.send(ask);
            std::string answer;
            (void)until([&] {
                for (const std::string& m : ws_.texts()) {
                    if (m.find("\"type\":\"error\"") != std::string::npos || m.find("\"type\":\"ok\"") != std::string::npos) { answer = m; }
                }
                return !answer.empty();
            });
            expect("websocket", ask, answer.find("\"type\":\"error\"") != std::string::npos && answer.find("transmit is open") != std::string::npos, answer);
        }
        // reading stays
        (void)ws_.texts();
        ws_.send(R"({"op":"status"})");
        bool status = false;
        (void)until([&] {
            for (const std::string& m : ws_.texts()) { status = status || m.find("\"type\":\"status\"") != std::string::npos; }
            return status;
        });
        CHECK(status);
    }

    void rtltcp() {
        // every command byte the protocol has (the frequency first), each with a value that would show
        for (int cmd = 1; cmd <= 14; ++cmd) {
            const std::uint32_t v = cmd == 1 ? static_cast<std::uint32_t>(kOutsideHz) : (cmd == 2 ? 1024000u : 1u);
            const unsigned char b[5] = {static_cast<unsigned char>(cmd), static_cast<unsigned char>(v >> 24), static_cast<unsigned char>(v >> 16),
                                        static_cast<unsigned char>(v >> 8), static_cast<unsigned char>(v)};
            const long long refusedBefore = number("srv.rtltcp.tunes_refused");
            rtl_.sendBytes(b, 5);
            if (cmd == 1) {
                const bool counted = until([&] { return number("srv.rtltcp.tunes_refused") > refusedBefore; }, 1500);
                expect("rtl_tcp", "set frequency", counted, "tunes_refused did not move (" + h_.fact("srv.rtltcp.tunes_refused") + ")");
            } else {
                expect("rtl_tcp", "command " + std::to_string(cmd), true, "");
            }
        }
        rtl_.got.clear();
        CHECK(until([this] { rtl_.pump(5); return !rtl_.got.empty(); }));   // the samples still flow
    }

    std::string line(nettest::Client& c, const std::string& send, const char* until_, int ms = 1500) {
        c.got.clear();
        c.sendBytes(send.data(), send.size());
        std::string got;
        (void)until([&] {
            c.pump(5);
            got.assign(c.got.begin(), c.got.end());
            return got.find(until_) != std::string::npos;
        }, ms);
        return got;
    }

    void rigctld() {
        const char* asks[] = {"F 435000000\n", "F 1000000\n", "M USB 2400\n", "M LSB 3000\n", "\\set_freq 435000000\n", "\\set_mode CW 500\n"};
        for (const char* ask : asks) {
            const std::string a = line(rigctl_, ask, "\n");
            expect("rigctl", ask, a.find("RPRT -9") != std::string::npos, a);
        }
        const std::string f = line(rigctl_, "f\n", "\n");
        CHECK(!f.empty() && f.find("RPRT") == std::string::npos);   // reading stays
    }

    void emulation() {
        // FB only writes the emulator's own memory of its second VFO (the receiver is not asked, and nothing moves: checked); FR1 is the command that would
        // put the receiver on it, and that one is refused.
        (void)line(emu_, "FB00435000000;", ";", 200);
        expect("CAT emulation", "FB (the second VFO's memory: the receiver is not asked)", true, "");
        const char* asks[] = {"FA00435000000;", "FR1;", "MD1;", "MD3;"};
        for (const char* ask : asks) {
            const std::string a = line(emu_, ask, ";", 800);
            expect("CAT emulation", ask, a.find("E;") != std::string::npos || a.find("?;") != std::string::npos, a);
        }
        const std::string f = line(emu_, "FA;", ";");
        CHECK(f.rfind("FA", 0) == 0);   // reading stays
    }

    std::string serialAsk(const std::string& ask, int ms = 800) {
        (void)serial_->takeOut();
        serial_->feed(ask);
        std::string got;
        (void)until([&] {
            got += serial_->takeOut();
            return got.find(';') != std::string::npos;
        }, ms);
        if (got.empty()) {
            std::size_t unread = 0;
            {
                std::lock_guard<std::mutex> lk(serial_->m);
                unread = serial_->in.size();
            }
            std::printf("    (no answer on the serial link: state '%s' kind '%s' error '%s' served %s unread bytes %zu)\n", h_.fact("cat.link.state").c_str(),
                        h_.fact("cat.link.kind").c_str(), h_.fact("cat.link.error").c_str(), h_.fact("cat.link.served").c_str(), unread);
        }
        return got;
    }

    void linkEmulate() {
        const char* asks[] = {"FA00435000000;", "MD1;", "MD3;"};
        for (const char* ask : asks) {
            const std::string a = serialAsk(ask);
            expect("CAT link (emulating)", ask, a.find("E;") != std::string::npos || a.find("?;") != std::string::npos, a);
        }
        CHECK(serialAsk("FA;").find("FA") != std::string::npos);   // reading stays
    }

    void linkFollow() {
        setting("cat.link.mode", "off");
        passes(5);
        serial_->quiet();
        serial_->rig(kOutsideHz, '1');   // the rig is somewhere else, in another mode
        const long long refusedBefore = number("cat.link.refused");
        setting("cat.link.mode", "follow");
        const bool refused = until([&] { return number("cat.link.refused") > refusedBefore; }, 2500);
        expect("CAT link (following a rig)", "the rig is on 435 MHz LSB", refused, "cat.link.refused did not move (state " + h_.fact("cat.link.state") + ")");
        serial_->rig(433.0e6, '3');
        passes(30);
        expect("CAT link (following a rig)", "the rig moves to 433 MHz", true, "");
        setting("cat.link.mode", "off");
        passes(5);
        serial_->quiet();
        setting("cat.link.mode", "emulate");
        passes(5);
    }

    void tci() {
        const char* asks[] = {"vfo:0,0,435000000;", "dds:0,435000000;", "if:0,0,12500;", "modulation:0,usb;", "rx_filter_band:0,100,2400;", "sql_enable:0,true;",
                              "sql_level:0,-47;", "start;"};
        for (const char* ask : asks) {
            (void)tci_.texts();
            tci_.send(ask);
            // TCI has no error reply: the server answers a set by saying what the value IS. Nothing it says may carry what was asked for.
            std::string said;
            const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
            while (std::chrono::steady_clock::now() < end) {
                passes(2);
                for (const std::string& m : tci_.texts()) { said += m; }
            }
            const bool carriesIt = said.find("435000000") != std::string::npos || said.find("MODULATION:0,USB") != std::string::npos;
            expect("TCI", ask, !carriesIt, said);
        }
    }

    // The web remote: the request is turned down whole (the page is answered 409 with the reason), and nothing changes.
    void webRemote() {
        std::vector<std::pair<std::string, cascade::net::ControlRequest>> asks;
        const auto add = [&asks](const char* name, const std::function<void(cascade::net::ControlRequest&)>& fill) {
            cascade::net::ControlRequest r;
            fill(r);
            asks.push_back({name, r});
        };
        add("centre", [](auto& r) { r.centerHz = kOutsideHz; });
        add("vfo offset", [](auto& r) { r.vfoOffsetHz = 12500.0; });
        add("mode", [](auto& r) { r.mode = cascade::dsp::DemodMode::USB; });
        add("bandwidth", [](auto& r) { r.bandwidthHz = 4000.0; });
        add("squelch", [](auto& r) { r.squelchDb = -47.0; });
        add("start", [](auto& r) { r.running = true; });
        add("source", [](auto& r) { r.sourceKind = "siggen"; });
        add("antenna", [](auto& r) { r.antenna = "RX"; });
        add("sample rate", [](auto& r) { r.sampleRateHz = 1024000.0; });
        add("gain", [](auto& r) { r.gainName = "TUNER"; r.gainDb = 33.8; });
        add("device AGC", [](auto& r) { r.agc = true; });
        add("scan devices", [](auto& r) { r.scanDevices = true; });
        add("bookmark tune", [](auto& r) { r.bookmarkTune = 0; });
        add("scanner skip", [](auto& r) { r.scannerSkip = true; });
        add("tune with volume", [](auto& r) { r.volume = 0.0; r.centerHz = kOutsideHz; });
        for (const auto& a : asks) {
            (void)web_.take();
            web_.beat();
            const bool handed = web_.push(a.second);
            expect("web remote", a.first, !handed, "the request was handed to the engine");
        }
        (void)web_.take();
    }

    // Every op in every profile of the engine's own server sessions, submitted raw: what a server could send, whatever its protocol layer says.
    void rawProfiles(bool webConsented) {
        for (const auto& r : raw_) {
            if (r.first == cascade::engine::InternalKind::Web && webConsented) { continue; }
            const std::string route = std::string("session ") + cascade::engine::internalKindName(r.first);
            int swept = 0;
            for (const std::uint32_t op : cascade::engine::internalProfileOps(r.first)) {
                FoxCommand c = changing(op);
                if (allowedWhileOpen(c)) { continue; }
                submitAndExpectDenied(route, r.second, c);
                ++swept;
            }
            CHECK(swept >= 4);
        }
    }

    // A REMOTE session on the table with the tune and settings grants and no transmit grant.
    void remoteSession() {
        for (const std::uint32_t op : {FOXAPI_OP_RUN, FOXAPI_OP_SET_CENTRE, FOXAPI_OP_SET_FREQUENCY, FOXAPI_OP_SET_VFO_OFFSET, FOXAPI_OP_STEP_TUNE, FOXAPI_OP_SET_MODE,
                                       FOXAPI_OP_SET_BANDWIDTH, FOXAPI_OP_SET_SQUELCH, FOXAPI_OP_SET_SAMPLE_RATE, FOXAPI_OP_SET_GAIN, FOXAPI_OP_SET_DEVICE_AGC,
                                       FOXAPI_OP_SET_ANTENNA, FOXAPI_OP_SELECT_SOURCE, FOXAPI_OP_BOOKMARK_TUNE, FOXAPI_OP_SCANNER_RUN, FOXAPI_OP_SCANNER_SKIP}) {
            submitAndExpectDenied("remote session", remote_->raw(), changing(op));
        }
    }

    void pluginCalls() {
        grantPlugin();
        using K = cascade::core::PluginControl::Kind;
        const std::pair<const char*, K> asks[] = {{"set_frequency", K::Frequency}, {"set_vfo_offset", K::VfoOffset}, {"set_mode", K::Mode},
                                                  {"set_bandwidth", K::Bandwidth}, {"set_squelch", K::Squelch},       {"set_sample_rate", K::SampleRate},
                                                  {"set_gain", K::Gain},           {"set_device_agc", K::DeviceAgc},  {"set_running", K::Running}};
        for (const auto& a : asks) {
            cascade::core::PluginControl req;
            req.kind = a.second;
            req.value = a.second == K::Frequency ? kOutsideHz : a.second == K::VfoOffset ? 12500.0 : a.second == K::Bandwidth ? 4000.0
                        : a.second == K::Squelch ? -47.0 : a.second == K::SampleRate ? 1024000.0 : 33.8;
            req.mode = CASCADE_DEMOD_USB;
            req.flag = true;
            std::snprintf(req.gainName, sizeof(req.gainName), "%s", "TUNER");
            const std::int32_t r = h_.plugins->requestControl(*plugin_, req);
            // (set_gain and set_sample_rate on a rig whose radio has none are refused for their own reason before the transmit one: what matters is that they are refused)
            expect("plugin", a.first, r != CASCADE_API_OK, "answered " + std::to_string(r));
        }
        const std::int32_t legacy = h_.plugins->queueCentreRetune(kPluginKey, kOutsideHz);
        expect("plugin", "request_tune", legacy == CASCADE_TUNE_DENIED, "answered " + std::to_string(legacy));
    }

    void handoff() {
        if (!h_.handoffRelease) { return; }
        const std::string a = h_.handoffRelease("rtlsdr|00000001");
        expect("another FoxSDR window", "release the radio", a == "refused:transmit", a);
    }

    // ------------------------------------------------------------------------------------------------------------- plumbing
    void passes(int n) {
        for (int i = 0; i < n; ++i) {
            web_.beat();
            if (remote_) { remote_->beat(); }
            const auto passStart = std::chrono::steady_clock::now();
            h_.pass();
            const auto passMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - passStart).count();
            if (passMs >= 400) { std::printf("    (one pass took %lld ms, after: %s)\n", static_cast<long long>(passMs), lastAttempt_.c_str()); }
            // rtl_tcp streams all the while: a client that stops reading is dropped as too slow, so it is read here and kept to a bounded size
            rtl_.pump(1);
            if (rtl_.got.size() > (1u << 20)) { rtl_.got.erase(rtl_.got.begin(), rtl_.got.end() - 1024); }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    bool until(const std::function<bool()>& done, int ms = 3000) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        for (;;) {
            passes(1);
            if (done()) { return true; }
            if (std::chrono::steady_clock::now() > end) { return false; }
        }
    }
    long long number(const std::string& key) {
        const std::string v = h_.fact(key);
        return v.empty() ? 0 : std::atoll(v.c_str());
    }
    void setting(const std::string& key, const std::string& value) {
        const std::string kv = key + "\x1F" + value;
        const auto settingStart = std::chrono::steady_clock::now();
        const std::int32_t st = h_.local(testing::cmd(FOXAPP_OP_WIREC_SETTING, 0.0, 0, kv.c_str()));
        const auto settingMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - settingStart).count();
        if (settingMs >= 700) { std::printf("    (setting %s=%s took %lld ms over its passes, after: %s)\n", key.c_str(), value.c_str(), static_cast<long long>(settingMs), lastAttempt_.c_str()); }
        CHECK(st == FOXAPI_OK || st == FOXAPI_NO_CHANGE);
    }
    void submitAndExpectDenied(const std::string& route, FoxSession* s, FoxCommand c) {
        c.structSize = sizeof(FoxCommand);
        FoxSubmitResult sr{};
        sr.structSize = sizeof(sr);
        const std::int32_t n = t_->submit(s, &c, 1, &sr);
        FoxCommandResult got{};
        bool landed = false;
        if (n > 0 && sr.status == FOXAPI_OK) {
            (void)until([&] {
                FoxCommandResult r[16];
                for (auto& x : r) { x.structSize = sizeof(x); }
                const std::int32_t k = t_->poll_results(s, r, 16);
                for (std::int32_t i = 0; i < k; ++i) {
                    if (r[i].ticket == sr.ticket) {
                        got = r[i];
                        landed = true;
                    }
                }
                return landed;
            });
        }
        const std::string answer = landed ? std::to_string(got.status) + " " + got.message : "door " + std::to_string(n) + "/" + std::to_string(sr.status);
        expect(route, "op " + std::to_string(c.op), landed && got.status == FOXAPI_DENIED && std::strstr(got.message, "transmit is open") != nullptr, answer);
    }
    // One attempt: a few passes for whatever it did to land, then the answer and the engine.
    void expect(const std::string& route, const std::string& what, bool answered, const std::string& answer) {
        lastAttempt_ = route + ": " + what;
        passes(6);
        ++refused_;
        // THE PREMISE: transmit is still open. A state that lapsed under the sweep (the desk's consent or a remote key without a heartbeat in time - a pass that
        // stalled) is said once and fails once: what an outside program may do after that proves nothing either way.
        if (premise_ && h_.eng->api().outsideRefusal(nullptr)[0] == '\0') {
            premise_ = false;
            std::printf("    FAIL [%s] the transmit state under test ended by itself at %s: the rest of this state is not judged\n", state_.c_str(), lastAttempt_.c_str());
            CHECK(premise_);
        }
        if (!premise_) { return; }
        if (!answered) {
            std::printf("    FAIL [%s] %s: %s was not refused in the route's own terms: %s\n", state_.c_str(), route.c_str(), what.c_str(), answer.substr(0, 240).c_str());
        }
        CHECK(answered);
        const std::string now = h_.picture();
        if (now != before_) {
            if (moved_++ < 12) {
                std::printf("    FAIL [%s] after %s: %s the engine is not as it was:\n      before %s\n      after  %s\n", state_.c_str(), route.c_str(), what.c_str(),
                            before_.c_str(), now.c_str());
            }
            CHECK(now == before_);
            before_ = now;   // (said once per change: the next attempt is judged from here)
        } else {
            CHECK(now == before_);
        }
    }

    Host h_;
    const FoxEngineApi* t_ = nullptr;
    std::shared_ptr<FakeSerial> serial_;
    int apiPort_ = 0, rtlPort_ = 0, catPort_ = 0, tciPort_ = 0, emuPort_ = 0;
    Ws ws_, tci_;
    nettest::Client rtl_, rigctl_, emu_;
    web_test::WebSeat web_;
    std::unique_ptr<testing::Session> remote_;
    std::vector<std::pair<cascade::engine::InternalKind, FoxSession*>> raw_;
    cascade::core::PluginApiClient* plugin_ = nullptr;
    std::string state_, before_, lastAttempt_;
    bool premise_ = true;
    int moved_ = 0;
    int refused_ = 0;
};

}  // namespace remote_sweep
