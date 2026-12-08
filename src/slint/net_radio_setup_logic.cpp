// net_radio_setup_logic.cpp - see net_radio_setup_logic.hpp.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "net_radio_setup_logic.hpp"

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>

namespace foxsdr::slintnetradio {
namespace {

using cascade::core::formatText;
using cascade::i18n::tr;
using foxsdr::slintlanek::kErr;
using foxsdr::slintlanek::kWarn;
using foxsdr::slintlanek::rChoice;
using foxsdr::slintlanek::rNote;
using foxsdr::slintlanek::rReadout;

constexpr int kDefaultPort = 1024;
constexpr int kRatesHz[kRateChoices] = {0, 48000, 96000, 192000, 384000};

const std::string kPrefix = "hpsdr1:";

// the value of "<key>=" in a comma-separated argument list ("" when absent)
std::string argOf(const std::string& args, const std::string& key) {
    const std::string needle = key + "=";
    std::size_t at = 0;
    while (at < args.size()) {
        const std::size_t end = args.find(',', at);
        const std::string part = args.substr(at, end == std::string::npos ? std::string::npos : end - at);
        if (part.compare(0, needle.size(), needle) == 0) { return part.substr(needle.size()); }
        if (end == std::string::npos) { break; }
        at = end + 1;
    }
    return std::string();
}

}  // namespace

std::vector<RadioInfo> parseRadios(const std::string& factText) {
    std::vector<RadioInfo> out;
    if (factText.empty()) { return out; }
    const nlohmann::json j = nlohmann::json::parse(factText, nullptr, false);
    if (!j.is_array()) { return out; }
    for (const nlohmann::json& o : j) {
        if (!o.is_object()) { continue; }
        RadioInfo r;
        r.name = o.value("name", std::string());
        r.ip = o.value("ip", std::string());
        r.port = o.value("port", kDefaultPort);
        r.mac = o.value("mac", std::string());
        r.board = o.value("board", 0);
        r.family = o.value("family", std::string());
        r.fw = o.value("fw", std::string());
        r.hl2 = o.value("hl2", false);
        r.inUse = o.value("inUse", false);
        if (r.ip.empty()) { continue; }
        out.push_back(std::move(r));
    }
    return out;
}

bool isNetworkRowId(const std::string& id) { return id.compare(0, kPrefix.size() + 7, kPrefix + "hpsdr1=") == 0; }

bool rowIdParts(const std::string& id, std::string& ip, int& port, std::string& mac) {
    if (!isNetworkRowId(id)) { return false; }
    const std::string args = id.substr(kPrefix.size());
    const std::string addr = argOf(args, "hpsdr1");
    if (addr.empty()) { return false; }
    const std::size_t colon = addr.rfind(':');
    if (colon == std::string::npos) {
        ip = addr;
        port = kDefaultPort;
    } else {
        ip = addr.substr(0, colon);
        port = std::atoi(addr.c_str() + colon + 1);
        if (port <= 0 || port > 65535) { port = kDefaultPort; }
    }
    mac = argOf(args, "mac");
    return !ip.empty();
}

const RadioInfo* findRadio(const std::vector<RadioInfo>& radios, const std::string& rowId) {
    std::string ip, mac;
    int port = kDefaultPort;
    if (!rowIdParts(rowId, ip, port, mac)) { return nullptr; }
    for (const RadioInfo& r : radios) {
        if (!mac.empty() && r.mac == mac) { return &r; }
    }
    for (const RadioInfo& r : radios) {
        if (r.ip == ip && r.port == port) { return &r; }
    }
    return nullptr;
}

State openState(const std::string& rowId, Mode mode, int slot, const std::vector<RadioInfo>& radios) {
    State s;
    s.shown = true;
    s.rowId = rowId;
    s.mode = mode;
    s.slot = slot;
    if (const RadioInfo* r = findRadio(radios, rowId)) {
        s.radio = *r;
        s.listed = true;
    } else {
        s.listed = false;   // it did not answer the last search: what the id says is all there is
        std::string mac;
        rowIdParts(rowId, s.radio.ip, s.radio.port, mac);
        s.radio.mac = mac;
        s.radio.name = s.radio.ip;
        s.radio.hl2 = argOf(rowId.substr(kPrefix.size()), "profile") == "hl2";
        s.radio.family = s.radio.hl2 ? "Hermes Lite 2" : "openHPSDR radio";
    }
    // a row id already carries the rate and the profile it was opened with: the choices start there
    const std::string args = rowId.substr(std::min(rowId.size(), kPrefix.size()));
    const int rate = std::atoi(argOf(args, "rate").c_str());
    for (int i = 1; i < kRateChoices; ++i) { if (kRatesHz[i] == rate) { s.rate = i; } }
    return s;
}

std::string titleOf(const State& s) {
    const std::string& who = s.radio.family.empty() ? s.radio.ip : s.radio.family;
    return formatText(tr("Set up %s"), who.c_str());
}

std::string inUseWords(bool inUse) {
    return inUse ? tr("In use: it is already sending to a program. Close that program first, then press Open.")
                 : tr("Free: no program is using it right now.");
}

std::vector<Row> buildRows(const State& s) {
    std::vector<Row> v;
    const RadioInfo& r = s.radio;
    v.push_back(rReadout(tr("Name"), r.family.empty() ? r.ip : r.family));
    v.push_back(rReadout(tr("Address"), r.port == kDefaultPort ? r.ip : r.ip + ":" + std::to_string(r.port)));
    if (s.listed) {
        const std::string board = r.family.find("board id") != std::string::npos ? r.family : formatText(tr("%s (board id %d)"), r.family.c_str(), r.board);
        v.push_back(rReadout(tr("Board"), board));
        v.push_back(rReadout(tr("Firmware version"), r.fw));
        Row st = rReadout(tr("Status"), inUseWords(r.inUse));
        st.tone = r.inUse ? kWarn : foxsdr::slintlanek::kGood;
        v.push_back(std::move(st));
    } else {
        v.push_back(rNote(tr("This radio did not answer the last search, so what it said about itself is not known. You can still press Open to try it."), kWarn));
    }
    std::vector<std::string> rates;
    rates.push_back(tr("Automatic"));
    for (int i = 1; i < kRateChoices; ++i) { rates.push_back(formatText(tr("%d kHz"), kRatesHz[i] / 1000)); }
    v.push_back(rChoice("n.rate", tr("Sample rate"), rates, std::clamp(s.rate, 0, kRateChoices - 1)));
    const std::vector<std::string> kinds = {tr("As the radio says it is"), tr("Hermes Lite 2"), tr("Other openHPSDR radio")};
    v.push_back(rChoice("n.profile", tr("How FoxSDR talks to it"), kinds, std::clamp(s.profile, 0, kProfileChoices - 1)));
    if (s.profile == 1 && !r.hl2) {
        v.push_back(rNote(tr("This radio did not say it is a Hermes Lite 2. If it will not open with this choice, choose the first one."), kWarn));
    }
    v.push_back(rNote(tr("Receive only: FoxSDR does not transmit with this radio.")));
    v.push_back(rNote(tr("Not tried by us on a real Hermes Lite 2: please send a report if it does not work."), kWarn));
    if (!s.error.empty()) { v.push_back(rNote(s.error, kErr)); }
    return v;
}

std::string openId(const State& s) {
    const RadioInfo& r = s.radio;
    std::string id = "open-hpsdr1:hpsdr1=" + r.ip;   // the typed-address id: the engine opens it with ANY options (a row id only matches the scanned row exactly, so a chosen rate would find no row)
    if (r.port != kDefaultPort) { id += ":" + std::to_string(r.port); }
    if (!r.mac.empty()) { id += ",mac=" + r.mac; }
    const bool hl2 = s.profile == 1 || (s.profile == 0 && r.hl2);
    if (hl2) { id += ",profile=hl2"; }
    const int rate = kRatesHz[std::clamp(s.rate, 0, kRateChoices - 1)];
    if (rate > 0) { id += ",rate=" + std::to_string(rate); }
    return id;
}

bool applyChoice(State& s, const std::string& id, const std::string& text) {
    const int i = std::atoi(text.c_str());
    if (id == "n.rate") {
        if (i < 0 || i >= kRateChoices) { return false; }
        s.rate = i;
        s.error.clear();
        return true;
    }
    if (id == "n.profile") {
        if (i < 0 || i >= kProfileChoices) { return false; }
        s.profile = i;
        s.error.clear();
        return true;
    }
    return false;
}

std::string addressOf(const RadioInfo& r) { return r.port == kDefaultPort ? r.ip : r.ip + ":" + std::to_string(r.port); }

std::string rowIdFor(const RadioInfo& r) {
    std::string id = kPrefix + "hpsdr1=" + addressOf(r);
    if (!r.mac.empty()) { id += ",mac=" + r.mac; }
    if (r.hl2) { id += ",profile=hl2"; }
    return id;
}

std::string foundLine(const RadioInfo& r) { return formatText(tr("Found on your network: %s at %s"), r.family.c_str(), addressOf(r).c_str()); }

std::string foundKeyLabel(const RadioInfo& r) { return formatText(tr("Use the radio at %s"), addressOf(r).c_str()); }

std::string noAnswerAddition(const std::string& typedHost, const std::vector<RadioInfo>& found, bool outsideOwn) {
    std::string out;
    if (outsideOwn) { out = tr("That address is not on this computer's own network. Home network addresses usually begin 192.168: check the address."); }
    std::string list;
    for (const RadioInfo& r : found) {
        if (r.ip == typedHost) { continue; }   // the one typed: "it was found" would contradict the sentence that says nothing answered there
        list += (list.empty() ? "" : ", ") + r.family + " (" + addressOf(r) + ")";
    }
    if (!list.empty()) { out += (out.empty() ? "" : " ") + formatText(tr("A radio was found on your network: %s. Press its key above to use it."), list.c_str()); }
    return out;
}

}  // namespace foxsdr::slintnetradio
