// hpsdr_netsearch.cpp - see hpsdr_netsearch.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/hpsdr_netsearch.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
// (winsock2.h first)
#include <iphlpapi.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "iphlpapi.lib")
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace cascade::source::hpsdr {

namespace {

#if defined(_WIN32)
using SockT = SOCKET;
const SockT kBad = INVALID_SOCKET;
void closeS(SockT s) { ::closesocket(s); }
bool netUp() {
    static const bool ok = [] {
        WSADATA d{};
        return ::WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}
using SockLen = int;
#else
using SockT = int;
const SockT kBad = -1;
void closeS(SockT s) { ::close(s); }
bool netUp() { return true; }
using SockLen = socklen_t;
#endif

std::atomic<std::uint64_t> g_sent{0};

std::string lower(std::string s) {
    for (char& c : s) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }
    return s;
}

}  // namespace

bool isLocalNetworkAddress(std::uint32_t a) {
    const std::uint32_t b0 = a >> 24, b1 = (a >> 16) & 0xFFu;
    if (b0 == 10) { return true; }
    if (b0 == 172 && b1 >= 16 && b1 <= 31) { return true; }
    if (b0 == 192 && b1 == 168) { return true; }
    if (b0 == 169 && b1 == 254) { return true; }
    return false;
}

std::uint32_t directedBroadcast(std::uint32_t addr, int prefixLen) {
    if (prefixLen < 0 || prefixLen > 32) { return 0xFFFFFFFFu; }
    const std::uint32_t mask = prefixLen == 0 ? 0u : (0xFFFFFFFFu << (32 - prefixLen));
    return (addr & mask) | ~mask;
}

bool adapterNameIsTunnel(const std::string& nameOrDescription) {
    const std::string n = lower(nameOrDescription);
    static const char* const kWords[] = {"vpn", "tap-", "tap ", "wireguard", "mullvad", "tailscale", "zerotier", "wintun", "tunnel", "hamachi",
                                         "openvpn", "nordlynx", "proton", "pangp", "anyconnect"};
    for (const char* w : kWords) {
        if (n.find(w) != std::string::npos) { return true; }
    }
    return false;
}

std::string ipv4Text(std::uint32_t a) {
    char b[24];
    std::snprintf(b, sizeof(b), "%u.%u.%u.%u", (a >> 24) & 0xFFu, (a >> 16) & 0xFFu, (a >> 8) & 0xFFu, a & 0xFFu);
    return b;
}

std::vector<SearchTarget> localSearchTargets() {
    std::vector<SearchTarget> out;
    auto add = [&out](std::uint32_t addr, int prefix) {
        if (out.size() >= kNetSearchMaxTargets) { return; }
        if (!isLocalNetworkAddress(addr) || prefix < 8 || prefix > 30) { return; }
        SearchTarget t;
        t.bindAddr = ipv4Text(addr);
        t.destAddr = ipv4Text(directedBroadcast(addr, prefix));
        t.destPort = kDevicePort;
        for (const SearchTarget& e : out) {
            if (e.bindAddr == t.bindAddr) { return; }
        }
        out.push_back(t);
    };
#if defined(_WIN32)
    ULONG len = 0;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (::GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &len) != ERROR_BUFFER_OVERFLOW || len == 0) { return out; }
    std::vector<unsigned char> buf(len + 1024);
    IP_ADAPTER_ADDRESSES* head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    len = static_cast<ULONG>(buf.size());
    if (::GetAdaptersAddresses(AF_INET, flags, nullptr, head, &len) != NO_ERROR) { return out; }
    for (IP_ADAPTER_ADDRESSES* a = head; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) { continue; }
        // Ethernet (6, 62, 69, 117) and Wi-Fi (71) only: tunnels, PPP, loopback and software adapters are never searched.
        if (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211 && a->IfType != 62 && a->IfType != 69 && a->IfType != 117) { continue; }
        char friendly[256] = {0}, desc[256] = {0};
        ::WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, friendly, sizeof(friendly) - 1, nullptr, nullptr);
        ::WideCharToMultiByte(CP_UTF8, 0, a->Description, -1, desc, sizeof(desc) - 1, nullptr, nullptr);
        if (adapterNameIsTunnel(friendly) || adapterNameIsTunnel(desc)) { continue; }
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET) { continue; }
            const sockaddr_in* sa = reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr);
            add(ntohl(sa->sin_addr.s_addr), static_cast<int>(u->OnLinkPrefixLength));
        }
    }
