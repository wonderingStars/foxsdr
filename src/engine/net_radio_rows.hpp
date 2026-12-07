// net_radio_rows.hpp - what the engine, the radio journal and the screen share about the rows of NETWORK radios found by the search (lane F2 of 0.99.118,
// engine_net_radios.cpp). Pure: no engine state.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>
#include <vector>

#include "source/device_source.hpp"
#include "source/hpsdr_netsearch.hpp"

namespace cascade::engine {

// A found network radio is a row of the native list whose driver is the existing hpsdr1 source ("open-hpsdr1" in the new window).
inline constexpr const char* kNetworkRadioDriverKey = "hpsdr1";
// The user's switch, in the settings registry (engine/wire_c.cpp): "Look for network radios (Hermes Lite, openHPSDR) on my local network". On by default.
inline constexpr const char* kNetworkSearchSwitchKey = "net.hpsdr_search";

bool isNetworkRadioRow(const cascade::source::NativeDeviceInfo& d);
// "Hermes Lite 2 (at 192.168.1.20)": the family name from the reply and the address it answered from. NOT translated: core::modelFromNativeLabel cuts it at
// " (at " so the model, never the address, reaches a log or a report.
std::string networkRadioLabel(const cascade::source::hpsdr::NetworkRadio& r);

// What the setup screen reads (fact "net.radios"): a JSON array, one object a radio the search last found:
//   name (as the row), ip, port, mac, board (the reply's Board_ID), family, fw ("73.2": the reply's code version, and for a Hermes Lite 2 the gateware minor), hl2, inUse (status byte 0x03: it is sending to a program)
// "" when none were found. Pure; nothing here leaves the machine.
std::string networkRadiosFactText(const std::vector<cascade::source::hpsdr::NetworkRadio>& radios);

}  // namespace cascade::engine
