// radio_mix_logic.hpp - THE STRIP, THE AUDIO MIX, THE STATUS CHIPS AND THE ADD-A-RADIO CARD (docs/multi-radio-records/screen-s4.md, stage S4): the host's arithmetic and words for the parts of the
// multi-radio screen that are not a pane. Pure logic over the engine's facts and states: it reads nothing and draws nothing, so the host tests drive it with a made-up engine and the publisher
// (radio_mix_publish.cpp) turns its answers into the WorkspaceModel of ui/workspace.slint.
//
// THE RULES (owner decisions of 2026-11-11 for this stage):
//  - MASTER lamps: one per OPEN radio (up to eight), captioned with the radio's number; lit green while it runs, red when it has failed, dark when it is stopped; a click selects that radio and turns
//    the page to it. Shown only when more than one radio is open.
//  - The strip's radio selector shows the radios of the visible page; with more than four radios it follows the page (a block of four: 1-4, 5-8).
//  - STOP Rn acts on the selected radio; STOP ALL / START ALL act on every open radio (START ALL shows while nothing runs).
//  - THE ADD-A-RADIO CARD lists the devices not already held and adds through RADIO_ADD; a refusal is shown as the engine worded it, unchanged.
//  - THE AUDIO MIX: per radio the route (both, left, right, none), solo, mute and volume. Solo is kept here: the engine publishes no read-back of it (a seam, screen-s4.md).
//  - A figure the engine does not give per radio shows "--", never radio 1's value.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/app_commands.hpp"
#include "foxsdr_api.h"
#include "radio_view.hpp"
#include "workspace_logic.hpp"

