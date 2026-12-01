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
// EVERY OTHER OUTSIDE PROGRAM IS HELD TO THE SAME RULE (lane E20B, 2026-12-01). E20 closed the MCP server and found the same gap open to the WebSocket program
// interface, rtl_tcp, CAT, TCI and a plugin's tune grant. "Outside" is everything that is not the person at the window: those, the web remote, any REMOTE session
// on the engine's table, the engine's own server sessions, and another FoxSDR window asking for the radio. While anything of transmit is open or armed, a change
// from outside is refused in the route's own terms - txOutsideAllows below is the whole list of what is still applied - and checked where it is applied (as well as
// where it is asked, where the route has an answer to give). THE ONE EXCEPTION is the transmit operator's own remote: the web remote, or a REMOTE session holding
// the TRANSMIT grant, while the desk's "Allow remote transmit" is given, no plugin window is armed and no other hand holds the key (engine/fox_engine_api.cpp).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include "core/app_commands.hpp"
#include "foxsdr_api.h"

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

inline bool txProgramOpen(const TxProgramState& s) { return s.pageOpen || s.openPending || s.radioOpen || s.pluginArmed || s.remoteAllowed || s.keyed; }

// "" = a change may be made.
inline const char* txProgramRefusal(const TxProgramState& s) { return txProgramOpen(s) ? kTxProgramRefusal : ""; }

// The same two sentences for every other outside program (lane E20B). "transmit is open" comes early on purpose: a result's message is a fixed slot of 128 bytes.
inline constexpr const char* kTxOutsideRefusal =
    "Refused, nothing was changed: transmit is open in FoxSDR, so another program cannot change the receiver. Close transmit first.";
inline constexpr const char* kTxOutsideUnknownRefusal =
    "Refused, nothing was changed: FoxSDR cannot tell yet whether transmit is open, so another program cannot change the receiver.";

inline const char* txOutsideRefusal(const TxProgramState& s) { return txProgramOpen(s) ? kTxOutsideRefusal : ""; }

// WHAT AN OUTSIDE PROGRAM MAY STILL DO WHILE TRANSMIT IS OPEN - the whole list; anything not on it is refused, so a NEW command is refused until somebody puts it
// here. None of these changes what, where or whether FoxSDR transmits: listening only (volume, mute, the audio processing, the display's range), the bookmark
// list, a recording, the session's own radio focus - and what only makes transmit safer (the receiver stopped). The PTT passes to the key rules, which refuse a
// remote press without the desk's consent and always let a release through (core/tx_key_rules.hpp).
inline bool txOutsideAllows(const FoxCommand& c) {
    switch (c.op) {
        case FOXAPI_OP_RADIO_FOCUS:
        case FOXAPI_OP_TX_PTT:
        case FOXAPI_OP_SET_VOLUME:
        case FOXAPI_OP_SET_MUTED:
        case FOXAPI_OP_SET_DISPLAY_RANGE:
        case FOXAPP_OP_SET_DISPLAY_MIN:
        case FOXAPP_OP_SET_DISPLAY_MAX:
        case FOXAPI_OP_SET_DEEMPHASIS:
        case FOXAPI_OP_SET_STEREO:
        case FOXAPI_OP_SET_NR:
        case FOXAPP_OP_SET_NR_STRENGTH:
        case FOXAPI_OP_SET_NOTCH:
        case FOXAPP_OP_SET_NOTCH_FREQUENCY:
        case FOXAPP_OP_SET_NOTCH_Q:
        case FOXAPI_OP_SET_AUTO_NOTCH:
        case FOXAPI_OP_RECORD_IQ:
        case FOXAPI_OP_RECORD_AUDIO:
        case FOXAPI_OP_BOOKMARK_ADD:
        case FOXAPI_OP_BOOKMARK_REMOVE:
            return true;
        case FOXAPI_OP_RUN:
            return c.ival[0] == 0;
        default:
            return false;
    }
}

// Of those, the commands that only make transmit safer: handed on even out of a request that is otherwise refused whole (a key release must never wait on it).
inline bool txOutsideMakesSafer(const FoxCommand& c) { return (c.op == FOXAPI_OP_TX_PTT || c.op == FOXAPI_OP_RUN) && c.ival[0] == 0; }

}  // namespace cascade::core