#else
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) { return out; }
    for (ifaddrs* i = list; i != nullptr; i = i->ifa_next) {
        if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET || i->ifa_netmask == nullptr) { continue; }
        if ((i->ifa_flags & IFF_UP) == 0 || (i->ifa_flags & IFF_LOOPBACK) != 0 || (i->ifa_flags & IFF_POINTOPOINT) != 0 || (i->ifa_flags & IFF_BROADCAST) == 0) { continue; }
        if (i->ifa_name != nullptr && adapterNameIsTunnel(i->ifa_name)) { continue; }
        const std::uint32_t addr = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr);
        const std::uint32_t mask = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr);
        int prefix = 0;
        for (std::uint32_t m = mask; (m & 0x80000000u) != 0; m <<= 1) { ++prefix; }
        add(addr, prefix);
    }
    ::freeifaddrs(list);
#endif
    return out;
}

std::vector<LocalNet> localIpv4Networks() {
    std::vector<LocalNet> out;
#if defined(_WIN32)
    ULONG len = 0;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    if (::GetAdaptersAddresses(AF_INET, flags, nullptr, nullptr, &len) != ERROR_BUFFER_OVERFLOW || len == 0) { return out; }
    std::vector<unsigned char> buf(len + 1024);
    IP_ADAPTER_ADDRESSES* head = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    len = static_cast<ULONG>(buf.size());
    if (::GetAdaptersAddresses(AF_INET, flags, nullptr, head, &len) != NO_ERROR) { return out; }
    for (IP_ADAPTER_ADDRESSES* a = head; a != nullptr; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) { continue; }
        for (IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->Address.lpSockaddr == nullptr || u->Address.lpSockaddr->sa_family != AF_INET) { continue; }
            out.push_back({ntohl(reinterpret_cast<const sockaddr_in*>(u->Address.lpSockaddr)->sin_addr.s_addr), static_cast<int>(u->OnLinkPrefixLength)});
        }
    }
#else
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0) { return out; }
    for (ifaddrs* i = list; i != nullptr; i = i->ifa_next) {
        if (i->ifa_addr == nullptr || i->ifa_addr->sa_family != AF_INET || i->ifa_netmask == nullptr || (i->ifa_flags & IFF_UP) == 0) { continue; }
        int prefix = 0;
        for (std::uint32_t m = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr); (m & 0x80000000u) != 0; m <<= 1) { ++prefix; }
        out.push_back({ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr.s_addr), prefix});
    }
    ::freeifaddrs(list);
#endif
    return out;
}

bool isOutsideOwnNetworks(const std::string& host, const std::vector<LocalNet>& nets) {
    in_addr parsed{};
    if (::inet_pton(AF_INET, host.c_str(), &parsed) != 1) { return false; }
    const std::uint32_t a = ntohl(parsed.s_addr);
    const std::uint32_t first = a >> 24;
    if (isLocalNetworkAddress(a) || first == 0 || first == 127 || first >= 224 || (a & 0xFFC00000u) == 0x64400000u) { return false; }   // 100.64/10: carrier NAT and many VPNs
    for (const LocalNet& n : nets) {
        if (n.prefix < 8 || n.prefix > 32) { continue; }
        const std::uint32_t mask = 0xFFFFFFFFu << (32 - n.prefix);
        if ((a & mask) == (n.addr & mask)) { return false; }
    }
    return true;
}

std::uint64_t networkDatagramsSent() { return g_sent.load(); }

