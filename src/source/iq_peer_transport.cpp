// iq_peer_transport.cpp - see iq_peer_transport.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/iq_peer_transport.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <thread>

#include "core/i18n.hpp"

namespace cascade::source {
namespace sock = cascade::net::sock;
namespace zmtp = cascade::net::zmtp;
using Clock = std::chrono::steady_clock;

namespace {

// A frame that declares more than this ends the connection unread; one between the message bound and this is read past and counted.
constexpr std::uint64_t kHardFrameLimit = 256ull * 1024ull * 1024ull;
constexpr std::size_t kReceiveBytes = 64 * 1024;
constexpr std::size_t kMaxResponseBytes = 8192;   // a WebSocket server's answer to the opening request
// Plain integer milliseconds on purpose (net/tcp_fanout.hpp says why): they are compared with a clock, never waited on by a stopping thread.
constexpr int kSliceMs = 20;
constexpr int kConnectMs = 3000;
constexpr int kHandshakeMs = 5000;
constexpr int kRetryMs = 250;

}  // namespace

IqPeerTransport::IqPeerTransport(Protocol protocol, std::string host, std::uint16_t port, std::string path, std::size_t maxMessage, std::chrono::milliseconds ioWait)
    : protocol_(protocol), host_(std::move(host)), port_(port), path_(std::move(path)), maxMessage_(maxMessage), ioWait_(ioWait), rx_(kReceiveBytes), rng_(std::random_device{}()) {}

IqPeerTransport::~IqPeerTransport() { sock::closeHandle(sock_); }

bool IqPeerTransport::recvSome(void* data, std::size_t max, std::size_t& got) {
    got = 0;
    const auto deadline = Clock::now() + ioWait_;
    for (;;) {
        if (shut_.load()) {
            error_ = "the connection is closed";
            return false;
        }
        while (!ready_.empty()) {
            const std::vector<std::uint8_t> m = std::move(ready_.front());
            ready_.pop_front();
            if (m.size() > max) {
                ++bad_;
                continue;
            }
            std::memcpy(data, m.data(), m.size());
            got = m.size();
            return true;
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            error_ = "receive timed out";
            return false;
        }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        step(static_cast<int>(std::clamp<long long>(left, 1, kSliceMs)));
    }
}

void IqPeerTransport::step(int sliceMs) {
    switch (state_) {
        case State::Idle:
            if (Clock::now() < retryAt_) {
                sock::pollMany(nullptr, 0, sliceMs);
                return;
            }
            startConnect();
            return;
        case State::Connecting: {
            const int c = sock::connectState(sock_, sliceMs);
            if (c == 1) {
                onConnected();
            } else if (c < 0 || Clock::now() - since_ > std::chrono::milliseconds(kConnectMs)) {
                drop(cascade::i18n::tr("nothing accepts a connection at this address and port"));
            }
            return;
        }
        case State::Open: {
            if (!flushOut()) {
                drop(std::string());
                return;
            }
            sock::PollItem it;
            it.s = sock_;
            it.want = sock::kReadable | (out_.empty() ? 0u : static_cast<unsigned>(sock::kWritable));
            if (sock::pollMany(&it, 1, sliceMs) > 0 && (it.got & (sock::kReadable | sock::kError)) != 0) {
                const long r = sock::recvSome(sock_, rx_.data(), rx_.size());
                if (r > 0) {
                    consume(rx_.data(), static_cast<std::size_t>(r));
                    if (state_ == State::Open && !flushOut()) { drop(std::string()); }
                } else if (r == 0 || !sock::wouldBlock()) {
                    drop(std::string());
                }
            }
            if (state_ == State::Open && !handshaken_ && Clock::now() - since_ > std::chrono::milliseconds(kHandshakeMs)) {
                drop(protocol_ == Protocol::ZeroMq ? cascade::i18n::tr("the other side does not answer as a ZeroMQ publisher")
                                                   : cascade::i18n::tr("the other side does not answer as a WebSocket server"));
            }
            return;
        }
    }
}

void IqPeerTransport::startConnect() {
    std::uint32_t ip = 0;
    if (!sock::ensureStarted() || (!sock::parseIpv4(host_, ip) && !sock::resolveIpv4(host_, ip))) {
        drop(cascade::i18n::tr("the host name could not be found"));
        return;
    }
    sock_ = sock::beginConnectTcp(ip, port_);
    if (sock_ == sock::kInvalid) {
        drop(cascade::i18n::tr("nothing accepts a connection at this address and port"));
        return;
    }
    state_ = State::Connecting;
    since_ = Clock::now();
}

void IqPeerTransport::onConnected() {
    state_ = State::Open;
    since_ = Clock::now();
    handshaken_ = false;
    out_.clear();
    sock::setNoDelay(sock_);
    sock::setBuffers(sock_, 4 << 20, 0);   // best effort: a fast stream survives a reader that is off the processor for a moment
    if (protocol_ == Protocol::ZeroMq) {
        zmq_ = std::make_unique<zmtp::Decoder>(maxMessage_, kHardFrameLimit);
        messageSpoiled_ = false;
        zmtp::appendGreeting(out_);
    } else {
        std::array<std::uint8_t, 16> nonce{};
        for (std::uint8_t& b : nonce) { b = static_cast<std::uint8_t>(rng_()); }
        wsKey_ = ws::base64(nonce.data(), nonce.size());
        wsHead_.clear();
        wsFrames_ = std::make_unique<ws::FrameParser>(maxMessage_);
        wsFrames_->skipOversize(kHardFrameLimit);
        wsSkippedSeen_ = 0;
        const std::string req = ws::handshakeRequest(host_, port_, path_, nonce);
        out_.assign(req.begin(), req.end());
    }
}

void IqPeerTransport::drop(const std::string& problem) {
    sock::closeHandle(sock_);
    sock_ = sock::kInvalid;
    state_ = State::Idle;
    handshaken_ = false;
    out_.clear();
    zmq_.reset();
    wsFrames_.reset();
    wsHead_.clear();
    retryAt_ = Clock::now() + std::chrono::milliseconds(kRetryMs);
    if (!problem.empty()) { problem_ = problem; }
}

bool IqPeerTransport::flushOut() {
    while (!out_.empty()) {
        const long r = sock::sendSome(sock_, out_.data(), out_.size());
        if (r > 0) {
            out_.erase(out_.begin(), out_.begin() + r);
            continue;
        }
        return r < 0 && sock::wouldBlock();
    }
    return true;
}

void IqPeerTransport::consume(const std::uint8_t* data, std::size_t n) {
    if (protocol_ == Protocol::ZeroMq) {
        consumeZmq(data, n);
    } else {
        consumeWs(data, n);
    }
    // A peer that makes us owe it more than this (a flood of pings) is not a publisher worth keeping.
    if (out_.size() > kReceiveBytes) { drop(std::string()); }
}

void IqPeerTransport::consumeZmq(const std::uint8_t* data, std::size_t n) {
    const char* const notZmq = cascade::i18n::tr("the other side does not speak ZeroMQ: check that it is a ZeroMQ publisher");
    const char* const notPub = cascade::i18n::tr("the other side is a ZeroMQ socket but not a publisher (PUB)");
    zmq_->feed(data, n);
    zmtp::Event e;
    while (zmq_->next(e)) {
        switch (e.kind) {
            case zmtp::Event::Kind::Greeting:
                zmtp::appendReady(out_, "SUB");
                break;
            case zmtp::Event::Kind::Command: {
                std::string name;
                std::vector<std::uint8_t> body;
                if (!zmtp::parseCommand(e.body, name, body) || name == "ERROR") {
                    drop(notPub);
                    return;
                }
                if (!handshaken_) {
                    const std::string type = name == "READY" ? zmtp::readySocketType(body) : std::string();
                    if (type != "PUB" && type != "XPUB") {
                        drop(notPub);
                        return;
                    }
                    const std::uint8_t everything = 0x01;   // subscribe, to the empty topic
                    zmtp::appendFrame(out_, 0, &everything, 1);
                    handshaken_ = true;
                    problem_.clear();
                } else if (name == "PING") {
                    const std::size_t from = std::min<std::size_t>(2, body.size());
                    zmtp::appendCommand(out_, "PONG", body.data() + from, std::min<std::size_t>(16, body.size() - from));
                }
                break;
            }
            case zmtp::Event::Kind::Message:
            case zmtp::Event::Kind::Skipped:
                if (!handshaken_) {
                    drop(notZmq);
                    return;
                }
                if (e.kind == zmtp::Event::Kind::Skipped) { messageSpoiled_ = true; }
                if (!e.more) {   // the message is complete: its last frame holds the samples
                    if (messageSpoiled_) {
                        ++bad_;
                    } else if (!e.body.empty()) {
                        ready_.push_back(std::move(e.body));
                    }
                    messageSpoiled_ = false;
                }
                break;
        }
    }
    if (zmq_->failed()) {
        if (handshaken_) { ++bad_; }
        drop(notZmq);
    }
}

void IqPeerTransport::consumeWs(const std::uint8_t* data, std::size_t n) {
    std::vector<std::uint8_t> rest;
    if (!handshaken_) {
        wsHead_.append(reinterpret_cast<const char*>(data), n);
        const std::size_t end = wsHead_.find("\r\n\r\n");
        if (end == std::string::npos) {
            if (wsHead_.size() > kMaxResponseBytes) { drop(cascade::i18n::tr("the other side does not answer as a WebSocket server")); }
            return;
        }
        if (end + 4 > kMaxResponseBytes || !ws::checkHandshakeResponse(wsHead_.substr(0, end + 4), wsKey_).empty()) {
            drop(cascade::i18n::tr("the other side does not answer as a WebSocket server"));
            return;
        }
        handshaken_ = true;
        problem_.clear();
        rest.assign(wsHead_.begin() + static_cast<std::ptrdiff_t>(end + 4), wsHead_.end());
        wsHead_.clear();
        data = rest.data();
        n = rest.size();
        if (n == 0) { return; }
    }
    wsFrames_->feed(data, n);
    ws::Message m;
    while (wsFrames_->next(m)) {
        if (m.op == ws::kBinary) {
            if (!m.payload.empty()) { ready_.push_back(std::move(m.payload)); }
        } else if (m.op == ws::kText) {
            ++bad_;   // samples are binary
        } else if (m.op == ws::kPing) {
            std::array<std::uint8_t, 4> mask{};
            for (std::uint8_t& b : mask) { b = static_cast<std::uint8_t>(rng_()); }
            const std::vector<std::uint8_t> pong = ws::encodeClientFrame(ws::kPong, m.payload.data(), m.payload.size(), mask);
            out_.insert(out_.end(), pong.begin(), pong.end());
        } else if (m.op == ws::kClose) {
            drop(std::string());
            return;
        }
    }
    bad_ += wsFrames_->skipped() - wsSkippedSeen_;
    wsSkippedSeen_ = wsFrames_->skipped();
    if (wsFrames_->failed()) {
        ++bad_;
        drop(cascade::i18n::tr("the other side broke the WebSocket protocol"));
    }
}

}  // namespace cascade::source
