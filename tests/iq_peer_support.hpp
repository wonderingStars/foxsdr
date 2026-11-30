// iq_peer_support.hpp - the stand-in peers of the ZeroMQ and WebSocket I/Q tests (lane E9), and the "who listens where" check.
//
// INDEPENDENT ON PURPOSE. The ZeroMQ bytes here are written out by hand from the ZMTP 3.0 specification (https://rfc.zeromq.org/spec/23/):
// nothing of net/zmtp.* is used, so a mistake in FoxSDR's own codec cannot hide behind the same mistake in the test. (The WebSocket peers are
// cpp-httplib's own client and server, a second implementation of RFC 6455.) Everything talks to 127.0.0.1.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "net_test_support.hpp"

#if defined(_WIN32)
#include <winsock2.h>
#include <iphlpapi.h>
#pragma comment(lib, "iphlpapi.lib")
#endif

namespace iqpeer {

namespace sock = cascade::net::sock;
using Bytes = std::vector<std::uint8_t>;
using nettest::Clock;
using nettest::msSince;

// The 64 octets: FF, eight zeros, 7F, version 3.0, "NULL" padded to 20, as-server 0, 31 zeros.
inline Bytes greeting() {
    Bytes g(64, 0);
    g[0] = 0xFF;
    g[9] = 0x7F;
    g[10] = 3;
    g[11] = 0;
    std::memcpy(g.data() + 12, "NULL", 4);
    return g;
}

// One frame: flags (bit 0 MORE, bit 1 LONG, bit 2 COMMAND), the size in 1 octet or 8 (network order), the body.
inline Bytes frame(std::uint8_t flags, const Bytes& body, bool forceLong = false) {
    Bytes f;
    const std::uint64_t n = body.size();
    if (n > 255 || forceLong) {
        f.push_back(static_cast<std::uint8_t>(flags | 0x02));
        for (int i = 7; i >= 0; --i) { f.push_back(static_cast<std::uint8_t>(n >> (8 * i))); }
    } else {
        f.push_back(flags);
        f.push_back(static_cast<std::uint8_t>(n));
    }
    f.insert(f.end(), body.begin(), body.end());
    return f;
}

// A frame header only, declaring `n` octets (for a peer that lies about, or really sends, a huge frame).
inline Bytes frameHeaderLong(std::uint8_t flags, std::uint64_t n) {
    Bytes f;
    f.push_back(static_cast<std::uint8_t>(flags | 0x02));
    for (int i = 7; i >= 0; --i) { f.push_back(static_cast<std::uint8_t>(n >> (8 * i))); }
    return f;
}

// The READY command with one property, Socket-Type.
inline Bytes ready(const std::string& socketType) {
    Bytes b;
    b.push_back(5);
    for (char c : std::string("READY")) { b.push_back(static_cast<std::uint8_t>(c)); }
    const std::string name = "Socket-Type";
    b.push_back(static_cast<std::uint8_t>(name.size()));
    b.insert(b.end(), name.begin(), name.end());
    b.push_back(0);
    b.push_back(0);
    b.push_back(0);
    b.push_back(static_cast<std::uint8_t>(socketType.size()));
    b.insert(b.end(), socketType.begin(), socketType.end());
    return frame(0x04, b);
}

// Splits a byte stream (after the greeting) into frames; `used` is how far whole frames reach.
struct Frame {
    std::uint8_t flags = 0;
    Bytes body;
};
inline std::vector<Frame> frames(const Bytes& s, std::size_t from, std::size_t* used = nullptr) {
    std::vector<Frame> out;
    std::size_t p = from;
    while (p + 2 <= s.size()) {
        const std::uint8_t fl = s[p];
        std::uint64_t n = 0;
        std::size_t h = 2;
        if ((fl & 0x02) != 0) {
            if (p + 9 > s.size()) { break; }
            for (int i = 0; i < 8; ++i) { n = (n << 8) | s[p + 1 + static_cast<std::size_t>(i)]; }
            h = 9;
        } else {
            n = s[p + 1];
        }
        if (n > s.size() - p - h) { break; }
        Frame f;
        f.flags = fl;
        f.body.assign(s.begin() + static_cast<std::ptrdiff_t>(p + h), s.begin() + static_cast<std::ptrdiff_t>(p + h + n));
        out.push_back(std::move(f));
        p += h + static_cast<std::size_t>(n);
    }
    if (used != nullptr) { *used = p; }
    return out;
}

inline bool containsText(const Bytes& b, const std::string& t) { return std::search(b.begin(), b.end(), t.begin(), t.end()) != b.end(); }

inline bool sendAll(sock::Handle s, const Bytes& b, int ms = 5000) {
    std::size_t off = 0;
    const auto t0 = Clock::now();
    while (off < b.size() && msSince(t0) < ms) {
        const long r = sock::sendSome(s, b.data() + off, b.size() - off);
        if (r > 0) {
            off += static_cast<std::size_t>(r);
        } else if (r < 0 && sock::wouldBlock()) {
            sock::PollItem it;
            it.s = s;
            it.want = sock::kWritable;
            sock::pollMany(&it, 1, 5);
        } else {
            return false;
        }
    }
    return off == b.size();
}

// A port nothing listens on right now (bound, read, released).
inline std::uint16_t freePort() {
    std::string err;
    std::uint32_t ip = 0;
    sock::parseIpv4("127.0.0.1", ip);
    const sock::Handle h = sock::listenTcp(ip, 0, 1, err);
    const std::uint16_t p = sock::boundPort(h);
    sock::closeHandle(h);
    return p;
}

// A ZeroMQ PUBLISHER stand-in, one connection at a time: it exchanges the greeting and READY, records what the subscriber sends, and sends what
// the test queues. `mute` makes it accept and say nothing at all (a blocked peer); `speakRaw` replaces the greeting with those bytes.
class PubPeer {
public:
    struct Options {
        bool mute = false;
        Bytes speakRaw;
    };
    bool start(std::uint16_t port = 0) { return start(port, Options()); }
    bool start(std::uint16_t port, Options o) {
        opt_ = std::move(o);
        std::string err;
        std::uint32_t ip = 0;
        sock::parseIpv4("127.0.0.1", ip);
        listener_ = sock::listenTcp(ip, port, 4, err);
        if (listener_ == sock::kInvalid) { return false; }
        port_ = sock::boundPort(listener_);
        stop_.store(false);
        th_ = std::thread([this] { loop(); });
        return true;
    }
    ~PubPeer() { stop(); }
    void stop() {
        if (!th_.joinable()) { return; }
        stop_.store(true);
        th_.join();
        sock::closeHandle(conn_);
        conn_ = sock::kInvalid;
        sock::closeHandle(listener_);
        listener_ = sock::kInvalid;
    }
    std::uint16_t port() const { return port_; }
    int accepted() const { return accepted_.load(); }
    // True once the CURRENT connection's subscriber has said READY and subscribed to everything.
    bool subscribed() const { return subscribed_.load(); }
    bool waitSubscribed(int ms) {
        const auto t0 = Clock::now();
        while (!subscribed() && msSince(t0) < ms) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        return subscribed();
    }
    Bytes received() {
        std::lock_guard<std::mutex> lk(m_);
        return in_;
    }
    // Queues raw bytes (frames) for the current connection.
    void send(const Bytes& b) {
        std::lock_guard<std::mutex> lk(m_);
        out_.insert(out_.end(), b.begin(), b.end());
    }
    // One single-frame message of these octets.
    void sendMessage(const Bytes& body) { send(frame(0x00, body)); }
    void dropConnection() { drop_.store(true); }

private:
    void loop() {
        std::uint8_t buf[65536];
        while (!stop_.load()) {
            if (drop_.exchange(false) && conn_ != sock::kInvalid) {
                sock::closeHandle(conn_);
                conn_ = sock::kInvalid;
                subscribed_.store(false);
            }
            if (conn_ == sock::kInvalid) {
                const sock::Handle h = sock::acceptOne(listener_);
                if (h != sock::kInvalid) {
                    conn_ = h;
                    accepted_.fetch_add(1);
                    std::lock_guard<std::mutex> lk(m_);
                    in_.clear();
                    out_.clear();
                    sentReady_ = false;
                    if (!opt_.mute) {
                        const Bytes g = opt_.speakRaw.empty() ? greeting() : opt_.speakRaw;
                        out_.insert(out_.end(), g.begin(), g.end());
                    }
                }
            }
            if (conn_ != sock::kInvalid) {
                const long r = sock::recvSome(conn_, buf, sizeof(buf));
                if (r > 0) {
                    std::lock_guard<std::mutex> lk(m_);
                    in_.insert(in_.end(), buf, buf + r);
                } else if (r == 0 || (r < 0 && !sock::wouldBlock())) {
                    sock::closeHandle(conn_);
                    conn_ = sock::kInvalid;
                    subscribed_.store(false);
                    continue;
                }
                std::lock_guard<std::mutex> lk(m_);
                if (!opt_.mute && opt_.speakRaw.empty() && in_.size() >= 64) {
                    if (!sentReady_) {
                        const Bytes rd = ready("PUB");
                        out_.insert(out_.end(), rd.begin(), rd.end());
                        sentReady_ = true;
                    }
                    for (const Frame& f : frames(in_, 64)) {
                        if ((f.flags & 0x04) == 0 && !f.body.empty() && f.body.size() == 1 && f.body[0] == 1) { subscribed_.store(true); }
                    }
                }
                if (!out_.empty()) {
                    const long w = sock::sendSome(conn_, out_.data(), std::min<std::size_t>(out_.size(), 1u << 16));
                    if (w > 0) { out_.erase(out_.begin(), out_.begin() + w); }
                    else if (w < 0 && !sock::wouldBlock()) { out_.clear(); }
                }
            }
            bool idle;
            {
                std::lock_guard<std::mutex> lk(m_);
                idle = out_.empty();
            }
            if (idle) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
        }
    }

