// test_iq_net_source.cpp - I/Q IN OVER ZeroMQ (a SUB socket) AND WebSocket (a client), source/raw_iq_net_source.hpp's "zmq://" and "ws://" (lane E9).
//
//   A  the address grammar;
//   B  ZeroMQ: the exact samples (f32 and s16, short and long frames, a topic frame before the data) from a publisher hand-written from the spec;
//   C  the publisher absent at the start, then appearing; vanishing mid-stream and coming back; vanishing for good (declared lost, with a sentence);
//   D  bad input is dropped and COUNTED and the next good message is intact: a huge message, a frame declaring a terabyte, a message that is not
//      whole samples; a peer that is not ZeroMQ is named in the fault;
//   E  stop and close return within their bound with the peer blocked (it accepts and never speaks);
//   F  a source that connects out creates no listening socket;
//   G  the FXIQ header over ZeroMQ gives the rate and centre; a missing message shows as a gap;
//   H  WebSocket, with cpp-httplib's own server: exact samples, a text message and an oversize one dropped and counted, the server vanishing.
// Loopback sockets only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "httplib.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "iq_peer_support.hpp"
#include "net/zmtp.hpp"
#include "source/raw_iq_net_source.hpp"
#include "test_check.hpp"

using cascade::source::NetSampleSource;
using cascade::source::RawIqNetSource;
namespace rq = cascade::source::rawiq;
using iqpeer::Bytes;
using nettest::msSince;

