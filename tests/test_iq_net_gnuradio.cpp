// test_iq_net_gnuradio.cpp - NETWORK I/Q BETWEEN FoxSDR AND A REAL GNU RADIO, two processes on this computer (lane E9).
//
// OPT-IN, NEVER SILENT. It runs only when FOXSDR_GNURADIO_PYTHON names the python.exe of an INSTALLED GNU Radio (with its DLL folders on PATH);
// nothing is installed or downloaded for it. Without that it says SKIPPED and checks nothing. The other process is tests/iq_gnuradio_peer.py:
// GNU Radio's own blocks over ZeroMQ (its libzmq), TCP and UDP, every address 127.0.0.1.
//
//   1  GNU Radio ZMQ PUB Sink  -> FoxSDR zmq://   (complex float; complex 16-bit; with the sink's key set)
//   2  FoxSDR ZeroMQ output    -> GNU Radio ZMQ SUB Source     bit for bit
//   3  FoxSDR raw TCP output   -> a plain Python socket in a second process, bit for bit (NOT GNU Radio: its TCP Source does not start as a
//                                 client on Windows)
//   4  GNU Radio UDP Sink      -> FoxSDR udp://   (losses counted)
// NOT RUN: FoxSDR's UDP output into GNU Radio's UDP Source - that block cannot be told to listen on 127.0.0.1 only.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <chrono>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "iq_peer_support.hpp"
#include "net/iq_out.hpp"
#include "source/raw_iq_net_source.hpp"
#include "test_check.hpp"

#if defined(_WIN32)
#include <windows.h>
#endif

using cascade::source::RawIqNetSource;
using namespace cascade::net;
using nettest::msSince;

namespace {

constexpr int kCycle = 4096;

#if defined(_WIN32)
// The peer: a second process, ended (and never left behind) when this object goes.
struct Peer {
    PROCESS_INFORMATION pi{};
    bool ok = false;
    Peer(const std::string& python, const std::string& args) {
        const std::string script = (std::filesystem::path(__FILE__).parent_path() / "iq_gnuradio_peer.py").string();
        std::string line = "\"" + python + "\" -B \"" + script + "\" " + args;
        std::printf("   peer: %s\n", args.c_str());
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        ok = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi) != 0;
    }
    bool wait(int ms, unsigned long& code) {
        if (!ok || WaitForSingleObject(pi.hProcess, static_cast<DWORD>(ms)) != WAIT_OBJECT_0) { return false; }
        DWORD c = 1;
        GetExitCodeProcess(pi.hProcess, &c);
        code = c;
        return true;
    }
    ~Peer() {
        if (!ok) { return; }
        if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 0);
            WaitForSingleObject(pi.hProcess, 5000);
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
};

