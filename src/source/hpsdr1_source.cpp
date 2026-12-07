// hpsdr1_source.cpp - see hpsdr1_source.hpp and hpsdr1_frames.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "source/hpsdr1_source.hpp"
#include "source/hpsdr_netsearch.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/hpsdr_words.hpp"
#include "core/radio_events.hpp"
#include "core/utf8_text.hpp"

namespace cascade::source {
namespace rre = ::cascade::core::radioreport;

namespace hp = hpsdr;
namespace h1 = hpsdr1;

namespace {

constexpr int kPollMs = 200;
constexpr int kRefreshMs = 100;
constexpr double kHl2MaxHz = 38400000.0;  // the Hermes-Lite 2 wiki: ADC 76.8 MHz, "0 Hz to 38.4 MHz (76.8/2)"
constexpr int kHl2DefaultLnaDb = 20;      // the Hermes-compatible default of +20 dB, so a fresh start behaves like one
constexpr double kRedPitayaMaxHz = 61440000.0;  // Pavel Demin's Red Pitaya page: "from 0 Hz to 61.44 MHz"
// Where a radio just opened sits until it is tuned (the 40 m amateur band, inside every profile's range). It was 0 Hz: a Hermes-Lite 2 opened from a receiver on
// 100 MHz refuses that frequency, and was left receiving nothing.
constexpr double kOpenedHz = 7100000.0;
namespace words = ::cascade::core::hpsdrwords;

}  // namespace

// ---------------------------------------------------------------------------------------
// the state shared with the reader thread
// ---------------------------------------------------------------------------------------

struct Hpsdr1Source::Rx {
    std::shared_ptr<UdpTransport> udp;

    std::mutex cmdMutex;
    h1::CommandState cmd;
    std::uint32_t epSeq = 0;
    std::atomic<std::uint64_t> commandPackets{0};

    std::mutex trackMutex;
    hp::SequenceTracker tracker;
    bool armed = true;
    std::chrono::steady_clock::time_point armDeadline{};
    std::atomic<std::uint64_t> bad{0};
    std::atomic<std::uint64_t> overload{0};
    std::atomic<bool> hl2{false};
    std::mutex telMutex;
    hl2::Telemetry latest;  // merged over addresses 0, 1 and 2 (Hermes-Lite 2 profile)
    int silentTicks = 0;
    int silentLimit = 10;
    std::atomic<bool> gotData{false};   // I/Q has arrived since the last Start: which of the two silences this one is
    std::string what, ip;               // "Hermes Lite 2", "192.168.1.20": set before the reader starts, for the sentence
    std::chrono::steady_clock::time_point nextRefresh{};
    std::vector<std::uint8_t> buf = std::vector<std::uint8_t>(4096);
    std::vector<std::vector<std::complex<float>>> perRx;

    // The full set of command frames, two to a data packet. False if a send failed.
    bool sendRefresh() {
        std::vector<std::array<std::uint8_t, h1::kFrameBytes>> frames;
        {
            std::lock_guard<std::mutex> lk(cmdMutex);
            for (int a : h1::refreshAddresses(cmd)) { frames.push_back(h1::buildCommandFrame(cmd, a)); }
            if (frames.size() % 2 == 1) { frames.push_back(h1::buildCommandFrame(cmd, h1::kAddrGeneral)); }
        }
        bool ok = true;
        for (std::size_t i = 0; i + 1 < frames.size(); i += 2) {
            std::uint8_t both[2 * h1::kFrameBytes];
            std::memcpy(both, frames[i].data(), h1::kFrameBytes);
            std::memcpy(both + h1::kFrameBytes, frames[i + 1].data(), h1::kFrameBytes);
            std::uint32_t seq;
            {
                std::lock_guard<std::mutex> lk(cmdMutex);
                seq = epSeq++;
            }
            const std::vector<std::uint8_t> pkt = hp::buildDataPacket(hp::kEndpointToDevice, seq, both);
            if (!udp->sendAll(pkt.data(), pkt.size())) { ok = false; } else { commandPackets.fetch_add(1, std::memory_order_relaxed); }
        }
        return ok;
    }

