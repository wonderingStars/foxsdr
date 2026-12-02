// vehicle_publish.hpp - VEHICLE MODE on the screen (CV1c): ui/vehicle.slint's VehicleModel filled and its keys wired, over the rules (vehicle_logic.hpp), the engine
// driver (vehicle_drive.hpp), the plugins' map targets (plugin_kit.hpp) and the map compositor. It writes no log line (vehicle_logic.hpp says why).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "foxsdr_api.h"
#include "main.h"   // the generated Slint window: MainWindow and the VehicleModel global
#include "map_compositor.hpp"
#include "vehicle_drive.hpp"
#include "vehicle_logic.hpp"

namespace foxsdr::slintkit {
class PluginKit;
}

namespace foxsdr::slintvehicle {

// What the window hands over: everything the mode needs that is not the engine's.
struct Env {
    const FoxEngineApi* api = nullptr;
    FoxSession* session = nullptr;
    foxsdr::slintkit::PluginKit* kit = nullptr;   // the map's targets and basemap; may be null (a test): the map is then the coastline alone
    std::string configPath;                        // vehicle.json goes beside it; "" keeps everything in memory
    std::string version;                           // recorded with an acceptance
    std::string exePath;                           // what "start with Windows" runs
    bool storeCopy = false;                        // a Microsoft Store copy: its start-up entry is the package's, not the Run key's
    Autostart* autostart = nullptr;                // never null
    std::function<void(bool)> fullscreen;          // the window goes full screen (true) and comes back (false)
};

class Publisher {
public:
    Publisher(MainWindow& ui, Env env);

    // Connects VehicleModel's keys. Once.
    void wire();
    // Vehicle mode is asked for (the menu; `atStart`: the --vehicle start). Shows the notice with its tick unless today's text has been accepted.
    void request(bool atStart);
    // Vehicle mode is left (its own key, or the window closing: the hold is lifted).
    void leave();
    // Once a window tick. `state` is radio 1's, as the window reads it; `nowS` a steady clock.
    void tick(const FoxReceiverState& state, double nowS);
    // A shortcut of the window's key table while the notice or the vehicle screen is up: true = dealt with here, or not allowed under it.
    bool shortcut(const std::string& id);

    bool active() const { return gate_.state() == GateState::On; }
    bool noticeUp() const { return gate_.state() == GateState::AskingNotice; }
    // The red night colours are wanted now: the mode is on (or its notice is up) and night is chosen.
    bool night() const { return active() && store_.get().night; }
    Driver& driver() { return driver_; }

private:
    void enter(bool atStart);
    void publishGate();
    void publishFigures(const FoxReceiverState& state);
    void publishAutostart();
    void publishMap(const FoxReceiverState& state);
    void send(const FoxCommand& c);
    static std::string today();

    MainWindow& ui_;
    Env env_;
    SettingsStore store_;
    Gate gate_;
    Driver driver_;
    bool atStart_ = false;
    double enteredAtS_ = -1.0;
    bool holdSeen_ = false;
    double volume_ = 0.0;
    bool muted_ = false;
    std::string autostartTrouble_;

    // the map
    slintmap::TileCompositor map_;
    std::vector<std::uint8_t> mapPixels_;   // the composed picture, in day colours
    int mapW_ = 0, mapH_ = 0;
    bool mapDirty_ = true;
    bool mapNightShown_ = false;
    bool tilesSet_ = false;
    std::string tilesAttribution_;
    double centreLat_ = 0.0, centreLon_ = 0.0, spanDeg_ = 180.0;
    bool follow_ = true;                    // the centre is the receiver's position
    bool viewChosen_ = false;               // a first position (the receiver's, or a target's) has set the view
    std::string targetsSignature_;
};

}  // namespace foxsdr::slintvehicle
