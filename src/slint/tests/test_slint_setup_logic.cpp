// test_slint_setup_logic.cpp - THE PLUGIN SETUP WALKTHROUGH'S PURE RULES (docs/setup-walkthrough.md; ../setup_logic.cpp): the four steps, what each draws,
// which keys it offers and when, over the guide table (core/plugin_setup). No window, no engine, no files.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>
#include <vector>

#include "setup_logic.hpp"
#include "test_check.hpp"

using namespace foxsdr::slintsetup;
namespace cs = cascade::core::setup;
using foxsdr::slintlanek::kKey;

namespace {

const cs::Guide& guide(const char* id) {
    const cs::Guide* g = cs::guideById(id);
    if (g == nullptr) {
        std::printf("FAIL no guide %s\n", id);
        std::exit(1);
    }
    return *g;
}

std::string allText(const std::vector<Row>& rows) {
    std::string out;
    for (const auto& r : rows) { out += r.label + " = " + r.value + "\n"; }
    return out;
}
bool says(const std::vector<Row>& rows, const std::string& part) { return allText(rows).find(part) != std::string::npos; }

const Row* keyRow(const std::vector<Row>& rows, const std::string& id) {
    for (const auto& r : rows) {
        if (r.kind == kKey && r.id == id) { return &r; }
    }
    return nullptr;
}

std::vector<std::string> keys(const std::vector<Row>& rows) {
    std::vector<std::string> out;
    for (const auto& r : rows) {
        if (r.kind == kKey) { out.push_back(r.id); }
    }
    return out;
}

void testOneNeed() {
    View v = openView(guide("dmr-monitor"));
    CHECK(v.need == 0 && v.step == 1);
    CHECK(titleOf(v) == "Set up DMR Monitor");
    CHECK(stepLineOf(v) == "Step 1 of 4: What is needed");
    CHECK(!canBack(v) && canNext(v) && nextLabelOf(v) == "Next");

    // 1: what, why, the files, the licence, the patent note, and that FoxSDR supplies none of it. No key does anything outward here.
    std::vector<Row> rows = buildRows(v);
    CHECK(says(rows, "mbelib.dll, libmbe.dll, mbe.dll"));
    CHECK(says(rows, "ISC"));
    CHECK(says(rows, "patent"));
    CHECK(says(rows, "unencrypted"));
    CHECK(says(rows, "FoxSDR does not include or supply it."));
    CHECK(keys(rows).empty());

    // 2: where, as text, and the one key that opens the page
    CHECK(goNext(v));
    rows = buildRows(v);
    CHECK(stepLineOf(v) == "Step 2 of 4: Where to get it");
    CHECK(says(rows, "https://github.com/szechyjs/mbelib"));
    CHECK(says(rows, "no ready-made Windows file"));
    CHECK(keys(rows) == std::vector<std::string>{"g.page"});
    CHECK(says(rows, "FoxSDR downloads and installs nothing."));

    // 3: the numbered steps; "Choose the file" is dead when this version of the plugin has no setting to save in
    CHECK(goNext(v));
    v.facts[0].folder = "C:/profile/plugins";
    rows = buildRows(v);
    CHECK(says(rows, "1. Build mbelib"));
    CHECK(says(rows, "C:/profile/plugins"));
    CHECK(keyRow(rows, "g.folder") != nullptr);
    CHECK(keyRow(rows, "g.choose") != nullptr && !keyRow(rows, "g.choose")->enabled);
    CHECK(says(rows, "This version of the plugin has no setting"));
    CHECK(keyRow(rows, "g.enable") == nullptr);
    v.facts[0].settingExists = true;
    v.facts[0].enableExists = true;
    rows = buildRows(v);
    CHECK(keyRow(rows, "g.choose")->enabled);
    CHECK(keyRow(rows, "g.enable") != nullptr);
    CHECK(says(rows, "(empty)"));
    // a refused choice says nothing was saved; an accepted one says it was
    v.facts[0].choiceMade = true;
    v.facts[0].choice.status = cs::Status::Wrong32Bit;
    v.facts[0].choice.sentence = "it is 32-bit";
    rows = buildRows(v);
    CHECK(says(rows, "it is 32-bit") && says(rows, "Nothing was saved."));
    v.facts[0].choice.status = cs::Status::Ready;
    v.facts[0].choiceSaved = true;
    rows = buildRows(v);
    CHECK(says(rows, "Saved in the plugin's setting."));
    CHECK(!says(rows, "Nothing was saved."));

    // 4: PASS or FAIL with the reason and the places looked in
    CHECK(goNext(v));
    CHECK(stepLineOf(v) == "Step 4 of 4: Check");
    CHECK(nextLabelOf(v) == "Done");
    rows = buildRows(v);
    CHECK(says(rows, "Press Check again to check."));
    v.checking = true;
    rows = buildRows(v);
    CHECK(says(rows, "Checking..."));
    CHECK(!keyRow(rows, "g.check")->enabled);
    v.checking = false;
    v.facts[0].checked = true;
    v.facts[0].result.status = cs::Status::NotFound;
    v.facts[0].result.sentence = "Not found: there is no mbelib.dll";
    for (int i = 0; i < 12; ++i) { v.facts[0].result.lookedIn.push_back("C:/place" + std::to_string(i)); }
    rows = buildRows(v);
    CHECK(says(rows, "FAIL") && says(rows, "Not found: there is no mbelib.dll") && says(rows, "Press Back"));
    CHECK(says(rows, "C:/place7") && !says(rows, "C:/place8") && says(rows, "and 4 more places"));
    CHECK(says(rows, "It does not load or run it."));
    CHECK(keyRow(rows, "g.enable") != nullptr);   // the tick is still off
    v.facts[0].result.status = cs::Status::Ready;
    v.facts[0].enableOn = true;
    rows = buildRows(v);
    CHECK(says(rows, "PASS") && !says(rows, "FAIL") && !says(rows, "Press Back"));
    CHECK(keyRow(rows, "g.enable") == nullptr);

    // Done closes a plugin with one need; Back walks down and stops at step 1
    CHECK(!goNext(v));
    goBack(v);
    CHECK(v.step == 3);
    goBack(v);
    goBack(v);
    goBack(v);
    CHECK(v.step == 1 && v.need == 0);
}

void testStateWords() {
    View v = openView(guide("dmr-monitor"));
    CHECK(stateWordOf(v, 0) == "Not checked");
    v.checking = true;
    CHECK(stateWordOf(v, 0) == "Checking...");
    v.checking = false;
    v.facts[0].checked = true;
    CHECK(stateWordOf(v, 0) == "Not set up (optional)");
    v.facts[0].result.status = cs::Status::Ready;
    v.facts[0].enableExists = true;
    CHECK(stateWordOf(v, 0) == "Found, but not turned on");
    v.facts[0].enableOn = true;
    CHECK(stateWordOf(v, 0) == "Ready");
    View f = openView(guide("freedv-rx"));
    f.facts[0].checked = true;
    CHECK(stateWordOf(f, 0) == "Needs setup");
    CHECK(stateWordOf(f, 7) == "Not checked");
}

void testSeveralNeeds() {
    View v = openView(guide("dab"));
    CHECK(v.need == -1);
    CHECK(stepLineOf(v).empty());
    CHECK(!canBack(v) && !canNext(v));
    std::vector<Row> rows = buildRows(v);
    CHECK((keys(rows) == std::vector<std::string>{"g.need.0", "g.need.1"}));
    CHECK(says(rows, "Set up: ffmpeg (DAB+ sound)"));
    v.need = 1;
    CHECK(canBack(v));
    goBack(v);
    CHECK(v.need == -1);
    v.need = 0;
    for (int i = 0; i < 3; ++i) { CHECK(goNext(v)); }
    CHECK(v.step == 4);
    CHECK(goNext(v));          // Done goes back to the list, where the other need is
    CHECK(v.need == -1 && v.step == 1);
}

// A SETUP NEED (not software): its own step names, its settings as boxes and ticks on step 3, a field under a tick only while the tick is on.
void testSetupNeed() {
    View v = openView(guide("dx-spots"));
    CHECK(stepLineOf(v) == "Step 1 of 4: What is needed");
    std::vector<Row> rows = buildRows(v);
    CHECK(!says(rows, "Looks for") && !says(rows, "FoxSDR does not include or supply it."));
    CHECK(says(rows, "Nothing is fetched until"));
    v.step = 2;
    CHECK(stepLineOf(v) == "Step 2 of 4: What to have ready");
    CHECK(keys(buildRows(v)).empty());   // no page: none of these plugins' outside pages was opened
    v.step = 3;
    CHECK(stepLineOf(v) == "Step 3 of 4: Set it up");
    const cs::Need& n = v.guide->needs[0];
    v.facts[0].fields.assign(n.fields.size(), FieldNow{});
    for (std::size_t i = 0; i < n.fields.size(); ++i) {
        v.facts[0].fields[i].exists = true;
        v.facts[0].fields[i].tick = n.fields[i].tick;
    }
    const auto row = [&](const std::string& id) -> const Row* {
        static std::vector<Row> held;
        held = buildRows(v);
        for (const auto& r : held) {
            if (r.id == id) { return &r; }
        }
        return nullptr;
    };
    CHECK(row("g.f.spots.enabled") != nullptr && row("g.f.spots.enabled")->kind == foxsdr::slintlanek::kTick && !row("g.f.spots.enabled")->on);
    CHECK(row("g.f.cluster.host") == nullptr);
    for (std::size_t i = 0; i < n.fields.size(); ++i) {
        if (n.fields[i].key == "cluster.enabled") { v.facts[0].fields[i].value = "1"; }
        if (n.fields[i].key == "cluster.host") {
            v.facts[0].fields[i].value = "node.example";
            v.facts[0].fields[i].hint = "host name";
        }
    }
    CHECK(row("g.f.cluster.host") != nullptr && row("g.f.cluster.host")->kind == foxsdr::slintlanek::kField && row("g.f.cluster.host")->value == "node.example");
    // a setting this version of the plugin lacks is said, never drawn as a dead box
    v.facts[0].fields[0].exists = false;
    rows = buildRows(v);
    CHECK(says(rows, "has no setting called \"Show DX spots\""));
    CHECK(row("g.f.spots.enabled") == nullptr);

    // what cannot be checked is neither a pass nor a fail
    View m = openView(guide("packet-tnc"));
    m.step = 4;
    m.facts[0].checked = true;
    m.facts[0].result.status = cs::Status::CannotCheck;
    m.facts[0].result.sentence = "cannot see it";
    rows = buildRows(m);
    CHECK(says(rows, "NOT CHECKED") && !says(rows, "PASS") && !says(rows, "FAIL") && !says(rows, "Press Back"));
    CHECK(stateWordOf(m, 0) == "Cannot be checked here");
}

// EVERY guide draws every step of every need, and a page key appears exactly where the table has a page. Nothing offers an outward action without a key.
void testEveryGuide() {
    for (const cs::Guide& g : cs::guides()) {
        for (std::size_t n = 0; n < g.needs.size(); ++n) {
            View v = openView(g);
            v.need = static_cast<int>(n);
            for (int step = 1; step <= kSteps; ++step) {
                v.step = step;
                const std::vector<Row> rows = buildRows(v);
                CHECK(!rows.empty());
                CHECK((keyRow(rows, "g.page") != nullptr) == (step == 2 && !g.needs[n].pageUrl.empty()));
                CHECK((keyRow(rows, "g.choose") != nullptr) == (step == 3 && g.needs[n].choosable));
                CHECK((keyRow(rows, "g.check") != nullptr) == (step == 4));
            }
        }
    }
    const View none;
    CHECK(buildRows(none).empty());
    CHECK(titleOf(none).empty());
}

}  // namespace

int main() {
    testOneNeed();
    testStateWords();
    testSeveralNeeds();
    testSetupNeed();
    testEveryGuide();
    return testSummary("test_slint_setup_logic");
}
