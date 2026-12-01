// tour_logic.hpp - the first-launch tour's PURE rules (LANE UI, design TOUR-DESIGN-2026-11-24.md sections 1-3 and 8). No Slint, no engine, no clock, no file but the one text it parses.
//
// WHAT IT HOLDS
//   * the profile state (F1): absent / pending / never, its text form (a tiny file beside the settings) and the rule that makes it `pending` (a brand-new profile only);
//   * the offer rule (F2, F8): when the welcome card may appear. OFF UNLESS THE WEBSITE SAYS ON (0.99.118): no tour, no card and no menu entry until foxsdr.com has answered this
//     session's update check without switching the tour off, and the card only ever offers itself when that answer came soon after the window appeared;
//   * the radio-check settle rule (F3): when the window knows enough to speak about the radio;
//   * the step machine (F2-F5): card, radio check, up to eight stops, the end, every way of leaving, the three counts and the state each ending leaves behind;
//   * the stops that are left out (G3) and the step counter that follows;
//   * the caption card's placement (G3): always wholly inside the window, a pure function;
//   * the saved window state (F7) and what puts it back;
//   * the guarded start (F5): a tour that cannot start leaves the program as it was.
//
// ONE INPUT FROM OUTSIDE: setSiteOn(on, how long the window has been up), fed by HostDuties::featureAllowed("tour") on every tick. The count is an OUTPUT (Hooks::note): the window
// gives it the usage ledger (tour_counts.hpp), which keeps a count only while Usage reporting and Diagnostics are on; the list kept here is the one the drive scripts read.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace foxsdr::slinttour {

// ------------------------------------------------------------------------------------------------------ the numbers on the card
// OWNER DECIDES (prep/TOUR-STRINGS-2026-11-24.md, line card.l2.num): the number in "More than N decoders in the plugin store". 40 is the only claim the evidence supports: the
// released catalogue is 43 ids; the proposal's 100 was "from my notes". ONE constant, used by decoderLine() only.
inline constexpr int kCardDecoderCount = 40;
inline constexpr int kStops = 8;
inline constexpr int kMaxRadios = 8;        // the card and stop 7 say "eight": src/engine/receiver.hpp kMaxReceivers; a test compares them in the source scan

// ------------------------------------------------------------------------------------------------------ F1: the profile state
enum class State { Absent, Pending, Never };
const char* stateName(State s);                       // "absent" / "pending" / "never"
std::string stateToText(State s);                     // the file's content: {"state":"pending"}
State stateFromText(const std::string& text);         // anything unreadable is Absent: the person is never offered because of a damaged file
// The file: `tour.json` beside the settings (its own file: no AppConfig member, no halves-table row, nothing the Legacy window reads). Absent file or an empty folder name = Absent.
State readStateFile(const std::string& settingsDir);
bool writeStateFile(const std::string& settingsDir, State s);                  // false when it could not be written (the tour then simply offers again next time)
// A brand-new profile (the wizard's firstRunNeeded) by a version that has the tour starts `pending`; an updating profile has no value and stays Absent. `never` is never overwritten.
State stateForNewProfile(State existing, bool brandNewProfile);

// ------------------------------------------------------------------------------------------------------ F2, F8: the offer rule
struct OfferInputs {
    State state = State::Absent;
    bool siteOn = false;             // the website's switch: true only while its answer allows the tour (off until it has answered)
    bool answeredInTime = false;     // that answer first allowed the tour within kOfferAnswerMs of the window appearing: a later one must not pop a card up in the middle of a session
    bool modalBusy = false;          // another sheet is up (the wizard counts): the card waits
    bool bounded = false;            // a bounded --frames run
    bool seamForce = false;          // FOXSDR_SLINT_TOUR=1: a bounded run may offer
    bool offeredThisSession = false; // the card is offered once a session
    bool active = false;             // a tour is on the screen
};
bool shouldOffer(const OfferInputs& in);
// The App menu entry and the palette row: by hand, whatever the profile state, but only while the website allows the tour and never over a tour.
bool menuEntryAllowed(bool siteOn, bool active);

