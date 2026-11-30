// setup_logic.hpp - THE PLUGIN SETUP WALKTHROUGH's pure rules (docs/setup-walkthrough.md): which step is showing, and the rows each step draws, from the
// guide table (core/plugin_setup.hpp) and the checks' answers. No window, no engine, no file access: the publisher (setup_publish) supplies the facts.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/plugin_setup.hpp"
#include "lanek_logic.hpp"

#include <string>
#include <vector>

namespace foxsdr::slintsetup {

using foxsdr::slintlanek::Row;

constexpr int kSteps = 4;   // 1 what, 2 where to get it, 3 put it in place, 4 check

// One of a setup need's settings as this version of the plugin has it now.
struct FieldNow {
    bool exists = false;                      // the plugin's settings form declares the key
    bool tick = false;
    bool isPath = false;
    std::string value;                        // the saved text, else the plugin's default
    std::string hint;                         // the plugin's own placeholder
    std::vector<std::pair<std::string, std::string>> choices;   // (value, label) of a drop-down; empty = a box
};

// What is known about one need right now.
struct NeedFacts {
    std::vector<FieldNow> fields;             // one per Need::fields, in the same order
    bool checked = false;
    cascade::core::setup::Result result;      // the last check of what the plugin would find
    bool choiceMade = false;
    cascade::core::setup::Result choice;      // the answer about the last chosen file
    bool choiceSaved = false;                 // it passed and the plugin's setting was written
    std::string settingNow;                   // the setting's saved text ("" empty)
    bool settingExists = false;               // this version of the plugin declares the setting
    bool enableExists = false;                // ... and the tick box it also needs
    bool enableOn = false;
    std::string folder;                       // what "Open that folder" opens ("" none)
};

struct View {
    const cascade::core::setup::Guide* guide = nullptr;
    int need = -1;                            // -1 = the list of needs (only a guide with more than one has it)
    int step = 1;                             // 1..kSteps
    bool checking = false;                    // a check is running
    std::string notice;                       // one line about the last action ("The page could not be opened: ..."), "" none
    int noticeTone = 0;                       // lanek RowTone
    std::vector<NeedFacts> facts;             // one per need
};

// A view of `guide` opened at the start: the list when it has several needs, else step 1 of its only need.
View openView(const cascade::core::setup::Guide& guide);

// The ids the rows carry (the publisher answers them): "g.need.<i>", "g.page", "g.folder", "g.choose", "g.enable", "g.check", and for a setup need's
// settings "g.f.<key>" (the text typed, "1" / "0" for a tick, the option's index for a drop-down) and "g.browse.<key>".
std::vector<Row> buildRows(const View& v);

std::string titleOf(const View& v);       // "Set up DMR Monitor"
std::string stepLineOf(const View& v);    // "Step 2 of 4: Where to get it" ("" on the list)
bool canBack(const View& v);
bool canNext(const View& v);              // false on the list; true on every step (the last one's Next closes)
std::string nextLabelOf(const View& v);   // "Next", or "Done" on the last step
void goBack(View& v);
// Next; returns false when the walkthrough is finished (Done on the last step of a single-need guide). Done on a guide with several needs goes back to the list.
bool goNext(View& v);

// "Ready", "Needs setup", "Not set up (optional)", "Checking...": the state of one need in a word.
std::string stateWordOf(const View& v, std::size_t need);

}  // namespace foxsdr::slintsetup
