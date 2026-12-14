// sdrplay_saved_hint.hpp - WHICH RADIO THE SAVED ONE IS, AND WHICH ONES ARE THERE (0.99.121, lane SQ1, to-fix row 45).
//
// THE FIELD. "SDRplay open failed - no SDRplay device matches '<saved radio>'" is 38 radio-journal rows from five installs (on 0.99.119: 14 rows, two installs; on
// 0.99.120: one row). The service listed at least one RSP (that is what separates it from "no SDRplay device is connected"), but none with the saved serial
// number. The sentence the person read quoted the saved radio's arguments back ("serial=...") and said nothing of what WAS there.
//
// THE SENTENCE. It names the saved radio by the last four characters of its serial number (the number is printed on the RSP's own label; the sentence is shown on
// the person's own screen and goes nowhere else), and the radios the service lists now, by model and the last four of the serial, and says where to pick one.
// Nothing here is sent: the radio journal and the problem reports carry the DRIVER's reason as before, which this does not touch.
//
// PURE: no vendor call, no state. `listed` is what the last scan found (NativeDeviceInfo::label and ::args of the SDRplay rows).
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "core/i18n.hpp"
#include "core/utf8_text.hpp"

namespace cascade::source {

// The value of "serial=" in a device-argument string such as "serial=1717000001" (or "serial=1717000001,tuner=2"); empty when there is none.
inline std::string sdrPlaySerialOf(const std::string& args) {
    const std::string key = "serial=";
    std::size_t at = args.find(key);
    if (at == std::string::npos) { return std::string(); }
    at += key.size();
    std::size_t end = args.find(',', at);
    return args.substr(at, end == std::string::npos ? std::string::npos : end - at);
}

// The last four characters of a serial number, for the screen ("1717000001" -> "0001").
inline std::string sdrPlaySerialTail(const std::string& serial) {
    return serial.size() <= 4 ? serial : serial.substr(serial.size() - 4);
}

// One listed radio: its model as the scan labels it ("SDRplay RSP1A") and its device arguments.
using SdrPlayListedRadio = std::pair<std::string, std::string>;

// The sentence for a saved radio the service does not list, or "" when there is nothing to add (the saved arguments carry no serial, or the scan listed no
// SDRplay radio at all - "not connected" already says that). Translated.
inline std::string sdrPlaySavedRadioAdvice(const std::string& savedArgs, const std::vector<SdrPlayListedRadio>& listed) {
    const std::string saved = sdrPlaySerialOf(savedArgs);
    if (saved.empty() || listed.empty()) { return std::string(); }
    std::string names;
    for (const SdrPlayListedRadio& r : listed) {
        if (!names.empty()) { names += ", "; }
        const std::string tail = sdrPlaySerialTail(sdrPlaySerialOf(r.second));
        if (tail.empty()) {
            names += r.first;
        } else {
            std::string item;
            cascade::core::formatUtf8(item, cascade::i18n::tr("%s (serial ending %s)"), r.first.c_str(), tail.c_str());
            names += item;
        }
    }
    // The format string is translated whole (core/i18n.hpp); both %s are text.
    const char* fmt = cascade::i18n::tr(
        "The saved SDRplay radio (serial ending %s) is not among the radios SDRplay's service lists now: %s. Pick the one you want in the Source section, or plug the saved one in.");
    std::string out;
    cascade::core::formatUtf8(out, fmt, sdrPlaySerialTail(saved).c_str(), names.c_str());
    return out;
}

}  // namespace cascade::source
