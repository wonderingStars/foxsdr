// zmtp.cpp - see zmtp.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net/zmtp.hpp"

#include <algorithm>
#include <cstring>

namespace cascade::net::zmtp {

void appendGreeting(std::vector<std::uint8_t>& out) {
    std::uint8_t g[kGreetingBytes] = {};
    g[0] = 0xFF;        // the signature: FF, eight octets of padding, 7F
    g[9] = 0x7F;
    g[10] = 3;          // version 3.0
    g[11] = 0;
    std::memcpy(g + 12, "NULL", 4);   // the mechanism, 20 octets, zero padded; as-server (32) and the filler stay zero
    out.insert(out.end(), g, g + kGreetingBytes);
}

std::size_t writeFrameHeader(std::uint8_t flags, std::uint64_t size, std::uint8_t* out) noexcept {
    if (size <= 255) {
        out[0] = flags;
        out[1] = static_cast<std::uint8_t>(size);
        return 2;
    }
    out[0] = static_cast<std::uint8_t>(flags | kFlagLong);
    for (int i = 0; i < 8; ++i) { out[1 + i] = static_cast<std::uint8_t>(size >> (8 * (7 - i))); }
    return 9;
}

void appendFrame(std::vector<std::uint8_t>& out, std::uint8_t flags, const std::uint8_t* body, std::size_t n) {
    std::uint8_t h[kMaxFrameHeaderBytes];
    const std::size_t hn = writeFrameHeader(flags, n, h);
    out.insert(out.end(), h, h + hn);
    if (n > 0) { out.insert(out.end(), body, body + n); }
}

void appendCommand(std::vector<std::uint8_t>& out, const char* name, const std::uint8_t* data, std::size_t n) {
    const std::size_t nameLen = std::strlen(name);
    std::vector<std::uint8_t> body;
    body.reserve(1 + nameLen + n);
    body.push_back(static_cast<std::uint8_t>(nameLen));
    body.insert(body.end(), name, name + nameLen);
    if (n > 0) { body.insert(body.end(), data, data + n); }
    appendFrame(out, kFlagCommand, body.data(), body.size());
}

void appendReady(std::vector<std::uint8_t>& out, const char* socketType) {
    static constexpr char kName[] = "Socket-Type";
    const std::size_t nameLen = sizeof(kName) - 1, valueLen = std::strlen(socketType);
    std::vector<std::uint8_t> props;
    props.push_back(static_cast<std::uint8_t>(nameLen));
    props.insert(props.end(), kName, kName + nameLen);
    for (int i = 3; i >= 0; --i) { props.push_back(static_cast<std::uint8_t>(valueLen >> (8 * i))); }
    props.insert(props.end(), socketType, socketType + valueLen);
    appendCommand(out, "READY", props.data(), props.size());
}

bool parseCommand(const std::vector<std::uint8_t>& body, std::string& name, std::vector<std::uint8_t>& data) {
    if (body.empty()) { return false; }
    const std::size_t n = body[0];
    if (n == 0 || 1 + n > body.size()) { return false; }
    name.assign(body.begin() + 1, body.begin() + static_cast<std::ptrdiff_t>(1 + n));
    data.assign(body.begin() + static_cast<std::ptrdiff_t>(1 + n), body.end());
    return true;
}

std::string readySocketType(const std::vector<std::uint8_t>& d) {
    std::size_t p = 0;
    std::string found;
    while (p < d.size()) {
        const std::size_t nameLen = d[p++];
        if (nameLen == 0 || nameLen > d.size() - p) { return std::string(); }
        std::string name(d.begin() + static_cast<std::ptrdiff_t>(p), d.begin() + static_cast<std::ptrdiff_t>(p + nameLen));
        p += nameLen;
        if (d.size() - p < 4) { return std::string(); }
        std::uint32_t valueLen = 0;
        for (int i = 0; i < 4; ++i) { valueLen = (valueLen << 8) | d[p++]; }
        if (valueLen > d.size() - p) { return std::string(); }
        for (char& c : name) {
            if (c >= 'A' && c <= 'Z') { c = static_cast<char>(c - 'A' + 'a'); }
        }
        if (name == "socket-type") { found.assign(d.begin() + static_cast<std::ptrdiff_t>(p), d.begin() + static_cast<std::ptrdiff_t>(p + valueLen)); }
        p += valueLen;
    }
    return found;
}

void Decoder::compact() {
    if (pos_ == buf_.size()) {
        buf_.clear();
        pos_ = 0;
    } else if (pos_ > 64 * 1024 && pos_ * 2 > buf_.size()) {
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
        pos_ = 0;
    }
}

void Decoder::feed(const std::uint8_t* data, std::size_t n) {
    if (failed() || n == 0) { return; }
    // Octets of a frame being thrown away are never stored (when nothing else is waiting in front of them).
    if (skipping_ > 0 && buffered() == 0) {
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(skipping_, n));
        skipping_ -= take;
        data += take;
        n -= take;
        if (skipping_ == 0) {
            // next() reports it: remembered as a zero-length remainder
            skipDone_ = true;
        }
        if (n == 0) { return; }
    }
    compact();
    buf_.insert(buf_.end(), data, data + n);
}

