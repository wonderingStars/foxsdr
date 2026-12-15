// hpsdr_netsim.hpp - a STAND-IN openHPSDR protocol 1 radio for the network-search tests and the end-to-end run (lane F2, 0.99.118). It answers the
// 63-byte discovery request with a 60-byte reply laid out as hl2_protocol.hpp / the Hermes-Lite 2 wiki page "Protocol" describe (status, MAC, gateware
// major at byte 9, Board_ID at byte 10, receivers at 0x13, gateware minor at 0x15), counts what it was sent, and on the Start command streams I/Q
// frames carrying one tone. It proves FoxSDR's code is consistent with that text, not that a real Hermes-Lite 2 behaves so: UNVERIFIED on hardware.
// Header only; binds to the address it is given (127.0.0.1 in the tests).
//
// WHO GETS THE ANSWER (lane HL1, 0.99.119; read from the Hermes-Lite 2 gateware, softerhardware/Hermes-Lite2 commit 10da726e, rtl/ethernet/network.v and
// rtl/usopenhpsdr1.v - facts only, no code taken): while the radio streams to one program, a request another program sends to port 1024 is answered to the
// STREAM's address, not to the asker, so the second program hears nothing; its Start changes nothing; a Stop from anyone stops the stream. This stand-in does
// the same. The other cases (Hold, mute, stop after a time) are shapes a program must survive, not claims about a real radio.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "src_test_net.hpp"

namespace netsim {

using srctest::Bytes;

struct SimConfig {
    std::string bindIp = "127.0.0.1";
    std::uint16_t port = 0;        // 0 = any free port
    std::uint8_t board = 0x06;
    std::uint8_t macLast = 0x77;
    std::uint8_t gatewareMajor = 73;
    std::uint8_t gatewareMinor = 2;
    bool answers = true;           // false: reads and counts, never answers (a radio that stopped answering)
    double toneHz = 9000.0;        // the tone in the baseband I/Q it streams
    std::size_t replyBytes = 60;   // less: a board whose discovery reply carries no Hermes-Lite 2 extension
};

// Why the stand-in does not serve THIS program: nobody else (None), another program holds it the Hermes-Lite 2 way and this one hears nothing (Silent), or the
// reply reaches this program with the "sending" status and no data ever does (SaysSending).
enum class Hold { None, Silent, SaysSending };

class NetSim {
public:
    explicit NetSim(const SimConfig& c = SimConfig()) : cfg_(c) {}
    ~NetSim() { stop(); }

