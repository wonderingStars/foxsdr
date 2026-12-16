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
#include <optional>
#include <string>
#include <vector>

#include "dab_face_publish.hpp"
#include "foxsdr_api.h"
#include "kit_publish.hpp"
#include "main.h"
#include "plugin_kit.hpp"
#include "simple_view_logic.hpp"
#include "simple_view_rows.hpp"

namespace foxsdr::simpleview {

// What the host gives it: the engine's commands, the saved text, the spectrum, and the three things only the host can do.
struct Hooks {
    std::function<void(const std::vector<Act>&)> act;                    // the acts, as the Standard view's keys send them (main.cpp turns each into one command)
    std::function<std::string()> loadText;                              // the interface half's view3d text
    std::function<void(const std::string&)> saveText;                   // ...and its saver
    std::function<std::string()> loadMemory;                            // what Simple remembers on this PC (the config key "simpleMemory"): the plugins used lately and what Simple itself started
    std::function<void(const std::string&)> saveMemory;                 // ...and its saver. Nothing of it is sent anywhere.
    std::function<std::int32_t(std::uint64_t, FoxSpectrumInfo&, float*, std::uint32_t)> spectrum;   // read_spectrum's contract
    std::function<void()> lookAgain;                                    // the first run's FM look, started again (core/first_sound_host.hpp)
    std::function<bool()> looking;                                      // ...and whether it is running
    std::function<std::string()> lookNote;                              // ...and, when it could not look, why (one sentence); "" after a look that ran
    std::function<std::string()> radioTrouble;                          // the chosen radio's "losing signal" sentence ("" none; radioTroubleLine)
    std::function<SourceKind()> source;                                 // what the chosen radio is really listening to (sourceOf; unset: a real radio)
    std::function<void()> setupRadio;                                   // "Set up a radio": the setup run again, which opens at its radio page
    std::function<void()> placeOpen;                                    // "Tell FoxSDR where you are": the host's way to ask (the setup's own country-and-town entry; the Standard view's position entry only when no window could be made)
    cascade::core::firstsound::Band band;                               // the FM band of this country
    std::function<std::optional<simplegain::Dev>()> gain;               // the chosen radio's gain (nothing: no open radio, or none to adjust); read every tick
    std::function<void(const std::vector<simplegain::Send>&)> gainSend;
    std::function<void(const std::string&)> quietPage;   // the plugin beside which the receiver is quiet ("" none)  // ...and the writes the Gain row asks for (job SG1)
    std::function<BandList()> bandList;                                 // lane WF1's page: in AM its stations are on the keys (unset: FM, the view's own list); read every tick
};

// a station on the keys: where it is, the name it sends (RDS; "" not heard) and how far it stood above the noise (for the waterfall's labels)
struct KnownStation {
    double hz = 0.0;
    std::string name;
    double snrDb = 0.0;
};

class SimpleViewPublisher {
public:
    std::vector<KnownStation> knownStations() const;
    SimpleViewPublisher(MainWindow& ui, foxsdr::slintkit::KitPublisher& kit, foxsdr::slintkit::PluginKit& plugins, Hooks hooks);
    // Wires the keys of the SimpleView global (once, after the window is created) and reads the saved choice.
    void wire();
    // Once a tick, with the radio's state (it publishes only while the Simple view is up).
    void tick(const FoxReceiverState& state);
    bool simple() const { return session_.simple(); }
    // The view switch: sends the engine nothing, so a radio that plays keeps playing; saves the choice.
    void setSimple(bool simple);
    // The program closes: the radio gets back the gain it had before Simple changed it.
    void closing();
    const std::string& chosen() const { return session_.chosen(); }
    // The read-back seam of a bounded run: "view=simple;face=<n>;rail=<id,id>;chosen=<id>;stations=<n>".
    std::string stateLine() const;

private:
    void pick(const std::string& id);             // a key of the column or of "More": stop what Simple started, start the new one, bring the radio back
    void carryOut(const std::string& id);         // planSwitch's plan, sent
    void keepMemory();                            // saves what changed
    std::vector<std::string> muteFiles() const;   // the module files of the plugins that hold the sound
    void publishMore();
    void publishNote(const FoxReceiverState& state);
    void publishSource();                         // the line that says there is no real radio, on every face
    void publishRail(const std::vector<RailItem>& rail);
    void publishRadio(const FoxReceiverState& state);
    void stepStation(int dir);                    // Previous / Next: through the FM list, or through WF1's AM list
    void publishFaceKeys(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state);
    void pressFaceKey(int index);
    void publishPlugin(const RailItem& item, const FoxReceiverState& state);
    void publishAircraft(const foxsdr::slintkit::PluginRow& row, const FoxReceiverState& state);
    void feedStations(const FoxReceiverState& state);
    void release(bool leaving);
    void gainTick(const std::optional<simplegain::Page>& page);   // the Gain row: applies, gives back and publishes (simple_gain.hpp)
    void pressGain(int dir);                                      // its minus (-1), plus (+1) and Auto (0)
    RadioIn radioIn(const FoxReceiverState& state) const;
    bool changed(const std::string& key, const std::string& sig);