    bool pump(NetLink& link) {
        std::size_t got = 0;
        if (!udp->recvSome(buf.data(), buf.size(), got)) {
            if (!link.run.load(std::memory_order_relaxed)) { return false; }
            const char* e = udp->lastError();
            if (e != nullptr && std::strstr(e, "timed out") != nullptr) {
                if (!link.streaming.load(std::memory_order_relaxed)) {
                    silentTicks = 0;
                } else if (++silentTicks >= silentLimit) {
                    const int seconds = (silentLimit * kPollMs + 999) / 1000;
                    link.faultSaying("the HPSDR radio stopped sending", cascade::core::formatText(gotData.load() ? words::kStopped : words::kNoData, what.c_str(), ip.c_str(), seconds));
                    return false;
                } else if (std::chrono::steady_clock::now() >= nextRefresh) {
                    nextRefresh = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRefreshMs);
                    sendRefresh();
                }
                return true;
            }
            link.fault("the HPSDR network connection failed", e != nullptr ? e : "");
            return false;
        }
        silentTicks = 0;
        if (link.streaming.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() >= nextRefresh) {
            nextRefresh = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRefreshMs);
            sendRefresh();
        }
        hp::DataPacket p;
        if (!hp::parseDataPacket(buf.data(), got, p)) { bad.fetch_add(1, std::memory_order_relaxed); return true; }
        if (p.endpoint != hp::kEndpointIq) { return true; }  // the bandscope is not used
        {
            std::lock_guard<std::mutex> lk(trackMutex);
            if (!armed) {
                if (p.sequence == 0 || std::chrono::steady_clock::now() >= armDeadline) { armed = true; } else { return true; }
            }
            tracker.note(p.endpoint, p.sequence);
        }
        int nRx;
        {
            std::lock_guard<std::mutex> lk(cmdMutex);
            nRx = cmd.receivers;
        }
        for (int fi = 0; fi < 2; ++fi) {
            perRx.clear();
            h1::FrameStatus st;
            if (!h1::decodeRxFrame(p.frames + fi * h1::kFrameBytes, h1::kFrameBytes, nRx, perRx, st)) {
                bad.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            if (st.adcOverload()) { overload.fetch_add(1, std::memory_order_relaxed); }
            if (hl2.load(std::memory_order_relaxed)) {
                const hl2::Telemetry t = hl2::decodeStatus(st.c0, st.c1, st.c2, st.c3, st.c4);
                if (t.valid) {
                    std::lock_guard<std::mutex> tl(telMutex);
                    latest.valid = true;
                    if (t.radioAddress == 0) {
                        latest.adcOverload = t.adcOverload;
                        latest.txInhibitBit = t.txInhibitBit;
                        latest.fifoFlags = t.fifoFlags;
                        latest.txFifoMsb = t.txFifoMsb;
                        latest.firmwareVersion = t.firmwareVersion;
                    } else if (t.radioAddress == 1) {
                        latest.temperature = t.temperature;
                        latest.forwardPower = t.forwardPower;
                    } else if (t.radioAddress == 2) {
                        latest.reversePower = t.reversePower;
                        latest.current = t.current;
                    }
                }
            }
            if (!perRx.empty() && !perRx[0].empty()) {
                gotData.store(true, std::memory_order_relaxed);
                link.pushSamples(perRx[0].data(), perRx[0].size());
            }
        }
        return true;
    }
};

// ---------------------------------------------------------------------------------------
// the source
// ---------------------------------------------------------------------------------------

Hpsdr1Source::~Hpsdr1Source() { closeDevice(); }

