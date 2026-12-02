// strip_logic.hpp - THE PLUGIN STATUS STRIP'S PURE LOGIC (lane E36): the one line at the top of every plugin page that says whether the plugin is being fed and, when it
// is not, why not - in the program's own sentence, with the key that mends it when the program can take that action.
//
// ONE FUNCTION, ONE TABLE. stripFor() returns the strip for one plugin from what the program already knows (the kit's PluginRow, the receiver's state, the radios that are
// open, the sample rates the radio offers). It walks stripReasonTable() in priority order and the FIRST row whose `applies` is true wins; so "the one the person can act on comes
// first" is the order of the rows, and a new reason (lanes E33 and E34 each add one: "a notice waits for an answer", "a switch is off") is ONE new row there - its words, its
// optional key, and the test of where it comes from - and nothing else. Nothing here acts: a key is a label and an action id; the host presses it only when the person does
// (kit_publish.cpp), and a key that would retune or start a radio says so in its own words.
//
// PRIVATE-DATA PLUGINS (CASCADE_FLAG_PRIVATE_DATA): the strip shows state, never content - the plugin's latest line is left out.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "kit_logic.hpp"

namespace foxsdr::slintkit {

// The page kinds (PageTab.kind) and whether a page of that kind belongs to ONE plugin: such a page carries the strip. A kind that is not in stripPageKinds() is a page that is not
// one plugin's (the Fitted list, the store...) and says so there, with its reason. tests/test_slint_host_strip.cpp fails when a kind that exists has no row.
enum class StripPolicy { Strip, NoPlugin };
struct StripPageKind { int kind; const char* name; StripPolicy policy; const char* why; };
const std::vector<StripPageKind>& stripPageKinds();
bool pageKindHasStrip(int kind);

// What a key under the strip does when pressed (the host does it; this unit only names it).
enum class StripAction {
    None = 0,
    StartPlugin,      // clear the plugin's stop / wake it (the Fitted modules page's START)
    Reenable,         // the containment's RE-ENABLE for a plugin it switched off
    AllowTune,        // the module's tune grant (FOXAPI_OP_PLUGIN_GRANT kind 1)
    AllowSettings,    // the module's radio-settings grant (kind 2)
    SetRate,          // FOXAPI_OP_SET_SAMPLE_RATE to StripModel::rateHz: it CHANGES THE RADIO'S SAMPLE RATE
    RunHere,          // PLUGIN_RADIO: put the plugin on the radio the page belongs to (StripModel::radio)
    StartReceiver,    // start the receiver: it STARTS THE RADIO
};

enum class StripReason {
    Refused = 0,        // the host refused the file
    Stopped,            // the person stopped it
    SwitchedOff,        // the fault containment switched it off
    PermissionTune,     // it asked to move the receiver and was refused
    PermissionSettings, // it asked to change the radio's settings and has not been allowed
    RateMismatch,       // it needs a rate the receiver is not producing
    ReceiverStopped,    // a radio is open and the receiver is stopped
    RadioOpening,       // a radio is being opened
    Asleep,             // nothing is using it, so it is not running
    OnOtherRadio,       // it is placed on another radio than the one this page is read from (open or not)
    NoRadio,            // no radio is open and the receiver is stopped
    RunnerSentence,     // the runner's own recorded sentence (create failed, no capability, poll failed, starting)
    NoSignal,           // it declares no decoder: nothing is routed to it, and nothing should be
    NotFedUnrecorded,   // not fed and the program recorded no reason
    FedSilent,          // fed, nothing decoded yet
    FedDecoding,        // fed, and it has decoded something
};

enum class StripTone { Neutral, Good, Warn };

// What the strip knows about one plugin and the radio it runs on. Built by the publisher each tick; a test fills it by hand.
struct StripInput {
    const PluginRow* row = nullptr;          // null: no such module (a page whose plugin is gone)
    bool receiverRunning = false;            // FOXAPI_RX_RUNNING of the plugin's radio
    bool deviceOpen = false;                 // FOXAPI_RX_DEVICE_OPEN
    bool deviceOpening = false;              // FOXAPI_RX_DEVICE_OPENING
    std::uint32_t openRadioMask = 1u;        // bit n-1 = radio n is open
    int selectedRadio = 1;                   // the radio the lists (and so the plugin's fed flag) are read from: the selected one
    double sampleRateHz = 0.0;               // the receiver's rate now
    std::vector<double> deviceRatesHz;       // the rates the radio offers (FOXAPI_LIST_SAMPLE_RATES)
    std::string lastDenied;                  // fact.plugin.lastDenied: the module file whose request to tune was refused last
    double fedSeconds = 0.0;                 // how long the window has seen it fed without a break
    bool decoded = false;                    // the page has something on it (a picture, rows, a face, targets, a line)
    std::string latestLine;                  // the plugin's own newest line, "" none
};

struct StripModel {
    bool shown = false;                      // false: the page is not one plugin's, or the plugin is unknown
    StripReason reason = StripReason::Refused;
    std::string text;                        // the sentence
    std::string detail;                      // the plugin's own latest line ("" for a private-data plugin or none)
    std::string keyLabel;                    // "" no key
    StripAction action = StripAction::None;
    double rateHz = 0.0;                     // SetRate: the rate to set
    int radio = 0;                           // RunHere: the radio to put it on
    StripTone tone = StripTone::Neutral;
    bool fed = false;
    std::string name;                        // the reason's stable name, for the drive scripts and the tests ("rate-mismatch")
};

// One row of THE table: where the reason comes from today is recorded in `computedAt`, where it was shown before the strip in `shownBefore`.
struct StripReasonRow {
    StripReason id;
    const char* name;
    bool (*applies)(const StripInput&);
    // Fills text / keyLabel / action / rateHz / tone (the rest is set by stripFor).
    void (*fill)(const StripInput&, StripModel&);
    bool hasKey;                             // the row can offer a key (a row whose key depends on the radio may still offer none)
    const char* computedAt;
    const char* shownBefore;
};
const std::vector<StripReasonRow>& stripReasonTable();

// The strip of one plugin: the first row of the table that applies, plus the plugin's own latest line when it is fed (and not private).
StripModel stripFor(const StripInput& in);

// "42 s", "3 min 12 s", "1 h 05 min".
std::string stripDuration(double seconds);
// "2.4 MS/s", "250 kS/s", "192 kS/s" (the label of the Set key).
std::string stripRateLabel(double hz);

// The SetRate key is offered only for a rate the radio offers (a rate the radio cannot make is not offered, so the key never fails).
bool stripRateOffered(const std::vector<double>& offered, double wantHz);

}  // namespace foxsdr::slintkit
