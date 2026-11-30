// iq_sessions.cpp - see iq_sessions.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net/iq_sessions.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "net/ws_frame.hpp"
#include "net/zmtp.hpp"

namespace cascade::net {
namespace {

using Verdict = FanoutSession::Verdict;

class ZmqPubSession final : public FanoutSession {
public:
    void open(std::vector<std::uint8_t>& reply) override { zmtp::appendGreeting(reply); }

    Verdict receive(const std::uint8_t* data, std::size_t n, std::vector<std::uint8_t>& reply) override {
        in_.feed(data, n);
        zmtp::Event e;
        while (in_.next(e)) {
            switch (e.kind) {
                case zmtp::Event::Kind::Greeting:
                    zmtp::appendReady(reply, "PUB");
                    break;
                case zmtp::Event::Kind::Command: {
                    std::string name;
                    std::vector<std::uint8_t> body;
                    if (!zmtp::parseCommand(e.body, name, body)) { return Verdict::Refused; }
                    if (!ready_) {
                        if (name != "READY") { return Verdict::Refused; }
                        const std::string type = zmtp::readySocketType(body);
                        if (type != "SUB" && type != "XSUB") {
                            static constexpr char kWhy[] = "this is a publisher: connect a SUB socket";
                            std::vector<std::uint8_t> why;
                            why.push_back(static_cast<std::uint8_t>(sizeof(kWhy) - 1));
                            why.insert(why.end(), kWhy, kWhy + sizeof(kWhy) - 1);
                            zmtp::appendCommand(reply, "ERROR", why.data(), why.size());
                            return Verdict::Refused;
                        }
                        ready_ = true;
                    } else if (name == "SUBSCRIBE") {   // how a ZMTP 3.1 peer subscribes
                        if (body.empty()) { subscribe(true); }
                    } else if (name == "CANCEL") {
                        if (body.empty()) { subscribe(false); }
                    } else if (name == "PING") {        // 2 octets of time-to-live, then up to 16 of context that the PONG returns
                        const std::size_t from = std::min<std::size_t>(2, body.size());
                        const std::size_t len = std::min<std::size_t>(16, body.size() - from);
                        zmtp::appendCommand(reply, "PONG", body.data() + from, len);
                    } else if (name == "ERROR") {
                        return Verdict::Closed;
                    }
                    break;
                }
                case zmtp::Event::Kind::Message:
                    if (!ready_) { return Verdict::Refused; }
                    // How a ZMTP 3.0 peer subscribes: 01 and the topic; 00 and the topic takes it back. A publisher discards anything else.
                    if (!e.more && e.body.size() == 1 && (e.body[0] == 0x00 || e.body[0] == 0x01)) { subscribe(e.body[0] == 0x01); }
                    break;
                case zmtp::Event::Kind::Skipped:
                    return Verdict::Refused;   // unreachable with the bounds below, and refused if it ever is not
            }
        }
        return in_.failed() ? Verdict::Refused : Verdict::Keep;
    }

    bool handshakeDone() const override { return ready_; }
    bool wantsRecords() const override { return everything_ > 0; }

private:
    void subscribe(bool on) {
        if (on) {
            if (everything_ < 1000000) { ++everything_; }
        } else if (everything_ > 0) {
            --everything_;
        }
    }
    zmtp::Decoder in_{kIqClientMessageBytes, kIqClientMessageBytes};   // a listener's frame longer than this is refused unread
    bool ready_ = false;
    int everything_ = 0;   // subscriptions to the empty topic, which add up (the spec's rule)
};

class WsServerSession final : public FanoutSession {
public:
    Verdict receive(const std::uint8_t* data, std::size_t n, std::vector<std::uint8_t>& reply) override {
        if (!open_) {
            head_.append(reinterpret_cast<const char*>(data), n);
            const std::size_t end = head_.find("\r\n\r\n");
            if (end == std::string::npos) { return head_.size() > ws::kMaxHandshakeBytes ? Verdict::Refused : Verdict::Keep; }
            if (end + 4 > ws::kMaxHandshakeBytes) { return Verdict::Refused; }
            const ws::Handshake hs = ws::parseHandshake(std::string_view(head_).substr(0, end + 4));
            if (!hs.ok) {
                append(reply, ws::handshakeRefusal(hs.status, hs.error));
                return Verdict::Refused;
            }
            if (hs.hasOrigin) {
                append(reply, ws::handshakeRefusal(403, "a web page may not read this stream"));
                return Verdict::Refused;
            }
            append(reply, ws::handshakeAcceptResponse(hs.key));
            open_ = true;
            const std::string rest = head_.substr(end + 4);
            head_.clear();
            head_.shrink_to_fit();
            return rest.empty() ? Verdict::Keep : frames(rest.data(), rest.size(), reply);
        }
        return frames(reinterpret_cast<const char*>(data), n, reply);
    }

    bool handshakeDone() const override { return open_; }
    bool wantsRecords() const override { return open_; }

private:
    static void append(std::vector<std::uint8_t>& out, const std::string& s) { out.insert(out.end(), s.begin(), s.end()); }

    Verdict frames(const char* data, std::size_t n, std::vector<std::uint8_t>& reply) {
        in_.feed(data, n);
        ws::Message m;
        while (in_.next(m)) {
            if (m.op == ws::Opcode::Ping) {
                append(reply, ws::encodeFrame(ws::Opcode::Pong, m.payload));
            } else if (m.op == ws::Opcode::Close) {
                append(reply, ws::encodeClose(ws::kCloseNormal, ""));
                return Verdict::Closed;
            }
        }
        if (in_.failed()) {
            append(reply, ws::encodeClose(in_.errorCode(), in_.errorText()));
            return Verdict::Refused;
        }
        return Verdict::Keep;
    }

    std::string head_;
    ws::FrameDecoder in_{kIqClientMessageBytes};
    bool open_ = false;
};

}  // namespace

std::unique_ptr<FanoutSession> makeZmqPubSession() { return std::make_unique<ZmqPubSession>(); }
std::unique_ptr<FanoutSession> makeWsServerSession() { return std::make_unique<WsServerSession>(); }

std::size_t writeWsBinaryHeader(std::uint64_t n, std::uint8_t* out) noexcept {
    out[0] = 0x82;   // FIN, binary; a server does not mask (RFC 6455 section 5.1)
    if (n < 126) {
        out[1] = static_cast<std::uint8_t>(n);
        return 2;
    }
    if (n <= 0xFFFF) {
        out[1] = 126;
        out[2] = static_cast<std::uint8_t>(n >> 8);
        out[3] = static_cast<std::uint8_t>(n);
        return 4;
    }
    out[1] = 127;
    for (int i = 0; i < 8; ++i) { out[2 + i] = static_cast<std::uint8_t>(n >> (8 * (7 - i))); }
    return 10;
}

}  // namespace cascade::net
