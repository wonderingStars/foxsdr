// WHERE A PERSON IS LEFT AFTER A PRESET OR START (lane E35; src/slint/land_logic.hpp): which page is a plugin's main page, when a preset opens the shared text page, the
// strip's lines of one plugin, and the ledger of the PERSON'S presses - the one thing that may bring a page to the front.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "land_logic.hpp"
#include "core/plugin_abi.h"
#include "test_check.hpp"

#include <deque>
#include <string>

using namespace foxsdr::slintkit;

namespace {

DecoderLine line(std::uint64_t id, const char* plugin, const char* text) {
    DecoderLine l;
    l.id = id;
    l.plugin = plugin;
    l.text = text;
    return l;
}

void kinds() {
    // THE MAIN PAGE is the first of panel, instrument, picture and map (the SHOW key's order); a plugin with none of them lands on the text page when it writes lines, else on its module page.
    CHECK(landKindFor(CASCADE_CAP_PANEL) == LandKind::Panel);
    CHECK(landKindFor(CASCADE_CAP_PANEL | CASCADE_CAP_INSTRUMENT | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE) == LandKind::Panel);
    CHECK(landKindFor(CASCADE_CAP_INSTRUMENT | CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_DECODER) == LandKind::Instrument);
    CHECK(landKindFor(CASCADE_CAP_IMAGE_DECODER | CASCADE_CAP_TRACK_SOURCE) == LandKind::Image);
    CHECK(landKindFor(CASCADE_CAP_TRACK_SOURCE | CASCADE_CAP_DECODER) == LandKind::Map);
    CHECK(landKindFor(CASCADE_CAP_DECODER) == LandKind::Output);
    CHECK(landKindFor(CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET) == LandKind::Output);   // a raw-signal decoder writes lines too: before E35 it had no way to show them
    CHECK(landKindFor(CASCADE_CAP_PRESET) == LandKind::Module);
    CHECK(landKindFor(0u) == LandKind::Module);
    CHECK(landKindFor(CASCADE_CAP_TRACK_INFO) == LandKind::Module);
}

void outputRule() {
    // A text decoder with no page of its own opens the text page, whatever the preset says.
    CHECK(presetOpensOutput(CASCADE_CAP_DECODER, 0u));
    // H2: a RAW-SIGNAL decoder is a text decoder for this purpose (before E35 only the audio bit counted, so its preset opened nothing).
    CHECK(presetOpensOutput(CASCADE_CAP_IQ_DECODER, 0u));
    CHECK(presetOpensOutput(CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PRESET, 0u));
    // A decoder WITH a map, picture or panel of its own keeps to it unless its preset asks for the text page too (H7).
    CHECK(!presetOpensOutput(CASCADE_CAP_DECODER | CASCADE_CAP_TRACK_SOURCE, 0u));
    CHECK(presetOpensOutput(CASCADE_CAP_DECODER | CASCADE_CAP_TRACK_SOURCE, CASCADE_PRESET_SHOW_TEXT_OUTPUT));
    CHECK(presetOpensOutput(CASCADE_CAP_IQ_DECODER | CASCADE_CAP_PANEL, CASCADE_PRESET_SHOW_TEXT_OUTPUT));
    CHECK(!presetOpensOutput(CASCADE_CAP_DECODER | CASCADE_CAP_IMAGE_DECODER, CASCADE_PRESET_KEEP_TUNED_ON_START));   // another flag does not ask for it
    // The instrument is not "a page of its own" for this rule (a pager's face still shares the text page; the old rule, kept).
    CHECK(presetOpensOutput(CASCADE_CAP_DECODER | CASCADE_CAP_INSTRUMENT, 0u));
    // A plugin that writes no lines never opens it, flag or not.
    CHECK(!presetOpensOutput(CASCADE_CAP_PANEL, CASCADE_PRESET_SHOW_TEXT_OUTPUT));
    CHECK(!presetOpensOutput(CASCADE_CAP_IMAGE_DECODER, 0u));
    CHECK(!presetOpensOutput(0u, CASCADE_PRESET_SHOW_TEXT_OUTPUT));
}

void staysPut() {
    // already on the plugin's own page: a press there leaves the person where they are (before this, START on a module page moved them to Decoder output)
    CHECK(frontIsPluginsOwn(7, "a.dll", "", "a.dll", "A"));      // its module page
    CHECK(frontIsPluginsOwn(3, "a.dll", "", "a.dll", "A"));      // its panel
    CHECK(frontIsPluginsOwn(4, "a.dll", "", "a.dll", "A"));      // its instrument
    CHECK(frontIsPluginsOwn(2, "a.dll", "", "a.dll", "A"));      // its picture
    CHECK(frontIsPluginsOwn(5, "a.dll", "", "a.dll", "A"));      // its map
    CHECK(frontIsPluginsOwn(1, "", "A", "a.dll", "A"));          // Decoder output filtered to it
    // somebody else's page, the shared pages and no page: not its own
    CHECK(!frontIsPluginsOwn(7, "b.dll", "", "a.dll", "A"));
    CHECK(!frontIsPluginsOwn(3, "b.dll", "", "a.dll", "A"));
    CHECK(!frontIsPluginsOwn(1, "", "", "a.dll", "A"));          // Decoder output showing everyone
    CHECK(!frontIsPluginsOwn(1, "", "B", "a.dll", "A"));         // filtered to another plugin
    CHECK(!frontIsPluginsOwn(6, "", "", "a.dll", "A"));          // Fitted modules
    CHECK(!frontIsPluginsOwn(0, "", "", "a.dll", "A"));          // the receiver
    CHECK(!frontIsPluginsOwn(7, "", "", "", "A"));               // no file: nothing can match
}

void output() {
    std::deque<DecoderLine> ring;
    CHECK(outputLines(ring, "").empty());
    CHECK(outputLines(ring, "A").empty());
    ring.push_back(line(1, "A", "a1"));
    ring.push_back(line(2, "B", "b1"));
    ring.push_back(line(3, "A", "a2"));
    CHECK(outputLines(ring, "").size() == 3);                 // no filter: every plugin's lines, as the page always showed
    const auto a = outputLines(ring, "A");
    CHECK(a.size() == 2 && a[0]->text == "a1" && a[1]->text == "a2");   // filtered: only that plugin's, in order
    const auto b = outputLines(ring, "B");
    CHECK(b.size() == 1 && b[0]->text == "b1");
    CHECK(outputLines(ring, "C").empty());
}

void strip() {
    std::deque<DecoderLine> ring;
    CHECK(lastLinesOf(ring, "A", 3).empty());
    ring.push_back(line(1, "A", "a1"));
    ring.push_back(line(2, "B", "b1"));
    ring.push_back(line(3, "A", "a2"));
    ring.push_back(line(4, "A", "a3"));
    ring.push_back(line(5, "A", "a4"));
    ring.push_back(line(6, "B", "b2"));
    const std::vector<DecoderLine> a = lastLinesOf(ring, "A", 3);
    CHECK(a.size() == 3);
    CHECK(a.size() == 3 && a[0].text == "a2" && a[1].text == "a3" && a[2].text == "a4");   // the newest three of A, oldest first, B's lines left out
    const std::vector<DecoderLine> b = lastLinesOf(ring, "B", 3);
    CHECK(b.size() == 2 && b[0].text == "b1" && b[1].text == "b2");
    CHECK(lastLinesOf(ring, "C", 3).empty());
    CHECK(lastLinesOf(ring, "A", 0).empty());
    CHECK(lastLinesOf(ring, "", 3).empty());
}

void ledger() {
    // DECISION 4: a page comes to the front only for a plugin the PERSON just pressed. Everything else - a saved session at launch, a schedule, a patch, another plugin - has no entry.
    LandLedger l;
    CHECK(l.empty());
    CHECK(!l.take("a.dll", true, 0));                      // nobody pressed: nothing comes to the front
    CHECK(!l.take("b.dll", true, 100));
    l.pressed("a.dll", 1000);
    CHECK(!l.take("b.dll", true, 1000));                   // another plugin's preset (or start) while a.dll waits: b.dll is not brought forward
    CHECK(!l.take("a.dll", false, 1100));                  // pressed but not running yet (a START the engine has not answered): wait
    CHECK(!l.empty());
    CHECK(l.take("a.dll", true, 1200));                    // running: it lands, once
    CHECK(!l.take("a.dll", true, 1300));
    CHECK(l.empty());
    // a press the engine never answered is forgotten, and does not land when the plugin starts for another reason later
    l.pressed("c.dll", 2000);
    CHECK(!l.take("c.dll", false, 2000 + LandLedger::kExpiryMs - 1));
    CHECK(!l.take("c.dll", true, 2000 + LandLedger::kExpiryMs + 1));   // a saved session starts it long after: no landing
    CHECK(l.empty());
    // an empty file name is no press
    l.pressed("", 3000);
    CHECK(l.empty());
    // two presses of the same plugin land once; a later press lands again
    l.pressed("d.dll", 4000);
    l.pressed("d.dll", 4050);
    CHECK(l.take("d.dll", true, 4100));
    CHECK(!l.take("d.dll", true, 4150));
    l.pressed("d.dll", 9000);
    CHECK(l.take("d.dll", true, 9100));
    // dropped (the module was removed) never lands
    l.pressed("e.dll", 10000);
    l.drop("e.dll");
    CHECK(!l.take("e.dll", true, 10050));
    CHECK(l.pending().empty());
}

}  // namespace

int main() {
    kinds();
    outputRule();
    staysPut();
    output();
    strip();
    ledger();
    return testSummary("test_slint_host_land");
}
