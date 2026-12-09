// test_hpsdr_netsearch.cpp - the search for openHPSDR protocol 1 radios on the local network (src/source/hpsdr_netsearch.*, lane F2 of 0.99.118):
// the row a discovery reply makes, the unknown board that is still listed, an in-use radio, a malformed reply, no answer inside the bound, two radios,
// one radio seen twice, the datagram count, and the pure address rules. Against STAND-IN radios on loopback (tests/hpsdr_netsim.hpp): UNVERIFIED on a
// real Hermes-Lite 2.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <chrono>
#include <string>
#include <vector>

#include "hpsdr_netsim.hpp"
#include "source/hpsdr1_source.hpp"
#include "source/hpsdr_netsearch.hpp"
#include "test_check.hpp"

namespace hp = cascade::source::hpsdr;
using netsim::NetSim;
using netsim::SimConfig;

namespace {

hp::SearchTarget toSim(const NetSim& s) { return {"127.0.0.1", "127.0.0.1", s.port()}; }

void testPureRules() {
    CHECK(hp::isLocalNetworkAddress(0x0A000001u) && hp::isLocalNetworkAddress(0xC0A80101u) && hp::isLocalNetworkAddress(0xAC100001u));
    CHECK(hp::isLocalNetworkAddress(0xAC1FFFFEu) && hp::isLocalNetworkAddress(0xA9FE0101u));
    CHECK(!hp::isLocalNetworkAddress(0x7F000001u));   // loopback
    CHECK(!hp::isLocalNetworkAddress(0xAC200001u));   // 172.32.x.x is public
    CHECK(!hp::isLocalNetworkAddress(0x08080808u));   // a public address
    CHECK(!hp::isLocalNetworkAddress(0x64400001u));   // 100.64/10 (carrier NAT, many VPNs): not a LAN
    CHECK(hp::directedBroadcast(0xC0A80114u, 24) == 0xC0A801FFu && hp::directedBroadcast(0x0A010203u, 8) == 0x0AFFFFFFu);
    CHECK(hp::directedBroadcast(0xC0A80114u, 22) == 0xC0A803FFu);
    CHECK(hp::ipv4Text(0xC0A80114u) == "192.168.1.20");
    CHECK(hp::adapterNameIsTunnel("Mullvad VPN") && hp::adapterNameIsTunnel("Wintun Userspace Tunnel") && hp::adapterNameIsTunnel("TAP-Windows Adapter V9"));
    CHECK(hp::adapterNameIsTunnel("Tailscale") && !hp::adapterNameIsTunnel("Ethernet") && !hp::adapterNameIsTunnel("Intel(R) Wi-Fi 6 AX201 160MHz"));
    // the real adapters: whatever this PC has, every target is a private, bounded-prefix LAN address with a directed broadcast beside it, never loopback
    for (const hp::SearchTarget& t : hp::localSearchTargets()) {
        unsigned a = 0, b = 0, c = 0, d = 0;
        CHECK(std::sscanf(t.bindAddr.c_str(), "%u.%u.%u.%u", &a, &b, &c, &d) == 4);
        CHECK(hp::isLocalNetworkAddress((a << 24) | (b << 16) | (c << 8) | d));
        CHECK(t.destPort == 1024 && t.destAddr != "255.255.255.255" && t.destAddr != t.bindAddr && t.destAddr.size() >= 7);
    }
}

void testNaming() {
    hp::DiscoveryReply r;
    r.boardId = 0x06;
    CHECK(hp::isHermesLite2(r) && hp::radioFamilyName(r) == "Hermes Lite 2");
    r.boardId = 0x01;
    CHECK(!hp::isHermesLite2(r) && hp::radioFamilyName(r) == "Hermes");
    r.boardId = 0x05;
    CHECK(hp::radioFamilyName(r) == "Orion");
    r.boardId = 0x0A;  // not in our table: still named, never dropped
    CHECK(hp::radioFamilyName(r) == "openHPSDR radio (board id 10)");
    r.boardId = 0xFF;
    CHECK(hp::radioFamilyName(r) == "openHPSDR radio (board id 255)");
    hp::NetworkRadio n;
    n.ip = "192.168.1.20";
    n.reply = r;
    n.reply.mac = {0x00, 0x1c, 0xc0, 0xa2, 0x13, 0x77};
    // an unknown board opens with the generic profile (no profile word), unless the person chose the Hermes Lite 2 profile by hand
    CHECK(hp::openArgsFor(n, hp::NetProfile::Auto, 0) == "hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77");
    CHECK(hp::openArgsFor(n, hp::NetProfile::HermesLite2, 96000) == "hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2,rate=96000");
    CHECK(hp::openArgsFor(n, hp::NetProfile::Generic, 0).find("profile") == std::string::npos);
    n.reply.boardId = 0x06;
    CHECK(hp::openArgsFor(n, hp::NetProfile::Auto, 0) == "hpsdr1=192.168.1.20,mac=00:1c:c0:a2:13:77,profile=hl2");
    CHECK(hp::openArgsFor(n, hp::NetProfile::Generic, 0).find("profile") == std::string::npos);
    n.port = 2000;
    CHECK(hp::openArgsFor(n, hp::NetProfile::Auto, 0).rfind("hpsdr1=192.168.1.20:2000,", 0) == 0);
}

// THE ROW APPEARS FROM A DISCOVERY REPLY.
void testRowFromReply() {
    NetSim sim;
    CHECK(sim.start());
    const std::uint64_t before = hp::networkDatagramsSent();
    const hp::SearchOutcome o = hp::searchNetworkRadios({toSim(sim)}, std::chrono::milliseconds(400));
    CHECK(o.datagramsSent == 1 && hp::networkDatagramsSent() == before + 1);
    CHECK(o.radios.size() == 1);
    if (o.radios.size() != 1) { return; }
    const hp::NetworkRadio& r = o.radios[0];
    CHECK(r.ip == "127.0.0.1" && r.port == sim.port());
    CHECK(hp::radioFamilyName(r.reply) == "Hermes Lite 2" && hp::isHermesLite2(r.reply));
    CHECK(r.reply.codeVersion == 73 && !r.reply.sending && r.reply.macText() == "00:1c:c0:a2:13:77");
    CHECK(hp::openArgsFor(r, hp::NetProfile::Auto, 0) == "hpsdr1=127.0.0.1:" + std::to_string(sim.port()) + ",mac=00:1c:c0:a2:13:77,profile=hl2");
    CHECK(sim.discoveries() == 1);
}

// NO ANSWER ADDS NOTHING, AND THE SEARCH ENDS INSIDE THE BOUND.
void testNoAnswer() {
    SimConfig c;
    c.answers = false;
    NetSim sim(c);
    CHECK(sim.start());
    const auto t0 = std::chrono::steady_clock::now();
    const hp::SearchOutcome o = hp::searchNetworkRadios({toSim(sim)}, std::chrono::milliseconds(hp::kNetSearchWindowMs));
    const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(o.radios.empty() && o.problem.empty() && o.datagramsSent == 1);
    CHECK(took >= hp::kNetSearchWindowMs - 20);
    CHECK(took < hp::kNetSearchWindowMs + 400);
    // no target at all: nothing is sent and it returns at once
    const std::uint64_t before = hp::networkDatagramsSent();
    const auto t1 = std::chrono::steady_clock::now();
    const hp::SearchOutcome none = hp::searchNetworkRadios({}, std::chrono::milliseconds(hp::kNetSearchWindowMs));
    CHECK(none.radios.empty() && none.datagramsSent == 0 && hp::networkDatagramsSent() == before);
    CHECK(std::chrono::steady_clock::now() - t1 < std::chrono::milliseconds(100));
    // a cancel ends the wait early
    std::atomic<bool> cancel{true};
    const auto t2 = std::chrono::steady_clock::now();
    hp::searchNetworkRadios({toSim(sim)}, std::chrono::milliseconds(2000), &cancel);
    CHECK(std::chrono::steady_clock::now() - t2 < std::chrono::milliseconds(300));
}

void testTwoRadiosAndDuplicates() {
    SimConfig a, b;
    a.macLast = 0x01;
    b.macLast = 0x02;
    b.board = 0x01;
    NetSim s1(a), s2(b);
    CHECK(s1.start() && s2.start());
    const hp::SearchOutcome o = hp::searchNetworkRadios({toSim(s1), toSim(s2)}, std::chrono::milliseconds(400));
    CHECK(o.datagramsSent == 2 && o.radios.size() == 2);
    if (o.radios.size() == 2) {
        const bool order = o.radios[0].reply.macText() < o.radios[1].reply.macText();
        const hp::NetworkRadio& first = order ? o.radios[0] : o.radios[1];
        const hp::NetworkRadio& second = order ? o.radios[1] : o.radios[0];
        CHECK(hp::radioFamilyName(first.reply) == "Hermes Lite 2" && hp::radioFamilyName(second.reply) == "Hermes");
        CHECK(first.port != second.port);
    }
    // one radio answering through two adapters of one LAN is one row (by MAC)
    const hp::SearchOutcome dup = hp::searchNetworkRadios({toSim(s1), toSim(s1)}, std::chrono::milliseconds(400));
    CHECK(dup.datagramsSent == 2 && dup.radios.size() == 1);
}

void testInUseAndUnknownBoard() {
    SimConfig c;
    c.board = 0x0A;  // a board id we do not know (a Hermes Lite derivative may say anything)
    NetSim sim(c);
    CHECK(sim.start());
    sim.setStatus(3);  // 3 = already sending to another program
    const hp::SearchOutcome o = hp::searchNetworkRadios({toSim(sim)}, std::chrono::milliseconds(400));
    CHECK(o.radios.size() == 1);  // UNKNOWN BOARD IDS ARE LISTED, NOT DROPPED
    if (o.radios.size() == 1) {
        CHECK(o.radios[0].reply.sending);
        CHECK(hp::radioFamilyName(o.radios[0].reply) == "openHPSDR radio (board id 10)");
        CHECK(!hp::isHermesLite2(o.radios[0].reply));
    }
}

// A MALFORMED REPLY IS IGNORED, and a good radio after it is still found.
void testMalformedReply() {
    // a raw UDP "radio" that answers with junk first, then a short reply, a wrong-magic reply, a bad-status reply, then a valid one
    srctest::UdpSock junk;
    CHECK(junk.open());
    std::atomic<bool> run{true};
    std::thread th([&] {
        srctest::Bytes d;
        std::uint16_t from = 0;
        while (run.load()) {
            if (!junk.recvFrom(run, d, from)) { continue; }
            NetSim helper;  // only for its reply layout
            srctest::Bytes good = helper.reply();
            srctest::Bytes shortR = helper.reply(8);
            srctest::Bytes wrongMagic = good;
            wrongMagic[0] = 0x00;
            srctest::Bytes badStatus = good;
            badStatus[2] = 0x07;
            const unsigned char text[] = "hello";
            junk.sendTo(from, text, sizeof(text));
            junk.sendTo(from, shortR.data(), shortR.size());
            junk.sendTo(from, wrongMagic.data(), wrongMagic.size());
            junk.sendTo(from, badStatus.data(), badStatus.size());
            junk.sendTo(from, good.data(), good.size());
        }
    });
    const hp::SearchOutcome o = hp::searchNetworkRadios({{"127.0.0.1", "127.0.0.1", junk.port()}}, std::chrono::milliseconds(500));
    run.store(false);
    th.join();
    CHECK(o.radios.size() == 1);  // only the one valid reply, nothing from the malformed ones
}

void testSwitchOffSendsNothingAtThisLevel() {
    // The module itself has no switch (the engine owns it, test_engine_net_radios); this pins that an EMPTY target list is the "send nothing" form the
    // engine uses, and that the process counter does not move.
    const std::uint64_t before = hp::networkDatagramsSent();
    hp::searchNetworkRadios({}, std::chrono::milliseconds(50));
    CHECK(hp::networkDatagramsSent() == before);
}

// Lane F's typed-EMPTY-address open (hpsdr1=) searches through the per-adapter transport, not a limited broadcast from the wildcard address (which a VPN default
// route takes away from the LAN): the one datagram per target is counted by networkDatagramsSent(), and the choice among the answers is lane F's own.
void testEmptyAddressUsesThePerAdapterSearch() {
    {
        NetSim sim;
        CHECK(sim.start());
        const std::vector<hp::SearchTarget> targets{toSim(sim)};
        hp::setTypedSearchTargetsForTest(&targets);
        const std::uint64_t before = hp::networkDatagramsSent();
        cascade::source::Hpsdr1Source src;
        CHECK(src.open("hpsdr1="));
        CHECK(hp::networkDatagramsSent() == before + 1);   // one datagram, from the per-adapter search
        CHECK(sim.discoveries() >= 1);
        src.closeDevice();
        hp::setTypedSearchTargetsForTest(nullptr);
    }
    {
        // nobody answers: the plain sentence, and the datagram still went out the per-adapter way
        SimConfig cfg;
        cfg.answers = false;
        NetSim silent(cfg);
        CHECK(silent.start());
        const std::vector<hp::SearchTarget> targets{toSim(silent)};
        hp::setTypedSearchTargetsForTest(&targets);
        const std::uint64_t before = hp::networkDatagramsSent();
        cascade::source::Hpsdr1Source src;
        CHECK(!src.open("hpsdr1=,timeout=300"));
        CHECK(std::string(src.lastError()).find("no HPSDR radio answered on this network") != std::string::npos);
        CHECK(hp::networkDatagramsSent() == before + 1);
        hp::setTypedSearchTargetsForTest(nullptr);
    }
    {
        // two answer: lane F's refusal lists them and asks for an address
        SimConfig c2;
        c2.macLast = 0x78;
        NetSim a, b(c2);
        CHECK(a.start() && b.start());
        const std::vector<hp::SearchTarget> targets{toSim(a), toSim(b)};
        hp::setTypedSearchTargetsForTest(&targets);
        cascade::source::Hpsdr1Source src;
        CHECK(!src.open("hpsdr1="));
        CHECK(std::string(src.lastError()).find("2 HPSDR radios answered") != std::string::npos);
        hp::setTypedSearchTargetsForTest(nullptr);
    }
}

}  // namespace

