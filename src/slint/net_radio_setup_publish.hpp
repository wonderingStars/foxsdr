// net_radio_setup_publish.hpp - THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK in the window (lane F2 of 0.99.118): fills the NetRadioSetup global
// (ui/net_radio_setup.slint) from the pure rules (net_radio_setup_logic) and answers its act(id, text). It reads the engine's fact "net.radios" (what the radio said in
// its reply) and sends ONE command when Open is pressed: the row's own id, with the rate and the profile chosen here. It never contacts the radio itself.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "net_radio_setup_logic.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "foxsdr_api.h"
#include "main.h"

namespace foxsdr::slintnetradio {

class NetRadioSetupPublisher {
public:
    struct Env {
        MainWindow* ui = nullptr;
        std::function<std::string()> radiosFact;   // the engine's fact "net.radios" ("" = none)
        // Sends the open: Mode::Source = SELECT_SOURCE on the selected radio, Mode::Add = RADIO_ADD into cell `slot`. Returns the command's ticket (0 = nothing was sent).
        std::function<std::uint64_t(Mode mode, int slot, const std::string& id)> send;
    };

    explicit NetRadioSetupPublisher(Env env);
    ~NetRadioSetupPublisher();
    NetRadioSetupPublisher(const NetRadioSetupPublisher&) = delete;
    NetRadioSetupPublisher& operator=(const NetRadioSetupPublisher&) = delete;

    void wire();                                  // registers NetRadioSetup.act (once)
    void tick();                                  // follows the fact, publishes what moved
    // Opens the screen for a network row's id; false when the id is not a network row.
    bool open(const std::string& rowId, Mode mode, int slot);
    void close();
    bool isOpen() const;
    void act(const std::string& id, const std::string& text);
    // The engine's answer to the command this screen sent: a refusal is shown in the engine's own words, an accepted open closes the screen.
    void onAnswer(const FoxCommandResult& r);
    // `state netsetup.<what>` for the drive scripts and the tests: open, name, address, board, firmware, status, rate, profile, id, error, rows
    std::string readState(const std::string& what, std::string& out) const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace foxsdr::slintnetradio
