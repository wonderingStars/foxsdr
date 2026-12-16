// raw_iq_net_source.hpp - a radio that is a stream of raw I/Q on a network socket (engine serial lane A, row R5).
//
// WHAT IT IS. Anything that can send interleaved I, Q, I, Q ... over TCP or UDP becomes a radio: another FoxSDR's network I/Q out (net/iq_out.hpp: this is its receiving end), an rtl_sdr or
// rx_sdr pipe through netcat, a GNU Radio or SoapySDR sink, a script. There is no standard framing for this; the one chosen is the one FoxSDR's own sender uses, so the pair works with no setting
// but the address, and a stream from anything else needs only to say its format and rate.
//
// ADDRESS (the text after "open-rawiq:"):
//     [tcp://|udp://|zmq://|ws://|vita49://]host:port[?key=value&key=value ...]        (ws:// may carry a path: ws://host:port/path?...)
//   tcp (the default): FoxSDR connects to host:port and reads the stream.
//   zmq: FoxSDR is a ZeroMQ SUB socket that connects to a publisher at host:port - GNU Radio's "ZMQ PUB Sink" with the address tcp://127.0.0.1:<port>, which binds there. Every message holds whole samples
//     (its last frame, when it has a topic or key frame in front). WHOLE SAMPLES matters with 16-bit or 8-bit I/Q from GNU Radio: make one item one I,Q pair (vector length 2), or it may cut a
//     message between I and Q, which FoxSDR drops rather than swap I and Q. Leave the sink's Pass Tags off.
//   ws: FoxSDR is a WebSocket client of the server at host:port: every BINARY message holds whole samples.
//     zmq and ws (source/iq_peer_transport.hpp): the other program need not be there yet, and may go and come back: FoxSDR keeps trying until the silence limit (timeout=) declares the radio lost. A message over
//     kMaxMessageBytes, one that is not whole samples and a WebSocket text message are dropped and counted (strayDatagrams()). With hdr=1 EVERY message starts with the header, as every datagram does.
//     No password and no encryption: FoxSDR connects out to the address typed, and listens for nothing.
//   vita49: FoxSDR listens on host:port over UDP (like udp: say 127.0.0.1 to hear this computer only) for VITA 49 (VRT) packets, one to a datagram (source/vita49.hpp says what is read and where the layout comes
//     from; it has met no receiver made by anyone else). fmt=s16 (default) or f32; endian=be (default, the standard's) or le; sid=<number> takes that stream identifier alone (without it: the first one heard).
//     rate=<Hz> may be left out: the rate (and the centre, when given) then come from the first context packet, waited for when the source is opened, and a later context packet with another rate ends the stream.
//     A rate that is typed is the rate. Lost packets are counted from the packets' 4-bit counter (droppedBuffers()); repeats, other streams and anything that is not a packet are dropped and counted.
//   udp: FoxSDR listens on host:port (the local address and port to bind: say 127.0.0.1 to hear this computer only; 0.0.0.0 is spelled out when it is meant) and reads datagrams.
//   fmt=u8|s16|f32     the sample format when there is no header: u8 = unsigned bytes, (u - 127.5) / 127.5 (rtl_sdr's); s16 = little-endian signed, s / 32767; f32 = little-endian IEEE single (default)
//   rate=<Hz>          the sample rate; REQUIRED without a header (1 000 to 100 000 000)
//   freq=<Hz>          the centre frequency to show (default 0; a stream has no tuner: the number is a label)
//   hdr=1              the stream carries FoxSDR's 28-byte FXIQ header (see net/iq_out.hpp): sent ONCE at the start of a TCP connection, at the start of EVERY UDP datagram. The format, the
//                      rate and the centre then come from the header (the keys above are ignored); a header that changes the format or the rate mid-stream is a fault. The first header is
//                      waited for (3 s) when the source is opened, so the rate is known before the first sample.
//   timeout=ms         how long the sender may be silent before the radio is declared lost (default 3000)
//
// ON THE WIRE (headerless): the samples, nothing else, little-endian; a TCP read may end in the middle of a sample and the rest comes with the next (the odd bytes are carried); an odd tail of a UDP
// datagram is dropped. With a header, every UDP datagram's sequence number is checked: a gap counts the datagrams missing (droppedBuffers()), a repeat or a stray datagram that is not a FXIQ one
// is dropped and counted, never fatal; a TCP stream that stops, closes or breaks is a fault with a sentence. Non-finite floats are read as zero.
//
// The pump is NetSampleSource's: one reader thread, the ring, the keep-or-discard gate, the bounded join. Nothing personal is read or kept: this is a radio's own samples.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "source/net_sample_source.hpp"