const HpsdrDevice* chooseDiscovered(const std::vector<HpsdrDevice>& found, bool searching, const std::string& wantMac, std::string& why) {
    const HpsdrDevice* chosen = nullptr;
    for (const HpsdrDevice& d : found) {
        if (wantMac.empty() || d.reply.macText() == wantMac) { chosen = &d; break; }
    }
    if (chosen == nullptr) {
        if (searching && found.empty()) {
            why = words::kNoAnswerSearch;
        } else {
            why = found.empty() ? "no HPSDR radio answered the discovery request"
                                : "no HPSDR radio with that MAC address answered (" + std::to_string(found.size()) + " other(s) did)";
        }
        return nullptr;
    }
    if (searching && wantMac.empty() && found.size() > 1) {
        // More than one answered and nothing says which: list them (board and address) and let the user type the address of the one wanted.
        std::string list;
        for (const HpsdrDevice& d : found) { list += (list.empty() ? "" : "; ") + std::string(hp::boardName(d.reply.boardId)) + " at " + d.ip; }
        why = cascade::core::formatText(words::kSeveral, static_cast<int>(found.size()), list.c_str());
        return nullptr;
    }
    return chosen;
}

bool Hpsdr1Source::open(const std::string& args) {
    closeDevice();
    std::lock_guard<std::mutex> lk(mutex_);
    std::string host = "255.255.255.255";
    std::uint16_t port = hp::kDevicePort;
    const std::string addr = argValue(args, "hpsdr1");
    std::string err;
    if (!addr.empty() && !parseHostPort(addr, hp::kDevicePort, host, port, err)) { setError(err); return false; }
    timeoutMs_ = 2000;
    const std::string to = argValue(args, "timeout");
    if (!to.empty()) {
        const long v = std::strtol(to.c_str(), nullptr, 10);
        if (v < 100 || v > 60000) { setError("the timeout must be 100 to 60000 ms"); return false; }
        timeoutMs_ = static_cast<int>(v);
    }
    const std::string prof = argValue(args, "profile");
    const bool profileTyped = !prof.empty();   // a typed profile= always wins; without one the radio's own board id chooses (below)
    profile_ = Hpsdr1Profile::Generic;
    if (prof == "redpitaya") { profile_ = Hpsdr1Profile::RedPitaya; }
    else if (prof == "hl2") { profile_ = Hpsdr1Profile::HermesLite2; }
    else if (!prof.empty() && prof != "generic") { setError("the profile must be generic, redpitaya or hl2"); return false; }
    hl2WatchdogOff_ = false;
    const std::string wd = argValue(args, "watchdog");
    if (!wd.empty()) {
        if (profileTyped && profile_ != Hpsdr1Profile::HermesLite2) { setError("watchdog= belongs to the hl2 profile"); return false; }
        if (wd != "on" && wd != "off") { setError("watchdog is on or off"); return false; }
        hl2WatchdogOff_ = wd == "off";
    }
    int rate = 192000;
    const std::string rt = argValue(args, "rate");
    if (!rt.empty()) {
        char* e = nullptr;
        const long v = std::strtol(rt.c_str(), &e, 10);
        if (e == rt.c_str() || *e != '\0' || h1::speedCodeForRate(static_cast<int>(v)) < 0 ||
            (profile_ == Hpsdr1Profile::RedPitaya && v == 384000)) {
            setError(profile_ == Hpsdr1Profile::RedPitaya ? "the rate must be 48000, 96000 or 192000"
                                                           : "the rate must be 48000, 96000, 192000 or 384000");
            return false;
        }
        rate = static_cast<int>(v);
    }
    std::string wantMac = argValue(args, "mac");
    for (char& c : wantMac) { c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

    // TAKE-OVER, only when typed (takeover=1). A radio another program holds can only be had by stopping its stream - a Hermes-Lite 2 takes a Stop from anybody and,
    // while it runs, does not even answer us - so with an address typed the Stop goes first.
    const bool takeover = argValue(args, "takeover") == "1";
    const auto sendStopTo = [](const std::string& to, std::uint16_t toPort) {
        std::string why;
        std::unique_ptr<UdpTransport> t = UdpTransport::bindLocal("0.0.0.0", 0, std::chrono::milliseconds(kPollMs), why);
        if (!t || !t->connectTo(to, toPort)) { return; }
        const std::vector<std::uint8_t> stopCmd = hp::buildStartStop(hp::kStopAll);
        t->sendAll(stopCmd.data(), stopCmd.size());
    };
    if (takeover && !addr.empty()) { sendStopTo(host, port); }

    // No address typed: the search is ONE broadcast on this PC's own network (a 63-byte request, nothing leaves the network), asked for by the user's own
    // press, and bounded by the discovery window; this runs on the device-open worker, never on the screen or control thread.
    const bool searching = addr.empty();
    std::vector<HpsdrDevice> found;
    bool searched = false;
    if (searching) {
        // lane F2: the empty-address search leaves by each local network's own adapter (hpsdr_netsearch), not as a limited broadcast from the wildcard address, which a VPN default route
        // would take away from the LAN. No qualifying adapter: the old broadcast below.
        const std::vector<hp::SearchTarget> targets = hp::typedSearchTargets();
        if (!targets.empty()) {
            const hp::SearchOutcome out = hp::searchNetworkRadios(targets, std::chrono::milliseconds(timeoutMs_));
            for (const hp::NetworkRadio& r : out.radios) {
                HpsdrDevice d;
                d.ip = r.ip;
                d.port = r.port;
                d.reply = r.reply;
                found.push_back(d);
            }
            if (found.empty() && !out.problem.empty()) { setError(out.problem); return false; }
            searched = true;
        }
    }
    if (!searched && !discoverHpsdr(host, port, std::chrono::milliseconds(timeoutMs_), found, err)) { setError(err); return false; }
    const HpsdrDevice* chosen = chooseDiscovered(found, searching, wantMac, err);
    if (chosen == nullptr) {
        if (!searching && found.empty()) { err = cascade::core::formatText(words::kNoAnswerAt, host.c_str()); }
        setError(err);
        return false;
    }
    dev_ = *chosen;
    // THE RADIO SAYS IT IS SENDING TO SOMEBODY: not ours to interrupt unless the person typed takeover=1.
    if (dev_.reply.sending) {
        if (!takeover) {
            setError(cascade::core::formatText(words::kInUse, hp::radioFamilyName(dev_.reply).c_str(), dev_.ip.c_str()));
            return false;
        }
        sendStopTo(dev_.ip, dev_.port);
    }
    hl2Info_ = hl2::Info{};
    if (!profileTyped && dev_.reply.boardId == hl2::kBoardId && hl2::parseDiscovery(dev_.reply.raw.data(), dev_.reply.rawSize).valid) {
        profile_ = Hpsdr1Profile::HermesLite2;   // Board_ID 0x06 is the Hermes-Lite 2 (its project's protocol page, "Protocol"): the HL2 profile follows from the radio's own reply
    }
    if (!argValue(args, "watchdog").empty() && profile_ != Hpsdr1Profile::HermesLite2) { setError("watchdog= belongs to the hl2 profile"); return false; }
    if (profile_ == Hpsdr1Profile::HermesLite2) {
        hl2Info_ = hl2::parseDiscovery(dev_.reply.raw.data(), dev_.reply.rawSize);
        if (!hl2Info_.valid) {
            setError(dev_.reply.boardId == hl2::kBoardId ? std::string(words::kTooShort) : cascade::core::formatText(words::kNotHl2, hp::radioFamilyName(dev_.reply).c_str()));
            return false;
        }
    }
    std::unique_ptr<UdpTransport> u = UdpTransport::bindLocal("0.0.0.0", 0, std::chrono::milliseconds(kPollMs), err);
    if (!u) { setError(err); return false; }
    if (!u->connectTo(dev_.ip, dev_.port)) { setError(u->lastError()); return false; }
    u->setReceiveBuffer(4 * 1024 * 1024);  // 1500 packets a second at 192 kS/s; ride out a stalled reader
    udp_ = std::shared_ptr<UdpTransport>(u.release());

    auto rx = std::make_shared<Rx>();
    rx->udp = udp_;
    rx->cmd.speedCode = h1::speedCodeForRate(rate);
    rx->cmd.receivers = 1;
    if (profile_ == Hpsdr1Profile::HermesLite2) {
        rx->cmd.lnaDirect = true;
        rx->cmd.lnaCode = static_cast<std::uint8_t>(kHl2DefaultLnaDb - hl2::kLnaMinDb);
        rx->hl2.store(true);
    }
    rx->silentLimit = std::max(3, timeoutMs_ / kPollMs);
    rx->what = hp::radioFamilyName(dev_.reply);
    rx->ip = dev_.ip;
    rx->cmd.rxHz[0] = static_cast<std::uint32_t>(kOpenedHz);
    rx_ = rx;
    freqHz_ = kOpenedHz;
    if (!beginReader([rx](NetLink& l) { return rx->pump(l); }, [rx]() { rx->udp->shutdown(); }, rx)) {
        rx_.reset();
        udp_.reset();
        return false;
    }
    markOpen(true);
    setName("HPSDR: " + dev_.name());
    return true;
}

// A Hermes-Lite 2 that has gone silent on us is sent no Stop: it takes a Stop from anyone, so if another program stopped it and started it again, ours would end THEIR
// stream. If the stream is still ours (a firewall dropping it), the radio's own watchdog ends it once our packets cease - unless the watchdog was switched off.
bool Hpsdr1Source::leaveItRunning() const { return faulted() && profile_ == Hpsdr1Profile::HermesLite2 && !hl2WatchdogOff_; }

void Hpsdr1Source::closeDevice() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_ && !isOpen()) { endReader(); return; }
    const std::string keep = lastError();
    if (udp_ && active_ && !leaveItRunning()) {
        const std::vector<std::uint8_t> stopCmd =
            hp::buildStartStop(profile_ == Hpsdr1Profile::HermesLite2 ? hl2::stopCommand(hl2WatchdogOff_) : hp::kStopAll);
        udp_->sendAll(stopCmd.data(), stopCmd.size());  // best effort
    }
    active_ = false;
    markOpen(false);
    endReader();
    if (udp_) { udp_->close(); }
    udp_.reset();
    rx_.reset();
    if (!keep.empty()) { setError(keep); }
    setName("network radio: (not connected)");
}