SearchOutcome searchNetworkRadios(const std::vector<SearchTarget>& targets, std::chrono::milliseconds window, const std::atomic<bool>* cancel) {
    SearchOutcome out;
    if (targets.empty()) { return out; }
    if (!netUp()) { out.problem = "the network could not be started"; return out; }
    const std::vector<std::uint8_t> req = buildDiscoveryRequest();
    std::vector<SockT> socks;
    for (const SearchTarget& t : targets) {
        if (socks.size() >= kNetSearchMaxTargets) { break; }
        const SockT s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == kBad) { out.problem = "could not open a UDP socket"; continue; }
        sockaddr_in me{};
        me.sin_family = AF_INET;
        if (::inet_pton(AF_INET, t.bindAddr.c_str(), &me.sin_addr) != 1 || ::bind(s, reinterpret_cast<sockaddr*>(&me), sizeof(me)) != 0) {
            closeS(s);
            out.problem = "could not bind a UDP socket";
            continue;
        }
        int yes = 1;
        ::setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = ::htons(t.destPort);
        if (::inet_pton(AF_INET, t.destAddr.c_str(), &to.sin_addr) != 1) {
            closeS(s);
            continue;
        }
        if (::sendto(s, reinterpret_cast<const char*>(req.data()), static_cast<int>(req.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to)) !=
            static_cast<int>(req.size())) {
            closeS(s);
            out.problem = "could not send the discovery request";
            continue;
        }
        g_sent.fetch_add(1);
        ++out.datagramsSent;
        socks.push_back(s);
    }
    std::set<std::string> seen;  // by MAC: one radio on two adapters of one LAN is one row
    const auto end = std::chrono::steady_clock::now() + window;
    while (!socks.empty()) {
        if (cancel != nullptr && cancel->load(std::memory_order_relaxed)) { break; }
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now());
        if (left.count() <= 0) { break; }
        const long slice = static_cast<long>(std::min<long long>(left.count(), 50));  // short slices so a cancel is noticed
        fd_set rf;
        FD_ZERO(&rf);
        SockT maxFd = 0;
        for (const SockT s : socks) {
            FD_SET(s, &rf);
            if (s > maxFd) { maxFd = s; }
        }
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = slice * 1000;
#if defined(_WIN32)
        const int r = ::select(0, &rf, nullptr, nullptr, &tv);
#else
        const int r = ::select(static_cast<int>(maxFd) + 1, &rf, nullptr, nullptr, &tv);
#endif
        if (r <= 0) { continue; }
        for (const SockT s : socks) {
            if (!FD_ISSET(s, &rf)) { continue; }
            std::uint8_t buf[2048];
            sockaddr_in from{};
            SockLen fl = sizeof(from);
            const int n = ::recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
            if (n <= 0) { continue; }
            DiscoveryReply rep;
            if (!parseDiscoveryReply(buf, static_cast<std::size_t>(n), rep)) { continue; }  // not a discovery reply (or malformed): ignored
            if (!seen.insert(rep.macText()).second) { continue; }
            NetworkRadio nr;
            nr.ip = ipv4Text(ntohl(from.sin_addr.s_addr));
            nr.port = ntohs(from.sin_port);
            nr.reply = rep;
            out.radios.push_back(nr);
        }
    }
    for (const SockT s : socks) { closeS(s); }
    return out;
}

bool isHermesLite2(const DiscoveryReply& r) { return r.boardId == 0x06; }

std::string radioFamilyName(const DiscoveryReply& r) {
    switch (r.boardId) {
        case 0x00: return "Metis";
        case 0x01: return "Hermes";
        case 0x02: return "Griffin";
        case 0x04: return "Angelia";
        case 0x05: return "Orion";
        case 0x06: return "Hermes Lite 2";
        default: break;
    }
    return "openHPSDR radio (board id " + std::to_string(static_cast<int>(r.boardId)) + ")";
}

std::string openArgsFor(const NetworkRadio& r, NetProfile profile, int rateHz) {
    std::string a = "hpsdr1=" + r.ip;
    if (r.port != kDevicePort) { a += ":" + std::to_string(r.port); }
    a += ",mac=" + r.reply.macText();
    const bool hl2 = profile == NetProfile::HermesLite2 || (profile == NetProfile::Auto && isHermesLite2(r.reply));
    if (hl2) { a += ",profile=hl2"; }
    if (rateHz > 0) { a += ",rate=" + std::to_string(rateHz); }
    return a;
}

namespace {
const std::vector<SearchTarget>* g_typedOverride = nullptr;
}  // namespace

void setTypedSearchTargetsForTest(const std::vector<SearchTarget>* targets) { g_typedOverride = targets; }

std::vector<SearchTarget> typedSearchTargets() { return g_typedOverride != nullptr ? *g_typedOverride : localSearchTargets(); }

}  // namespace cascade::source::hpsdr
