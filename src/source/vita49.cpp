// vita49.cpp - see vita49.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/vita49.hpp"

#include <bit>
#include <cmath>

namespace cascade::source::vita49 {
namespace {

std::uint32_t word(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) | (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

// A 64-bit two's complement number with 20 bits after the point, high word first.
double fixed20(const unsigned char* p) {
    const std::uint64_t u = (static_cast<std::uint64_t>(word(p)) << 32) | word(p + 4);
    return static_cast<double>(static_cast<std::int64_t>(u)) / 1048576.0;
}

bool parseContext(const unsigned char* p, std::size_t n, std::size_t at, Packet& out) {
    if (n - at < 4) { return false; }
    const std::uint32_t cif0 = word(p + at);
    at += 4;
    for (const int bit : {1, 2, 3, 7}) {   // the further indicator words stand before any field
        if ((cif0 & (1u << bit)) != 0) {
            if (n - at < 4) { return false; }
            at += 4;
        }
    }
    if ((cif0 & (1u << 7)) != 0) { return true; }   // field attributes: the fields' lengths are not the ones below, so none is read
    struct Field { int bit; std::size_t words; };
    static constexpr Field kFields[] = {{30, 1}, {29, 2}, {28, 2}, {27, 2}, {26, 2}, {25, 2}, {24, 1}, {23, 1}, {22, 1}, {21, 2}};
    for (const Field& f : kFields) {
        if ((cif0 & (1u << f.bit)) == 0) { continue; }
        if (n - at < f.words * 4) { return false; }
        if (f.bit == 27) {
            const double v = fixed20(p + at);
            if (std::fabs(v) <= kMaxRfHz) {
                out.hasRfHz = true;
                out.rfHz = v;
            }
        } else if (f.bit == 21) {
            const double v = fixed20(p + at);
            if (v >= kMinRateHz && v <= kMaxRateHz) {
                out.hasSampleRate = true;
                out.sampleRateHz = v;
            }
        }
        at += f.words * 4;
    }
    return true;   // (what follows the sample rate is not needed and not read)
}

std::uint32_t item32(const unsigned char* p, bool little) {
    if (!little) { return word(p); }
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) | (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

}  // namespace

bool parsePacket(const unsigned char* p, std::size_t n, Packet& out) {
    out = Packet{};
    if (p == nullptr || n < 4 || n % 4 != 0) { return false; }
    const std::uint32_t head = word(p);
    if (static_cast<std::size_t>(head & 0xFFFFu) * 4 != n) { return false; }
    const unsigned type = head >> 28;
    out.count = (head >> 16) & 0xFu;
    if (type > 7) { return false; }
    if (type != 0 && type != 1 && type != 4) {
        out.kind = Kind::Other;
        return true;
    }
    out.kind = type == 4 ? Kind::Context : Kind::SignalData;
    std::size_t at = 4;
    if (type != 0) {
        if (n - at < 4) { return false; }
        out.hasStreamId = true;
        out.streamId = word(p + at);
        at += 4;
    }
    std::size_t skip = 0;
    if ((head & (1u << 27)) != 0) { skip += 8; }       // class identifier
    if (((head >> 22) & 3u) != 0) { skip += 4; }       // integer time
    if (((head >> 20) & 3u) != 0) { skip += 8; }       // fraction time
    if (n - at < skip) { return false; }
    at += skip;
    if (type == 4) { return parseContext(p, n, at, out); }
    const std::size_t trailer = (head & (1u << 26)) != 0 ? 4 : 0;
    if (n - at < trailer) { return false; }
    out.payloadOffset = at;
    out.payloadBytes = n - at - trailer;
    return true;
}

void decodeS16(const unsigned char* b, std::size_t pairs, bool little, std::complex<float>* out) {
    auto item = [little](const unsigned char* p) {
        const unsigned v = little ? static_cast<unsigned>(p[0]) | (static_cast<unsigned>(p[1]) << 8) : (static_cast<unsigned>(p[0]) << 8) | static_cast<unsigned>(p[1]);
        return static_cast<float>(static_cast<std::int16_t>(v)) / 32767.0f;
    };
    for (std::size_t i = 0; i < pairs; ++i) { out[i] = {item(b + 4 * i), item(b + 4 * i + 2)}; }
}

void decodeF32(const unsigned char* b, std::size_t pairs, bool little, std::complex<float>* out) {
    for (std::size_t i = 0; i < pairs; ++i) {
        const float re = std::bit_cast<float>(item32(b + 8 * i, little)), im = std::bit_cast<float>(item32(b + 8 * i + 4, little));
        out[i] = {std::isfinite(re) ? re : 0.0f, std::isfinite(im) ? im : 0.0f};
    }
}

}  // namespace cascade::source::vita49