bool Hpsdr1Source::start() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!isOpen() || !rx_) { setError("start() called with no HPSDR radio open"); return false; }
    if (faulted()) { return false; }
    if (active_) { return true; }
    {
        std::lock_guard<std::mutex> tl(rx_->trackMutex);
        rx_->tracker.reset();
        rx_->gotData.store(false);
        rx_->armed = false;
        rx_->armDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    }
    {
        std::lock_guard<std::mutex> cl(rx_->cmdMutex);
        rx_->epSeq = 0;  // the PC's sequence restarts at each Start (Metis guide)
    }
    rx_->nextRefresh = std::chrono::steady_clock::now() + std::chrono::milliseconds(kRefreshMs);
    // settings first, then Start (the document asks for command frames before data on boards that
    // select their clock from them)
    if (!rx_->sendRefresh()) {
        setError(std::string("could not send the radio's settings: ") + udp_->lastError());
        return false;
    }
    const std::vector<std::uint8_t> cmd =
        hp::buildStartStop(profile_ == Hpsdr1Profile::HermesLite2 ? hl2::startCommand(hl2WatchdogOff_) : hp::kStartIq);
    if (!udp_->sendAll(cmd.data(), cmd.size())) {
        setError(std::string("could not send the start command: ") + udp_->lastError());
        return false;
    }
    active_ = true;
    return startKeeping();
}