namespace foxsdr::slinthost {

// ---- the engine's words for a radio (fact.radio.<n>.*) ----
struct RadioFacts {
    bool exists = false;
    std::string state;        // "opening", "running", "stopped", "faulted", "lent"; "" when the radio is not there
    std::string device;       // the key of the device it holds ("" on the generator or a file)
    std::string label;
    std::string audio = "both";   // both, left, right, none
    std::string refusal;      // why its device could not be had
    std::string note;         // an added radio's last refused change: its frequency note, else its source line (fact.radio.<n>.tuneNote / .sourceError)
};
RadioFacts readRadioFacts(const EngineReads& engine, int radio);   // radio is 1-based

// ---- the audio route: 0 both, 1 left, 2 right, 3 none (RADIO_AUDIO's ival[1]) ----
constexpr int kRouteBoth = 0, kRouteLeft = 1, kRouteRight = 2, kRouteNone = 3, kRouteCount = 4;
int routeOfWord(const std::string& word);          // unknown words read as both
const char* routeWordOf(int route);                // the engine's word
std::string routeText(int route);                  // the translated caption: Both, Left, Right, None
int nextRoute(int route);                          // the key cycles both -> left -> right -> none -> both

// ---- the MASTER lamp of a radio ----
enum class MasterState { Off = 0, On = 1, Failed = 2 };
MasterState masterStateOf(const RadioFacts& f, const FoxReceiverState& st);

struct MasterLampData {
    int radio = 0;
    std::string caption;      // "1" .. "8": the radio's number
    std::string name;         // "Radio 2 master": the accessible name
    std::string tip;          // what it says now, with the radio's state word
    MasterState state = MasterState::Off;
    bool selected = false;
};
// One per open radio, in order. `facts[i]` and `states[i]` are the radio in slot i (only read for an open one).
std::vector<MasterLampData> masterLamps(std::uint32_t mask, int selectedSlot, const RadioFacts* facts, const FoxReceiverState* states);

// ---- the strip's selector: the radios of the page shown, as radio numbers (1-based) ----
std::vector<int> selectorRadios(int shownLayout, int page, int selectedSlot, std::uint32_t mask);

struct StripWords {
    std::string stopSelected;       // "STOP R2"
    std::string stopSelectedTip;
    bool selectedRunning = false;
    std::string stopAll;            // "STOP ALL" while any radio runs, else "START ALL"
    std::string stopAllTip;
    bool anyRunning = false;
};
StripWords stripWords(int selectedRadio, bool selectedRunning, bool anyRunning);

// The radio heard alone, from the engine's fact.radio.solo ("0" = nobody): 1..8 when that radio is open (mask bit n-1), else 0. The Audio mix shows this, never a copy of its own (screen stage S6, B4).
int soloFromFact(const std::string& fact, std::uint32_t openMask);

// ---- the audio mix rows ----
struct MixRowData {
    int radio = 0;
    std::string name;           // "Radio 2"
    int route = 0;
    std::string routeText, routeLabel, routeTip;
    bool muted = false;
    std::string muteLabel;
    bool solo = false;
    std::string soloLabel, soloTip;
    float volume = 0;           // 0..1
    std::string volumeLabel, volumeText;
    bool running = false;
};
MixRowData mixRow(int radio, const RadioFacts& f, const FoxReceiverState& st, int soloRadio);

// ---- the status bar's chips: one per open radio ----
struct RadioChipData {
    std::string key;            // "R2"
    std::string value;          // the state word: RUNNING, STOPPED, FAIL, OPENING, LENT TO PATCH
    std::string detail;         // the frequency and mode, "--" where the radio has none yet
    int tone = 0;               // 0 neutral, 1 good, 2 warn, 3 err
    bool lampLit = false, lampRed = false;
    int radio = 0;
};
RadioChipData radioChip(int radio, const RadioFacts& f, const FoxReceiverState& st, bool haveState);

// ---- what a pane says about its radio's device (screen stage S6, B3) ----
// The engine's reason a radio sits on the generator: fact.radio.<n>.refusal ("RTL-SDR did not open: ..."), else the line of fact.radio.restore that starts "Radio <n>: " (a saved radio whose
// device was missing at start; the pane names the radio, so the prefix is cut), else `note`, an added radio's last refused change. "" when there is none.
std::string paneNotice(const std::string& refusal, const std::string& restore, int radio, const std::string& note = std::string());

// ---- the Add-a-radio card ----
// One row of the engine's device list, as the card needs it.
struct DeviceRow {
    int index = 0;              // the row in FOXAPI_LIST_DEVICES: 0 the signal generator, 1 the I/Q file, 2 the sound card, 3 and up the scanned radios
    std::string name;
    std::string detail;         // "soapy:driver=rtlsdr", "rtlsdr:0" ...; "pluto:" and "rtltcp:" rows are not scanned devices
};
// A DEVICES entry as the card holds it. The entry's detail holds 159 bytes and a device id can be longer (a SoapySDR or Pluto id): the whole one is fact.source.id.<entry id>.
DeviceRow deviceRowOf(int index, const FoxListItem& it, const std::function<bool(const std::string&, std::string&)>& fact);
// RADIO_ADD of `id` into radio `slot`, started running. An id longer than the command's own text (an I/Q file path can be) travels beside it, to be sent with submit_text.
cascade::core::cmd::QueuedCommand addRadioCommand(int slot, const std::string& id);
struct DeviceChoice {
    std::string caption;        // what the key says
    std::string accessible;     // "Add Signal generator"
    std::string id;             // RADIO_ADD's text: "generator" or "<kind>:<args>"
    bool entry = false;         // a source that needs something typed first (a file, an address): the card draws a field and an Add key instead of one key
    std::string placeholder;    // the field's hint
    std::string prefix;         // RADIO_ADD's text is this prefix followed by the typed text
};
// The devices a second radio can open that no open radio already holds (`held` = the device keys of the open radios): the signal generator (each radio has its own), and the scanned radios.
// NOT offered, and why: the I/Q file, the sound card, a Pluto and an rtl_tcp address - RADIO_ADD refuses them (UNSUPPORTED, engine stage 4: "a second radio opens a scanned device or the signal generator").
std::vector<DeviceChoice> addChoices(const std::vector<DeviceRow>& rows, const std::vector<std::string>& held);
// THE SOURCE KINDS THE ENGINE ACCEPTS BESIDES THE SCANNED DEVICES (engine RADIO_ADD, wave 3): an I/Q file ("file:<path>"), an rtl_tcp server ("open-rtltcp:<address>"), a Pluto
// ("open-pluto:<address>"), and the sound card, which the engine REFUSES with a sentence of its own ("the sound card is the first radio's ..."): the row is offered anyway and the sentence is
// shown, never hidden (screen stage S6, B3).
std::vector<DeviceChoice> addKindChoices();
// THE ADD-A-RADIO CARD'S DEVICE ROWS (lane RF2): FOXAPI_LIST_DEVICES as the engine has it now. `read` is read_list's contract for that list (the count, `out` filled when index < count).
using DeviceListRead = std::function<std::int32_t(std::uint32_t index, FoxListItem* out)>;
// `fact` reads one engine fact: an id longer than a list entry holds is read whole from it (deviceRowOf).
using DeviceFactRead = std::function<bool(const std::string& key, std::string& out)>;
std::vector<DeviceRow> readDeviceRowList(const DeviceListRead& read, const DeviceFactRead& fact = {});
// Called on the window's tick: while the card is open its rows follow the engine's list (a search that lands, a radio plugged in or pulled out). Closed, nothing is read.
void followDeviceRows(std::vector<DeviceRow>& rows, bool cardOpen, const DeviceListRead& read, const DeviceFactRead& fact = {});
// Every choice the card offers: the devices (addChoices), then the kinds above.
std::vector<DeviceChoice> addAllChoices(const std::vector<DeviceRow>& rows, const std::vector<std::string>& held);
// RADIO_ADD's text for a choice and what was typed: the prefix and the trimmed text, "" when the choice needs text and none was typed; a choice without a prefix is its own id.
std::string addIdFor(const DeviceChoice& choice, const std::string& typed);

// The key the engine's ledger would hold for a row ("" for the generator), spelled as fact.radio.<n>.device is.
std::string deviceKeyOf(const DeviceRow& row);

// The engine's answer to a RADIO_ADD from the card: taken (OK, or NO_CHANGE for a radio that is open already) or refused. A refusal's note is the engine's message, byte for byte: it names every
// holder ("in use by Radio 1", "in use by patch radio 2") and states the limit of eight; nothing here rewords it.
struct AddOutcome {
    bool accepted = false;
    std::string note;           // "" when accepted
};
AddOutcome addOutcome(std::int32_t status, const char* message);

// The words of the card
std::string addCardTitle();
std::string addCardHint();
std::string addCardRescan();
std::string addCardNone();                 // "No other radio found." (English only)
std::string addCardSlotName(int slot);     // "Add a radio to pane %d"

// ---- removing a radio ----
// A stopped radio goes at once; a running one, or one that is recording, asks first.
bool removeNeedsConfirm(const FoxReceiverState& st);
std::string removeQuestion(int radio);     // "Remove Radio 2?" (English only)
std::string removeExplain(const FoxReceiverState& st);   // what removal does to a running or recording radio (English only)

}  // namespace foxsdr::slinthost
