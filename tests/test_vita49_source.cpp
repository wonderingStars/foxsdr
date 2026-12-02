// test_vita49_source.cpp - VITA 49 (VRT) I/Q OVER UDP AS A SOURCE (lane E9): source/vita49.hpp and source/raw_iq_net_source.hpp's "vita49://".
//
// THE PACKETS ARE GENERATED HERE, from the layout as source/vita49.hpp cites it. No device and no second implementation was available, so what
// these tests prove is that FoxSDR reads that layout and is safe against anything else; not that a particular receiver sends it.
//
//   A  the address grammar;
//   B  the packet parser: every optional field in every combination, the context fields in order, values worked out by hand; truncated,
//      oversize and 200,000 random buffers (never past the end);
//   C  signal data packets become the exact samples (16-bit and float, either byte order, with a stream identifier, class, time stamps, trailer);
//   D  a lost packet is counted from the 4-bit counter, a repeat and another stream are dropped, garbage is dropped and counted, never fatal;
//   E  with no rate typed, the rate and centre come from the context packet, a later change of rate ends the stream with a sentence, and with
//      no context packet the open fails with a sentence;
//   F  real datagrams on 127.0.0.1 from a second sender; silence declares the radio lost; closing is quick;
//   G  with no sid= typed and two streams on the port, the stream of the context packet the rate came from is the one played, not the first data heard.
// Loopback sockets only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "net_test_support.hpp"
#include "source/raw_iq_net_source.hpp"
#include "source/vita49.hpp"
#include "test_check.hpp"

using cascade::source::RawIqNetSource;
using cascade::source::UdpTransport;
using cascade::source::iiod::Transport;
namespace rq = cascade::source::rawiq;
namespace vr = cascade::source::vita49;
using nettest::msSince;
using Bytes = std::vector<unsigned char>;

namespace {

void be32(Bytes& b, std::uint32_t v) { for (int i = 3; i >= 0; --i) { b.push_back(static_cast<unsigned char>(v >> (8 * i))); } }
void be64(Bytes& b, std::uint64_t v) {
    be32(b, static_cast<std::uint32_t>(v >> 32));
    be32(b, static_cast<std::uint32_t>(v));
}
// Hz as the context fields carry it: 64 bits with 20 of them after the point.
std::uint64_t hz(double v) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::llround(v * 1048576.0))); }

struct Opt {
    unsigned type = 1;          // 0 data without stream identifier, 1 data with, 4 context
    bool cls = false;
    bool trailer = false;
    unsigned tsi = 0, tsf = 0;
    unsigned count = 0;
    std::uint32_t sid = 0x1234;
};
Bytes packet(const Opt& o, const Bytes& body) {
    Bytes rest;
    if (o.type != 0 && o.type != 2) { be32(rest, o.sid); }
    if (o.cls) { be32(rest, 0x00FFFFFA); be32(rest, 0x00010002); }
    if (o.tsi != 0) { be32(rest, 0x65000000); }
    if (o.tsf != 0) { be64(rest, 123456789012ull); }
    rest.insert(rest.end(), body.begin(), body.end());
    if (o.trailer) { be32(rest, 0xDEADBEEF); }
    const std::uint32_t words = static_cast<std::uint32_t>(1 + rest.size() / 4);
    std::uint32_t h = (o.type << 28) | (words & 0xFFFFu);
    if (o.cls) { h |= 1u << 27; }
    if (o.trailer) { h |= 1u << 26; }
    h |= (o.tsi & 3u) << 22;
    h |= (o.tsf & 3u) << 20;
    h |= (o.count & 15u) << 16;
    Bytes p;
    be32(p, h);
    p.insert(p.end(), rest.begin(), rest.end());
    return p;
}
// 16-bit pairs, I first, each big-endian unless `little`.
Bytes s16body(const std::vector<std::pair<int, int>>& s, bool little = false) {
    Bytes b;
    for (const auto& v : s) {
        for (const int x : {v.first, v.second}) {
            const auto u = static_cast<std::uint16_t>(static_cast<std::int16_t>(x));
            const unsigned char hi = static_cast<unsigned char>(u >> 8), lo = static_cast<unsigned char>(u & 0xFF);
            b.push_back(little ? lo : hi);
            b.push_back(little ? hi : lo);
        }
    }
    return b;
}
Bytes f32body(const std::vector<std::complex<float>>& s) {
    Bytes b;
    for (const auto& v : s) {
        be32(b, std::bit_cast<std::uint32_t>(v.real()));
        be32(b, std::bit_cast<std::uint32_t>(v.imag()));
    }
    return b;
}
// A context body: the indicator word, then the fields given (bit -> words), highest bit first.
Bytes contextBody(std::uint32_t cif0, const std::vector<std::uint32_t>& afterIndicators) {
    Bytes b;
    be32(b, cif0);
    for (const std::uint32_t w : afterIndicators) { be32(b, w); }
    return b;
}
Bytes rateAndFreqContext(double rate, double rf, unsigned sidCount = 0) {
    const std::uint32_t cif0 = (1u << 29) | (1u << 27) | (1u << 23) | (1u << 21);   // bandwidth, RF reference, gain, sample rate
    std::vector<std::uint32_t> w;
    auto q = [&w](std::uint64_t v) { w.push_back(static_cast<std::uint32_t>(v >> 32)); w.push_back(static_cast<std::uint32_t>(v)); };
    q(hz(rate * 0.8));
    q(hz(rf));
    w.push_back(0x00000100);
    q(hz(rate));
    Opt o;
    o.type = 4;
    o.tsi = 1;
    o.tsf = 2;
    o.count = sidCount;
    return packet(o, contextBody(cif0, w));
}