    MainWindow& ui_;
    foxsdr::slintkit::KitPublisher& kit_;
    foxsdr::slintkit::PluginKit& plugins_;
    dabface::Publisher dab_{ui_, kit_, plugins_};   // the LCD radio (lane LR1): the page of a plugin with the RADIO instrument
    Hooks hooks_;
    Session session_;
    StationList stations_;
    BandList band_;                              // as the hook gave it on the last tick
    SourceKind source_ = SourceKind::Radio;      // as the hook gave it on the last tick
    std::vector<float> bins_;
    std::optional<double> meterSnrDb_;          // the signal meter: how far the channel at meterHz_ stands above the noise; empty when the capture cannot tell
    double meterHz_ = 0.0;
    std::uint64_t spectrumSeq_ = 0;
    FoxReceiverState state_{};
    std::vector<RailItem> rail_;     // every activity
    std::vector<RailItem> shown_;    // the column as it is drawn (shortRailOf)
    // every list on screen keeps one model and is updated in place, so that a press is not lost when something else changes (simple_view_rows.hpp)
    SteadyRows<::SimpleRailRow> railRows_;
    SteadyRows<::SimpleRailRow> moreRows_;
    SteadyRows<::SimpleChip> chipRows_;
    SteadyRows<::SimpleFact> factRows_;
    std::vector<Station> chipStations_;   // the stations the keys on screen stand for, in their order
    Memory memory_;
    simplegain::Keeper gain_;
    std::string gainPage_;
    Silencer silencer_;
    void quiet(const std::string& key) { if (const std::optional<std::string> ask = silencer_.tick(key); ask && hooks_.quietPage) { hooks_.quietPage(*ask); } }           // the page whose gain the row is showing ("" no row)
    std::string memorySaved_;
    std::string typed_;              // the search box of "More"
    std::string freqNote_;           // "" or why what was typed was not tuned
    bool lookAsked_ = false;         // "Look for stations again" was pressed and its answer is not on the page yet
    double lastBandHz_ = 0.0;        // the last broadcast frequency heard with no plugin holding the sound (returnAfterSoundStop)
    std::string lookNote_;           // that answer: how many it found, or why it could not look; "" none
    std::map<std::int64_t, std::string> names_;   // station names heard (RDS), by 100 kHz channel, while the program runs
    std::int64_t tunedChannel_ = 0;
    int tunedTicks_ = 0;             // ticks on this channel: a name is only believed once the tuning has settled
    bool resume_ = false;            // the first tick opens on what Simple left running
    std::map<std::string, std::string> sigs_;
    std::string shownFile_;          // the plugin whose page the face is drawing now ("" none)
    std::string rateSetFor_;   // the page whose waited-for rate has been set, so that it is asked once per opening
    bool wired_ = false;
    bool wasUp_ = false;
    int face_ = 0;
};

}  // namespace foxsdr::simpleview