// ------------------------------------------------------------------------------------------------------ F3: the radio check
enum class Verdict { Wait, Found, None, NoneWrongDriver };
struct RadioInputs {
    long msInStep = 0;               // since the radio-check step opened
    bool scanSent = false;           // the start-up scan op has gone out (1500 ms after the first publish)
    bool busy = false;               // the source line still shows "Scanning for devices..."
    bool setupDone = false;          // the radio-setup probe holds a result
    int deviceRows = 0;              // device rows beyond the fixed ones (signal generator, I/Q file, sound card)
    bool rtlWrongDriver = false;     // the probe has a wrong-driver finding for an RTL-SDR
};
inline constexpr long kRadioCapMs = 6000;
inline constexpr long kOfferAnswerMs = 10000;     // the website's "on" must arrive within this long of the window appearing for the card to offer itself (the menu entry has no such limit)
Verdict radioVerdict(const RadioInputs& in);

// ------------------------------------------------------------------------------------------------------ the counts (the OUTPUT seam)
enum class CountKind { Started, Finished, Skipped };
// The fixed tokens (design section 4): tour.started, tour.finished, tour.skip0 .. tour.skip8
std::string countToken(CountKind k, int step);

// ------------------------------------------------------------------------------------------------------ G3: placement
struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
};
bool rectUsable(const Rect& r, float winW, float winH);      // at least 8 x 8 and inside the window (G3)
// Where the caption card goes: below the target, else above, else right, else left, else over the window's middle; always wholly inside the window with `margin` to spare.
Rect placeCaption(const Rect& target, float cardW, float cardH, float winW, float winH, float margin = 12.f, float gap = 14.f);

// ------------------------------------------------------------------------------------------------------ F7: the saved window state
struct Saved {
    int bank = 0;
    int view = 0;
    bool railFolded = false;
    unsigned openSections = 0;        // bit per row of the bank the tour opens things in
    float panelScroll = 0.f;
    bool operator==(const Saved& o) const {
        return bank == o.bank && view == o.view && railFolded == o.railFolded && openSections == o.openSections && panelScroll == o.panelScroll;
    }
};
// The steps that put `now` back to `saved`, in the order the window must do them. Empty when nothing differs.
struct RestoreStep {
    enum class Kind { View, Bank, Rail, Sections, Scroll } kind;
    int value;
};
std::vector<RestoreStep> restoreSteps(const Saved& saved, const Saved& now);

// ------------------------------------------------------------------------------------------------------ the flow
enum class Phase { Idle, Card, Radio, Stop, End };

// Everything the window draws, in one value.
struct View {
    Phase phase = Phase::Idle;
    int stop = 0;                     // 1..8 while phase == Stop
    int shown = 0;                    // the step counter: this stop's place among the stops not left out
    int total = 0;                    // the stops not left out (so far as is known)
    bool hasBack = false;             // a stop before this one that is not left out
    bool hasNext = false;             // a stop after this one that is not known to be left out
    bool endCard = false;             // this stop (or the End phase) carries the closing sentence and its two keys
    bool highlight = false;           // a target is drawn (false in Card, Radio, End)
    Verdict radio = Verdict::Wait;    // while phase == Radio
};

class Flow {
public:
    struct Hooks {
        std::function<void(CountKind, int)> note;       // the OUTPUT seam: started, finished, skipped at step n (0 = the radio check)
        std::function<void(State)> persist;             // the profile state changed
        std::function<std::uint64_t()> period;          // the counting period of whoever keeps the counts (the usage ledger's countingPeriod): "once a session" is once in each; none = one
    };
    explicit Flow(Hooks h = {});

    // --- the INPUT: the website's switch, told on every tick with how long the window has been up
    void setSiteOn(bool on, long msSinceWindowUp);      // turning off closes a running tour at once: no count, window restored
    bool siteOn() const { return siteOn_; }
    bool answeredInTime() const { return firstOnMs_ >= 0 && firstOnMs_ <= kOfferAnswerMs; }

