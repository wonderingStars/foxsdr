// tour_publish.hpp - the first-launch tour's PUBLISHER (LANE UI): the Tour global of the Slint window filled and its act(id, text) answered, over the pure rules of tour_logic.hpp.
//
// WHAT IT DOES: reads the profile state (tour.json beside the settings), offers the welcome card when tour_logic's rule says so, answers the keys, and for each stop makes the control visible by
// the routes the keys use (Env::prepare), reads the rectangle the control's own anchor handed to the global, cuts it to what is really visible, places the caption card wholly inside the window
// and, on every way out, puts the window back as it was (Env::capture / Env::restore). It sends no engine command; the only thing the tour ever changes is the source, on the one key
// "Try the built-in generator" (Env::selectGenerator, the same call the Source list makes).
//
// THE SEAMS (design section 8; the core lane replaces them when it is merged):
//   switchedOff   FOXSDR_SLINT_TOUR_OFF=1 (read every tick), or setSwitchedOff();
//   updateSettled true FOXSDR_SLINT_TOUR_SETTLE_MS (default 4000) after the window is up, or setUpdateSettled();
//   the counts    Env::note (null = none); every count is also kept in a list the drive scripts read as `state tour.count.<token>`.
// TEST SEAMS (a bounded run only): FOXSDR_SLINT_TOUR=1 lets the card appear; FOXSDR_SLINT_TOUR_STATE=pending|never|absent sets the profile state; FOXSDR_SLINT_TOUR_SAVE=1 lets a bounded run write
// tour.json; FOXSDR_SLINT_TOUR_RADIO=found|none|driver stands in for the radio check's facts.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <functional>
#include <memory>
#include <string>

#include <slint.h>

#include "main.h"
#include "tour_logic.hpp"

namespace foxsdr::slinttour {

class TourPublisher {
public:
    struct RadioFacts { bool scanSent = false; bool busy = false; bool setupDone = false; int deviceRows = 0; bool rtlWrongDriver = false; };
    struct Env {
        MainWindow* ui = nullptr;
        std::string settingsDir;                        // where tour.json lives; "" = nothing is kept
        bool bounded = false;                           // a bounded --frames run
        bool brandNewProfile = false;                   // the wizard's firstRunNeeded
        std::function<Saved()> capture;                 // the window as it is now (F7)
        std::function<void(const RestoreStep&)> restore;   // puts one thing back
        std::function<bool(int)> prepare;               // makes the control of stop n visible by the keys' own routes; false = it cannot be (the stop is left out)
        std::function<RadioFacts()> radioFacts;         // the radio check's facts
        std::function<void()> openRadioSetup;           // the Source section's RADIO SETUP route
        std::function<void()> selectGenerator;          // the Source list's row 0
        std::function<void(CountKind, int)> note;       // the count seam (OUTPUT)
    };
    explicit TourPublisher(Env env);
    ~TourPublisher();
    TourPublisher(const TourPublisher&) = delete;
    TourPublisher& operator=(const TourPublisher&) = delete;

    void wire();                          // registers Tour.act (once, after the window is created)
    void tick(long tickNo);
    bool startByHand();                   // the App menu entry and the palette row (false when switched off or already running)
    bool entryAllowed() const;            // the menu and palette show the entry
    void escape();                        // the window's Esc
    bool active() const;
    void setSwitchedOff(bool off);        // INPUT seam (the core lane's featureOff("tour"))
    void setUpdateSettled(bool settled);  // INPUT seam (the core lane's "update check settled")
    std::string readState(const std::string& what, std::string& out) const;   // `state tour.<what>`

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace foxsdr::slinttour
