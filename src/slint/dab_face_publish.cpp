// dab_face_publish.cpp - THE LCD RADIO'S PUBLISHER (dab_face_publish.hpp; 0.99.122, lane LR1).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "dab_face_publish.hpp"

#include <algorithm>
#include <source_location>

#include "core/i18n.hpp"
#include "safe_text.hpp"
#include "simple_view_logic.hpp"

namespace foxsdr::simpleview::dabface {

namespace {
// How long the received station must have had no sound before the page offers what the plugin needs (a station takes a few seconds to start).
constexpr std::chrono::seconds kSilence{6};

slint::SharedString ss(const std::string& s, std::source_location loc = std::source_location::current()) { return foxsdr::slintsafe::shared(s, loc); }   // the text boundary

::DabKey key(const std::string& label, const std::string& full, bool on) {
    ::DabKey k{};
    k.label = ss(label);
    k.full = ss(full);
    k.on = on;
    return k;
}
}  // namespace

std::vector<Station> Publisher::stationsNow(const foxsdr::slintkit::PluginRow& row) const {
    std::vector<CascadePanelRow> rows;
    for (const cascade::core::HostPanel& p : plugins_.panels()) {
        if (p.plugin == row.name) { rows.insert(rows.end(), p.rows.begin(), p.rows.end()); }
    }
    const cascade::core::HostInstrument* in = radioOf(plugins_.instruments(), row.name);
    return stationsOf(rows, row.commands, in != nullptr ? cleanText(inOf(in, true, true).station) : std::string());
}

void Publisher::pressStation(int shown) {
    const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, file_);
    if (row == nullptr || shown < 0 || shown >= static_cast<int>(shown_.size())) { return; }
    // the station the KEY shows, under the id it has now (a plugin may bind its ids anew)
    const std::uint32_t id = commandFor(stationsNow(*row), shown_[static_cast<std::size_t>(shown)]);
    if (id != 0u) { plugins_.pressCommand(file_, id); }
}

void Publisher::step(int dir) {
    const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, file_);
    if (row == nullptr) { return; }
    const std::vector<Station> now = stationsNow(*row);
    const int to = stationStep(now, dir);
    if (to >= 0) { plugins_.pressCommand(file_, now[static_cast<std::size_t>(to)].command); }
}

void Publisher::pressChannel(const std::vector<Channel>& keys, int index) {
    const foxsdr::slintkit::PluginRow* row = foxsdr::slintkit::rowByFile(plugins_.lists().rows, file_);
    if (row == nullptr || index < 0 || index >= static_cast<int>(keys.size())) { return; }
    const int preset = keys[static_cast<std::size_t>(index)].preset;
    if (preset >= 0 && preset < static_cast<int>(row->presets.size())) { plugins_.applyPreset(file_, row->presets[static_cast<std::size_t>(preset)]); }
}

void Publisher::wire() {
    if (wired_) { return; }
    wired_ = true;
    auto& g = ui_.global<::DabFace>();
    g.set_stations(stationRows_.model());
    g.set_channels(channelRows_.model());
    g.set_more_channels(moreRows_.model());
    g.set_bar_count(kBars);
    g.on_station_picked([this](int i) { pressStation(i); });
    g.on_previous_station([this] { step(-1); });
    g.on_next_station([this] { step(1); });
    g.on_channel_picked([this](int i) { pressChannel(channels_.shown, i); });
    g.on_more_channel_picked([this](int i) { pressChannel(channels_.more, i); });
    g.on_allow([this] { plugins_.setGrant(file_, 1, true); });   // the person's own press: the grant of the plugin's page
    g.on_setup([this] { kit_.runSetup(file_); });
}

bool Publisher::publish(const foxsdr::slintkit::PluginRow& row, bool running, const FoxReceiverState& state) {
    const cascade::core::HostInstrument* radio = radioOf(plugins_.instruments(), row.name);
    if (radio != nullptr) { radios_.insert(row.file); }
    else if (running || radios_.count(row.file) == 0) { return false; }
    wire();
    auto& g = ui_.global<::DabFace>();
    if (file_ != row.file) {
        file_ = row.file;
        silentSince_.reset();
        g.set_more_open(false);
    }
    const In in = inOf(radio, running, (state.flags & FOXAPI_RX_RUNNING) != 0u);
    const Screen s = screenOf(in);
    g.set_ensemble(ss(s.ensemble));
    g.set_mode(ss(s.mode));
    g.set_bars(s.bars);
    g.set_bars_label(ss(cascade::core::formatText(cascade::i18n::tr("Signal %d of %d"), s.bars, kBars)));
    g.set_station(ss(s.station));
    g.set_main(ss(s.main));
    g.set_artist(ss(s.artist));
    g.set_text(ss(s.text));
    g.set_spoken(ss(s.spoken));
    // the station keys: none while the plugin is stopped
    shown_ = running ? stationsNow(row) : std::vector<Station>{};
    std::vector<::DabKey> keys;
    for (const Station& st : shown_) { keys.push_back(key(st.name, st.name, st.on)); }
    stationRows_.set(keys);
    channels_ = channelsOf(row.presets, state.centreHz, state.tunedHz);
    const auto chips = [](const std::vector<Channel>& from) {
        std::vector<::DabKey> out;
        for (const Channel& c : from) { out.push_back(key(c.label, c.full, c.on)); }
        return out;
    };
    channelRows_.set(chips(channels_.shown));
    moreRows_.set(chips(channels_.more));
    // "Allow it to move the receiver": only where there is no channel to press and nothing is received
    const bool ask = running && !in.locked && row.presets.empty() && faceKeysOf(row, state.centreHz, state.tunedHz).askTune;
    g.set_allow_label(ss(ask ? std::string(cascade::i18n::tr("Allow it to move the receiver")) : std::string()));
    // "Set up what it needs": only when a chosen station has stayed silent
    if (!soundMissing(in)) { silentSince_.reset(); }
    else if (!silentSince_) { silentSince_ = std::chrono::steady_clock::now(); }
    const bool silent = silentSince_ && std::chrono::steady_clock::now() - *silentSince_ >= kSilence;
    g.set_setup_label(ss(silent && kit_.offersSetup(&row) ? std::string(cascade::i18n::tr("Set up what it needs")) : std::string()));
    return true;
}

}  // namespace foxsdr::simpleview::dabface
