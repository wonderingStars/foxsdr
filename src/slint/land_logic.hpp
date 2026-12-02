// land_logic.hpp - WHERE A PERSON IS LEFT AFTER A PRESET OR START (lane E35, 1 Dec 2026; no Slint, no engine; test_slint_host_land.cpp).
//
// Three audits of all 112 catalogue plugins found that a stranger could use 16 of them in the first minute, and that the largest single cause was in the
// program: after a preset or START the person was left looking at the receiver, with the plugin's page opened behind it or not at all, and what the plugin
// writes shown nowhere. The rules that decide it are here, pure, so they are held by tests:
//
//   landKindFor      which page of the plugin is its MAIN page (the first of its panel, instrument, picture and map pages, as the Fitted modules SHOW key
//                    chooses), else the Decoder output filtered to it, else its module page.
//   presetOpensOutput  whether a preset's press opens the shared Decoder output page: a plugin that writes lines (an audio decoder OR a raw-signal one)
//                    and has no map, picture or panel page of its own, or any such plugin whose preset asks for it (CASCADE_PRESET_SHOW_TEXT_OUTPUT).
//   lastLinesOf      the newest few lines of ONE plugin, for the strip on its page.
//   LandLedger       the PERSON'S presses: a page comes to the front only for a plugin whose preset or START the person just pressed. A plugin started by a
//                    saved session at launch, by a schedule, by a patch or by another plugin has no entry here, so nothing is brought to the front.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include "kit_logic.hpp"

namespace foxsdr::slintkit {

enum class LandKind { Panel, Instrument, Image, Map, Output, Module };

// The capability bits of a plugin that has a page of its own besides the shared text page.
bool hasOwnPage(std::uint32_t caps);                // a panel, an instrument, a picture or a map
bool hasOwnPageForOutput(std::uint32_t caps);       // the rule the Decoder output has always used: a map, picture or panel (NOT an instrument: a pager's instrument still shares the text page)
bool writesLines(std::uint32_t caps);               // an audio decoder or a raw-signal (I/Q) decoder
LandKind landKindFor(std::uint32_t caps);
bool presetOpensOutput(std::uint32_t caps, std::uint32_t presetFlags);

// A person who presses a preset or START on a page that is ALREADY the plugin's own is left where they are: its module page (START, Keep running), its panel, instrument, picture or map,
// or the Decoder output filtered to it. `pageKind` is the page in front (PageTab kinds: 1 Decoder output, 2 picture, 3 panel, 4 instrument, 5 map, 7 a module's page; 0 = none, the
// receiver or another tab), `pageFile` its module file ("" for the shared pages).
bool frontIsPluginsOwn(int pageKind, const std::string& pageFile, const std::string& outputFilter, const std::string& file, const std::string& name);

// The Decoder output page's lines: every plugin's when `filter` is empty, else only that plugin's (a preset or START that landed on the page, or "Open all" of a plugin's strip).
std::vector<const DecoderLine*> outputLines(const std::deque<DecoderLine>& ring, const std::string& filter);

// The newest `n` lines the ring holds of plugin `name` (oldest first).
std::vector<DecoderLine> lastLinesOf(const std::deque<DecoderLine>& ring, const std::string& name, std::size_t n);

class LandLedger {
public:
    static constexpr std::int64_t kExpiryMs = 5000;   // a press the engine has not answered in this long is forgotten
    // The person pressed a preset or START of this module (its file name).
    void pressed(const std::string& file, std::int64_t nowMs);
    // Called once a tick with what the lists say: `ready` = the module is loaded and not stopped. True ONCE for a pressed module that is ready (the entry is
    // then spent); false for a module nobody pressed, one that is not ready yet, and one whose press expired.
    bool take(const std::string& file, bool ready, std::int64_t nowMs);
    std::vector<std::string> pending() const;
    void drop(const std::string& file) { entries_.erase(file); }
    bool empty() const { return entries_.empty(); }
private:
    std::map<std::string, std::int64_t> entries_;   // file -> the ms of the press
};

}  // namespace foxsdr::slintkit