    bool start() {
        if (!srctest::startNet()) { return false; }
        s_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s_ == srctest::kBadSock) { return false; }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        ::inet_pton(AF_INET, cfg_.bindIp.c_str(), &a.sin_addr);
        a.sin_port = ::htons(cfg_.port);
        if (::bind(s_, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) { return false; }
        srctest::SockLen len = sizeof(a);
        ::getsockname(s_, reinterpret_cast<sockaddr*>(&a), &len);
        port_ = ::ntohs(a.sin_port);
        run_.store(true);
        th_ = std::thread([this] { loop(); });
        return true;
    }
    void stop() {
        run_.store(false);
        if (th_.joinable()) { th_.join(); }
        stopStream();
        srctest::closeSock(s_);
        s_ = srctest::kBadSock;
    }
    std::uint16_t port() const { return port_; }
    std::string address() const { return cfg_.bindIp; }
    int discoveries() const { return discoveries_.load(); }
    int starts() const { return starts_.load(); }
    int stops() const { return stops_.load(); }
    int moxFrames() const { return mox_.load(); }
    int speedBits() const { return speedBits_.load(); }   // the last sample-rate code the program sent (0 48k, 1 96k, 2 192k, 3 384k)
    bool streaming() const { return streaming_.load(); }
    void setAnswers(bool on) { answers_.store(on); }
    void setStatus(std::uint8_t s) { status_.store(s); }  // 2 not sending, 3 sending
    void setHold(Hold h) { hold_.store(static_cast<int>(h)); }
    void setHoldAfter(int answered) { holdAfter_.store(answered); }   // answer this many discovery requests, then Hold::Silent (found while free, taken since)
    void setMute(bool on) { mute_.store(on); }                       // answers discovery, counts Start, never sends I/Q
    void setStopAfterMs(int ms) { stopAfterMs_.store(ms); }          // streams this long after a Start, then nothing (0 = no limit)
    int settingsFrames() const { return settings_.load(); }          // endpoint-2 packets received
    // THE FREQUENCY WORDS the program sent (lane FQ1, 0.99.120): address 2 is receiver 1's frequency and address 1 the transmitter's, in hertz, as the radio would take them.
    // 0 = none received yet. rxHistory() is every change of receiver 1's, in order: "7100000,21074000,".
    std::uint32_t rx1Hz() const { return rx1_.load(); }
    std::uint32_t txHz() const { return tx_.load(); }
    std::string rxHistory() const { std::lock_guard<std::mutex> lk(lnaMutex_); return rxHistory_; }
    int lnaCode() const { return lna_.load(); }                       // the last Hermes-Lite 2 LNA code received (address 10, direct bit): dB + 12; -1 none
    std::string lnaHistory() const { std::lock_guard<std::mutex> lk(lnaMutex_); return lnaHistory_; }   // every change of it, in order: "32,40,"
    // A reply built the way the wiki table lays it out; `len` < 60 gives a short (malformed) one.
    Bytes reply(std::size_t len = 60) const {
        Bytes r(60, 0);
        r[0] = 0xEF;
        r[1] = 0xFE;
        r[2] = (streaming_.load() || hold_.load() != 0) ? 3 : status_.load();
        const std::uint8_t mac[6] = {0x00, 0x1c, 0xc0, 0xa2, 0x13, cfg_.macLast};
        for (int i = 0; i < 6; ++i) { r[static_cast<std::size_t>(3 + i)] = mac[i]; }
        r[0x09] = cfg_.gatewareMajor;
        r[0x0A] = cfg_.board;
        r[0x13] = 1;
        r[0x14] = 0x40 | 0x05;
        r[0x15] = cfg_.gatewareMinor;
        r.resize(len);
        return r;
    }

private:
    bool readable(int ms) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s_, &rf);
        timeval tv{};
        tv.tv_usec = ms * 1000;
#if defined(_WIN32)
        return ::select(0, &rf, nullptr, nullptr, &tv) > 0;
#else
        return ::select(s_ + 1, &rf, nullptr, nullptr, &tv) > 0;
#endif
    }
    void loop() {
        while (run_.load()) {
            if (!readable(10)) { continue; }
            std::uint8_t buf[2048];
            sockaddr_in from{};
            srctest::SockLen fl = sizeof(from);
            const int n = ::recvfrom(s_, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) { continue; }
            if (n == 63 && buf[0] == 0xEF && buf[1] == 0xFE && buf[2] == 0x02) {
                const int nth = ++discoveries_;
                if (holdAfter_.load() >= 0 && nth > holdAfter_.load()) { hold_.store(static_cast<int>(Hold::Silent)); }
                if (cfg_.answers && answers_.load() && hold_.load() != static_cast<int>(Hold::Silent)) {
                    const Bytes r = reply(cfg_.replyBytes);
                    sockaddr_in to = from;
                    if (streaming_.load()) { std::lock_guard<std::mutex> lk(hm_); to = holder_; }   // a running radio answers port 1024 to its stream's address
                    ::sendto(s_, reinterpret_cast<const char*>(r.data()), static_cast<int>(r.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
                }
            } else if (n == 64 && buf[0] == 0xEF && buf[1] == 0xFE && buf[2] == 0x04) {
                if ((buf[3] & 1) != 0) {
                    ++starts_;
                    // A Start while it already runs, or while another program holds it, changes nothing.
                    if (!streaming_.load() && hold_.load() == 0 && !mute_.load()) { startStream(from); }
                } else {
                    ++stops_;
                    stopStream();
                    holdAfter_.store(-1);
                    hold_.store(0);   // a Stop from anyone stops the radio, the holder's stream included
                }
            } else if (n == 1032 && buf[0] == 0xEF && buf[1] == 0xFE && buf[2] == 0x01 && buf[3] == 0x02) {
                ++settings_;
                for (int fi = 0; fi < 2; ++fi) {
                    const std::uint8_t* f = &buf[8 + 512 * fi];
                    if (f[0] != 0x7F || f[1] != 0x7F || f[2] != 0x7F) { continue; }
                    if ((f[3] & 1) != 0) { ++mox_; }
                    if (((f[3] >> 1) & 0x3F) == 0) { speedBits_.store(f[4] & 3); }
                    const int addr = (f[3] >> 1) & 0x3F;
                    if (addr == 1 || addr == 2) {
                        const std::uint32_t word = (static_cast<std::uint32_t>(f[4]) << 24) | (static_cast<std::uint32_t>(f[5]) << 16) | (static_cast<std::uint32_t>(f[6]) << 8) | f[7];
                        if (addr == 1) { tx_.store(word); }
                        if (addr == 2 && rx1_.exchange(word) != word) {
                            std::lock_guard<std::mutex> lk(lnaMutex_);
                            rxHistory_ += std::to_string(word) + ",";
                        }
                    }
                    if (((f[3] >> 1) & 0x3F) == 10 && (f[7] & 0x40) != 0 && lna_.exchange(f[7] & 0x3F) != (f[7] & 0x3F)) {
                        std::lock_guard<std::mutex> lk(lnaMutex_);
                        lnaHistory_ += std::to_string(f[7] & 0x3F) + ",";
                    }
                }
            }
        }
    }
    void startStream(const sockaddr_in& to) {
        stopStream();
        { std::lock_guard<std::mutex> lk(hm_); holder_ = to; }
        streamRun_.store(true);
        streaming_.store(true);
        stream_ = std::thread([this, to] {
            std::uint32_t seq = 0;
            double phase = 0.0;
            int rot = 0;
            auto next = std::chrono::steady_clock::now();
            const auto began = next;
            while (streamRun_.load()) {
                const int limit = stopAfterMs_.load();
                if (limit > 0 && std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(limit)) { break; }
                const int bits = speedBits_.load();
                const int rate = bits == 3 ? 384000 : bits == 2 ? 192000 : bits == 1 ? 96000 : 48000;
                const double dphi = 2.0 * 3.14159265358979323846 * cfg_.toneHz / rate;
                Bytes p = {0xEF, 0xFE, 0x01, 0x06, static_cast<std::uint8_t>(seq >> 24), static_cast<std::uint8_t>(seq >> 16), static_cast<std::uint8_t>(seq >> 8),
                           static_cast<std::uint8_t>(seq)};
                p.resize(1032, 0);
                for (int fi = 0; fi < 2; ++fi) {
                    std::uint8_t* f = &p[8 + 512 * fi];
                    f[0] = f[1] = f[2] = 0x7F;
                    const int a = rot++ % 3;
                    f[3] = static_cast<std::uint8_t>(a << 3);
                    if (a == 0) { f[7] = 0x46; }
                    for (int k = 0; k < 63; ++k) {
                        std::uint8_t* b = f + 8 + 8 * k;
                        // WIRE ORDER of a real protocol-1 radio (HS1, 0.99.121): the FIRST 24-bit group carries the sine (the imaginary part of the
                        // standard re + j im sample: a tone ABOVE the tuned frequency) and the SECOND the cosine, as SDR++ hermes_source and Quisk read it.
                        const std::int32_t I = static_cast<std::int32_t>(std::lround(0.5 * std::sin(phase) * 8388607.0));
                        const std::int32_t Q = static_cast<std::int32_t>(std::lround(0.5 * std::cos(phase) * 8388607.0));
                        phase += dphi;
                        if (phase > 6.283185307179586) { phase -= 6.283185307179586; }
                        b[0] = static_cast<std::uint8_t>(I >> 16); b[1] = static_cast<std::uint8_t>(I >> 8); b[2] = static_cast<std::uint8_t>(I);
                        b[3] = static_cast<std::uint8_t>(Q >> 16); b[4] = static_cast<std::uint8_t>(Q >> 8); b[5] = static_cast<std::uint8_t>(Q);
                    }
                }
                ::sendto(s_, reinterpret_cast<const char*>(p.data()), static_cast<int>(p.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
                ++seq;
                // 126 samples per packet at the stream's rate: pace by the clock, so the reader sees a real-time stream.
                next += std::chrono::microseconds(static_cast<long long>(126.0 * 1e6 / rate));
                std::this_thread::sleep_until(next);
            }
            if (streamRun_.load()) { streaming_.store(false); }   // ended by stopafter: the radio is free again, as one whose stream the watchdog ended
        });
    }
    void stopStream() {
        streamRun_.store(false);
        std::lock_guard<std::mutex> lk(sm_);
        if (stream_.joinable()) { stream_.join(); }
        streaming_.store(false);
    }

    SimConfig cfg_;
    srctest::Sock s_ = srctest::kBadSock;
    std::uint16_t port_ = 0;
    std::atomic<bool> run_{false}, streamRun_{false}, streaming_{false}, answers_{true};
    std::atomic<int> discoveries_{0}, starts_{0}, stops_{0}, mox_{0}, speedBits_{2}, lna_{-1};
    std::atomic<std::uint32_t> rx1_{0}, tx_{0};
    mutable std::mutex lnaMutex_;
    std::string lnaHistory_, rxHistory_;
    std::atomic<std::uint8_t> status_{2};
    std::atomic<int> hold_{0}, holdAfter_{-1}, stopAfterMs_{0}, settings_{0};
    std::atomic<bool> mute_{false};
    sockaddr_in holder_{};
    std::mutex hm_;
    std::thread th_, stream_;
    std::mutex sm_;
};

}  // namespace netsim
