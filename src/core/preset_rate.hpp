// THE RATE TO ASK A RADIO FOR WHEN A PLUG-IN'S PRESET IS PRESSED AND ITS DECODER NEEDS ONE (0.99.122).
//
// The same is done for the few published decoders that need one without declaring it (minimumWorkingRateHz).
//
// A decoder that declares requiredRateHz is fed by converting a faster radio down to it, and a slower radio leaves it IDLE (core/plugin_runner.cpp). A radio
// with a fixed list of rates takes its NEAREST, which can be the slower one: GSM's 1.083333 MS/s became 1.024 on an RTL-SDR, so the preset started nothing.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cmath>
#include <string>
#include <vector>

namespace cascade::core {

// `presetHz` is what the preset asks, `needHz` the lowest rate the decoder works at (0: none known), `offeredHz` every rate the radio can deliver, in any order.
// Answers presetHz unless the radio's nearest rate to it is below needHz and some rate reaches needHz: then the lowest that does.
inline double presetDeviceRateHz(double presetHz, double needHz, const std::vector<double>& offeredHz) {
    constexpr double kSameHz = 2.0;
    if (!(needHz > 0.0)) { return presetHz; }
    double nearest = 0.0;
    double reaches = 0.0;
    for (const double r : offeredHz) {
        if (!(r > 0.0)) { continue; }
        const double gap = std::fabs(r - presetHz);
        const double best = std::fabs(nearest - presetHz);
        if (nearest == 0.0 || gap < best || (gap == best && r < nearest)) { nearest = r; }   // (a tie is taken as the lower one, as the dongle drivers do)
        if (r + kSameHz >= needHz && (reaches == 0.0 || r < reaches)) { reaches = r; }
    }
    if (nearest == 0.0 || nearest + kSameHz >= needHz || reaches == 0.0) { return presetHz; }
    return reaches;
}

// PUBLISHED DECODERS THAT DECLARE NO REQUIRED RATE AND DO NOT WORK BELOW ONE, by the name they declare. Each was measured on its published build with made
// signals (16 Dec 2026), and each asks its preset for a rate some radios do not have. 0 for every other: a decoder is never moved up on a guess.
inline double minimumWorkingRateHz(const std::string& plugin) {
    if (plugin == "ADS-B") { return 2.4e6; }                                  // 1.14.1: at 2.048 MS/s it decodes a small part of what it does at 2.4 and 3
    if (plugin == "UAT 978 MHz (EXPERIMENTAL)") { return 2083334.0; }         // 0.3.1: refuses less than two samples a bit
    if (plugin == "WORKBENCH") { return 2.4e6; }                              // 0.3.1: its ACARS band cannot divide 2.048; 3 MS/s works, its other bands too
    if (plugin == "Bluetooth LE Advertising") { return 4.0e6; }               // 0.4.1: nothing decodes at an Airspy Mini's 3 MS/s; 6 does
    return 0.0;
}

// Every rate a radio with a divider after its own clock can deliver: `listedHz` is its list AT THE CURRENT decimation `current`, `choices` the dividers it
// has. (An Airspy lists two rates and answers a deliberate request over every decimation.)
inline std::vector<double> everyDecimatedRateHz(const std::vector<double>& listedHz, unsigned current, const std::vector<unsigned>& choices) {
    std::vector<double> all;
    for (const unsigned d : choices) {
        if (d == 0) { continue; }
        for (const double r : listedHz) { all.push_back(r * static_cast<double>(current) / static_cast<double>(d)); }
    }
    return all;
}

}  // namespace cascade::core