    // --- the profile
    void setState(State s) { state_ = s; }
    State state() const { return state_; }

    // --- the offer
    OfferInputs offerInputs(bool modalBusy, bool bounded, bool seamForce) const;
    bool offer(bool modalBusy, bool bounded, bool seamForce);   // shows the card when shouldOffer; true when it did
    bool startByHand();                                  // App menu / palette: at the card whatever the state, not when switched off or running

    // --- the card
    void showMeAround();                                 // card -> radio check; counts "started"
    void notNow();                                       // card: stays pending, no count
    void dontShowAgain();                                // card or end: never, no count on the card; at the end it also counts the finish

    // --- the radio check
    void setRadioVerdict(Verdict v);                     // the settle rule's answer (Wait until it knows)
    // --- the stops
    void next();
    void back();
    void skip();                                         // Skip: counts skipped at this step
    void escape();                                       // Esc and a click outside the caption: the same as Skip (the card: Not now; the end: finished)
    void clickOutside() { escape(); }
    void remindNextTime();                               // the end: finished, stays pending
    // The host reports whether the target of stop n is usable after it prepared the window (G2/G3); an unusable one is left out and the flow moves on the way it was going.
    void reportTarget(int stop, bool usable);
    bool targetPending() const { return phase_ == Phase::Stop && !known_[static_cast<std::size_t>(stop_ - 1)]; }
    bool leftOut(int stop) const;

    // --- what the window shows, and what it must undo
    View view() const;
    bool active() const { return phase_ != Phase::Idle; }
    // True once after every exit of an active tour: the window puts the saved state back (F7). The publisher calls it every tick.
    bool takeRestoreDue();
    // The saved state is taken when the tour is first shown to move things (the first stop); see publisher.
    bool navigated() const { return navigated_; }
    void markNavigated() { navigated_ = true; }

    // --- the session record (test-visible)
    const std::vector<std::pair<CountKind, int>>& counts() const { return counts_; }
    bool offeredThisSession() const { return offered_; }
    int lastExitStop() const { return lastExit_; }

private:
    void goStop(int n, int dir);                         // into stop n (n in 1..8) travelling dir (+1 / -1), over the stops already known to be left out
    void finishAt(Phase endedPhase, bool counted, int step, CountKind kind);
    void leave();                                        // back to Idle, restore due
    void note(CountKind k, int step);
    int nextOpen(int from, int dir) const;               // the next stop after `from` in direction dir that is not known to be left out, 0 when none
    bool laterOpen(int from) const { return nextOpen(from, +1) != 0; }

    Hooks hooks_;
    State state_ = State::Absent;
    bool siteOn_ = false;                                // off until told otherwise
    long firstOnMs_ = -1;                                // how long the window had been up when the website first allowed the tour; -1 = never yet
    bool offered_ = false;
    Phase phase_ = Phase::Idle;
    int stop_ = 0;
    int dir_ = +1;
    Verdict radio_ = Verdict::Wait;
    std::array<bool, kStops> known_{};                   // the target of stop i+1 has been reported
    std::array<bool, kStops> out_{};                     // ... and is left out
    bool restoreDue_ = false;
    bool navigated_ = false;
    int lastExit_ = -1;
    std::vector<std::pair<CountKind, int>> counts_;
    std::uint64_t countedPeriod_ = 0;                    // the counting period of the entries of counts_ from periodStart_ on
    std::size_t periodStart_ = 0;
};

// The card's line about the store: the program's number is kCardDecoderCount (decoderLine in the publisher fills the translated key with it).
int cardDecoderCount();

// ------------------------------------------------------------------------------------------------------ F5: the guarded start
// Runs `start`; an exception (or a false return) leaves the program as it was and says so. Never lets the tour's failure out.
bool guardedStart(const std::function<bool()>& start);

}  // namespace foxsdr::slinttour
