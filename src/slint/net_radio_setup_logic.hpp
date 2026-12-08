// net_radio_setup_logic.hpp - THE SETUP SCREEN OF A RADIO FOUND ON THE LOCAL NETWORK (lane F2 of 0.99.118; docs/MANUAL.md "Finding a Hermes Lite automatically"):
// the pure rules. What the screen says about the radio from its own reply (name, address, board, firmware version, whether it is in use), what it lets the person
// choose (the sample rate; how FoxSDR talks to it, with the Hermes Lite 2 profile choosable by hand) and the id of the radio the key Open sends. No window and no
// engine: the publisher (net_radio_setup_publish) supplies the facts and sends the command.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "lanek_logic.hpp"

#include <string>
#include <vector>

namespace foxsdr::slintnetradio {

using foxsdr::slintlanek::Row;

// One radio of the engine's fact "net.radios" (engine/net_radio_rows.hpp): what it said in its reply to the search.
struct RadioInfo {
    std::string name;          // the row's name, "Hermes Lite 2 (at 192.168.1.20)"
    std::string ip;
    int port = 1024;
    std::string mac;           // "aa:bb:cc:dd:ee:ff"
    int board = 0;             // the reply's Board_ID
    std::string family;        // "Hermes Lite 2", "Hermes", "openHPSDR radio (board id 10)"
    std::string fw;            // the reply's firmware (code) version, "73" or "73.2"
    bool hl2 = false;
    bool inUse = false;        // the reply's status byte said 0x03: it is sending to a program
};

std::vector<RadioInfo> parseRadios(const std::string& factText);

// The id of a native row of a radio found by the search: "hpsdr1:hpsdr1=<ip>[:<port>],mac=<mac>[,profile=hl2][,rate=N]" (the engine's row id, the Source list's id).
bool isNetworkRowId(const std::string& id);
// The radio a row id names: its address and hardware address. false = the id is not a network row.
bool rowIdParts(const std::string& id, std::string& ip, int& port, std::string& mac);
// The fact's radio the row id names (by hardware address, else by address); nullptr when the last search did not find it.
const RadioInfo* findRadio(const std::vector<RadioInfo>& radios, const std::string& rowId);

enum class Mode { Source = 0, Add = 1 };   // opened for the selected radio's Source, or as another radio from the Add-a-radio card

constexpr int kRateChoices = 5;      // Automatic, 48, 96, 192, 384 kHz
constexpr int kProfileChoices = 3;   // from the radio's reply, Hermes Lite 2, other openHPSDR radio

struct State {
    bool shown = false;
    std::string rowId;          // the row it was opened for
    RadioInfo radio;            // what is known (from the id alone when the fact no longer lists it)
    bool listed = true;         // the last search still lists it
    Mode mode = Mode::Source;
    int slot = 0;               // Mode::Add: the cell (1-based)
    int rate = 0;               // index into the rate choices
    int profile = 0;            // index into the profile choices
    std::string error;          // the engine's own sentence, when it refused
};

State openState(const std::string& rowId, Mode mode, int slot, const std::vector<RadioInfo>& radios);

std::string titleOf(const State& s);
std::vector<Row> buildRows(const State& s);
// "Free" / "in use" in plain words, for the row and for the tests.
std::string inUseWords(bool inUse);
// What Open sends: "open-hpsdr1:hpsdr1=<ip>[:<port>],mac=<mac>[,profile=hl2][,rate=N]", the engine's typed-address id carrying the rate and the profile chosen here.
std::string openId(const State& s);
// The ids the rows carry: "n.rate" and "n.profile" (the option's index as text). The keys Open and Cancel are the window's own.
bool applyChoice(State& s, const std::string& id, const std::string& text);

// ---- the SYSTEM page, where an HPSDR radio's address is typed (lane HF1): what the search has found is shown there too, so nobody has to type anything ----
// "192.168.1.20", with ":port" only when it is not the usual 1024.
std::string addressOf(const RadioInfo& r);
// The Source list's id of that radio (the engine's openArgsFor): what the radio's key on the page opens the setup screen for.
std::string rowIdFor(const RadioInfo& r);
std::string foundLine(const RadioInfo& r);       // "Found on your network: <family> at <address>"
std::string foundKeyLabel(const RadioInfo& r);   // "Use the radio at <address>"
// What follows the failure sentence under a key whose typed address nothing answered; "" when there is nothing to add. `typedHost` is that address without its port;
// `outsideOwn` says it is a public address on none of this computer's networks. For the screen only: none of it goes to a log or a report.
std::string noAnswerAddition(const std::string& typedHost, const std::vector<RadioInfo>& found, bool outsideOwn);

}  // namespace foxsdr::slintnetradio