void Hpsdr1Source::stop() {
    std::lock_guard<std::mutex> lk(mutex_);
    stopKeeping();
    if (active_ && udp_ && !leaveItRunning()) {
        const std::vector<std::uint8_t> cmd =
            hp::buildStartStop(profile_ == Hpsdr1Profile::HermesLite2 ? hl2::stopCommand(hl2WatchdogOff_) : hp::kStopAll);
        udp_->sendAll(cmd.data(), cmd.size());
    }
    active_ = false;
}

double Hpsdr1Source::sampleRateHz() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_) { return 0.0; }
    std::lock_guard<std::mutex> cl(rx_->cmdMutex);
    return h1::rateForSpeedCode(rx_->cmd.speedCode);
}

std::vector<double> Hpsdr1Source::supportedSampleRatesHz() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!isOpen()) { return {}; }
    std::vector<double> v{48000.0, 96000.0, 192000.0};
    if (profile_ != Hpsdr1Profile::RedPitaya) { v.push_back(384000.0); }  // the Hermes-Lite 2 wiki: speed 11 = 384 kHz
    return v;
}

bool Hpsdr1Source::setSampleRateHz(double hz) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!isOpen() || !rx_) { setError("setSampleRateHz() called with no HPSDR radio open"); return false; }
    const int code = std::isfinite(hz) && hz == std::floor(hz) && hz > 0 && hz < 1e7 ? h1::speedCodeForRate(static_cast<int>(hz)) : -1;
    if (code < 0 || (profile_ == Hpsdr1Profile::RedPitaya && code == 3)) {
        setError(profile_ == Hpsdr1Profile::RedPitaya ? "this radio takes 48000, 96000 or 192000 samples per second"
                                                       : "an HPSDR radio takes 48000, 96000, 192000 or 384000 samples per second");
        return false;
    }
    {
        std::lock_guard<std::mutex> cl(rx_->cmdMutex);
        rx_->cmd.speedCode = code;
    }
    if (active_ && !rx_->sendRefresh()) { setError(rre::noteControlRefusedText(this, "hpsdr1", rre::Control::Rate, "could not send the new rate to the radio")); return false; }
    return true;
}

