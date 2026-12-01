// source/iq_peer_transport.hpp - I/Q IN from a program that sends MESSAGES: a ZeroMQ publisher (FoxSDR is a SUB socket, net/zmtp.hpp) or a
// WebSocket server (FoxSDR is its client, source/websocket_client.hpp), as an iiod::Transport that source/raw_iq_net_source reads.
//
// WHAT recvSome() DELIVERS: ONE WHOLE MESSAGE (the caller's buffer must hold rawiq::kMaxMessageBytes). From ZeroMQ it is the LAST frame of a
// message (a publisher that sends a topic or a key sends it in a frame of its own, in front of the samples). From WebSocket it is one binary message.
//
// IT CONNECTS OUT AND NEVER LISTENS, and it keeps connecting: a peer that is not there yet, or goes away and comes back, is tried again every
// quarter second, for as long as the caller keeps asking. "The radio is lost" is the caller's silence rule, not this class's; peerProblem() says
// in words what is wrong with the peer when something is known.
//
// BOUNDS. Nothing a peer says is trusted: a data message longer than kMaxMessageBytes, a WebSocket text message, and a connection broken off
// for breaking the protocol are counted (badMessages()); at most one message of kMaxMessageBytes plus one receive of 64 KiB is ever stored.
//
// THREADS. recvSome() and everything it touches belong to ONE thread at a time (the opener, then the reader). shutdown() and close() may be
// called from any thread: they raise a flag the reading thread sees within 20 ms. The one wait that cannot be interrupted is the name lookup of
// a host given by name (the reader's bounded join covers it: net_sample_source.hpp). The socket closes with the object.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "net/net_sock.hpp"
#include "net/zmtp.hpp"
#include "source/iiod_client.hpp"
#include "source/websocket_client.hpp"

namespace cascade::source {

class IqPeerTransport final : public iiod::Transport {
public:
    enum class Protocol { ZeroMq, WebSocket };

    IqPeerTransport(Protocol protocol, std::string host, std::uint16_t port, std::string path, std::size_t maxMessage, std::chrono::milliseconds ioWait);
    ~IqPeerTransport() override;

    bool sendAll(const void*, std::size_t) override { return false; }   // a listener: nothing of the caller's is ever sent
    bool recvAll(void*, std::size_t) override { return false; }
    bool recvSome(void* data, std::size_t max, std::size_t& got) override;
    void shutdown() override { shut_.store(true); }
    void close() override { shut_.store(true); }
    const char* lastError() const override { return error_.c_str(); }

    // Messages thrown away since the start, and connections given up for what the peer sent.
    std::uint64_t badMessages() const { return bad_; }
    // What is wrong with the peer, as a sentence for the user; empty while nothing is.
    const std::string& peerProblem() const { return problem_; }

private:
    enum class State { Idle, Connecting, Open };

    void step(int sliceMs);
    void startConnect();
    void onConnected();
    void drop(const std::string& problem);   // the connection ends; another is tried shortly
    bool flushOut();
    void consume(const std::uint8_t* data, std::size_t n);
    void consumeZmq(const std::uint8_t* data, std::size_t n);
    void consumeWs(const std::uint8_t* data, std::size_t n);

    const Protocol protocol_;
    const std::string host_;
    const std::uint16_t port_;
    const std::string path_;
    const std::size_t maxMessage_;
    const std::chrono::milliseconds ioWait_;

    std::atomic<bool> shut_{false};
    std::string error_;
    std::string problem_;
    std::uint64_t bad_ = 0;

    State state_ = State::Idle;
    cascade::net::sock::Handle sock_ = cascade::net::sock::kInvalid;
    std::chrono::steady_clock::time_point since_{};
    std::chrono::steady_clock::time_point retryAt_{};
    bool handshaken_ = false;
    std::vector<std::uint8_t> out_;
    std::vector<std::uint8_t> rx_;
    std::deque<std::vector<std::uint8_t>> ready_;

    // ZeroMQ
    std::unique_ptr<cascade::net::zmtp::Decoder> zmq_;
    bool messageSpoiled_ = false;   // a frame of the message being received was thrown away
    // WebSocket
    std::unique_ptr<ws::FrameParser> wsFrames_;
    std::string wsHead_;
    std::string wsKey_;
    std::uint64_t wsSkippedSeen_ = 0;
    std::mt19937 rng_;
};

}  // namespace cascade::source
