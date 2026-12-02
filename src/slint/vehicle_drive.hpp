// vehicle_drive.hpp - VEHICLE MODE against the engine (CV1c): the receive-only hold, and the receive watchdog of every radio (vehicle_logic.hpp ReceiveWatchdog)
// fed from the C API table and answered with its commands. No Slint: tests/test_vehicle_watchdog.cpp drives the real engine with it.
//
// WHAT IT SENDS: FOXAPP_OP_RECEIVE_ONLY (on when the mode is entered, off when it is left), FOXAPI_OP_RUN, FOXAPI_OP_SCAN_DEVICES and FOXAPP_OP_UNATTENDED_SELECT.
// Nothing else, and no op of the transmitter's. It asks nothing of the user.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "foxsdr_api.h"
#include "vehicle_logic.hpp"

namespace foxsdr::slintvehicle {

inline constexpr int kVehicleRadios = 8;

class Driver {
public:
    Driver(const FoxEngineApi* api, FoxSession* session) : api_(api), session_(session) {}

    // Vehicle mode is entered. Radio 1 is wanted from now; every other radio that is running now is wanted too. `savedRadioId` is the radio vehicle mode last
    // received on, used when `atStart` (a start with Windows) and no radio is open yet.
    void enter(const std::string& savedRadioId, bool atStart);
    // Vehicle mode is left: the watchdogs stop and the receive-only hold is lifted.
    void leave();
    // Vehicle mode's STOP RECEIVE / START RECEIVE.
    void setReceive(bool on);
    // Once a tick while the mode is on. `nowS` is a steady clock in seconds.
    void tick(double nowS);

    bool active() const { return active_; }
    bool receiveWanted() const { return receive_; }
    // The engine says the receive-only hold is on (fact.receiveOnly).
    bool holdConfirmed();
    // The worst state among the watched radios, and the tries made for it (0 when receiving).
    WatchState state() const;
    int attempts() const;
    // The radio-1 device vehicle mode is receiving on, "" none: what vehicle.json keeps for a start with Windows.
    const std::string& radioId() const { return watch_[0].radioId(); }
    std::uint64_t restarts() const { return orders_; }   // orders sent since the mode was entered, the first start included

private:
    bool readLook(int radio, RadioLook& out);
    std::string fact(const std::string& key);
    void send(std::uint32_t op, int radio, std::int64_t ival, const std::string& text = std::string());

    const FoxEngineApi* api_;
    FoxSession* session_;
    bool active_ = false;
    bool receive_ = false;
    std::uint64_t orders_ = 0;
    std::array<ReceiveWatchdog, kVehicleRadios> watch_{};
    std::array<bool, kVehicleRadios> watched_{};
};

}  // namespace foxsdr::slintvehicle