namespace cascade::source {

namespace rawiq {

enum class Format : int { None = 0, U8 = 1, S16 = 2, F32 = 3 };
// How the samples arrive: Raw (tcp:// or udp://, nothing around them), Zmtp (zmq://, a ZeroMQ SUB socket), WebSocket (ws://, binary messages).
enum class Framing : int { Raw = 0, Zmtp = 1, WebSocket = 2, Vita49 = 3 };
// The largest ZeroMQ or WebSocket message that is taken; a longer one is skipped and counted.
inline constexpr std::size_t kMaxMessageBytes = 8u * 1024u * 1024u;
inline constexpr std::size_t kHeaderBytes = 28;
inline constexpr double kMinRateHz = 1000.0;
inline constexpr double kMaxRateHz = 100e6;

struct Header {
    Format format = Format::None;
    std::uint32_t rateHz = 0;
    double centreHz = 0.0;
    std::uint32_t sequence = 0;
};

// FXIQ version 1: false (out untouched) for a short buffer, a wrong magic or version, a format outside 1..3, a rate outside [kMinRateHz, kMaxRateHz], a centre that is not finite or beyond 1e13.
bool parseHeader(const unsigned char* p, std::size_t n, Header& out);
// Bytes in one I/Q pair of this format (0 for None).
std::size_t pairBytes(Format f);
// Decodes `pairs` whole I/Q pairs (nothing is read past pairs * pairBytes(f)).
void decode(Format f, const unsigned char* bytes, std::size_t pairs, std::complex<float>* out);

struct Spec {
    bool udp = false;
    Framing framing = Framing::Raw;
    std::string path = "/";   // ws:// only
    bool littleEndian = false;       // vita49:// only: the samples' byte order (the standard's is big-endian)
    bool haveStreamId = false;       // vita49:// only: take this stream identifier alone
    std::uint32_t streamId = 0;
    std::string host;
    std::uint16_t port = 0;
    bool header = false;
    Format format = Format::F32;
    double rateHz = 0.0;
    double centreHz = 0.0;
    int timeoutMs = 3000;
};
// False with a sentence in `error` for anything the grammar above does not take (an unknown key, a missing or odd rate, a port outside 1..65535, a format that is not one of the three, ...).
bool parseSpec(const std::string& args, Spec& out, std::string& error);

}  // namespace rawiq

class RawIqNetSource : public NetSampleSource {
public:
    RawIqNetSource() = default;
    ~RawIqNetSource() override;

    const char* driverKey() const override { return "rawiq"; }
    bool open(const std::string& args) override;
    // The same with a transport the caller made (tests): the address is parsed as usual and tells the framing, the transport is used instead of connecting.
    bool openWithTransportForTest(const std::string& args, std::shared_ptr<iiod::Transport> t);
    void closeDevice() override;

    bool start() override;
    void stop() override;

    double sampleRateHz() const override;
    RateSupply rateSupply() const override { return RateSupply::NotARadio; }   // another program sends at its own pace; the rate is only declared
    bool setSampleRateHz(double hz) override;   // never: the sender decides
    double centerFrequencyHz() const override;
    bool setCenterFrequencyHz(double hz) override;   // a label: stored and reported, nothing is tuned

    std::vector<GainInfo> gains() const override { return {}; }
    bool setGainDb(const std::string&, double) override { return false; }
    double gainDb(const std::string&) const override { return 0.0; }
    bool autoGainSupported() const override { return false; }
    bool setAutoGain(bool) override { return false; }
    bool autoGain() const override { return false; }
    std::vector<std::string> antennas() const override { return {}; }
    bool setAntenna(const std::string&) override { return false; }
    std::string antenna() const override { return std::string(); }
    std::vector<double> supportedSampleRatesHz() const override;
    bool frequencyRangeHz(double&, double&) const override { return false; }

    // Datagrams or messages dropped for what they held: strays, repeats, and (zmq, ws) bad, oversize or not-whole-sample messages.
    std::uint64_t strayDatagrams() const { return stray_.load(std::memory_order_relaxed); }

private:
    struct Reader;

    bool openImpl(const std::string& args, std::shared_ptr<iiod::Transport> injected);
    bool failOpen(const std::string& why);
    void teardown();

    mutable std::mutex mutex_;
    rawiq::Spec spec_;
    rawiq::Header header_;          // the first header seen (header streams)
    double rateHz_ = 0.0;
    double centreHz_ = 0.0;
    bool declaredCentre_ = false;      // the sender said where it is (header, or freq=): a retune cannot move it
    std::string lastCentreMsg_;
    std::shared_ptr<iiod::Transport> transport_;
    std::shared_ptr<Reader> reader_;
    std::atomic<std::uint64_t> stray_{0};
};

}  // namespace cascade::source