// (lane HF1) which typed addresses are said to be off this computer's networks: a rule on the screen only, nothing is refused and nothing is sent
void testOutsideOwnNetworks() {
    const std::vector<hp::LocalNet> nets = {{0xC0A80105u, 24}, {0xCB007105u, 24}};   // 192.168.1.5/24 and a public network 203.0.113.5/24
    CHECK(hp::isOutsideOwnNetworks("198.51.100.20", nets));
    CHECK(hp::isOutsideOwnNetworks("8.8.8.8", nets));
    CHECK(hp::isOutsideOwnNetworks("8.8.8.8", {}));                 // the networks could not be read: a public address is still a public one
    CHECK(!hp::isOutsideOwnNetworks("203.0.113.77", nets));         // public, and on one of this computer's networks
    for (const char* ordinary : {"192.168.1.20", "192.168.77.1", "10.1.2.3", "172.16.0.9", "172.31.255.1", "169.254.9.9", "127.0.0.1", "100.64.0.1", "100.127.255.1",
                                 "0.0.0.0", "224.0.0.1", "255.255.255.255"}) {
        CHECK(!hp::isOutsideOwnNetworks(ordinary, nets));
    }
    CHECK(hp::isOutsideOwnNetworks("172.32.0.1", nets) && hp::isOutsideOwnNetworks("100.128.0.1", nets));   // just past the private ranges
    for (const char* notAnAddress : {"", "radio.example.org", "shack-pi", "192.168.1", "198.51.100.256", "2001:db8::1"}) { CHECK(!hp::isOutsideOwnNetworks(notAnAddress, nets)); }
    CHECK(hp::isOutsideOwnNetworks("198.51.100.20", {{0x00000000u, 0}}));   // a prefix of nothing is not a network that holds everything
}

int main() {
    testPureRules();
    testNaming();
    testRowFromReply();
    testNoAnswer();
    testTwoRadiosAndDuplicates();
    testInUseAndUnknownBoard();
    testMalformedReply();
    testSwitchOffSendsNothingAtThisLevel();
    testEmptyAddressUsesThePerAdapterSearch();
    testOutsideOwnNetworks();
    return testSummary("test_hpsdr_netsearch");
}
