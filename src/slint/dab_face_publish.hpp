// dab_face_publish.hpp - THE LCD RADIO'S PUBLISHER (0.99.122, lane LR1): fills the DabFace global of ui/dab_radio_face.slint from the plugin's RADIO instrument, its panel rows and its presets, and
// turns its keys into the same presses the Standard view's page sends (dab_face_logic.hpp has the rules). Nothing is sent anywhere.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <chrono>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "dab_face_logic.hpp"
#include "foxsdr_api.h"
#include "kit_publish.hpp"
#include "main.h"
#include "plugin_kit.hpp"
#include "simple_view_rows.hpp"

namespace foxsdr::simpleview::dabface {

class Publisher {
public:
    Publisher(MainWindow& ui, foxsdr::slintkit::KitPublisher& kit, foxsdr::slintkit::PluginKit& plugins) : ui_(ui), kit_(kit), plugins_(plugins) {}
    // True when this plugin's page is the LCD radio (it has, or had before it was stopped, the RADIO instrument); the global is then up to date.
    bool publish(const foxsdr::slintkit::PluginRow& row, bool running, const FoxReceiverState& state);

private:
    void wire();
    std::vector<Station> stationsNow(const foxsdr::slintkit::PluginRow& row) const;
    void pressStation(int shown);
    void step(int dir);
    void pressChannel(const std::vector<Channel>& keys, int index);

    MainWindow& ui_;
    foxsdr::slintkit::KitPublisher& kit_;
    foxsdr::slintkit::PluginKit& plugins_;
    SteadyRows<::DabKey> stationRows_, channelRows_, moreRows_;   // one model each, updated in place, so that a press is not lost
    std::vector<Station> shown_;        // the stations the keys stand for, in their order
    Channels channels_;
    std::string file_;                  // the plugin on the glass
    std::set<std::string> radios_;      // the module files that have shown the instrument since the program started: stopped, they keep this page
    std::optional<std::chrono::steady_clock::time_point> silentSince_;
    bool wired_ = false;
};

}  // namespace foxsdr::simpleview::dabface
