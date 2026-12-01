// net/iq_sessions.hpp - the two client protocols of the network I/Q output, as sessions of net/tcp_fanout.hpp: a ZeroMQ PUB socket and a
// WebSocket server. Neither touches a socket: the fan-out hands each one its client's octets and queues what it replies.
//
//   ZeroMQ     ZMTP 3.0, NULL (net/zmtp.hpp). The client must be a SUB or XSUB. It is sent samples once it has subscribed to EVERYTHING (the empty
//              topic, which is what a subscriber that sets no topic asks for). FoxSDR's messages are one frame of samples with no topic, so a
//              subscription to a non-empty topic matches nothing and is sent nothing.
//   WebSocket  RFC 6455 (net/ws_frame.hpp), one binary message per chunk; whatever path is asked for. A request that carries an Origin header is
//              REFUSED (403): only a web page's browser sends one, and without this any page the person visits could read their radio through
//              this port. Pings are answered; anything else a client says is read and ignored, within a 4 KiB message bound.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_NET_IQ_SESSIONS_HPP
#define CASCADE_NET_IQ_SESSIONS_HPP

#include <cstddef>
#include <cstdint>
#include <memory>

#include "net/tcp_fanout.hpp"

namespace cascade::net {

inline constexpr std::size_t kIqClientMessageBytes = 4096;   // the longest thing a listener may say

std::unique_ptr<FanoutSession> makeZmqPubSession();
std::unique_ptr<FanoutSession> makeWsServerSession();

// The header of one unmasked binary WebSocket frame of `n` payload octets (2, 4 or 10 octets); returns how many. No allocation.
std::size_t writeWsBinaryHeader(std::uint64_t n, std::uint8_t* out) noexcept;

}  // namespace cascade::net

#endif
