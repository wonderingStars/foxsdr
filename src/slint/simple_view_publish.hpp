// simple_view_publish.hpp - THE SIMPLE VIEW'S PUBLISHER (0.99.121, lane SV1; owner, 11 Dec 2026: "a super simple ui for real beginners").
//
// Fills the SimpleView global of ui/simple_view.slint once a tick from what the program already knows (the receiver's state, the plugin kit's rows and tracks) and turns each of its keys into what
// the same Standard-view key does. The rules are simple_view_logic.cpp's (tested without a window); the page a plugin's face draws is the kit's own (KitPublisher::faceOpen, simple_view_kit.cpp).
//
// IT HIDES CONTROLS AND NEVER RESULTS, and it sends nothing: no new data goes anywhere, the receiver's position is read from the state and never leaves the program, and nothing about the use
// of this view is counted here. (A count of Simple users would hook in where the saved choice is written, `setSimple` below; nothing is built.)
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "foxsdr_api.h"
#include "kit_publish.hpp"
#include "main.h"
#include "plugin_kit.hpp"
#include "simple_view_logic.hpp"

namespace foxsdr::simpleview {

// What the host gives it: the engine's commands, the saved text, the spectrum, and the three things only the host can do.
struct Hooks {
    std::function<void(const std::vector<Act>&)> act;                    // the acts, as the Standard view's keys send them (main.cpp turns each into one command)
    std::function<std::string()> loadText;                              // the interface half's view3d text
    std::function<void(const std::string&)> saveText;                   // ...and its saver
    std::function<std::int32_t(std::uint64_t, FoxSpectrumInfo&, float*, std::uint32_t)> spectrum;   // read_spectrum's contract
    std::function<void()> lookAgain;                                    // the first run's FM look, started again (core/first_sound_host.hpp)
    std::function<bool()> looking;                                      // ...and whether it is running
    std::function<void()> placeOpen;                                    // "Tell FoxSDR where you are": the host's way to ask (the setup's own country-and-town entry; the Standard view's position entry only when no window could be made)
    cascade::core::firstsound::Band band;                               // the FM band of this country
};

class SimpleViewPublisher {
public:
    SimpleViewPublisher(MainWindow& ui, foxsdr::slintkit::KitPublisher& kit, foxsdr::slintkit::PluginKit& plugins, Hooks hooks);
    // Wires the keys of the SimpleView global (once, after the window is created) and reads the saved choice.
    void wire();
    // Once a tick, with the radio's state (it publishes only while the Simple view is up).
    void tick(const FoxReceiverState& state);
    bool simple() const { return session_.simple(); }
    // The view switch: sends the engine nothing, so a radio that plays keeps playing; saves the choice.
    void setSimple(bool simple);
    const std::string& chosen() const { return session_.chosen(); }
    // The read-back seam of a bounded run: "view=simple;face=<n>;rail=<id,id>;chosen=<id>;stations=<n>".
    std::string stateLine() const;

private:
    void publishRail(const std::vector<RailItem>& rail);
    void publishRadio(const FoxReceiverState& state);
    void publishPlugin(const RailItem& item, const FoxReceiverState& state);
    void publishAircraft(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state);
    void feedStations(const FoxReceiverState& state);
    void release(bool leaving);
    RadioIn radioIn(const FoxReceiverState& state) const;
    bool changed(const std::string& key, const std::string& sig);

    MainWindow& ui_;
    foxsdr::slintkit::KitPublisher& kit_;
    foxsdr::slintkit::PluginKit& plugins_;
    Hooks hooks_;
    Session session_;
    StationList stations_;
    std::vector<float> bins_;
    std::uint64_t spectrumSeq_ = 0;
    FoxReceiverState state_{};
    std::vector<RailItem> rail_;
    std::map<std::string, std::string> sigs_;
    std::string shownFile_;          // the plugin whose page the face is drawing now ("" none)
    bool wired_ = false;
    bool wasUp_ = false;
    int face_ = 0;
};

}  // namespace foxsdr::simpleview
