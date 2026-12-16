// setup_win_run.hpp - runs the first-run setup window (0.99.121, lane SW1): builds the host over the engine's own API, shows the window, and returns when the person is done. The program
// calls it BEFORE the main window is made (a new or half-done profile), from the menu row "Run the first-time setup again", and for the existing-user "Fix it now?" sheet.
//
// WHAT IT NEVER DOES: start a radio's reception beyond the check's own open, send anything anywhere, write outside the profile's own folder, or stay open when the window is closed (closing
// means "open FoxSDR anyway": nothing is lost, the answers so far are kept and setup resumes at the next start).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "core/setup_host.hpp"
#include "core/config.hpp"
#include "core/setup_look.hpp"
#include "core/window_handover.hpp"
#include "simple_view_choice.hpp"
#include "foxsdr_api.h"
#include "setup_win_publish.hpp"   // SetupWindow: main.h in the program, setup_window.h in a test

namespace foxsdr::setupwin {

struct RunInputs {
    const FoxEngineApi* api = nullptr;
    FoxEngine* engine = nullptr;
    FoxSession* session = nullptr;                 // the program's own session: this thread's. Heartbeated while the window is up.
    std::string configPath;                        // config.json of this profile
    cascade::core::setup::SetupHost::Mode mode = cascade::core::setup::SetupHost::Mode::Setup;
    cascade::core::setup::Origin origin = cascade::core::setup::Origin::NewProfile;
    cascade::core::setup::RunGuard guard = cascade::core::setup::RunGuard::Ok;
    cascade::core::setup::IdentityPort* identity = nullptr;   // who runAtStart asks about the account; null = this machine's own answer (a test hands its own: a desktop without a shell has no owner)
    bool storePackage = false;
    // SV1's one writer of the saved view choice (Simple / Standard): the seam the merge binds. null: nothing is written (the choice is only recorded in the answers file).
    std::function<bool(cascade::core::setup::Look)> saveViewChoice;
    // Makes the window (the program's renderer choice wraps this). Required.
    std::function<slint::ComponentHandle<SetupWindow>()> createWindow;
    // Runs on the new window before it is shown (the language's font faces).
    std::function<void(SetupWindow&)> prepareWindow;
    bool handedFromLegacy = false;                 // this program was started by the Legacy window (its look is Classic, whatever the choice file says)
    bool chosenByPerson = false;                   // ...and the person asked for that in Classic (its mode key or its Switch button): that choice wins over "they keep their window"
    bool ownHeartbeat = false;                     // true when nothing else heartbeats `session` while the window is up (the start-up run, before the program's tick exists)
};

// THE SETUP'S WRITER OF THE SAVED SIMPLE / STANDARD CHOICE, as the program hands it to RunInputs::saveViewChoice (main.cpp). Told Simple or Standard; never told Classic.
// `duties` holds the program's copy of the interface's half of the settings; `live` is the running Simple view's own switch, empty before that view exists.
template <class Duties>
bool saveSetupViewChoice(Duties& duties, cascade::core::setup::Look look, const std::function<void(bool)>& live) {
    const bool simple = look == cascade::core::setup::Look::Simple;
    cascade::core::AppConfig half = duties.interfaceHalf();
    // The setup tells the running engine the look's word itself; the program's own copy of the half must say the same, or its next save puts the old word back.
    const char* const word = cascade::core::setup::lookWord(look);
    const bool newWord = half.uiLook != word;
    half.uiLook = word;
    // Classic (told by setup_win_run.cpp, for the word alone): there is no view to choose, so the Simple memory stays as it is.
    if (look == cascade::core::setup::Look::Classic) { return !newWord || duties.saveInterfaceHalf(half); }
    if (live) {
        if (newWord) { (void)duties.saveInterfaceHalf(half); }
        live(simple);
        return true;
    }
    const std::string text = foxsdr::simpleview::withSimpleChoice(half.view3d, simple);
    if (!newWord && text == half.view3d) { return true; }
    half.view3d = text;
    return duties.saveInterfaceHalf(half);
}

// What the hand-over's mark says to runAtStart. Classic's own start-up hand-over for the setup carries "|setup"; any other one from Classic that did not fail is the person's choice.
inline void arrivedFrom(RunInputs& in, const cascade::core::handover::Marker& m) {
    in.handedFromLegacy = m.present && m.from == cascade::core::handover::Window::Legacy;
    in.chosenByPerson = in.handedFromLegacy && m.note.empty() && !m.forSetup;
}

struct RunOutcome {
    bool shown = false;                            // a window was put up
    bool openedFoxSdr = false;                     // the person pressed "Open FoxSDR" (or closed the window, or the sheet ended)
    bool setupFinished = false;                    // the whole setup ran to its end
    bool firstTimeSetup = false;                   // the first-time setup was offered (new or updating person), not the radio sheet
    bool sheetFixPressed = false;
    bool radioLeftSelected = false;                // closed before the end, a NEW person, and a radio the check found working was selected again
    bool backToLegacy = false;                     // an existing Legacy person was offered setup and kept that look: the caller hands back to the Legacy window
    cascade::core::setup::FinishResult finish;
};

// One setup on its window, driven by Slint's own timer: no event loop of its own, so it also runs INSIDE the running program (the menu's "Run the first-time setup again").
class SetupSession {
public:
    explicit SetupSession(RunInputs in);
    ~SetupSession();
    SetupSession(const SetupSession&) = delete;
    SetupSession& operator=(const SetupSession&) = delete;
    bool start();                                  // false: nothing to show (an existing profile asked for the new-profile setup)
    bool active() const;
    const RunOutcome& outcome() const;
    void onDone(std::function<void()> cb);         // called (once, on the UI thread) when the window has closed and the worker has stopped
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// THE PLACE ENTRY ON ITS OWN (the country-and-town entry of the Location step, nothing before it or after it): for any face that needs a receiver position and has none (lane SV1's place card `placeOpen`
// hook binds here at the merge). Non-modal like the menu's setup: hold the returned session while it is active. `onDone(saved)` runs once on the UI thread when the window has closed; `saved` is true
// when a position was kept (through the engine's SET_POSITION). nullptr when no window could be made.
std::unique_ptr<SetupSession> openPlaceEntry(RunInputs in, std::function<void(bool saved)> onDone);

// The three stores of the chosen look bound to THIS program (core/setup_look.hpp): store 1 (AppConfig::uiLook) through the running engine's interface half, store 2 through `saveViewChoice` (SV1's
// writer, bound at the merge), store 3 the hand-over's. The mode button calls core::setup::setLook(look, liveLookPorts(...)).
cascade::core::setup::LookPorts liveLookPorts(const FoxEngineApi* api, FoxSession* session, const std::string& configPath, std::function<bool(cascade::core::setup::Look)> saveViewChoice);

// Blocks in Slint's event loop until the window is closed. Call on the program's UI thread.
RunOutcome runSetup(RunInputs in);

// The program's start-up call, BEFORE the main window: a profile that needs setup (new, or half done) gets the whole setup; an existing profile is offered it once
// (0.99.122, its own settings filled in) and after that gets the "Fix it now?" sheet when RK1's rules
// say so (at most once a day, never while a radio works); anything else returns at once with `shown` false. Only as the ordinary user (the run guard).
RunOutcome runAtStart(RunInputs in);

// THE AIRCRAFT DECODER (core/own_plugins.hpp; the owner: installed "no matter what"). Called once the setup at the start is off the screen (finished, skipped, closed or never
// shown), at a real start only: writes its note unless it has been there once, and tells the running engine to look. The engine fetches it, never this window.
void askForAircraftPlugin(const RunInputs& in, bool engineWaits);   // engineWaits: ServiceOptions::ownPluginsAfterSetup held its look back

// The program's answer to "should the existing-user sheet be asked at this start?": reads the profile's facts (the radio probe, the saved radio, the flag, the day) and applies RK1's rules.
bool fixSheetDueNow(const std::string& configPath, const std::string& savedSourceKind);

}  // namespace foxsdr::setupwin
