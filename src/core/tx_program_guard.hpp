// core/tx_program_guard.hpp - WHEN A PROGRAM MAY CHANGE THE RECEIVER (lane E20, 2026-11-30).
//
// THE GAP THIS CLOSES (v0.99.117, lane P11's finding). The MCP server cannot key, but its `tune` ran the ordinary set-frequency command, and with SPLIT off (the
// default) the transmitter follows the receiver's dial until the moment it is keyed (docs/TRANSMITTING.md). So a program could choose the frequency of the next
// transmission.
//
// THE RULE: while anything of transmit is open or armed, no change asked for by the AI assistant (the MCP server) is made, whatever it is and whichever radio it is
// for. It is refused where the request arrives (net/mcp_server.hpp) and again where the engine would apply it (engine/s4b_servers.cpp). A STATE NOBODY HAS STATED
// IS A REFUSAL (net/control_hub.hpp starts with kTxProgramUnknownRefusal).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

namespace cascade::core {

// What counts. Every one alone is enough; a radio that is open is enough by itself because every key route (PTT, latch, remote, web, plugin) needs one.
struct TxProgramState {
    bool pageOpen = false;        // the TRANSMIT page holds its session open (shown or docked)
    bool openPending = false;     // a transmit radio is being opened
    bool radioOpen = false;       // a transmit radio is open
    bool pluginArmed = false;     // the arming window for plugins is open
    bool remoteAllowed = false;   // "Allow remote transmit" is given
    bool keyed = false;           // a key is held, or a carrier (its tail included) is still up
};

// The plain sentences the assistant is answered with.
inline constexpr const char* kTxProgramRefusal =
    "Refused, and nothing was changed: transmit is open in FoxSDR (the TRANSMIT page, a transmit radio, an armed window or a key), so the assistant cannot change "
    "the receiver's frequency or mode. The operator can close the transmit radio and the TRANSMIT page.";
inline constexpr const char* kTxProgramUnknownRefusal =
    "Refused, and nothing was changed: FoxSDR cannot tell yet whether transmit is open, so the assistant cannot change the receiver's frequency or mode.";

// "" = a change may be made.
inline const char* txProgramRefusal(const TxProgramState& s) {
    const bool open = s.pageOpen || s.openPending || s.radioOpen || s.pluginArmed || s.remoteAllowed || s.keyed;
    return open ? kTxProgramRefusal : "";
}

}  // namespace cascade::core