double Hpsdr1Source::centerFrequencyHz() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return freqHz_;
}

bool Hpsdr1Source::setCenterFrequencyHz(double hz) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!isOpen() || !rx_) { setError("setCenterFrequencyHz() called with no HPSDR radio open"); return false; }
    if (!(hz >= 0.0) || !std::isfinite(hz)) { setError("setCenterFrequencyHz() requires a frequency"); return false; }
    if (profile_ == Hpsdr1Profile::RedPitaya && hz > kRedPitayaMaxHz) {
        setError("the Red Pitaya receiver tunes 0 to 61.44 MHz");
        return false;
    }
    if (profile_ == Hpsdr1Profile::HermesLite2 && hz > kHl2MaxHz) {
        setError("the Hermes-Lite 2 receiver tunes 0 to 38.4 MHz");
        return false;
    }
    if (hz > 4294967295.0) { setError("the frequency field is 32 bits: 4.29 GHz at most"); return false; }
    {
        std::lock_guard<std::mutex> cl(rx_->cmdMutex);
        rx_->cmd.rxHz[0] = static_cast<std::uint32_t>(std::llround(hz));
    }
    freqHz_ = static_cast<double>(static_cast<std::uint32_t>(std::llround(hz)));
    if (active_ && !rx_->sendRefresh()) { setError(rre::noteControlRefusedText(this, "hpsdr1", rre::Control::Frequency, "could not send the new frequency to the radio")); return false; }
    return true;
}

bool Hpsdr1Source::frequencyRangeHz(double& lo, double& hi) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (profile_ == Hpsdr1Profile::HermesLite2) {
        lo = 0.0;
        hi = kHl2MaxHz;
        return true;
    }
    if (profile_ != Hpsdr1Profile::RedPitaya) { return false; }
    lo = 0.0;
    hi = kRedPitayaMaxHz;
    return true;
}

std::vector<GainInfo> Hpsdr1Source::gains() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<GainInfo> v;
    if (isOpen() && profile_ == Hpsdr1Profile::HermesLite2) {
        GainInfo g;  // address 10, bit 6 set: LNA[5:0] straight to the AD9866, -12 dB (0) to +48 dB (60)
        g.name = "LNA gain";
        g.minDb = hl2::kLnaMinDb;
        g.maxDb = hl2::kLnaMaxDb;
        g.stepDb = 1.0;
        v.push_back(g);
    } else if (isOpen() && profile_ == Hpsdr1Profile::Generic) {
        GainInfo g;
        g.name = "Attenuator";
        g.minDb = 0.0;
        g.maxDb = 31.0;
        g.stepDb = 1.0;
        v.push_back(g);
    }
    return v;
}

