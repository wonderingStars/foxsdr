// hpsdr_netsearch.hpp - finding openHPSDR protocol 1 radios (Hermes, Hermes-Lite 2, ...) on the LOCAL network without typing an address (0.99.118,
// lane F2). One discovery datagram per local network, a bounded wait for the answers, and the pure rules that name a radio from its reply and
// build the arguments Hpsdr1Source::open() takes. RECEIVE ONLY: nothing here starts a stream, and nothing sets MOX.
//
// WHAT IS SENT (the owner approved exactly this, 7 Dec 2026, "Yes, automatic"): the 63-byte discovery request EF FE 02 + 60 zero bytes
// (hpsdr_protocol.hpp: buildDiscoveryRequest), as a directed broadcast to port 1024 of each local network this PC is on - an Ethernet or Wi-Fi
// adapter that is up and holds a PRIVATE address (10/8, 172.16/12, 192.168/16, 169.254/16) with a real broadcast domain (prefix 8 to 30). Nothing in
// the datagram names the person or the PC. It goes to no server of ours and never to the internet: a VPN or tunnel adapter, a public address and a
// loopback address are never used. One datagram per adapter, so normally one in all.
//
// WHICH ADAPTERS. The older Hpsdr discovery (hpsdr_source.cpp) sends to 255.255.255.255 from a wildcard socket, which Windows routes by the default
// route - and the owner's default route is a VPN, so the limited broadcast would never reach the LAN. Here each qualifying adapter gets a socket
// bound to its own address and the datagram is addressed to that network's directed broadcast, so the datagram leaves by that adapter and by no other.
//
// THE REPLY BOUND. Metis-style radios answer in milliseconds on a LAN; the wait is kNetSearchWindowMs (600 ms) after the last datagram is sent.
// A search with no private adapter sends nothing and returns at once. The caller runs this on a worker thread, never the screen or control thread.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "source/hpsdr_protocol.hpp"

namespace cascade::source::hpsdr {

constexpr int kNetSearchWindowMs = 600;
constexpr std::size_t kNetSearchMaxTargets = 16;

// One radio that answered.
struct NetworkRadio {
    std::string ip;             // the address the reply came from
    std::uint16_t port = kDevicePort;
    DiscoveryReply reply;
};

// One datagram to send: from a socket bound to `bindAddr` (port 0), to destAddr:destPort.
struct SearchTarget {
    std::string bindAddr;
    std::string destAddr;
    std::uint16_t destPort = kDevicePort;
};

// The pure rules (tested alone).
bool isLocalNetworkAddress(std::uint32_t hostOrder);  // 10/8, 172.16/12, 192.168/16, 169.254/16
std::uint32_t directedBroadcast(std::uint32_t addrHostOrder, int prefixLen);
// False for an adapter that must not be searched: a name that says VPN or tunnel (the type test is the caller's).
bool adapterNameIsTunnel(const std::string& nameOrDescription);
std::string ipv4Text(std::uint32_t hostOrder);

// The targets of this PC's real adapters (empty with no qualifying adapter, and then nothing is sent).
std::vector<SearchTarget> localSearchTargets();

// THIS COMPUTER'S OWN IPv4 NETWORKS (lane HF1): every adapter that is up, its address and prefix length. Read for one sentence on the screen (a typed address that is on
// none of them); it is sent nowhere and written nowhere.
struct LocalNet {
    std::uint32_t addr = 0;  // host order
    int prefix = 0;
};
std::vector<LocalNet> localIpv4Networks();
// True for a typed dotted address that is a public one (not private, loopback, link-local, carrier-NAT, multicast or zero) and on none of `nets`. A host name: false.
bool isOutsideOwnNetworks(const std::string& host, const std::vector<LocalNet>& nets);

struct SearchOutcome {
    std::vector<NetworkRadio> radios;  // one per MAC, in the order they answered
    int datagramsSent = 0;
    std::string problem;               // a socket that could not be used; empty otherwise (a search that found nothing is no problem)
};

// Sends one discovery request per target and collects the valid replies for `window` after the last send. `cancel` (optional) ends the wait early.
// Every datagram sent counts in networkDatagramsSent().
SearchOutcome searchNetworkRadios(const std::vector<SearchTarget>& targets, std::chrono::milliseconds window, const std::atomic<bool>* cancel = nullptr);

// The targets of a search asked for by an EMPTY typed address (Hpsdr1Source::open, lane F): the same per-adapter targets as the automatic search, so a VPN default route
// does not take the request away; empty when no adapter qualifies (the caller then falls back to the old limited broadcast). A test points it at a loopback stand-in.
std::vector<SearchTarget> typedSearchTargets();
void setTypedSearchTargetsForTest(const std::vector<SearchTarget>* targets);   // nullptr clears

// How many discovery datagrams this process has sent through searchNetworkRadios (a test counts them: the off switch must leave it unchanged).
std::uint64_t networkDatagramsSent();

// ---- naming and opening -------------------------------------------------------------------------------------------------------------------------
enum class NetProfile { Auto, Generic, HermesLite2 };

bool isHermesLite2(const DiscoveryReply& r);                    // Board_ID 0x06 (the Hermes-Lite 2 wiki page "Protocol", 0x0A "Board ID, 0x06 for HL2")
std::string radioFamilyName(const DiscoveryReply& r);           // "Hermes Lite 2", "Hermes", ..., or "openHPSDR radio (board id N)"; English, untranslated
// The args Hpsdr1Source::open takes: "hpsdr1=<ip>[:port],mac=<mac>[,profile=hl2][,rate=N]". Auto picks hl2 for a Hermes Lite 2 and nothing otherwise.
std::string openArgsFor(const NetworkRadio& r, NetProfile profile, int rateHz);

}  // namespace cascade::source::hpsdr