namespace {

void put32(Bytes& v, std::uint32_t x) { for (int i = 0; i < 4; ++i) { v.push_back(static_cast<std::uint8_t>((x >> (8 * i)) & 0xFFu)); } }

std::vector<std::complex<float>> ramp(std::size_t n, float k = 1.0f) {
    std::vector<std::complex<float>> v;
    for (std::size_t i = 0; i < n; ++i) { v.emplace_back(0.5f * std::sin(0.01f * k * static_cast<float>(i + 1)), -0.25f * std::cos(0.02f * k * static_cast<float>(i + 1))); }
    return v;
}
Bytes f32bytes(const std::vector<std::complex<float>>& s) {
    Bytes b;
    for (const auto& v : s) {
        put32(b, std::bit_cast<std::uint32_t>(v.real()));
        put32(b, std::bit_cast<std::uint32_t>(v.imag()));
    }
    return b;
}
Bytes fxiq(int fmt, std::uint32_t rate, double centre, std::uint32_t seq) {
    Bytes h = {'F', 'X', 'I', 'Q', 1, 0, static_cast<std::uint8_t>(fmt), 0};
    put32(h, rate);
    const std::uint64_t b = std::bit_cast<std::uint64_t>(centre);
    put32(h, static_cast<std::uint32_t>(b & 0xFFFFFFFFu));
    put32(h, static_cast<std::uint32_t>(b >> 32));
    put32(h, seq);
    put32(h, 0);
    return h;
}

std::vector<std::complex<float>> drain(RawIqNetSource& s, std::size_t want, int ms) {
    std::vector<std::complex<float>> got;
    std::vector<std::complex<float>> buf(4096);
    const auto t0 = nettest::Clock::now();
    while (got.size() < want && msSince(t0) < ms) {
        const std::size_t n = s.read(buf.data(), std::min<std::size_t>(buf.size(), want - got.size()));
        got.insert(got.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        if (n == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
    return got;
}

template <class F>
bool waitFor(F f, int ms) {
    const auto t0 = nettest::Clock::now();
    while (msSince(t0) < ms) {
        if (f()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return f();
}

std::string zmqAt(std::uint16_t port, const std::string& query) { return "zmq://127.0.0.1:" + std::to_string(port) + "?" + query; }

void testGrammar() {
    std::printf("A: the address grammar\n");
    rq::Spec s;
    std::string e;
    CHECK(rq::parseSpec("zmq://127.0.0.1:5555?rate=240000", s, e));
    CHECK(!s.udp && s.framing == rq::Framing::Zmtp && s.host == "127.0.0.1" && s.port == 5555 && s.format == rq::Format::F32);
    CHECK(rq::parseSpec("ws://127.0.0.1:8080?rate=48000&fmt=s16", s, e));
    CHECK(s.framing == rq::Framing::WebSocket && s.path == "/" && s.port == 8080 && s.format == rq::Format::S16);
    CHECK(rq::parseSpec("ws://host.example:81/iq/stream?hdr=1", s, e));
    CHECK(s.framing == rq::Framing::WebSocket && s.host == "host.example" && s.path == "/iq/stream" && s.header);
    CHECK(rq::parseSpec("tcp://127.0.0.1:1?rate=48000", s, e) && s.framing == rq::Framing::Raw);
    for (const char* bad : {"zmq://127.0.0.1", "zmq://127.0.0.1:5555", "ws://:80?rate=48000", "ws://h:80/a b?rate=48000", "ws://h:80/\r\nX: 1?rate=48000", "tcp://h:5/path?rate=48000", "zmq://h:5/path?rate=48000", "http://h:5?rate=48000"}) {
        rq::Spec t;
        std::string err;
        CHECK(!rq::parseSpec(bad, t, err));
        CHECK(!err.empty());
    }
}

// The memory bound itself, which no stream through the source can show: a frame over the decoder's bound goes by WITHOUT BEING STORED.
void testDecoderNeverStoresTooMuch() {
    std::printf("A2: an oversize frame is not stored\n");
    namespace zmtp = cascade::net::zmtp;
    constexpr std::size_t kBound = 1000, kChunk = 4096, kHuge = 4u << 20;
    zmtp::Decoder d(kBound, 64u << 20);
    zmtp::Event e;
    const Bytes g = iqpeer::greeting();
    d.feed(g.data(), g.size());
    CHECK(d.next(e) && e.kind == zmtp::Event::Kind::Greeting);
    const Bytes head = iqpeer::frameHeaderLong(0x00, kHuge);
    d.feed(head.data(), head.size());
    CHECK(!d.next(e));
    const Bytes chunk(kChunk, 0x5A);
    std::size_t most = 0;
    bool skipped = false;
    for (std::size_t sent = 0; sent < kHuge; sent += kChunk) {
        d.feed(chunk.data(), chunk.size());
        most = std::max(most, d.buffered());
        while (d.next(e)) { skipped = skipped || e.kind == zmtp::Event::Kind::Skipped; }
    }
    std::printf("   most ever held while %zu octets went by: %zu\n", kHuge, most);
    CHECK(most <= kChunk);
    CHECK(skipped);
    CHECK(!d.failed());
    // and the stream goes on in step: the next small message arrives whole
    const Bytes small = iqpeer::frame(0x00, Bytes{1, 2, 3});
    d.feed(small.data(), small.size());
    CHECK(d.next(e) && e.kind == zmtp::Event::Kind::Message && (e.body == std::vector<std::uint8_t>{1, 2, 3}));
    // a frame over the hard limit is final
    const Bytes lie = iqpeer::frameHeaderLong(0x00, 1ull << 40);
    d.feed(lie.data(), lie.size());
    CHECK(!d.next(e) && d.failed());
}

void testZmqSamples() {
    std::printf("B: ZeroMQ, the exact samples\n");
    iqpeer::PubPeer pub;
    CHECK(pub.start());
    RawIqNetSource src;
    CHECK(src.open(zmqAt(pub.port(), "rate=240000&fmt=f32&freq=100.1e6")));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.sampleRateHz() == 240000.0 && src.centerFrequencyHz() == 100.1e6);
    CHECK(src.start());
    CHECK(pub.waitSubscribed(5000));
    // what FoxSDR sent the publisher: its greeting, READY as SUB, and the subscription to everything (00 01 01)
    const Bytes said = pub.received();
    CHECK(said.size() > 64 && said[0] == 0xFF && said[9] == 0x7F && said[10] == 3 && iqpeer::containsText(said, "READY") && iqpeer::containsText(said, "SUB"));
    const auto a = ramp(10), b = ramp(5000, 1.7f), c = ramp(31, 3.1f);
    pub.sendMessage(f32bytes(a));                               // a short frame
    pub.sendMessage(f32bytes(b));                               // a long one
    pub.send(iqpeer::frame(0x01, Bytes{'i', 'q'}));             // a topic frame (MORE) ...
    pub.send(iqpeer::frame(0x00, f32bytes(c)));                 // ... then the samples
    std::vector<std::complex<float>> want = a;
    want.insert(want.end(), b.begin(), b.end());
    want.insert(want.end(), c.begin(), c.end());
    const auto got = drain(src, want.size(), 5000);
    CHECK(got == want);
    CHECK(!src.faulted());
    CHECK(src.strayDatagrams() == 0);
    src.closeDevice();
    // s16: the decode of known words
    iqpeer::PubPeer pub2;
    CHECK(pub2.start());
    RawIqNetSource s16;
    CHECK(s16.open(zmqAt(pub2.port(), "rate=48000&fmt=s16")));
    CHECK(s16.start());
    CHECK(pub2.waitSubscribed(5000));
    pub2.sendMessage(Bytes{0xFF, 0x7F, 0x01, 0x80, 0x00, 0x00, 0x00, 0x40});
    const auto two = drain(s16, 2, 5000);
    CHECK(two.size() == 2);
    if (two.size() == 2) {
        CHECK(two[0] == std::complex<float>(1.0f, -1.0f));
        CHECK(two[1] == std::complex<float>(0.0f, 16384.0f / 32767.0f));
    }
}

void testZmqComesAndGoes() {
    std::printf("C: absent, appearing, vanishing\n");
    const std::uint16_t port = iqpeer::freePort();
    RawIqNetSource src;
    CHECK(src.open(zmqAt(port, "rate=48000&timeout=8000")));   // nobody there yet: that is not a failure
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(!src.faulted());
    auto pub = std::make_unique<iqpeer::PubPeer>();
    CHECK(pub->start(port));
    CHECK(pub->waitSubscribed(6000));
    const auto a = ramp(100);
    pub->sendMessage(f32bytes(a));
    CHECK(drain(src, a.size(), 5000) == a);
    // it vanishes in the middle of a message and comes back: no fault, nothing of the torn message
    Bytes torn = iqpeer::frame(0x00, f32bytes(ramp(1000, 5.0f)));
    torn.resize(torn.size() / 2);
    pub->send(torn);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    pub->dropConnection();
    CHECK(waitFor([&] { return pub->accepted() >= 2; }, 6000));
    CHECK(pub->waitSubscribed(6000));
    const auto b = ramp(100, 2.0f);
    pub->sendMessage(f32bytes(b));
    CHECK(drain(src, b.size(), 5000) == b);
    CHECK(!src.faulted());
    src.closeDevice();
    // vanishes for good: declared lost after the silence the address allows
    RawIqNetSource lost;
    iqpeer::PubPeer gone;
    CHECK(gone.start());
    CHECK(lost.open(zmqAt(gone.port(), "rate=48000&timeout=800")));
    CHECK(lost.start());
    CHECK(gone.waitSubscribed(5000));
    gone.sendMessage(f32bytes(a));
    CHECK(drain(lost, a.size(), 5000) == a);
    gone.stop();
    CHECK(waitFor([&] {
        std::complex<float> x[16];
        lost.read(x, 16);
        return lost.faulted();
    }, 5000));
    CHECK(std::strlen(lost.lastError()) > 0);
}

void testZmqBadInput() {
    std::printf("D: bad input is dropped and counted\n");
    iqpeer::PubPeer pub;
    CHECK(pub.start());
    RawIqNetSource src;
    CHECK(src.open(zmqAt(pub.port(), "rate=48000&timeout=10000")));
    if (!src.isOpen()) { return; }
    CHECK(src.start());
    CHECK(pub.waitSubscribed(5000));
    const auto good = ramp(64);
    // a message that is not whole samples (7 octets of an 8-octet sample)
    pub.sendMessage(Bytes(7, 0x11));
    pub.sendMessage(f32bytes(good));
    CHECK(drain(src, good.size(), 5000) == good);
    CHECK(src.strayDatagrams() == 1);
    // a huge message, really sent: beyond the bound it is skipped, not stored
    pub.sendMessage(Bytes(rq::kMaxMessageBytes + 8, 0x22));
    pub.sendMessage(f32bytes(good));
    CHECK(drain(src, good.size(), 15000) == good);
    CHECK(src.strayDatagrams() == 2);
    CHECK(!src.faulted());
    // a frame that declares a terabyte: the connection is given up at once and made again
    const int before = pub.accepted();
    pub.send(iqpeer::frameHeaderLong(0x00, 1ull << 40));
    CHECK(waitFor([&] { return pub.accepted() > before; }, 6000));
    CHECK(pub.waitSubscribed(6000));
    pub.sendMessage(f32bytes(good));
    CHECK(drain(src, good.size(), 5000) == good);
    CHECK(src.strayDatagrams() >= 3);
    src.closeDevice();
    // not ZeroMQ at all
    iqpeer::PubPeer raw;
    iqpeer::PubPeer::Options o;
    const std::string http = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
    o.speakRaw = Bytes(http.begin(), http.end());
    o.speakRaw.resize(128, ' ');
    CHECK(raw.start(0, o));
    RawIqNetSource wrong;
    CHECK(wrong.open(zmqAt(raw.port(), "rate=48000&timeout=1000")));
    CHECK(wrong.start());
    CHECK(waitFor([&] {
        std::complex<float> x[16];
        wrong.read(x, 16);
        return wrong.faulted();
    }, 6000));
    CHECK(std::string(wrong.lastError()).find("ZeroMQ") != std::string::npos);
}

void testStopWithBlockedPeer() {
    std::printf("E: stop with the peer blocked\n");
    for (const char* scheme : {"zmq", "ws"}) {
        iqpeer::PubPeer mute;
        iqpeer::PubPeer::Options o;
        o.mute = true;
        CHECK(mute.start(0, o));
        const auto abandoned = NetSampleSource::readersAbandoned();
        RawIqNetSource src;
        CHECK(src.open(std::string(scheme) + "://127.0.0.1:" + std::to_string(mute.port()) + "?rate=48000&timeout=60000"));
        if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); continue; }
        CHECK(src.start());
        CHECK(waitFor([&] { return mute.accepted() >= 1; }, 5000));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto t0 = nettest::Clock::now();
        src.stop();
        src.closeDevice();
        const double ms = msSince(t0);
        std::printf("   %s: stop and close with a silent peer: %.1f ms\n", scheme, ms);
        CHECK(ms < 1000.0);   // well inside the 2500 ms join bound: the transport was woken, not abandoned
        CHECK(NetSampleSource::readersAbandoned() == abandoned);
    }
}

void testNoListener() {
    std::printf("F: connecting out creates no listening socket\n");
#if defined(_WIN32)
    const std::uint16_t port = iqpeer::freePort();
    const std::size_t before = iqpeer::tcpListeners().size();
    RawIqNetSource a, b;
    CHECK(a.open(zmqAt(port, "rate=48000&timeout=60000")));
    CHECK(b.open("ws://127.0.0.1:" + std::to_string(port) + "?rate=48000&timeout=60000"));
    a.start();
    b.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(iqpeer::tcpListeners().size() == before);
#else
    SKIP_LINUX("the listening-socket table is read with the Windows IP Helper call");
#endif
}

void testZmqHeader() {
    std::printf("G: the FXIQ header over ZeroMQ\n");
    iqpeer::PubPeer pub;
    CHECK(pub.start());
    std::atomic<bool> done{false};
    const auto s = ramp(20);
    // The first header is waited for inside open(): the publisher speaks from another thread.
    std::thread speaker([&] {
        if (pub.waitSubscribed(5000)) {
            Bytes m = fxiq(3, 192000, 433.92e6, 10);
            const Bytes p = f32bytes(s);
            m.insert(m.end(), p.begin(), p.end());
            pub.sendMessage(m);
        }
        done = true;
    });
    RawIqNetSource src;
    const bool opened = src.open("zmq://127.0.0.1:" + std::to_string(pub.port()) + "?hdr=1&timeout=6000");
    speaker.join();
    CHECK(opened);
    if (!opened) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.sampleRateHz() == 192000.0 && src.centerFrequencyHz() == 433.92e6);
    CHECK(src.start());
    const auto before = src.droppedBuffers();
    Bytes m = fxiq(3, 192000, 433.92e6, 13);   // 11 and 12 are missing
    const Bytes p = f32bytes(s);
    m.insert(m.end(), p.begin(), p.end());
    pub.sendMessage(m);
    const auto got = drain(src, s.size(), 5000);
    CHECK(got.size() == s.size());
    CHECK(waitFor([&] { return src.droppedBuffers() == before + 2; }, 3000));
}

void testWebSocketIn() {
    std::printf("H: WebSocket in, with cpp-httplib's own server\n");
    struct Script {
        std::mutex m;
        std::condition_variable cv;
        std::deque<std::pair<bool, std::string>> q;   // binary?, payload
        bool quit = false;
    } sc;
    httplib::Server srv;
    std::atomic<int> connections{0};
    std::string seenPath;
    srv.WebSocket("/iq", [&](const httplib::Request& req, httplib::ws::WebSocket& ws) {
        {
            std::lock_guard<std::mutex> lk(sc.m);
            seenPath = req.path;
        }
        connections.fetch_add(1);
        for (;;) {
            std::unique_lock<std::mutex> lk(sc.m);
            sc.cv.wait_for(lk, std::chrono::milliseconds(50), [&] { return sc.quit || !sc.q.empty(); });
            if (sc.quit) { break; }
            if (sc.q.empty()) { continue; }
            auto item = std::move(sc.q.front());
            sc.q.pop_front();
            lk.unlock();
            const bool ok = item.first ? ws.send(item.second.data(), item.second.size()) : ws.send(item.second);
            if (!ok) { break; }
        }
    });
    const int port = srv.bind_to_any_port("127.0.0.1");
    CHECK(port > 0);
    std::thread th([&] { srv.listen_after_bind(); });
    auto push = [&](bool binary, const std::string& d) {
        {
            std::lock_guard<std::mutex> lk(sc.m);
            sc.q.emplace_back(binary, d);
        }
        sc.cv.notify_all();
    };
    {
        RawIqNetSource src;
        CHECK(src.open("ws://127.0.0.1:" + std::to_string(port) + "/iq?rate=96000&fmt=f32&timeout=10000"));
        if (src.isOpen()) {
            CHECK(src.start());
            CHECK(waitFor([&] { return connections.load() >= 1; }, 5000));
            const auto a = ramp(8), b = ramp(20000, 1.3f);
            const Bytes ab = f32bytes(a), bb = f32bytes(b);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            push(true, std::string(ab.begin(), ab.end()));
            push(false, "hello, I am a text message");
            push(true, std::string(rq::kMaxMessageBytes + 16, 'x'));   // beyond the bound
            push(true, std::string(bb.begin(), bb.end()));
            std::vector<std::complex<float>> want = a;
            want.insert(want.end(), b.begin(), b.end());
            const auto got = drain(src, want.size(), 20000);
            CHECK(got == want);
            CHECK(src.strayDatagrams() == 2);   // the text one and the huge one
            CHECK(!src.faulted());
            const auto t0 = nettest::Clock::now();
            src.closeDevice();
            CHECK(msSince(t0) < 1000.0);
        } else {
            std::printf("   %s\n", src.lastError());
        }
        CHECK(seenPath == "/iq");
    }
    {
        std::lock_guard<std::mutex> lk(sc.m);
        sc.quit = true;
    }
    sc.cv.notify_all();
    srv.stop();
    th.join();
}

}  // namespace

int main() {
    testGrammar();
    testDecoderNeverStoresTooMuch();
    testZmqSamples();
    testZmqComesAndGoes();
    testZmqBadInput();
    testStopWithBlockedPeer();
    testNoListener();
    testZmqHeader();
    testWebSocketIn();
    return testSummary("test_iq_net_source");
}
