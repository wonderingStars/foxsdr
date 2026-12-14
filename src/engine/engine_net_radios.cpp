// engine_net_radios.cpp - THE SEARCH FOR openHPSDR PROTOCOL 1 RADIOS ON THE LOCAL NETWORK (lane F2 of 0.99.118; owner, 7 Dec 2026: "Yes, automatic", kept ON by
// default with a switch).
//
// WHAT HAPPENS. When the program looks for radios (at start, and on the key "Look for radios again", the Source list's Refresh and its opening, and after the PC
// wakes), and the switch "net.hpsdr_search" is on, one discovery datagram per local network goes out from a worker thread (source/hpsdr_netsearch.hpp). The radios
// that answer within the bound become rows of the native list - after the USB radios, before the two address rows - when the answer lands, so the USB radios
// never wait for the network. No answer adds nothing and says nothing. Each search replaces the last one's rows: a radio that stopped answering leaves the list.
//
// WHAT IS NEVER DONE. With the switch off no datagram is sent, at start or on the key. A host that has not allowed it (every test, every bounded run, the headless
// engine) sends none either. A found radio is NOT a radio report (it is not a USB radio found, and its address is never a report's business): the rows are skipped by
// foundNativeRows and by the radio journal. Nothing is sent to the radio but the discovery request; choosing the row opens it through the existing hpsdr1 source.
//
// ONE ROW PER MAC. A radio this program already has open (found, or typed by address) is the same row: its row carries the args it was opened with, so the list shows
// it once and the selection stays on it.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <algorithm>
#include <cstdlib>

#include <nlohmann/json.hpp>

#include "core/diag_log.hpp"
#include "core/thread_beats.hpp"
#include "engine/engine.hpp"
#include "engine/net_radio_rows.hpp"
#include "engine/wire_c.hpp"
#include "source/hpsdr1_source.hpp"

namespace cascade::engine {

namespace hp = cascade::source::hpsdr;

namespace {

// "127.0.0.1:1234" -> a target on loopback (a bounded run's seam, FOXSDR_NET_RADIO_TARGET).
bool loopbackTarget(const std::string& text, hp::SearchTarget& t) {
    const std::size_t colon = text.rfind(':');
    if (colon == std::string::npos || text.rfind("127.", 0) != 0) { return false; }
    const long port = std::strtol(text.c_str() + colon + 1, nullptr, 10);
    if (port < 1 || port > 65535) { return false; }
    t.bindAddr = "127.0.0.1";
    t.destAddr = text.substr(0, colon);
    t.destPort = static_cast<std::uint16_t>(port);
    return true;
}

}  // namespace

bool isNetworkRadioRow(const cascade::source::NativeDeviceInfo& d) { return d.driver == kNetworkRadioDriverKey; }

std::string networkRadiosFactText(const std::vector<hp::NetworkRadio>& radios) {
    if (radios.empty()) { return std::string(); }
    nlohmann::json a = nlohmann::json::array();
    for (const hp::NetworkRadio& r : radios) {
        nlohmann::json o;
        o["name"] = networkRadioLabel(r);
        o["ip"] = r.ip;
        o["port"] = static_cast<int>(r.port);
        o["mac"] = r.reply.macText();
        o["board"] = static_cast<int>(r.reply.boardId);
        o["family"] = hp::radioFamilyName(r.reply);
        std::string fw = std::to_string(static_cast<int>(r.reply.codeVersion));
        if (hp::isHermesLite2(r.reply) && r.reply.rawSize > 0x15) { fw += "." + std::to_string(static_cast<int>(r.reply.raw[0x15])); }
        o["fw"] = fw;
        o["hl2"] = hp::isHermesLite2(r.reply);
        o["inUse"] = r.reply.sending;
        a.push_back(std::move(o));
    }
    return a.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);   // (house rule, tests/test_json_dump_policy: a reply's bytes are a radio's, never trusted to be UTF-8)
}

std::string networkRadioLabel(const hp::NetworkRadio& r) { return hp::radioFamilyName(r.reply) + " (at " + r.ip + ")"; }

bool Engine::networkRadioSearchAllowed() const { return networkSearchHost_; }

// Lane KM1 (0.99.121, to-fix row 120): does this person have a radio that needs the local network to be found? A saved radio of the openHPSDR kind, or one open now.
bool Engine::savedRadioNeedsNetworkSearch() const {
    for (const auto& r : receivers_) {
        if (!r) { continue; }
        if (r->restoreKeep_.kind == kNetworkRadioDriverKey || r->sourceKind_ == kNetworkRadioDriverKey) { return true; }
    }
    return false;
}