    Options opt_;
    sock::Handle listener_ = sock::kInvalid;
    sock::Handle conn_ = sock::kInvalid;
    std::uint16_t port_ = 0;
    std::thread th_;
    std::atomic<bool> stop_{true};
    std::atomic<bool> drop_{false};
    std::atomic<bool> subscribed_{false};
    std::atomic<int> accepted_{0};
    std::mutex m_;
    Bytes in_, out_;
    bool sentReady_ = false;
};

// --- who listens where -------------------------------------------------------------------------------------------------------------------

struct Listener {
    std::uint32_t address = 0;   // host byte order
    std::uint16_t port = 0;
};

#if defined(_WIN32)
// Every IPv4 TCP socket of THIS process in the LISTEN state, from the operating system's own table.
inline std::vector<Listener> tcpListeners() {
    std::vector<Listener> out;
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<std::uint8_t> buf(size + 4096);
    size = static_cast<DWORD>(buf.size());
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) { return out; }
    const auto* t = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
    for (DWORD i = 0; i < t->dwNumEntries; ++i) {
        if (t->table[i].dwOwningPid != GetCurrentProcessId()) { continue; }
        Listener l;
        l.address = ntohl(t->table[i].dwLocalAddr);
        l.port = ntohs(static_cast<u_short>(t->table[i].dwLocalPort));
        out.push_back(l);
    }
    return out;
}
#endif

}  // namespace iqpeer