// A scripted datagram socket: one queued item is one datagram.
class Datagrams final : public Transport {
public:
    void push(Bytes c) {
        std::lock_guard<std::mutex> lk(m_);
        q_.push_back(std::move(c));
    }
    bool sendAll(const void*, std::size_t) override { return false; }
    bool recvAll(void*, std::size_t) override { return false; }
    bool recvSome(void* data, std::size_t max, std::size_t& got) override {
        got = 0;
        {
            std::lock_guard<std::mutex> lk(m_);
            if (!q_.empty() && !shut_) {
                const Bytes f = std::move(q_.front());
                q_.pop_front();
                got = std::min(max, f.size());
                std::memcpy(data, f.data(), got);
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        err_ = shut_ ? "the connection is closed" : "receive timed out";
        return false;
    }
    void shutdown() override { shut_ = true; }
    void close() override { shut_ = true; }
    const char* lastError() const override { return err_.c_str(); }

private:
    std::mutex m_;
    std::deque<Bytes> q_;
    std::atomic<bool> shut_{false};
    std::string err_;
};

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
std::complex<float> w16(int i, int q) { return {static_cast<float>(i) / 32767.0f, static_cast<float>(q) / 32767.0f}; }

void testGrammar() {
    std::printf("A: the address grammar\n");
    rq::Spec s;
    std::string e;
    CHECK(rq::parseSpec("vita49://127.0.0.1:4991?rate=1000000", s, e));
    CHECK(s.framing == rq::Framing::Vita49 && s.udp && s.format == rq::Format::S16 && !s.littleEndian && !s.haveStreamId && s.rateHz == 1000000.0);
    CHECK(rq::parseSpec("vita49://127.0.0.1:4991", s, e) && s.rateHz == 0.0);   // the rate may come from the context packets
    CHECK(rq::parseSpec("vita49://127.0.0.1:4991?fmt=f32&endian=le&sid=0x1A2B&freq=100e6&timeout=900", s, e));
    CHECK(s.format == rq::Format::F32 && s.littleEndian && s.haveStreamId && s.streamId == 0x1A2Bu && s.centreHz == 100e6 && s.timeoutMs == 900);
    CHECK(rq::parseSpec("vita49://127.0.0.1:4991?sid=4294967295", s, e) && s.streamId == 0xFFFFFFFFu);
    for (const char* bad : {"vita49://127.0.0.1:4991?fmt=u8", "vita49://127.0.0.1:4991?hdr=1", "vita49://127.0.0.1:4991?sid=4294967296", "vita49://127.0.0.1:4991?sid=-1",
                            "vita49://127.0.0.1:4991?sid=abc", "vita49://127.0.0.1:4991?sid=", "vita49://127.0.0.1:4991?endian=middle", "udp://127.0.0.1:4991?rate=48000&sid=1",
                            "tcp://127.0.0.1:4991?rate=48000&endian=le", "vita49://127.0.0.1:4991?rate=999"}) {
        rq::Spec t;
        std::string err;
        CHECK(!rq::parseSpec(bad, t, err));
        CHECK(!err.empty());
    }
}

void testParser() {
    std::printf("B: the packet parser\n");
    // every optional prologue field, in every combination: the payload is found where it is
    const Bytes body = s16body({{1, 2}, {3, 4}, {5, 6}});
    for (unsigned type : {0u, 1u}) {
        for (int mask = 0; mask < 16; ++mask) {
            Opt o;
            o.type = type;
            o.cls = (mask & 1) != 0;
            o.trailer = (mask & 2) != 0;
            o.tsi = (mask & 4) != 0 ? 3 : 0;
            o.tsf = (mask & 8) != 0 ? 1 : 0;
            o.count = static_cast<unsigned>(mask);
            const Bytes p = packet(o, body);
            vr::Packet k;
            CHECK(vr::parsePacket(p.data(), p.size(), k));
            CHECK(k.kind == vr::Kind::SignalData && k.count == (static_cast<unsigned>(mask) & 15u));
            CHECK(k.hasStreamId == (type == 1) && (!k.hasStreamId || k.streamId == 0x1234u));
            CHECK(k.payloadBytes == body.size() && k.payloadOffset + k.payloadBytes <= p.size());
            CHECK(std::memcmp(p.data() + k.payloadOffset, body.data(), body.size()) == 0);
        }
    }
    {   // context: sample rate and RF reference frequency are found behind the fields in front of them
        const Bytes p = rateAndFreqContext(1920000.0, 100123456.5);
        vr::Packet k;
        CHECK(vr::parsePacket(p.data(), p.size(), k));
        CHECK(k.kind == vr::Kind::Context && k.hasSampleRate && k.sampleRateHz == 1920000.0 && k.hasRfHz && k.rfHz == 100123456.5);
    }
    {   // every field in front of the sample rate, each of its own length
        std::uint32_t cif0 = 0x80000000u;   // the change flag has no words
        std::vector<std::uint32_t> w;
        const int sizes[][2] = {{30, 1}, {29, 2}, {28, 2}, {27, 2}, {26, 2}, {25, 2}, {24, 1}, {23, 1}, {22, 1}, {21, 2}};
        for (const auto& f : sizes) {
            cif0 |= 1u << f[0];
            if (f[0] == 27) { const std::uint64_t v = hz(433920000.0); w.push_back(static_cast<std::uint32_t>(v >> 32)); w.push_back(static_cast<std::uint32_t>(v)); continue; }
            if (f[0] == 21) { const std::uint64_t v = hz(250000.0); w.push_back(static_cast<std::uint32_t>(v >> 32)); w.push_back(static_cast<std::uint32_t>(v)); continue; }
            for (int i = 0; i < f[1]; ++i) { w.push_back(0x7F7F7F7F); }
        }
        // three more indicator words (CIF1, CIF2, CIF3) stand between the first indicator word and the fields
        cif0 |= (1u << 1) | (1u << 2) | (1u << 3);
        std::vector<std::uint32_t> all = {0, 0, 0};
        all.insert(all.end(), w.begin(), w.end());
        Opt o;
        o.type = 4;
        const Bytes p = packet(o, contextBody(cif0, all));
        vr::Packet k;
        CHECK(vr::parsePacket(p.data(), p.size(), k));
        CHECK(k.hasSampleRate && k.sampleRateHz == 250000.0 && k.hasRfHz && k.rfHz == 433920000.0);
        // field attributes (CIF7) change the length of every field: then nothing is read from it
        const Bytes p7 = packet(o, contextBody(cif0 | (1u << 7), all));
        CHECK(vr::parsePacket(p7.data(), p7.size(), k) && !k.hasSampleRate && !k.hasRfHz);
    }
    {   // an absurd rate or frequency is not believed
        for (double bad : {0.0, 10.0, 2.0e9, -48000.0}) {
            const Bytes p = rateAndFreqContext(bad, 1.0e6);
            vr::Packet k;
            CHECK(vr::parsePacket(p.data(), p.size(), k) && !k.hasSampleRate);
        }
    }
    {   // not packets: short, not whole words, a size word that disagrees with what arrived, fields that do not fit
        const Bytes good = packet(Opt{}, body);
        vr::Packet k;
        CHECK(!vr::parsePacket(good.data(), 0, k));
        CHECK(!vr::parsePacket(good.data(), 3, k));
        CHECK(!vr::parsePacket(good.data(), good.size() - 1, k));
        CHECK(!vr::parsePacket(good.data(), good.size() - 4, k));
        Bytes longer = good;
        be32(longer, 0);
        CHECK(!vr::parsePacket(longer.data(), longer.size(), k));
        Bytes claims = good;
        claims[2] = 0xFF;
        claims[3] = 0xFF;
        CHECK(!vr::parsePacket(claims.data(), claims.size(), k));
        Bytes bare = {0x18, 0xF0, 0x00, 0x01};   // data with stream identifier, class and both time stamps, in one word
        CHECK(!vr::parsePacket(bare.data(), bare.size(), k));
        const Bytes cutContext = packet(Opt{4}, contextBody(1u << 21, {0}));   // a sample rate with one of its two words
        CHECK(vr::parsePacket(cutContext.data(), cutContext.size(), k) == false);
    }
    // 200,000 buffers of noise, each in its own exact-size allocation: never a read past the end, and whatever is accepted stays inside
    std::mt19937 rng(49);
    int accepted = 0;
    for (int i = 0; i < 200000; ++i) {
        const std::size_t n = rng() % 80;
        std::unique_ptr<unsigned char[]> p(new unsigned char[n == 0 ? 1 : n]);
        for (std::size_t j = 0; j < n; ++j) { p[j] = static_cast<unsigned char>(rng()); }
        if (n >= 4 && (i % 2) == 0) {
            p[2] = 0;
            p[3] = static_cast<unsigned char>(n / 4);   // half of them with a truthful size, so the fields are walked
        }
        vr::Packet k;
        if (vr::parsePacket(p.get(), n, k)) {
            ++accepted;
            CHECK(k.kind != vr::Kind::SignalData || k.payloadOffset + k.payloadBytes <= n);
        }
    }
    std::printf("   %d of 200000 noise buffers parsed as a packet\n", accepted);
}

void testSamples() {
    std::printf("C: signal data packets become the exact samples\n");
    auto link = std::make_shared<Datagrams>();
    RawIqNetSource src;
    CHECK(src.openWithTransportForTest("vita49://127.0.0.1:4991?rate=1000000", link));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    Opt o;
    o.cls = true;
    o.trailer = true;
    o.tsi = 1;
    o.tsf = 2;
    link->push(packet(o, s16body({{32767, -32767}, {1, 0}})));
    o.count = 1;
    link->push(rateAndFreqContext(1000000.0, 5.0e6));   // a context packet in between is not samples
    link->push(packet(o, s16body({{0, 16384}})));
    const auto got = drain(src, 3, 4000);
    CHECK((got == std::vector<std::complex<float>>{w16(32767, -32767), w16(1, 0), w16(0, 16384)}));
    CHECK(src.sampleRateHz() == 1000000.0);
    CHECK(src.droppedBuffers() == 0 && src.strayDatagrams() == 0);
    src.closeDevice();
    // little-endian 16-bit, and big-endian float, both asked for
    auto le = std::make_shared<Datagrams>();
    RawIqNetSource sle;
    CHECK(sle.openWithTransportForTest("vita49://127.0.0.1:4991?rate=48000&endian=le", le));
    CHECK(sle.start());
    le->push(packet(Opt{}, s16body({{258, -2}}, true)));
    CHECK((drain(sle, 1, 4000) == std::vector<std::complex<float>>{w16(258, -2)}));
    auto fl = std::make_shared<Datagrams>();
    RawIqNetSource sf;
    CHECK(sf.openWithTransportForTest("vita49://127.0.0.1:4991?rate=48000&fmt=f32", fl));
    CHECK(sf.start());
    const std::vector<std::complex<float>> v = {{0.25f, -0.5f}, {1.5f, 0.125f}};
    Opt n;
    n.type = 0;   // no stream identifier
    fl->push(packet(n, f32body(v)));
    CHECK(drain(sf, 2, 4000) == v);
}

void testLossAndGarbage() {
    std::printf("D: losses counted, repeats, other streams and garbage dropped\n");
    auto link = std::make_shared<Datagrams>();
    RawIqNetSource src;
    CHECK(src.openWithTransportForTest("vita49://127.0.0.1:4991?rate=1000000&timeout=60000", link));
    CHECK(src.start());
    auto send = [&](unsigned count, int v, std::uint32_t sid = 0x1234) {
        Opt o;
        o.count = count;
        o.sid = sid;
        link->push(packet(o, s16body({{v, v}})));
    };
    send(14, 1);
    send(15, 2);
    send(2, 3);                    // 0 and 1 are missing (the counter wraps at 16)
    send(2, 100);                  // a repeat
    send(3, 101, 0x9999);          // another stream on the same port
    link->push(Bytes(37, 0xAB));   // garbage
    link->push(Bytes{});           // an empty datagram
    Opt odd;
    odd.count = 3;
    Bytes half = s16body({{7, 7}});
    send(3, 4);
    const auto got = drain(src, 4, 4000);
    CHECK((got == std::vector<std::complex<float>>{w16(1, 1), w16(2, 2), w16(3, 3), w16(4, 4)}));
    CHECK(src.droppedBuffers() == 2);
    CHECK(waitFor([&] { return src.strayDatagrams() == 3; }, 3000));   // the repeat, the other stream, the garbage (an empty datagram is nothing)
    CHECK(!src.faulted());
    // a float stream's packet with an odd number of words holds no whole number of samples
    auto fl = std::make_shared<Datagrams>();
    RawIqNetSource sf;
    CHECK(sf.openWithTransportForTest("vita49://127.0.0.1:4991?rate=48000&fmt=f32&timeout=60000", fl));
    CHECK(sf.start());
    fl->push(packet(Opt{}, Bytes(12, 0)));
    Opt next;
    next.count = 1;
    fl->push(packet(next, f32body({{0.5f, 0.5f}})));
    CHECK((drain(sf, 1, 4000) == std::vector<std::complex<float>>{{0.5f, 0.5f}}));
    CHECK(sf.strayDatagrams() == 1);
    // a typed stream identifier chooses the stream, whichever arrives first
    auto two = std::make_shared<Datagrams>();
    RawIqNetSource pick;
    CHECK(pick.openWithTransportForTest("vita49://127.0.0.1:4991?rate=48000&sid=0x9999&timeout=60000", two));
    CHECK(pick.start());
    Opt a;
    two->push(packet(a, s16body({{1, 1}})));
    Opt b;
    b.sid = 0x9999;
    two->push(packet(b, s16body({{2, 2}})));
    CHECK((drain(pick, 1, 4000) == std::vector<std::complex<float>>{w16(2, 2)}));
}

void testContext() {
    std::printf("E: the rate from the context packet\n");
    {
        auto link = std::make_shared<Datagrams>();
        link->push(packet(Opt{}, s16body({{9, 9}})));   // samples before any context: not used
        link->push(rateAndFreqContext(1920000.0, 100123456.5));
        RawIqNetSource src;
        CHECK(src.openWithTransportForTest("vita49://127.0.0.1:4991?timeout=3000", link));
        if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
        CHECK(src.sampleRateHz() == 1920000.0 && src.centerFrequencyHz() == 100123456.5);
        CHECK(src.start());
        Opt o;
        o.count = 5;
        link->push(packet(o, s16body({{1, 1}})));
        CHECK((drain(src, 1, 4000) == std::vector<std::complex<float>>{w16(1, 1)}));
        link->push(rateAndFreqContext(1920000.0, 100123456.5, 1));   // the same again: nothing happens
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(!src.faulted());
        link->push(rateAndFreqContext(960000.0, 100123456.5, 2));
        CHECK(waitFor([&] {
            std::complex<float> x[8];
            src.read(x, 8);
            return src.faulted();
        }, 3000));
        CHECK(std::string(src.lastError()).find("sample rate") != std::string::npos);
    }
    {
        auto link = std::make_shared<Datagrams>();
        link->push(packet(Opt{}, s16body({{9, 9}})));
        RawIqNetSource src;
        CHECK(!src.openWithTransportForTest("vita49://127.0.0.1:4991?timeout=500", link));
        CHECK(std::string(src.lastError()).find("context") != std::string::npos);
        CHECK(!src.isOpen());
    }
    {   // a typed rate is the rate: the sender's context packet does not change it
        auto link = std::make_shared<Datagrams>();
        RawIqNetSource src;
        CHECK(src.openWithTransportForTest("vita49://127.0.0.1:4991?rate=48000&freq=7000000&timeout=60000", link));
        CHECK(src.start());
        link->push(rateAndFreqContext(960000.0, 1.0e6));
        link->push(packet(Opt{}, s16body({{1, 1}})));
        CHECK(drain(src, 1, 4000).size() == 1);
        CHECK(!src.faulted() && src.sampleRateHz() == 48000.0 && src.centerFrequencyHz() == 7000000.0);
    }
}

void testTwoStreamsNoSid() {
    std::printf("G: no sid= typed, two streams on one port: the stream of the context packet is the one played (drivers finding 7 of the 0.99.118 review)\n");
    auto link = std::make_shared<Datagrams>();
    link->push(rateAndFreqContext(1920000.0, 100123456.5));   // stream 0x1234's context: the rate the source opens at
    RawIqNetSource src;
    CHECK(src.openWithTransportForTest("vita49://127.0.0.1:4991?timeout=3000", link));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    // stream 0x9999's data arrives FIRST: it must not be taken as the stream just because it was heard first
    Opt other;
    other.sid = 0x9999;
    other.count = 0;
    link->push(packet(other, s16body({{7, 7}})));
    Opt mine;
    mine.sid = 0x1234;
    mine.count = 0;
    link->push(packet(mine, s16body({{1, 1}})));
    CHECK((drain(src, 1, 4000) == std::vector<std::complex<float>>{w16(1, 1)}));
    CHECK(waitFor([&] { return src.strayDatagrams() >= 1; }, 3000));   // the other stream's packet was dropped and counted
    CHECK(!src.faulted());
}

void testRealSockets() {
    std::printf("F: real datagrams on 127.0.0.1\n");
    std::uint16_t port = 0;
    {
        std::string err;
        auto probe = UdpTransport::bindLocal("127.0.0.1", 0, std::chrono::milliseconds(100), err);
        CHECK(probe != nullptr);
        if (!probe) { return; }
        port = probe->localPort();
    }
    RawIqNetSource src;
    CHECK(src.open("vita49://127.0.0.1:" + std::to_string(port) + "?rate=240000&timeout=800"));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    std::string err;
    auto sender = UdpTransport::bindLocal("127.0.0.1", 0, std::chrono::milliseconds(100), err);
    CHECK(sender != nullptr && sender->connectTo("127.0.0.1", port));
    std::vector<std::complex<float>> want;
    for (unsigned i = 0; i < 40; ++i) {
        std::vector<std::pair<int, int>> s;
        for (int j = 0; j < 256; ++j) {
            const int v = static_cast<int>(i) * 256 + j - 5000;
            s.emplace_back(v, -v);
            want.push_back(w16(v, -v));
        }
        Opt o;
        o.count = i & 15u;
        const Bytes p = packet(o, s16body(s));
        CHECK(sender->sendAll(p.data(), p.size()));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const auto got = drain(src, want.size(), 5000);
    if (got != want) {
        std::size_t i = 0;
        while (i < got.size() && i < want.size() && got[i] == want[i]) { ++i; }
        std::printf("   got %zu of %zu samples, first difference at %zu; lost %llu, dropped %llu, faulted %d (%s)\n", got.size(), want.size(), i,
                    static_cast<unsigned long long>(src.droppedBuffers()), static_cast<unsigned long long>(src.strayDatagrams()), src.faulted() ? 1 : 0, src.lastError());
    }
    CHECK(got == want);
    CHECK(src.droppedBuffers() == 0);
    CHECK(waitFor([&] {
        std::complex<float> x[16];
        src.read(x, 16);
        return src.faulted();
    }, 5000));
    const auto t0 = nettest::Clock::now();
    src.closeDevice();
    CHECK(msSince(t0) < 1000.0);
}

}  // namespace

int main() {
    testGrammar();
    testParser();
    testSamples();
    testLossAndGarbage();
    testContext();
    testTwoStreamsNoSid();
    testRealSockets();
    return testSummary("test_vita49_source");
}
