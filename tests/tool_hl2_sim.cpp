// tool_hl2_sim.cpp - the stand-in openHPSDR protocol 1 radio (hpsdr_netsim.hpp) as a program, for the end-to-end run of the local-network search and its setup screen
// (lane F2 of 0.99.118). Not a test: it never fails. It answers discovery, streams a tone on Start and writes what it was sent to a log file once a second.
//
//   tool_hl2_sim <bind ip> <port> <board id, decimal> <tone Hz> <seconds to live> <log file> [status 2|3] [mac=N] [hold=silent|says] [holdafter=N] [mute=1] [stopafter=ms] [len=N] [gw=major.minor]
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
        std::printf("usage: tool_hl2_sim <bind ip> <port> <board id> <tone Hz> <seconds> <log file> [status 2|3] [mac=N] [hold=silent|says] [holdafter=N] [mute=1] [stopafter=ms] [len=N] [gw=major.minor]\n");
        return 2;
    }
    netsim::SimConfig c;
    c.bindIp = argv[1];
    c.port = static_cast<std::uint16_t>(std::atoi(argv[2]));
    c.board = static_cast<std::uint8_t>(std::atoi(argv[3]));
    c.toneHz = std::atof(argv[4]);
    const int seconds = std::atoi(argv[5]);
    const std::string logPath = argv[6];
    std::string hold;
    int holdAfter = -1, stopAfter = 0, status = 0;
    bool mute = false;
    for (int i = 7; i < argc; ++i) {
        const std::string a = argv[i];
        const std::size_t eq = a.find('=');
        const std::string k = eq == std::string::npos ? std::string() : a.substr(0, eq);
        const std::string v = eq == std::string::npos ? a : a.substr(eq + 1);
        if (k.empty()) { status = std::atoi(v.c_str()); }
        else if (k == "mac") { c.macLast = static_cast<std::uint8_t>(std::atoi(v.c_str())); }
        else if (k == "len") { c.replyBytes = static_cast<std::size_t>(std::atoi(v.c_str())); }
        else if (k == "gw") { c.gatewareMajor = static_cast<std::uint8_t>(std::atoi(v.c_str())); const std::size_t dot = v.find('.'); if (dot != std::string::npos) { c.gatewareMinor = static_cast<std::uint8_t>(std::atoi(v.c_str() + dot + 1)); } }
        else if (k == "hold") { hold = v; }
        else if (k == "holdafter") { holdAfter = std::atoi(v.c_str()); }
        else if (k == "mute") { mute = std::atoi(v.c_str()) != 0; }
        else if (k == "stopafter") { stopAfter = std::atoi(v.c_str()); }
        else { std::printf("unknown argument %s\n", a.c_str()); return 2; }
    }
    netsim::NetSim sim(c);
    if (!sim.start()) {
        std::printf("could not bind %s:%s\n", argv[1], argv[2]);
        return 1;
    }
    if (status != 0) { sim.setStatus(static_cast<std::uint8_t>(status)); }
    if (hold == "silent") { sim.setHold(netsim::Hold::Silent); }
    if (hold == "says") { sim.setHold(netsim::Hold::SaysSending); }
    sim.setHoldAfter(holdAfter);
    sim.setMute(mute);
    sim.setStopAfterMs(stopAfter);
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (std::chrono::steady_clock::now() < end) {
        if (std::FILE* f = std::fopen(logPath.c_str(), "w")) {
            std::fprintf(f, "listening %s:%u board %d tone %.0f Hz\ndiscoveries %d\nstarts %d\nstops %d\nmox_frames %d\nstreaming %d\nspeed_bits %d\nsettings_frames %d\nlna_code %d\nlna_history %s\nrx_hz %u\ntx_hz %u\nrx_history %s\n", sim.address().c_str(), static_cast<unsigned>(sim.port()), c.board, c.toneHz,
                         sim.discoveries(), sim.starts(), sim.stops(), sim.moxFrames(), sim.streaming() ? 1 : 0, sim.speedBits(), sim.settingsFrames(), sim.lnaCode(), sim.lnaHistory().c_str(), sim.rx1Hz(), sim.txHz(), sim.rxHistory().c_str());
            std::fclose(f);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
    return 0;
}
