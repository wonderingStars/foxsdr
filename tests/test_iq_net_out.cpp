// test_iq_net_out.cpp - NETWORK I/Q OUT OVER ZeroMQ (ZMTP 3.0 PUB) AND WebSocket (lane E9): net/iq_out.hpp's `framing`.
//
//   A  ZeroMQ: a subscriber hand-written from the specification receives the exact samples, one message per chunk; nothing before it subscribes;
//   B  ZeroMQ with the FXIQ header: every message starts with it and the sequence counts up;
//   C  WebSocket: cpp-httplib's own client receives the exact samples as binary messages; a browser (an Origin header) is refused;
//   D  nobody at the start, a peer appears, vanishes mid-stream, another appears: the output goes on and the newcomer gets only new samples;
//   E  hostile peers (garbage, a huge declared frame, a silent connection) are dropped and counted and do not disturb a good one;
//   F  a subscriber that never reads: the producer is never held up, messages are dropped and COUNTED, stop() returns within its bound;
//   G  every listening socket is on 127.0.0.1, by the operating system's own table;
//   H  what cannot be framed is refused with a sentence.
// Loopback sockets only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "httplib.h"

#include "net/iq_out.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "iq_peer_support.hpp"
#include "test_check.hpp"

using namespace cascade::net;
using iqpeer::Bytes;
using nettest::Client;
using nettest::msSince;
namespace sock = cascade::net::sock;

namespace {

std::vector<float> randomIq(std::size_t nComplex, unsigned seed) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> v(nComplex * 2);
    for (float& x : v) { x = d(rng); }
    return v;
}

// The expectation, computed here and not by iqConvert.
Bytes expectBytes(IqFormat f, const std::vector<float>& iq) {
    Bytes b;
    for (float x : iq) {
        if (f == IqFormat::F32) {
            std::uint32_t u = 0;
            std::memcpy(&u, &x, 4);
            for (int i = 0; i < 4; ++i) { b.push_back(static_cast<std::uint8_t>(u >> (8 * i))); }
        } else {
            // round(x * 32767) with the product in FLOAT, as the format is defined (in double a value within a rounding step of .5 lands on the other side).
            const float scaled = x * 32767.0f;
            const auto s = static_cast<std::int16_t>(std::lround(scaled));
            b.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(s) & 0xFF));
            b.push_back(static_cast<std::uint8_t>(static_cast<std::uint16_t>(s) >> 8));
        }
    }
    return b;
}