bool Decoder::next(Event& out) {
    if (failed()) { return false; }
    out.body.clear();
    out.more = false;
    if (skipping_ > 0) {
        const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(skipping_, buffered()));
        skipping_ -= take;
        pos_ += take;
        compact();
        if (skipping_ > 0) { return false; }
        skipDone_ = true;
    }
    if (skipDone_) {
        skipDone_ = false;
        out.kind = Event::Kind::Skipped;
        out.more = skipMore_;
        return true;
    }
    const std::size_t have = buffered();
    const std::uint8_t* p = buf_.data() + pos_;
    if (!greeted_) {
        // The signature is judged as it arrives, so a peer that is something else is named at once.
        if (have >= 1 && p[0] != 0xFF) { error_ = "the greeting does not start as ZMTP does"; return false; }
        if (have >= 10 && (p[9] & 0x01) == 0) { error_ = "the greeting is not ZMTP 3"; return false; }
        if (have >= 11 && p[10] < 3) { error_ = "the peer speaks an older ZMTP than 3"; return false; }
        if (have < kGreetingBytes) { return false; }
        static constexpr std::uint8_t kNull[20] = {'N', 'U', 'L', 'L'};
        if (std::memcmp(p + 12, kNull, sizeof(kNull)) != 0) { error_ = "the peer asks for a ZeroMQ security mechanism; only NULL is spoken"; return false; }
        greeted_ = true;
        pos_ += kGreetingBytes;
        out.kind = Event::Kind::Greeting;
        return true;
    }
    if (have < 2) { return false; }
    const std::uint8_t flags = p[0];
    if ((flags & 0xF8) != 0) { error_ = "a frame with reserved flag bits"; return false; }
    const bool command = (flags & kFlagCommand) != 0;
    if (command && (flags & kFlagMore) != 0) { error_ = "a command frame marked as having more"; return false; }
    std::uint64_t size = 0;
    std::size_t header = 2;
    if ((flags & kFlagLong) != 0) {
        if (have < 9) { return false; }
        for (int i = 0; i < 8; ++i) { size = (size << 8) | p[1 + i]; }
        header = 9;
    } else {
        size = p[1];
    }
    if (size > maxBody_) {
        if (command || size > hardLimit_) { error_ = "a frame declares more octets than are ever accepted"; return false; }
        pos_ += header;
        skipping_ = size;
        skipMore_ = (flags & kFlagMore) != 0;
        return next(out);
    }
    if (have - header < size) { return false; }
    out.kind = command ? Event::Kind::Command : Event::Kind::Message;
    out.more = (flags & kFlagMore) != 0;
    out.body.assign(p + header, p + header + static_cast<std::size_t>(size));
    pos_ += header + static_cast<std::size_t>(size);
    compact();
    return true;
}

}  // namespace cascade::net::zmtp