void Engine::startNetworkRadioSearch(bool userAsked) {
    if (!networkRadioSearchAllowed()) { return; }
    // THE OFF SWITCH: nothing is sent, not even to see whether anything would answer.
    if (!wireC().settings().getBool(kNetworkSearchSwitchKey)) { return; }
    // Lane KM1 (row 120): the program no longer broadcasts at every start for everyone. It looks when the person asked (the key "Look for radios again", the
    // Refresh key, the Source list opening) or when a radio of this kind is saved and has to be found again (at start, after a wake).
    if (!userAsked && !savedRadioNeedsNetworkSearch()) { return; }
    if (netRadioPending_) { return; }  // one search at a time: the one in flight answers this request too
    std::vector<hp::SearchTarget> targets;
    if (!networkSearchTarget_.empty()) {
        // A bounded run's or a test's seam: stand-in radios on loopback, never the local networks.
        std::size_t from = 0;
        while (from <= networkSearchTarget_.size()) {
            std::size_t comma = networkSearchTarget_.find(',', from);
            if (comma == std::string::npos) { comma = networkSearchTarget_.size(); }
            hp::SearchTarget t;
            if (loopbackTarget(networkSearchTarget_.substr(from, comma - from), t)) { targets.push_back(t); }
            from = comma + 1;
        }
    } else {
        targets = hp::localSearchTargets();
    }
    netRadioCancel_->store(false);
    netRadioPending_ = true;
    // The model of what is done, not an address: this line goes in the log.
    cascade::core::diagLogf("source: looking for network radios (openHPSDR) on %d local network(s)", static_cast<int>(targets.size()));
    const std::shared_ptr<std::atomic<bool>> cancel = netRadioCancel_;
    netRadioFuture_ = std::async(std::launch::async, [targets, cancel] {
        cascade::core::beats::Registration beat(cascade::core::beats::kThreadDeviceScan);
        beat.beat("network-search");
        return hp::searchNetworkRadios(targets, std::chrono::milliseconds(hp::kNetSearchWindowMs), cancel.get());
    });
}

// Called every pass (pollSourceAsync). The first call after the host allowed the search is the START search; later ones collect the answer of the one in flight.
void Engine::pollNetworkRadioSearch() {
    if (!netRadioStartDone_ && networkRadioSearchAllowed()) {
        netRadioStartDone_ = true;
        startNetworkRadioSearch();
    }
    if (!netRadioPending_ || !netRadioFuture_.valid()) { return; }
    if (netRadioFuture_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) { return; }
    hp::SearchOutcome out = netRadioFuture_.get();
    netRadioPending_ = false;
    // A RADIO THIS PROGRAM HAS OPEN DOES NOT ANSWER ITS OWN SEARCH (lane HL1): a streaming Hermes-Lite 2 sends the reply to its stream's address, not to the search's
    // socket. It is still there, so its row is kept as it was.
    for (const hp::NetworkRadio& before : netRadios_) {
        const std::string mac = before.reply.macText();
        if (std::any_of(out.radios.begin(), out.radios.end(), [&mac](const hp::NetworkRadio& r) { return r.reply.macText() == mac; })) { continue; }
        for (const auto& rcv : receivers_) {
            if (!rcv || rcv->sourceKind_ != kNetworkRadioDriverKey || rcv->device_ == nullptr || rcv->pipeline_.faulted()) { continue; }
            const auto* h = dynamic_cast<const cascade::source::Hpsdr1Source*>(rcv->device_);
            if (h != nullptr && h->device().reply.macText() == mac) {
                out.radios.push_back(before);
                break;
            }
        }
    }
    if (!out.problem.empty() && out.radios.empty()) { cascade::core::diagLogf("source: the network radio search could not use a socket (%s)", out.problem.c_str()); }
    // Compare as the rows will read, so a search that finds the same radios again does not redo the list.
    const auto key = [](const std::vector<hp::NetworkRadio>& v) {
        std::vector<std::string> k;
        for (const hp::NetworkRadio& r : v) { k.push_back(r.ip + "|" + std::to_string(r.port) + "|" + r.reply.macText() + "|" + std::to_string(r.reply.sending ? 1 : 0) + "|" + std::to_string(r.reply.boardId) + "|" + std::to_string(r.reply.codeVersion)); }
        std::sort(k.begin(), k.end());
        return k;
    };
    const bool changed = key(out.radios) != key(netRadios_);
    netRadios_ = std::move(out.radios);
    netRadiosVersion_ += changed ? 1u : 0u;
    if (changed) {
        cascade::core::diagLogf("source: the network radio search found %d radio(s)", static_cast<int>(netRadios_.size()));
        scanNative();  // composes the list with the new rows (and keeps the selection on its radio)
    }
}

// The rows of the last answer, appended to nativeDevices_ by scanNative: after the USB radios, before the address rows it adds itself.
void Engine::appendNetworkRadioRows() {
    nativeDevices_.erase(std::remove_if(nativeDevices_.begin(), nativeDevices_.end(), [](const cascade::source::NativeDeviceInfo& d) { return isNetworkRadioRow(d); }), nativeDevices_.end());
    for (const hp::NetworkRadio& r : netRadios_) {
        cascade::source::NativeDeviceInfo row;
        row.driver = kNetworkRadioDriverKey;
        row.label = networkRadioLabel(r);
        row.args = hp::openArgsFor(r, hp::NetProfile::Auto, 0);
        // A radio this program already has open (typed by address, or opened from an earlier row) is that row: its args are the ones it was opened with.
        for (const auto& rcv : receivers_) {
            if (!rcv || rcv->sourceKind_ != kNetworkRadioDriverKey || rcv->device_ == nullptr) { continue; }
            if (const auto* h = dynamic_cast<const cascade::source::Hpsdr1Source*>(rcv->device_)) {
                if (h->device().reply.macText() == r.reply.macText()) { row.args = rcv->deviceArgs_; }
            }
        }
        nativeDevices_.push_back(std::move(row));
    }
}

}  // namespace cascade::engine
