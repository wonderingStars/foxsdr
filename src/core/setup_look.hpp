// setup_look.hpp - THE ONE WRITER OF THE CHOSEN LOOK (0.99.121, lane SW1).
//
// The look the person chose (Simple, Standard or Classic) is kept in THREE stores, by three different parts of the program:
//   1. AppConfig::uiLook          the settings key ("simple" / "standard" / "classic"; lane SM1). The Interface half of the settings file.
//   2. the Simple view's own saved choice (lane SV1's raw "simpleview" entry, written by SV1's one writer): Simple turns it on, Standard and Classic turn it off.
//   3. the window hand-over's remembered window (core/window_handover.hpp, the `window-choice` file): Legacy for Classic, New for the other two.
// They must never disagree, so ONE function writes all three: setLook(). The first-run setup calls it at its end; the mode button (lane MS1) calls it when the person changes mode later.
// Nothing else writes AppConfig::uiLook (applyOutcomeToConfig no longer does), and setLook never writes a store a second way: store 2 goes through the writer it is handed (SV1's), store 3 through
// handover::writeChoice (or the one it is handed in a test), store 1 through the port it is handed (the running engine's interface half in the program, the file with no engine).
//
// It tries all three even when one fails, and says which failed (LookResult), so a disagreement is never silent. lookStoresAgree() reads the three back for the tests and for a caller that wants to check.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef CASCADE_CORE_SETUP_LOOK_HPP
#define CASCADE_CORE_SETUP_LOOK_HPP

#include <functional>
#include <string>

#include "core/setup_flow.hpp"

namespace cascade::core::setup {

struct LookPorts {
    std::string configPath;                                  // config.json of this profile ("" = a hermetic run: stores 1 and 3 keep nothing)
    // Store 1. Bound to the running engine's interface half in the program (setupwin::liveLookPorts); left empty it is the FILE (ConfigStore load, set, save) - right only when no engine holds the file.
    std::function<bool(Look)> saveUiLook;
    // Store 2: lane SV1's one writer (SimpleViewPublisher::setSimple), bound at the merge. Called with EVERY look so the saved Simple choice can never outlive a change to another look.
    // Empty: the Simple view's choice is not kept by this build (result.viewBound is false and that is not a failure).
    std::function<bool(Look)> saveViewChoice;
    // Store 3. Empty: handover::writeChoice. A test hands in its own to make one store fail.
    std::function<bool(const std::string& configPath, bool legacy)> saveWindowChoice;
};

struct LookResult {
    Look look = Look::Simple;
    bool uiLookSaved = false;
    bool viewBound = false;       // a writer for store 2 was handed in
    bool viewSaved = false;
    bool windowSaved = false;
    bool classic = false;         // the Legacy window is the remembered one
    bool ok() const { return uiLookSaved && (!viewBound || viewSaved) && windowSaved; }
};

// Writes all three. A hermetic call (no configPath, no engine port) keeps nothing in stores 1 and 3 and reports them as not saved.
LookResult setLook(Look look, const LookPorts& ports);

// What the three stores hold now, read back. `simple` is -1 when the caller has no reader for store 2.
struct LookStores {
    std::string uiLook;           // store 1 as written in the file ("" when unset)
    int simple = -1;              // store 2: 1 on, 0 off, -1 not read
    bool legacy = false;          // store 3
};
// True when the three hold the same look: uiLook == lookWord(look); simple (when read) == (look == Simple); legacy == (look == Classic).
bool lookStoresAgree(Look look, const LookStores& s);
// Store 1 and 3 read from the profile's files (store 2 is the caller's to read).
LookStores readLookStoresFromFiles(const std::string& configPath);

// The default of store 1, when no engine holds the file: load, set uiLook, save. False when it could not be saved.
bool saveUiLookToFile(const std::string& configPath, Look look);

}  // namespace cascade::core::setup

#endif  // CASCADE_CORE_SETUP_LOOK_HPP
