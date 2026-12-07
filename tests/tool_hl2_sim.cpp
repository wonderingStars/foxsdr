// tool_hl2_sim.cpp - the stand-in openHPSDR protocol 1 radio (hpsdr_netsim.hpp) as a program, for the end-to-end run of the local-network search and its setup screen
// (lane F2 of 0.99.118). Not a test: it never fails. It answers discovery, streams a tone on Start and writes what it was sent to a log file once a second.
//
//   tool_hl2_sim <bind ip> <port> <board id, decimal> <tone Hz> <seconds to live> <log file> [status 2|3]
//
// UNVERIFIED against a real Hermes-Lite 2: this proves FoxSDR is consistent with the protocol text the stand-in was written from, no more.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "hpsdr_netsim.hpp"
#include "source/hpsdr_netsearch.hpp"

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--list-targets") {   // the networks a real search would use on this PC (nothing is sent)
        for (const cascade::source::hpsdr::SearchTarget& t : cascade::source::hpsdr::localSearchTargets()) { std::printf("from %s to %s:%u\n", t.bindAddr.c_str(), t.destAddr.c_str(), static_cast<unsigned>(t.destPort)); }
        return 0;
    }
    if (argc < 7) {
        std::printf("usage: tool_hl2_sim <bind ip> <port> <board id> <tone Hz> <seconds> <log file> [status 2|3]\n");
        return 2;
    }
    netsim::SimConfig c;
    c.bindIp = argv[1];
    c.port = static_cast<std::uint16_t>(std::atoi(argv[2]));
    c.board = static_cast<std::uint8_t>(std::atoi(argv[3]));
    c.toneHz = std::atof(argv[4]);
    const int seconds = std::atoi(argv[5]);
    const std::string logPath = argv[6];
    netsim::NetSim sim(c);
    if (!sim.start()) {
        std::printf("could not bind %s:%s\n", argv[1], argv[2]);
        return 1;
    }
    if (argc > 7) { sim.setStatus(static_cast<std::uint8_t>(std::atoi(argv[7]))); }
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (std::FILE* f = std::fopen(logPath.c_str(), "w")) {
            std::fprintf(f, "listening %s:%u board %d tone %.0f Hz\ndiscoveries %d\nstarts %d\nstops %d\nmox_frames %d\nstreaming %d\nspeed_bits %d\n", sim.address().c_str(), static_cast<unsigned>(sim.port()), c.board, c.toneHz,
                         sim.discoveries(), sim.starts(), sim.stops(), sim.moxFrames(), sim.streaming() ? 1 : 0, sim.speedBits());
            std::fclose(f);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return 0;
}