bool Hpsdr1Source::setGainDb(const std::string& name, double db) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!isOpen() || !rx_) { setError("setGainDb() called with no HPSDR radio open"); return false; }
    if (profile_ == Hpsdr1Profile::HermesLite2) {
        if (name != "LNA gain") { setError("this radio has one gain, \"LNA gain\""); return false; }
        if (!std::isfinite(db) || db != std::floor(db) || !hl2::lnaDbValid(static_cast<int>(db))) {
            setError("the LNA gain takes whole decibels, -12 to +48");
            return false;
        }
        {
            std::lock_guard<std::mutex> cl(rx_->cmdMutex);
            rx_->cmd.lnaDirect = true;
            rx_->cmd.lnaCode = static_cast<std::uint8_t>(static_cast<int>(db) - hl2::kLnaMinDb);
        }
        if (active_ && !rx_->sendRefresh()) { setError(rre::noteControlRefusedText(this, "hpsdr1", rre::Control::Gain, "could not send the new LNA gain to the radio")); return false; }
        return true;
    }
    if (profile_ != Hpsdr1Profile::Generic || name != "Attenuator") {
        setError(profile_ == Hpsdr1Profile::RedPitaya ? "this radio has no gain control" : "this radio has one gain, \"Attenuator\"");
        return false;
    }
    if (!(db >= 0.0 && db <= 31.0) || db != std::floor(db)) { setError("the attenuator takes whole decibels, 0 to 31"); return false; }
    {
        std::lock_guard<std::mutex> cl(rx_->cmdMutex);
        rx_->cmd.attenDb = static_cast<std::uint8_t>(db);
        rx_->cmd.attenEnable = true;
    }
    if (active_ && !rx_->sendRefresh()) { setError(rre::noteControlRefusedText(this, "hpsdr1", rre::Control::Gain, "could not send the new attenuation to the radio")); return false; }
    return true;
}

double Hpsdr1Source::gainDb(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_) { return 0.0; }
    std::lock_guard<std::mutex> cl(rx_->cmdMutex);
    if (profile_ == Hpsdr1Profile::HermesLite2) {
        return name == "LNA gain" ? static_cast<double>(rx_->cmd.lnaCode) + hl2::kLnaMinDb : 0.0;
    }
    if (name != "Attenuator") { return 0.0; }
    return rx_->cmd.attenDb;
}

HpsdrDevice Hpsdr1Source::device() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return dev_;
}

Hpsdr1Profile Hpsdr1Source::profile() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return profile_;
}

std::uint64_t Hpsdr1Source::packetsLost() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_) { return 0; }
    std::lock_guard<std::mutex> tl(rx_->trackMutex);
    return rx_->tracker.lost();
}

std::uint64_t Hpsdr1Source::packetsLate() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_) { return 0; }
    std::lock_guard<std::mutex> tl(rx_->trackMutex);
    return rx_->tracker.late();
}

std::uint64_t Hpsdr1Source::badPackets() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return rx_ ? rx_->bad.load() : 0;
}

std::uint64_t Hpsdr1Source::overloadFrames() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return rx_ ? rx_->overload.load() : 0;
}

hl2::Info Hpsdr1Source::hl2Info() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return hl2Info_;
}

hl2::Telemetry Hpsdr1Source::hl2Telemetry() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!rx_) { return hl2::Telemetry{}; }
    std::lock_guard<std::mutex> tl(rx_->telMutex);
    return rx_->latest;
}

std::uint64_t Hpsdr1Source::commandPacketsSent() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return rx_ ? rx_->commandPackets.load() : 0;
}

}  // namespace cascade::source