template <class F>
bool waitFor(F f, int ms) {
    const auto t0 = nettest::Clock::now();
    while (msSince(t0) < ms) {
        if (f()) { return true; }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return f();
}

std::vector<std::complex<float>> drain(RawIqNetSource& s, std::size_t want, int ms) {
    std::vector<std::complex<float>> got;
    std::vector<std::complex<float>> buf(4096);
    const auto t0 = nettest::Clock::now();
    while (got.size() < want && msSince(t0) < ms && !s.faulted()) {
        const std::size_t n = s.read(buf.data(), std::min<std::size_t>(buf.size(), want - got.size()));
        got.insert(got.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        if (n == 0) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    }
    return got;
}

// Where in the cycle a sample of the pattern sits, or -1 when it is not one of its samples (bit-exact). `scale`: 4096 for f32, 32767 for s16.
int cycleIndex(const std::complex<float>& v, bool s16) {
    for (int guess = -1; guess <= 1; ++guess) {
        const float scale = s16 ? 32767.0f : 4096.0f;
        const int k = static_cast<int>(std::lround(v.real() * scale)) + 2048 + guess;
        if (k < 0 || k >= kCycle) { continue; }
        const float i = static_cast<float>(k - 2048) / scale, q = static_cast<float>(2047 - k) / scale;
        if (v.real() == i && v.imag() == q) { return k; }
    }
    return -1;
}

// Every sample must be the pattern's, bit for bit; returns how many times the order broke (a loss), -1 for a sample that is not the pattern's.
int breaksInPattern(const std::vector<std::complex<float>>& s, bool s16) {
    int breaks = 0, last = -2;
    for (const auto& v : s) {
        const int k = cycleIndex(v, s16);
        if (k < 0) { return -1; }
        if (last >= 0 && k != (last + 1) % kCycle) { ++breaks; }
        last = k;
    }
    return breaks;
}

void gnuRadioPublishes(const std::string& python, const char* fmt, const char* key) {
    std::printf("1: GNU Radio ZMQ PUB Sink -> FoxSDR zmq:// (%s%s%s)\n", fmt, key[0] ? ", key " : "", key);
    const std::uint16_t port = iqpeer::freePort();
    Peer peer(python, "pub " + std::to_string(port) + " " + fmt + (key[0] ? std::string(" ") + key : std::string()));
    CHECK(peer.ok);
    RawIqNetSource src;
    CHECK(src.open("zmq://127.0.0.1:" + std::to_string(port) + "?rate=48000&timeout=60000&fmt=" + fmt));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    const auto got = drain(src, 48000, 45000);
    const int breaks = breaksInPattern(got, std::strcmp(fmt, "s16") == 0);
    std::printf("   %zu samples, %d break(s) in the order, %llu bad message(s), %llu lost in FoxSDR\n", got.size(), breaks,
                static_cast<unsigned long long>(src.strayDatagrams()), static_cast<unsigned long long>(src.droppedBuffers()));
    CHECK(got.size() == 48000);
    CHECK(breaks == 0);
    CHECK(src.strayDatagrams() == 0);
    CHECK(!src.faulted());
    src.closeDevice();
}

void gnuRadioReceives(const std::string& python, bool zmq) {
    std::printf("%s\n", zmq ? "2: FoxSDR ZeroMQ output -> GNU Radio ZMQ SUB Source" : "3: FoxSDR raw TCP output -> a plain Python TCP client (second process)");
    IqOutConfig cfg;
    cfg.format = IqFormat::F32;
    cfg.framing = zmq ? IqFraming::Zmtp : IqFraming::Raw;
    cfg.tcp.port = 0;
    cfg.tcp.clientQueueBytes = 8 << 20;
    cfg.tcp.ringBytes = 16 << 20;
    IqOut out(cfg);
    std::string err;
    CHECK(out.start(err));
    if (!out.running()) { std::printf("   %s\n", err.c_str()); return; }
    const std::size_t n = 200000;
    std::mt19937 rng(2026);
    std::uniform_real_distribution<float> d(-1.0f, 1.0f);
    std::vector<float> iq(n * 2);
    for (float& x : iq) { x = d(rng); }
    const std::filesystem::path file = std::filesystem::temp_directory_path() / (zmq ? "foxsdr_gr_sub.cf32" : "foxsdr_gr_tcp.cf32");
    std::error_code ec;
    std::filesystem::remove(file, ec);
    Peer peer(python, std::string(zmq ? "sub " : "tcp ") + std::to_string(out.tcpPort()) + " \"" + file.string() + "\" " + std::to_string(n));
    CHECK(peer.ok);
    // wait until GNU Radio is connected (ZeroMQ: and has subscribed)
    const bool listening = waitFor([&] { return out.stats().tcp.ready == 1; }, 60000);
    CHECK(listening);
    if (!listening) { return; }
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // paced in blocks, as a radio hands them over
    for (std::size_t done = 0; done < n; done += 4096) {
        const std::size_t k = std::min<std::size_t>(4096, n - done);
        CHECK(out.submit(iq.data() + 2 * done, k) == k);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    unsigned long code = 99;
    const bool finished = peer.wait(30000, code);
    CHECK(finished && code == 0);
    std::ifstream in(file, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const IqStats st = out.stats();
    std::printf("   the other process wrote %zu octets (sent %zu); messages dropped for a slow listener %llu\n", bytes.size(), n * 8,
                static_cast<unsigned long long>(st.tcp.clientRecordsDropped));
    CHECK(bytes.size() == n * 8);
    CHECK(bytes.size() == n * 8 && std::memcmp(bytes.data(), iq.data(), n * 8) == 0);   // bit for bit (no NaN or infinity went in)
    out.stop();
    in.close();
    std::filesystem::remove(file, ec);
}

void gnuRadioSendsUdp(const std::string& python) {
    std::printf("4: GNU Radio UDP Sink -> FoxSDR udp://\n");
    const std::uint16_t port = iqpeer::freePort();
    RawIqNetSource src;
    CHECK(src.open("udp://127.0.0.1:" + std::to_string(port) + "?rate=48000&fmt=f32&timeout=60000"));
    if (!src.isOpen()) { std::printf("   %s\n", src.lastError()); return; }
    CHECK(src.start());
    Peer peer(python, "udp " + std::to_string(port));
    CHECK(peer.ok);
    const auto got = drain(src, 48000, 45000);
    const int breaks = breaksInPattern(got, false);
    std::printf("   %zu samples, %d break(s) in the order (a headerless UDP stream cannot name what it lost)\n", got.size(), breaks);
    CHECK(got.size() == 48000);
    CHECK(breaks >= 0 && breaks <= 5);
    src.closeDevice();
}
#endif

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char* python = std::getenv("FOXSDR_GNURADIO_PYTHON");
#if defined(_WIN32)
    if (python != nullptr && python[0] != '\0') {
        gnuRadioPublishes(python, "f32", "");
        gnuRadioPublishes(python, "s16", "");
        gnuRadioPublishes(python, "f32", "iq");
        gnuRadioReceives(python, true);
        gnuRadioReceives(python, false);
        gnuRadioSendsUdp(python);
        return testSummary("test_iq_net_gnuradio");
    }
#endif
    (void)python;
    ++g_checksSkipped;
    std::printf("SKIPPED: set FOXSDR_GNURADIO_PYTHON to the python.exe of an installed GNU Radio (its DLL folders on PATH) to run this; nothing was checked\n");
    return testSummary("test_iq_net_gnuradio");
}
