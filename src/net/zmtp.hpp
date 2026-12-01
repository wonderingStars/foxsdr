// net/zmtp.hpp - the part of ZMTP, the ZeroMQ wire protocol, that network I/Q needs: version 3.0 with the NULL mechanism, with no sockets in it.
//
// WHY THIS AND NOT libzmq. FoxSDR needs two socket types for one kind of message (a PUB that sends samples, a SUB that takes them) so that
// programs which use ZeroMQ - GNU Radio's ZMQ PUB Sink and ZMQ SUB Source blocks among them - can be connected. Speaking the protocol keeps
// FoxSDR free of a third library to ship and update, and keeps every byte a peer sends under bounds written here.
//
// WRITTEN FROM THE SPECIFICATIONS, facts only (no text and no code of any ZeroMQ library): ZMTP 3.0 https://rfc.zeromq.org/spec/23/ (the 64-octet
// greeting, frames, commands, READY and its properties, subscriptions as messages), PUB-SUB https://rfc.zeromq.org/spec/29/, and ZMTP 3.1
// https://rfc.zeromq.org/spec/37/ for what a newer peer may send (SUBSCRIBE / CANCEL commands, PING / PONG). FoxSDR announces 3.0, so a
// newer peer talks 3.0 to it.
//
// WHAT IT IS NOT: no CURVE or PLAIN security (a peer that asks for them is refused), no ZMTP 1 or 2, no other socket types.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_NET_ZMTP_HPP
#define CASCADE_NET_ZMTP_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace cascade::net::zmtp {

inline constexpr std::size_t kGreetingBytes = 64;
inline constexpr std::uint8_t kFlagMore = 0x01;
inline constexpr std::uint8_t kFlagLong = 0x02;
inline constexpr std::uint8_t kFlagCommand = 0x04;
inline constexpr std::size_t kMaxFrameHeaderBytes = 9;   // flags and an 8-octet size

// Appends FoxSDR's greeting: version 3.0, mechanism NULL, as-server 0.
void appendGreeting(std::vector<std::uint8_t>& out);
// Writes the header of a frame of `size` octets (2 or 9 octets) and returns how many. No allocation. `flags` must not carry kFlagLong.
std::size_t writeFrameHeader(std::uint8_t flags, std::uint64_t size, std::uint8_t* out) noexcept;
void appendFrame(std::vector<std::uint8_t>& out, std::uint8_t flags, const std::uint8_t* body, std::size_t n);
// A command frame: the name's length, the name, then `data`.
void appendCommand(std::vector<std::uint8_t>& out, const char* name, const std::uint8_t* data, std::size_t n);
// READY with the one property every socket sends, Socket-Type.
void appendReady(std::vector<std::uint8_t>& out, const char* socketType);
// Splits a command body into its name and data; false when the name's length does not fit.
bool parseCommand(const std::vector<std::uint8_t>& body, std::string& name, std::vector<std::uint8_t>& data);
// The Socket-Type among READY's properties (names compare without case); "" when it is missing or the properties are malformed.
std::string readySocketType(const std::vector<std::uint8_t>& data);

struct Event {
    enum class Kind {
        Greeting,   // the peer's greeting was acceptable (once, first)
        Command,    // `body` is a command body
        Message,    // `body` is one message frame; `more` says another frame of the same message follows
        Skipped,    // a message frame longer than the bound went by without being stored; `more` as above
    };
    Kind kind = Kind::Greeting;
    bool more = false;
    std::vector<std::uint8_t> body;
};

// The receiving side, incrementally: feed() bytes as they arrive (any split), next() pulls events. It never stores more than one frame of at
// most `maxBody` octets. A longer MESSAGE frame is read and thrown away (Skipped) as long as it declares no more than `hardLimit`; a frame
// that declares more than that, a longer command, or anything the protocol forbids is final: failed().
class Decoder {
public:
    Decoder(std::size_t maxBody, std::uint64_t hardLimit) : maxBody_(maxBody), hardLimit_(hardLimit) {}
    void feed(const std::uint8_t* data, std::size_t n);
    bool next(Event& out);
    bool failed() const { return !error_.empty(); }
    const std::string& error() const { return error_; }
    std::size_t buffered() const { return buf_.size() - pos_; }

private:
    void compact();
    std::size_t maxBody_;
    std::uint64_t hardLimit_;
    std::vector<std::uint8_t> buf_;
    std::size_t pos_ = 0;
    bool greeted_ = false;
    std::uint64_t skipping_ = 0;   // octets of an oversize frame still to throw away
    bool skipMore_ = false;
    bool skipDone_ = false;         // the last of them has gone: next() says so
    std::string error_;
};

}  // namespace cascade::net::zmtp

#endif