template <class F>
bool waitFor(F f, int ms) {
    const auto t0 = nettest::Clock::now();
    while (msSince(t0) < ms) {
        if (f()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return f();
}

IqOutConfig zmqConfig(IqFormat f, std::size_t chunk = 500) {
    IqOutConfig c;
    c.format = f;
    c.framing = IqFraming::Zmtp;
    c.chunkSamples = chunk;
    c.tcp.port = 0;
    return c;
}

// A subscriber on a connected client socket: greeting, READY, and (optionally) the subscription to everything.
struct Sub {
    Client c;
    bool join(std::uint16_t port, bool subscribe = true) {
        if (!c.connect(port)) { return false; }
        if (!iqpeer::sendAll(c.s, iqpeer::greeting())) { return false; }
        if (!c.waitBytes(64, 3000)) { return false; }
        if (!iqpeer::sendAll(c.s, iqpeer::ready("SUB"))) { return false; }
        if (subscribe) { return iqpeer::sendAll(c.s, iqpeer::frame(0x00, Bytes{1})); }
        return true;
    }
    // The data messages received so far (commands left out).
    std::vector<iqpeer::Frame> messages() {
        std::vector<iqpeer::Frame> out;
        for (auto& f : iqpeer::frames(c.got, 64)) {
            if ((f.flags & 0x04) == 0) { out.push_back(std::move(f)); }
        }
        return out;
    }
    Bytes payload() {
        Bytes p;
        for (const auto& m : messages()) { p.insert(p.end(), m.body.begin(), m.body.end()); }
        return p;
    }
    bool waitPayload(std::size_t n, int ms) {
        return waitFor(
            [&] {
                c.pump(10);
                return payload().size() >= n;
            },
            ms);
    }
};

void testZmqBitExact() {
    std::printf("A: ZeroMQ, the exact samples\n");
    for (IqFormat f : {IqFormat::F32, IqFormat::S16}) {
        IqOut out(zmqConfig(f));
        std::string err;
        CHECK(out.start(err));
        if (!out.running()) { std::printf("   %s\n", err.c_str()); return; }
        Sub sub;
        CHECK(sub.join(out.tcpPort(), /*subscribe=*/false));
        // FoxSDR's side of the handshake, read by the test: the greeting and READY with Socket-Type PUB.
        CHECK(sub.c.waitBytes(64 + 2, 3000));
        CHECK(sub.c.got.size() >= 64 && sub.c.got[0] == 0xFF && sub.c.got[9] == 0x7F && sub.c.got[10] == 3);
        CHECK(sub.c.got.size() >= 64 && std::memcmp(sub.c.got.data() + 12, "NULL\0\0\0\0", 8) == 0);
        CHECK(waitFor([&] { sub.c.pump(10); return !iqpeer::frames(sub.c.got, 64).empty(); }, 3000));
        const auto first = iqpeer::frames(sub.c.got, 64);
        CHECK(!first.empty() && (first[0].flags & 0x04) != 0 && iqpeer::containsText(first[0].body, "READY") && iqpeer::containsText(first[0].body, "PUB"));
        // Before it subscribes nothing is sent to it.
        const std::vector<float> early = randomIq(500, 7);
        out.submit(early.data(), 500);
        sub.c.pump(150);
        CHECK(sub.messages().empty());
        // The subscription (00 01 01) makes it a listener.
        CHECK(iqpeer::sendAll(sub.c.s, iqpeer::frame(0x00, Bytes{1})));
        CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
        const std::vector<float> iq = randomIq(4321, 11);
        CHECK(out.submit(iq.data(), 4321) == 4321);
        const Bytes want = expectBytes(f, iq);
        CHECK(sub.waitPayload(want.size(), 5000));
        CHECK(sub.payload() == want);
        const auto msgs = sub.messages();
        CHECK(msgs.size() == 9);   // 8 chunks of 500 and one of 321
        for (const auto& m : msgs) {
            CHECK((m.flags & 0x01) == 0);   // single-frame messages
            CHECK(m.body.size() % iqBytesPerSample(f) == 0);
        }
        out.stop();
    }
}

void testZmqHeader() {
    std::printf("B: ZeroMQ with the FXIQ header on every message\n");
    IqOutConfig cfg = zmqConfig(IqFormat::S16, 100);
    cfg.header = true;
    cfg.sampleRateHz = 240000;
    cfg.centreHz = 100.1e6;
    IqOut out(cfg);
    std::string err;
    CHECK(out.start(err));
    if (!out.running()) { return; }
    Sub sub;
    CHECK(sub.join(out.tcpPort()));
    CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
    const std::vector<float> iq = randomIq(350, 3);
    out.submit(iq.data(), 350);
    CHECK(waitFor([&] { sub.c.pump(10); return sub.messages().size() >= 4; }, 5000));
    const auto m = sub.messages();
    CHECK(m.size() == 4);
    Bytes all;
    for (std::size_t i = 0; i < m.size(); ++i) {
        IqHeader h;
        CHECK(iqReadHeader(m[i].body.data(), m[i].body.size(), h));
        CHECK(h.sequence == i && h.sampleRateHz == 240000 && h.centreHz == 100.1e6 && h.format == IqFormat::S16);
        if (m[i].body.size() >= kIqHeaderBytes) { all.insert(all.end(), m[i].body.begin() + kIqHeaderBytes, m[i].body.end()); }
    }
    CHECK(all == expectBytes(IqFormat::S16, iq));
    out.stop();
}

void testWebSocket() {
    std::printf("C: WebSocket, with cpp-httplib's own client\n");
    IqOutConfig cfg = zmqConfig(IqFormat::F32, 700);
    cfg.framing = IqFraming::WebSocket;
    IqOut out(cfg);
    std::string err;
    CHECK(out.start(err));
    if (!out.running()) { std::printf("   %s\n", err.c_str()); return; }
    const std::string url = "ws://127.0.0.1:" + std::to_string(out.tcpPort()) + "/";
    {
        httplib::ws::WebSocketClient cli(url);
        cli.set_read_timeout(5, 0);
        CHECK(cli.connect());
        CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
        const std::vector<float> iq = randomIq(2000, 5);
        CHECK(out.submit(iq.data(), 2000) == 2000);
        const Bytes want = expectBytes(IqFormat::F32, iq);
        Bytes got;
        int messages = 0;
        while (got.size() < want.size()) {
            std::string msg;
            const auto r = cli.read(msg);
            CHECK(r == httplib::ws::Binary);
            if (r != httplib::ws::Binary) { break; }
            ++messages;
            got.insert(got.end(), msg.begin(), msg.end());
        }
        CHECK(got == want);
        CHECK(messages == 3);   // 700 + 700 + 600
        cli.close();
    }
    {
        // A web page in a browser sends Origin: any page the person visits could otherwise read the radio through this port.
        httplib::Headers h = {{"Origin", "http://example.invalid"}};
        httplib::ws::WebSocketClient browser(url, h);
        browser.set_read_timeout(3, 0);
        CHECK(!browser.connect());
    }
    CHECK(waitFor([&] { return out.stats().tcp.droppedProtocol >= 1; }, 3000));
    out.stop();
}

void testPeerComesAndGoes() {
    std::printf("D: nobody, then a peer, it vanishes mid-stream, another comes\n");
    IqOut out(zmqConfig(IqFormat::F32, 100));
    std::string err;
    CHECK(out.start(err));
    if (!out.running()) { return; }
    const std::vector<float> a = randomIq(1000, 1), b = randomIq(1000, 2), c = randomIq(1000, 3);
    for (int i = 0; i < 20; ++i) { CHECK(out.submit(a.data(), 1000) == 1000); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    {
        Sub s;
        CHECK(s.join(out.tcpPort()));
        CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
        out.submit(b.data(), 1000);
        CHECK(s.waitPayload(8000, 5000));
        CHECK(s.payload() == expectBytes(IqFormat::F32, b));   // nothing from before it came
        s.c.close();   // gone mid-stream
    }
    for (int i = 0; i < 20; ++i) { out.submit(a.data(), 1000); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    CHECK(waitFor([&] { return out.stats().tcp.clients == 0; }, 3000));
    Sub t;
    CHECK(t.join(out.tcpPort()));
    CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
    out.submit(c.data(), 1000);
    CHECK(t.waitPayload(8000, 5000));
    CHECK(t.payload() == expectBytes(IqFormat::F32, c));
    out.stop();
}

void testHostilePeers() {
    std::printf("E: hostile peers are dropped and counted\n");
    for (IqFraming framing : {IqFraming::Zmtp, IqFraming::WebSocket}) {
        IqOutConfig cfg = zmqConfig(IqFormat::U8, 100);
        cfg.framing = framing;
        cfg.tcp.handshakeMs = 400;
        IqOut out(cfg);
        std::string err;
        CHECK(out.start(err));
        if (!out.running()) { return; }
        // 1. garbage instead of a handshake
        {
            Client g;
            CHECK(g.connect(out.tcpPort()));
            std::mt19937 rng(99);
            Bytes junk(9000);
            for (auto& x : junk) { x = static_cast<std::uint8_t>(rng() | 1u); }
            junk[0] = 'x';
            iqpeer::sendAll(g.s, junk, 500);
            CHECK(g.waitEof(3000));
        }
        // 2. a connection that says nothing is dropped after the handshake time
        {
            Client quiet;
            CHECK(quiet.connect(out.tcpPort()));
            const auto t0 = nettest::Clock::now();
            CHECK(quiet.waitEof(4000));
            CHECK(msSince(t0) >= 200.0);
        }
        // 3. (ZeroMQ) a "subscription" frame that declares a gigabyte is refused before anything is stored
        if (framing == IqFraming::Zmtp) {
            Sub liar;
            CHECK(liar.join(out.tcpPort(), false));
            CHECK(iqpeer::sendAll(liar.c.s, iqpeer::frameHeaderLong(0x00, 1ull << 30)));
            CHECK(liar.c.waitEof(3000));
        }
        CHECK(out.stats().tcp.droppedProtocol >= (framing == IqFraming::Zmtp ? 3u : 2u));
        // and a good peer is served after all that
        if (framing == IqFraming::Zmtp) {
            Sub good;
            CHECK(good.join(out.tcpPort()));
            CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
            const std::vector<float> iq = randomIq(100, 4);
            out.submit(iq.data(), 100);
            CHECK(good.waitPayload(200, 5000));
        } else {
            httplib::ws::WebSocketClient good("ws://127.0.0.1:" + std::to_string(out.tcpPort()) + "/");
            good.set_read_timeout(5, 0);
            CHECK(good.connect());
            CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
            const std::vector<float> iq = randomIq(100, 4);
            out.submit(iq.data(), 100);
            std::string msg;
            CHECK(good.read(msg) == httplib::ws::Binary);
            CHECK(msg.size() == 200);
            good.close();
        }
        out.stop();
    }
}

void testBlockedPeer() {
    std::printf("F: a subscriber that never reads\n");
    for (IqFraming framing : {IqFraming::Zmtp, IqFraming::WebSocket}) {
        IqOutConfig cfg = zmqConfig(IqFormat::F32, 4096);
        cfg.framing = framing;
        cfg.tcp.clientQueueBytes = 256 * 1024;
        cfg.tcp.ringBytes = 4 << 20;
        cfg.tcp.socketSendBuffer = 8 * 1024;
        cfg.tcp.stallMs = 0;   // never disconnected: this is the "messages are dropped and counted" half
        IqOut out(cfg);
        std::string err;
        CHECK(out.start(err));
        if (!out.running()) { return; }
        Sub s;
        Client w;
        if (framing == IqFraming::Zmtp) {
            CHECK(s.join(out.tcpPort()));
        } else {
            CHECK(w.connect(out.tcpPort()));
            const std::string req = "GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
            CHECK(iqpeer::sendAll(w.s, Bytes(req.begin(), req.end())));
        }
        CHECK(waitFor([&] { return out.stats().tcp.ready == 1; }, 3000));
        const std::vector<float> iq = randomIq(100000, 8);
        double slowest = 0.0;
        for (int i = 0; i < 100; ++i) {
            const auto t0 = nettest::Clock::now();
            out.submit(iq.data(), 100000);
            slowest = std::max(slowest, msSince(t0));
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        const IqStats st = out.stats();
        std::printf("   slowest submit of 100000 samples %.2f ms; client messages dropped %llu; ring samples dropped %llu\n", slowest,
                    static_cast<unsigned long long>(st.tcp.clientRecordsDropped), static_cast<unsigned long long>(st.samplesDropped));
        CHECK(slowest < 100.0);   // the producer never waits for the peer (a blocking send would take for ever)
        CHECK(st.tcp.clientRecordsDropped > 0);
        CHECK(st.tcp.droppedSlow == 0);   // the PUB rule: the message is dropped, the subscriber stays
        CHECK(st.samplesIn == st.samplesQueued + st.samplesDropped);
        const auto t1 = nettest::Clock::now();
        out.stop();
        const double stopMs = msSince(t1);
        std::printf("   stop() with the peer blocked: %.1f ms\n", stopMs);
        CHECK(stopMs < 1000.0);
    }
}

void testLoopbackOnly() {
    std::printf("G: every listening socket is on 127.0.0.1\n");
#if defined(_WIN32)
    const std::size_t before = iqpeer::tcpListeners().size();
    std::vector<std::unique_ptr<IqOut>> outs;
    for (IqFraming framing : {IqFraming::Raw, IqFraming::Zmtp, IqFraming::WebSocket}) {
        IqOutConfig cfg;   // the DEFAULTS, the framing and a free port apart
        cfg.framing = framing;
        cfg.tcp.port = 0;
        outs.push_back(std::make_unique<IqOut>(cfg));
        std::string err;
        CHECK(outs.back()->start(err));
    }
    const auto ls = iqpeer::tcpListeners();
    CHECK(ls.size() == before + 3);
    for (const auto& l : ls) { CHECK(l.address == 0x7F000001u); }
    for (auto& o : outs) { o->stop(); }
#else
    SKIP_LINUX("the listening-socket table is read with the Windows IP Helper call");
#endif
}

void testRefusals() {
    std::printf("H: refusals\n");
    for (IqFraming framing : {IqFraming::Zmtp, IqFraming::WebSocket}) {
        IqOutConfig cfg = zmqConfig(IqFormat::U8);
        cfg.framing = framing;
        cfg.udp = true;
        cfg.udpCfg.port = 40000;
        IqOut out(cfg);
        std::string err;
        CHECK(!out.start(err));
        CHECK(err.find("TCP") != std::string::npos);
    }
    {
        // 0.0.0.0 stays refused unless asked for, whatever the framing
        IqOutConfig cfg = zmqConfig(IqFormat::U8);
        cfg.tcp.bindAddress = "0.0.0.0";
        IqOut out(cfg);
        std::string err;
        CHECK(!out.start(err));
        CHECK(!err.empty());
    }
}

}  // namespace

int main() {
    testZmqBitExact();
    testZmqHeader();
    testWebSocket();
    testPeerComesAndGoes();
    testHostilePeers();
    testBlockedPeer();
    testLoopbackOnly();
    testRefusals();
    return testSummary("test_iq_net_out");
}
