// source/vita49.hpp - THE VITA 49 (VRT) PACKET, as much of it as an I/Q source needs, with no sockets in it: the packet header and its
// optional fields, where a signal data packet's samples are, and from a context packet the sample rate and the RF reference frequency.
//
// WHERE THE LAYOUT COMES FROM. The standard (ANSI/VITA 49.0 and 49.2) is sold, and no copy was read: the free SDR Forum drafts found could not
// be read as text. The layout here is from two permissively licensed implementations that agree with each other, read as documentation
// (no code of either is used here): ember91/libvrt (MIT; include/vrt/vrt_types.h, src/vrt_read.c, README) and the "vita49" Rust crate 1.1.0
// (MIT or Apache-2.0; packet_header.rs, context.rs, cif0.rs, gain.rs). It was NOT checked against a receiver or sender made by anyone else.
//
//   HEADER WORD, bit 31 first: type(4)  class-id-present(1)  indicators(3: bit 26 = a signal data packet ends with a trailer word)
//   TSI(2)  TSF(2)  packet count(4, modulo 16)  packet size(16, in 32-bit words, the header included). Every word is big-endian.
//   TYPES: 0 signal data without a stream identifier, 1 with one, 4 context; 2, 3 extension data and 5-7 are passed over.
//   THEN, each only when it applies: stream identifier (1 word; types 1, 3, 4, 5), class identifier (2 words), integer time (1 word, TSI != 0),
//   fraction time (2 words, TSF != 0), the payload, the trailer (1 word).
//   CONTEXT: indicator word CIF0; one more indicator word for each of its bits 1, 2, 3 and 7; then the CIF0 fields, highest bit first:
//   30 (1 word), 29 bandwidth (2), 28 (2), 27 RF reference frequency (2), 26 (2), 25 (2), 24 (1), 23 gain (1), 22 (1), 21 sample rate (2).
//   Frequencies and the rate are 64-bit numbers with 20 bits after the point, in Hz. With bit 7 (field attributes) the fields have other
//   lengths, so nothing is read from such a packet.
//
// UNVERIFIED, AND SAID SO: the ORDER OF I AND Q and the byte order of the samples. FoxSDR reads I then Q, each item big-endian as the rest of
// the packet is ("endian=le" in the address for a sender that does otherwise). No source that was read states it; a sender with Q first would
// show a mirrored spectrum.
//
// BOUNDED. parsePacket() reads only inside the octets given; a packet is accepted only when its own size word equals what arrived (one
// datagram, one packet).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>

namespace cascade::source::vita49 {

enum class Kind {
    SignalData,   // types 0 and 1
    Context,      // type 4
    Other,        // a well-formed packet of another type: passed over
};

struct Packet {
    Kind kind = Kind::Other;
    unsigned count = 0;              // 0..15
    bool hasStreamId = false;
    std::uint32_t streamId = 0;
    std::size_t payloadOffset = 0;   // signal data: where the samples are, in octets from the start of the packet
    std::size_t payloadBytes = 0;
    bool hasSampleRate = false;      // context: only when it lies in [minRateHz, maxRateHz]
    double sampleRateHz = 0.0;
    bool hasRfHz = false;            // context: the RF reference frequency, only when its size is believable
    double rfHz = 0.0;
};

inline constexpr double kMinRateHz = 1000.0;
inline constexpr double kMaxRateHz = 100e6;
inline constexpr double kMaxRfHz = 1e13;

// False for anything that is not one whole packet filling exactly [p, p + n).
bool parsePacket(const unsigned char* p, std::size_t n, Packet& out);

// `pairs` I,Q pairs of 16-bit signed integers (scaled by 32767) from 4 * pairs octets, big-endian unless `little`.
void decodeS16(const unsigned char* bytes, std::size_t pairs, bool little, std::complex<float>* out);
// The same for IEEE-754 singles, 8 * pairs octets; a value that is not finite is read as zero.
void decodeF32(const unsigned char* bytes, std::size_t pairs, bool little, std::complex<float>* out);

}  // namespace cascade::source::vita49
