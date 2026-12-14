// The Slint window's scripted input (src/slint/input_script.hpp): the script's parser and the driver that runs its steps against a
// target, tested here against a FAKE target that records every call and answers what the test tells it to. No Slint, no engine:
// the real target (input_target.hpp) is exercised by test_slint_drive_run, which runs the window itself.
//
// What is held: the grammar (ticks absolute and relative, the wait, quoted labels with escapes, every verb's arguments, a '#'
// comment, the refusals - a tick going backwards, an unknown verb, a missing argument, a bad fraction, a bad key name); the
// driver (steps run in order at their tick and never twice, a refusal counts as a failure and the run goes on, a comparison of
// numbers is numeric and of words is exact, "contains" is a substring, a step whose tick never comes is "not reached", the
// summary line says all four counts); and the label index suffix ("Close"#2).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "input_script.hpp"
#include "test_check.hpp"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace foxsdr::slintdrive;

namespace {

struct FakeTarget : DriveTarget {
    std::vector<std::string> calls;
    std::map<std::string, std::string> values;   // "<label>/<what>" -> what read() answers
    std::map<std::string, std::string> states;   // name -> what state() answers
    std::string refuseLabel;                      // click/press/type/slider/choose on this label is refused

    std::string refusal(const std::string& label) const { return label == refuseLabel ? "no control labelled \"" + label + "\"" : std::string(); }
    std::string click(const std::string& label) override { calls.push_back("click " + label); return refusal(label); }
    std::string press(const std::string& label) override { calls.push_back("press " + label); return refusal(label); }
    std::string type(const std::string& label, const std::string& text) override { calls.push_back("type " + label + "=" + text); return refusal(label); }
    std::string key(const std::string& name) override { calls.push_back("key " + name); return std::string(); }
    std::string slider(const std::string& label, double frac) override { calls.push_back("slider " + label + "=" + std::to_string(frac)); return refusal(label); }
    std::string scroll(const std::string& label, double px) override { calls.push_back("scroll " + label + "=" + std::to_string(px)); return refusal(label); }
    std::string open(const std::string& label) override { calls.push_back("open " + label); return refusal(label); }
    std::string pick(const std::string& item) override { calls.push_back("pick " + item); return refusal(item); }
    std::string read(const std::string& label, const std::string& what, std::string& out) override {
        calls.push_back("read " + label + "/" + what);
        const auto it = values.find(label + "/" + what);
        if (it == values.end()) { return "\"" + label + "\" has no " + what; }
        out = it->second;
        return std::string();
    }
    std::string state(const std::string& name, std::string& out) override {
        calls.push_back("state " + name);
        const auto it = states.find(name);
        if (it == states.end()) { return "no state named " + name; }
        out = it->second;
        return std::string();
    }
    std::string shot(const std::string& file) override { calls.push_back("shot " + file); return std::string(); }
    std::string dumpControls() override { calls.push_back("dump"); return std::string(); }
};

std::vector<std::string> said;
void say(const std::string& s) { said.push_back(s); }

bool anySaid(const std::string& needle) {
    for (const auto& s : said) { if (s.find(needle) != std::string::npos) { return true; } }
    return false;
}

}  // namespace

int main() {
    std::printf("test_slint_host_input\n");

    // ---- the grammar ----
    {
        const Script s = parseInputScript(
            "# a comment\n"
            "\n"
            "20 dump\n"
            "click \"Stop the receiver (Ctrl+F2)\"   # same tick as the dump\n"
            "+10 state running == 0\n"
            "+1 type \"Bookmark name\" \"Probe \\\"one\\\"\"\n"
            "wait 500\n"
            "click \"Add current\"\n"
            "+15 state count.bookmarks >= 1\n"
            "expect \"Bookmark name\" value equals \"\"\n"
            "key enter\n"
            "key ctrl+a\n"
            "slider \"Volume\" 0.25\n"
            "choose \"Tune step\" \"12.5 kHz\"\n"
            "press \"NFM\"#2\n"
            "state mode contains FM\n"
            "scroll \"Sections\" -300\n"
            "shot \"drive.png\"\n");
        CHECK(s.errors.empty());
        for (const auto& e : s.errors) { std::printf("  unexpected error: %s\n", e.c_str()); }
        CHECK(s.steps.size() == 15);
        CHECK(s.steps.size() >= 14 && s.steps[13].verb == Verb::Scroll && s.steps[13].label == "Sections" && s.steps[13].number == -300);
        if (s.steps.size() == 14) {
            CHECK(s.steps[0].verb == Verb::Dump && s.steps[0].tick == 20 && s.steps[0].line == 3);
            CHECK(s.steps[1].verb == Verb::Click && s.steps[1].tick == 20 && s.steps[1].label == "Stop the receiver (Ctrl+F2)");
            CHECK(s.steps[2].verb == Verb::State && s.steps[2].tick == 30 && s.steps[2].label == "running" && s.steps[2].what == "==" && s.steps[2].text == "0");
            CHECK(s.steps[3].verb == Verb::Type && s.steps[3].tick == 31 && s.steps[3].label == "Bookmark name" && s.steps[3].text == "Probe \"one\"");
            // wait 500 ms = 16 ticks of 33 ms (rounded up), from the tick of the step before it
            CHECK(s.steps[4].verb == Verb::Click && s.steps[4].tick == 47 && s.steps[4].label == "Add current");
            CHECK(s.steps[5].verb == Verb::State && s.steps[5].tick == 62 && s.steps[5].what == ">=" && s.steps[5].text == "1");
            CHECK(s.steps[6].verb == Verb::Expect && s.steps[6].tick == 62 && s.steps[6].label == "Bookmark name" && s.steps[6].what == "value" && s.steps[6].compare == "equals" && s.steps[6].text.empty());
            CHECK(s.steps[7].verb == Verb::Key && s.steps[7].text == "enter");
            CHECK(s.steps[8].verb == Verb::Key && s.steps[8].text == "ctrl+a");
            CHECK(s.steps[9].verb == Verb::Slider && s.steps[9].label == "Volume" && s.steps[9].number > 0.249 && s.steps[9].number < 0.251);
            CHECK(s.steps[10].verb == Verb::Choose && s.steps[10].label == "Tune step" && s.steps[10].text == "12.5 kHz");
            CHECK(s.steps[11].verb == Verb::Press && s.steps[11].label == "NFM#2");
            CHECK(s.steps[12].verb == Verb::State && s.steps[12].what == "contains" && s.steps[12].text == "FM");
            CHECK(s.steps[13].verb == Verb::Shot && s.steps[13].label == "drive.png");
        }
    }
    // a position or size read (lane S1): left, top, right, bottom, width or height with a numeric comparison; the old words keep their two comparisons
    {
        const Script s = parseInputScript(
            "expect \"Report a bug / dislike\" right <= \"1280\"\n"
            "expect \"Layouts\" width >= \"20\"\n"
            "expect \"A\" bottom == \"28\"\n"
            "expect \"A\" value equals \"x\"\n");
        CHECK(s.errors.empty());
        CHECK(s.steps.size() == 4 && s.steps[0].what == "right" && s.steps[0].compare == "<=" && s.steps[0].text == "1280" && s.steps[3].compare == "equals");
        const Script bad = parseInputScript(
            "expect \"A\" right equals \"5\"\n"       // 1: a position is compared as a number
            "expect \"A\" value <= \"5\"\n"           // 2: a text is compared with equals or contains
            "expect \"A\" middle <= \"5\"\n");        // 3: unknown property
        CHECK(bad.errors.size() == 3);
    }
    // the first step without a tick runs at tick 1; a quoted value for state
    {
        const Script s = parseInputScript("click \"A\"\nstate deviceName == \"Signal generator\"\n");
        CHECK(s.errors.empty());
        CHECK(s.steps.size() == 2 && s.steps[0].tick == 1 && s.steps[1].text == "Signal generator");
    }
    // the refusals, each named by its line
    {
        const Script s = parseInputScript(
            "30 click \"A\"\n"          // 1
            "20 click \"B\"\n"          // 2: backwards
            "frob \"A\"\n"              // 3: unknown verb
            "click\n"                   // 4: missing label
            "slider \"V\" 1.5\n"        // 5: fraction out of range
            "key wobble\n"              // 6: unknown key
            "expect \"A\" colour equals \"x\"\n"   // 7: unknown property
            "state x ~ 1\n"             // 8: unknown comparison
            "type \"A\" unquoted\n"     // 9: text not quoted
            "wait 0\n"                  // 10: a wait of nothing
            "click \"A\" extra\n"       // 11: trailing words
            "scroll \"A\" far\n");      // 12: not a number of pixels
        CHECK(s.errors.size() == 11);
        for (const auto& e : s.errors) { std::printf("  (expected) %s\n", e.c_str()); }
        bool lines[13] = {};
        for (const auto& e : s.errors) {
            int n = 0;
            if (std::sscanf(e.c_str(), "line %d", &n) == 1 && n >= 1 && n <= 12) { lines[n] = true; }
        }
        for (int n = 2; n <= 12; ++n) { CHECK(lines[n]); }
        CHECK(!lines[1]);
        CHECK(s.steps.size() == 1);   // the good line still parses: a report of EVERY bad line, not just the first
    }
    // the label index suffix
    {
        std::string label = "Close#2";
        int index = 0;
        CHECK(splitLabelIndex(label, index) && label == "Close" && index == 2);
        label = "Close";
        CHECK(splitLabelIndex(label, index) && label == "Close" && index == 1);
        label = "Channel #12";   // a '#' inside the label is not an index
        CHECK(splitLabelIndex(label, index) && label == "Channel #12" && index == 1);
        label = "A#0";
        CHECK(!splitLabelIndex(label, index));
    }

    // ---- the driver ----
    {
        const Script s = parseInputScript(
            "5 click \"A\"\n"
            "state running == 1\n"
            "+5 click \"Nope\"\n"
            "state tunedHz == 100300000\n"
            "state mode contains FM\n"
            "expect \"Volume\" value equals \"72 %\"\n"
            "expect \"Volume\" checked equals \"true\"\n"
            "state tunedHz < 1e6\n"
            "+100 dump\n");
        CHECK(s.errors.empty());
        FakeTarget t;
        t.refuseLabel = "Nope";
        t.states["running"] = "1";
        t.states["tunedHz"] = "100300000.000000";   // the host prints doubles: compared as numbers
        t.states["mode"] = "WFM";
        t.values["Volume/value"] = "72 %";
        Driver d(s, t);
        said.clear();
        for (long tick = 1; tick <= 4; ++tick) { d.tick(tick, say); }
        CHECK(t.calls.empty());                    // nothing before tick 5
        d.tick(5, say);
        CHECK(t.calls.size() == 2 && t.calls[0] == "click A" && t.calls[1] == "state running");
        d.tick(5, say);                            // the same tick again runs nothing twice
        CHECK(t.calls.size() == 2);
        for (long tick = 6; tick <= 12; ++tick) { d.tick(tick, say); }
        CHECK(t.calls.size() == 8);
        const DriveReport r = d.report();
        CHECK(r.steps == 9);
        CHECK(r.ran == 8);
        CHECK(r.notReached == 1);
        // failed: "Nope" refused, Volume has no "checked", tunedHz < 1e6 false
        CHECK(r.failed == 3);
        CHECK(anySaid("line 3") && anySaid("no control labelled \"Nope\""));
        CHECK(anySaid("line 7") && anySaid("has no checked"));
        CHECK(anySaid("line 8") && anySaid("100300000"));
        CHECK(anySaid("line 1") && anySaid("ok"));
        CHECK(d.summaryLine() == "input script: 9 steps, 8 ran, 3 failed, 1 not reached");
        CHECK(!d.allRun());
    }
    // a clean run says so
    {
        const Script s = parseInputScript("1 click \"A\"\n2 state v == 2.0\n");
        FakeTarget t;
        t.states["v"] = "2";
        Driver d(s, t);
        said.clear();
        d.tick(1, say); d.tick(2, say);
        CHECK(d.allRun());
        CHECK(d.report().failed == 0);
        CHECK(d.summaryLine() == "input script: 2 steps, 2 ran, 0 failed, 0 not reached");
    }
    // a choose spans TWO ticks: the key is opened on the step's tick and the row picked on the next (the popup's rows exist only after a
    // frame), the steps after it wait for the pick; an open that is refused fails the step at once and never picks
    {
        const Script s = parseInputScript("3 choose \"Mode\" \"AM\"\nstate m == AM\n+2 choose \"Nope\" \"X\"\n+1 click \"B\"\n");
        CHECK(s.errors.empty());
        FakeTarget t;
        t.refuseLabel = "Nope";
        t.states["m"] = "AM";
        Driver d(s, t);
        said.clear();
        d.tick(1, say); d.tick(2, say);
        CHECK(t.calls.empty());
        d.tick(3, say);
        CHECK(t.calls == std::vector<std::string>{"open Mode"});          // opened, not yet picked; the state step waits
        CHECK(d.report().ran == 0);
        d.tick(4, say);
        CHECK((t.calls == std::vector<std::string>{"open Mode", "pick AM", "state m"}));
        CHECK(d.report().ran == 2 && d.report().failed == 0);
        CHECK(anySaid("line 1: choose \"Mode\" \"AM\" -> ok"));
        d.tick(5, say);
        CHECK(t.calls.size() == 4 && t.calls[3] == "open Nope");            // refused: failed at once
        CHECK(d.report().ran == 3 && d.report().failed == 1);
        CHECK(anySaid("line 3") && anySaid("no control labelled \"Nope\""));
        d.tick(6, say);
        CHECK(t.calls.size() == 5 && t.calls[4] == "click B");             // no pick after a refused open; the next step runs on its tick
        CHECK(d.allRun() == false);
        CHECK(d.summaryLine() == "input script: 4 steps, 4 ran, 1 failed, 0 not reached");
    }
    // TABTO (lane E30): Tab is pressed once a tick until the control is on screen - a panel scrolls to the control that has the focus, so it comes on screen when
    // the focus reaches it; the steps after it wait, and keep their distance from it; a control that never shows fails the step after <max> presses
    {
        struct Tabbed : FakeTarget {
            int pressed = 0;
            int showsAfter = 3;
            std::string key(const std::string& name) override { if (name == "tab") { ++pressed; } return FakeTarget::key(name); }
            std::string read(const std::string& label, const std::string& what, std::string& out) override {
                (void)what;
                if (label == "Last key" && pressed >= showsAfter) { out = "10.00"; return std::string(); }
                return "no control labelled \"" + label + "\"";
            }
        };
        const Script s = parseInputScript("2 tabto \"Last key\" 5\n+0 click \"A\"\n+2 click \"B\"\n");
        CHECK(s.errors.empty());
        Tabbed t;
        Driver d(s, t);
        said.clear();
        for (long k = 1; k <= 4; ++k) { d.tick(k, say); }
        CHECK(t.pressed == 3 && d.report().ran == 0);                      // one Tab a tick from the step's tick: ticks 2, 3, 4
        d.tick(5, say);
        CHECK(t.pressed == 3 && d.report().ran == 2 && d.report().failed == 0);   // on screen: done, and the +0 step with it
        CHECK(anySaid("line 1: tabto \"Last key\" 5 -> ok"));
        CHECK(anySaid("after 3 Tab presses"));
        d.tick(6, say);
        CHECK(d.report().ran == 2);                                        // the +2 step keeps its two ticks after the tabto's own end (tick 5)
        d.tick(7, say);
        CHECK(d.report().ran == 3 && d.allRun());
        Tabbed never;
        never.showsAfter = 99;
        Driver e(s, never);
        said.clear();
        for (long k = 1; k <= 20; ++k) { e.tick(k, say); }
        CHECK(never.pressed == 5 && e.report().failed == 1 && e.report().ran == 3);
        CHECK(anySaid("line 1: tabto \"Last key\" 5 -> FAILED: not on screen after 5 Tab presses: no control labelled \"Last key\""));
        CHECK(parseInputScript("1 tabto \"A\"\n").errors.size() == 1);        // the most presses must be said
        CHECK(parseInputScript("1 tabto \"A\" 0\n").errors.size() == 1);
        CHECK(parseInputScript("1 tabto \"A\" 2000\n").errors.size() == 1);
        CHECK(parseInputScript("1 tabto A 5\n").errors.size() == 1);
    }
    // a pick that is refused (no such row) fails the choose step with the row's name
    {
        const Script s = parseInputScript("1 choose \"Mode\" \"Nope\"\n");
        FakeTarget t;
        t.refuseLabel = "Nope";
        Driver d(s, t);
        said.clear();
        d.tick(1, say); d.tick(2, say);
        CHECK((t.calls == std::vector<std::string>{"open Mode", "pick Nope"}));
        CHECK(d.report().failed == 1);
        CHECK(anySaid("after opening \"Mode\": no control labelled \"Nope\""));
    }
    // A ROW FURTHER DOWN A LONG LIST (0.99.119): the list is turned a tick at a time until the row is there, the steps after it keep their distance from the pick, and a
    // list that never stops turning is given up after kChooseScrolls turns
    {
        struct LongList : FakeTarget {
            int turns = 0;
            int showsAfter = 3;
            std::string pick(const std::string& item) override {
                const std::string r = FakeTarget::pick(item);
                return turns >= showsAfter ? r : "no control labelled \"" + item + "\"";
            }
            bool scrollList(const std::string& openedLabel, const std::string& item) override { calls.push_back("turn " + openedLabel + " for " + item); ++turns; return true; }
        };
        const Script s = parseInputScript("1 choose \"Rate\" \"R250\"\n+3 click \"B\"\n");
        CHECK(s.errors.empty());
        LongList t;
        Driver d(s, t);
        said.clear();
        for (long k = 1; k <= 4; ++k) { d.tick(k, say); }
        CHECK(t.turns == 3 && d.report().ran == 0);
        d.tick(5, say);
        CHECK(d.report().ran == 1 && d.report().failed == 0);
        CHECK(anySaid("line 1: choose \"Rate\" \"R250\" -> ok"));
        d.tick(6, say);
        CHECK(d.report().ran == 1);                                        // "+3" after a pick due on tick 2 that happened on tick 5: due on tick 7
        d.tick(7, say);
        CHECK(d.report().ran == 2 && d.allRun());
        LongList never;
        never.showsAfter = 100000;
        Driver e(s, never);
        said.clear();
        for (long k = 1; k <= kChooseScrolls + 20; ++k) { e.tick(k, say); }
        CHECK(never.turns == kChooseScrolls && e.report().failed == 1 && e.report().ran == 2);
        CHECK(anySaid("after opening \"Rate\": no control labelled \"R250\""));
    }
    // a single character is a key of its own (typed into whatever has the focus); two are not
    {
        const Script s = parseInputScript("1 key a\nkey 7\nkey ab\nkey f\n");
        CHECK(s.errors.size() == 1);
        CHECK(!s.errors.empty() && s.errors[0].find("line 3") != std::string::npos && s.errors[0].find("unknown key") != std::string::npos);
    }
    // Ctrl with a letter or a digit is a chord (Ctrl+0 is the interface size's Auto, docs 6.61); Ctrl with a symbol or a second character is not
    {
        const Script s = parseInputScript("1 key ctrl+a\nkey ctrl+0\nkey ctrl+9\nkey ctrl+!\nkey ctrl+ab\n");
        CHECK(s.errors.size() == 2);
        CHECK(s.errors.size() == 2 && s.errors[0].find("line 4") != std::string::npos && s.errors[1].find("line 5") != std::string::npos);
        CHECK(s.steps.size() == 3);
    }
    // CHORDS (screen stage S5): ctrl+ shift+ alt+, in that order, once each, in front of a named key, a function key or one letter or digit: ctrl+pagedown, alt+pageup, ctrl+8, ctrl+shift+f5; refused: a chord with
    // no key, the modifiers twice or out of order, an unknown name, a chord of a symbol
    {
        const Script s = parseInputScript("1 key alt+pageup\nkey alt+pagedown\nkey ctrl+8\nkey ctrl+pagedown\nkey ctrl+shift+f5\nkey pageup\nkey home\nkey end\nkey shift+alt+x\n");
        CHECK(s.errors.empty() && s.steps.size() == 9);
        CHECK(s.steps.size() == 9 && s.steps[0].text == "alt+pageup" && s.steps[3].text == "ctrl+pagedown" && s.steps[4].text == "ctrl+shift+f5" && s.steps[5].text == "pageup");
        const Script bad = parseInputScript("1 key alt+\nkey ctrl+ctrl+a\nkey alt+ctrl+a\nkey ctrl+nokey\nkey alt+!\nkey ctrl+f13\nkey shift+ctrl+a\n");
        CHECK(bad.errors.size() == 7 && bad.steps.empty());
    }
    // THE `radio range` VERB (screen stage S5): a made-up tuning range for Link tuning, radio 1 to 8, low then high in Hz, low not above high; 0 0 takes it away
    {
        const Script s = parseInputScript("1 radio range 2 88000000 108000000\nradio range 1 0 0\nradio range 0 1 2\nradio range 2 5\nradio range 2 9 3\nradio range 2 x y\nradio range 9 1 2\nradio range 3 1 2 3\n");
        CHECK(s.steps.size() == 2 && s.errors.size() == 6);
        CHECK(s.steps.size() == 2 && s.steps[0].verb == Verb::Radio && s.steps[0].label == "range" && s.steps[0].radioNo == 2 && s.steps[0].number == 88000000 && s.steps[0].number2 == 108000000);
        struct RangeTarget : FakeTarget {
            std::string radio(const std::string& what, int n, double lo, double hi) override { calls.push_back("radio " + what + " " + std::to_string(n) + " " + std::to_string(static_cast<long long>(lo)) + " " + std::to_string(static_cast<long long>(hi))); return std::string(); }
        };
        RangeTarget rt;
        Driver d(s, rt);
        said.clear();
        d.tick(1, say);
        CHECK((rt.calls == std::vector<std::string>{"radio range 2 88000000 108000000", "radio range 1 0 0"}) && d.allRun());
    }
    // THE `drag` VERB AND `radio addsrc` (screen stage S6): a pointer drag from a control's centre by an offset right and down; a radio added by source id
    {
        const Script s = parseInputScript("1 drag \"Resize Radio 2\" 0 -40\ndrag \"x\" 10 5\ndrag \"x\" 0 0\ndrag \"x\" 9000 1\ndrag \"x\" a b\ndrag x 1 1\ndrag \"x\" 1\nradio addsrc 2 file:C:/iq/a.wav\nradio addsrc 0 \"file:C:/iq/a b.wav\"\nradio addsrc 3\nradio addsrc 9 generator\nradio addsrc 2 open-rtltcp:127.0.0.1:1234\n\n");
        CHECK(s.steps.size() == 5);
        CHECK(s.errors.size() == 7);
        if (s.steps.size() == 5) {
            CHECK(s.steps[0].verb == Verb::Drag && s.steps[0].label == "Resize Radio 2" && s.steps[0].number == 0 && s.steps[0].number2 == -40);
            CHECK(s.steps[1].verb == Verb::Drag && s.steps[1].number == 10 && s.steps[1].number2 == 5);
            CHECK(s.steps[2].verb == Verb::Radio && s.steps[2].label == "addsrc" && s.steps[2].radioNo == 2 && s.steps[2].text == "file:C:/iq/a.wav");
            CHECK(s.steps[3].radioNo == 0 && s.steps[3].text == "file:C:/iq/a b.wav");
            CHECK(s.steps[4].text == "open-rtltcp:127.0.0.1:1234");
        }
        struct DragTarget : FakeTarget {
            std::string drag(const std::string& label, double dx, double dy) override { calls.push_back("drag " + label + " " + std::to_string(static_cast<int>(dx)) + " " + std::to_string(static_cast<int>(dy))); return std::string(); }
            std::string radioSource(int n, const std::string& source) override { calls.push_back("addsrc " + std::to_string(n) + " " + source); return std::string(); }
        };
        const Script ok = parseInputScript("1 drag \"Resize Radio 2\" 0 -40\nradio addsrc 2 file:x.wav\n\n");
        DragTarget dt;
        Driver d(ok, dt);
        said.clear();
        d.tick(1, say);
        CHECK((dt.calls == std::vector<std::string>{"drag Resize Radio 2 0 -40", "addsrc 2 file:x.wav"}) && d.allRun());
        FakeTarget plain;   // the older interface: cannot drag, cannot add by source
        Driver d2(ok, plain);
        said.clear();
        d2.tick(1, say);
        CHECK(d2.report().failed == 2 && anySaid("cannot drag") && anySaid("by source"));
    }
    // `radio tune|mode|bw <n> <value>` (screen stage S6): the ordinary op aimed at a radio the script added, for a radio's setup (a fixture's centre, mode and passband)
    {
        const Script s = parseInputScript("1 radio tune 2 153350000\nradio mode 2 1\nradio bw 2 12500\nradio tune 0 1\nradio mode 2 9\nradio tune 2 x\nradio bw 2\nradio tune 2 1 2\n\n");
        CHECK(s.steps.size() == 3 && s.errors.size() == 5);
        if (s.steps.size() == 3) {
            CHECK(s.steps[0].label == "tune" && s.steps[0].radioNo == 2 && s.steps[0].number == 153350000);
            CHECK(s.steps[1].label == "mode" && s.steps[1].number == 1 && s.steps[2].label == "bw" && s.steps[2].number == 12500);
        }
        struct TuneTarget : FakeTarget {
            std::string radio(const std::string& what, int n, double v, double) override { calls.push_back("radio " + what + " " + std::to_string(n) + " " + std::to_string(static_cast<long long>(v))); return std::string(); }
        };
        TuneTarget tt;
        Driver d(s, tt);
        said.clear();
        d.tick(1, say);
        CHECK((tt.calls == std::vector<std::string>{"radio tune 2 153350000", "radio mode 2 1", "radio bw 2 12500"}) && d.allRun());
    }
    // THE `radio` VERB (docs/multi-radio-records/screen-s4.md): add [<n> [<toneHz>]] and remove <n>; the target is asked with the verb, the radio's number and the tone; a target that cannot
    // do it (a fake of the older interface) says so and the step fails; remove needs a number from 2; add takes a number 0..8 and a tone; anything else is a line of its own in the errors
    {
        const Script s = parseInputScript("1 radio add\nradio add 3\nradio add 4 60000\nradio remove 4\nradio remove 1\nradio add 9\nradio drop 2\nradio remove 3 5\nradio add 2.5\n\n");
        CHECK(s.steps.size() == 4);
        CHECK(s.errors.size() == 5);
        CHECK(s.errors.size() == 5 && s.errors[0].find("line 5") != std::string::npos && s.errors[1].find("line 6") != std::string::npos && s.errors[2].find("line 7") != std::string::npos
              && s.errors[3].find("line 8") != std::string::npos && s.errors[4].find("line 9") != std::string::npos);
        if (s.steps.size() == 4) {
            CHECK(s.steps[0].verb == Verb::Radio && s.steps[0].label == "add" && s.steps[0].radioNo == 0 && s.steps[0].number == 0);
            CHECK(s.steps[1].radioNo == 3 && s.steps[2].radioNo == 4 && s.steps[2].number == 60000);
            CHECK(s.steps[3].label == "remove" && s.steps[3].radioNo == 4);
        }
        struct RadioTarget : FakeTarget {
            std::string radio(const std::string& what, int n, double tone, double hz2) override { calls.push_back("radio " + what + " " + std::to_string(n) + " " + std::to_string(static_cast<int>(tone)) + (hz2 != 0.0 ? " " + std::to_string(static_cast<long long>(hz2)) : std::string())); return std::string(); }
        };
        const Script ok = parseInputScript("1 radio add 2 60000\nradio remove 2\n\n");
        RadioTarget rt;
        Driver d(ok, rt);
        said.clear();
        d.tick(1, say);
        CHECK((rt.calls == std::vector<std::string>{"radio add 2 60000", "radio remove 2 0"}));
        CHECK(d.allRun());
        FakeTarget plain;   // the older interface: no radio hook
        Driver d2(ok, plain);
        said.clear();
        d2.tick(1, say);
        CHECK(d2.report().failed == 2 && anySaid("cannot add or remove radios"));
    }
    // THE `hold` AND `release` VERBS (0.99.121): a press that stays down across the steps between, so a script can show what a real hand (50 to 150 ms between press and release) shows and a
    // `press` (press and release inside one tick) cannot: a control rebuilt by a publish while the button is down never hears the click
    {
        const Script s = parseInputScript("1 hold \"Altitude\"\n+3 state kit.tracks >= 1\n+1 release\n+1 hold \"Speed#2\"\nrelease\n");
        CHECK(s.errors.empty());
        CHECK(s.steps.size() == 5);
        if (s.steps.size() == 5) {
            CHECK(s.steps[0].verb == Verb::Hold && s.steps[0].label == "Altitude" && s.steps[0].tick == 1);
            CHECK(s.steps[1].verb == Verb::State && s.steps[1].tick == 4);
            CHECK(s.steps[2].verb == Verb::Release && s.steps[2].tick == 5);
            CHECK(s.steps[3].verb == Verb::Hold && s.steps[3].label == "Speed#2" && s.steps[4].verb == Verb::Release);
        }
        // a hold with no release, a release with no hold, two holds in a row, a hold without a label: each is a line of its own in the errors and the script does not run
        const Script open = parseInputScript("1 hold \"A\"\n");
        CHECK(open.errors.size() == 1 && open.errors[0].find("line 1") != std::string::npos && open.errors[0].find("never released") != std::string::npos);
        const Script loose = parseInputScript("1 release\n");
        CHECK(loose.errors.size() == 1 && loose.errors[0].find("no press is held") != std::string::npos);
        const Script twice = parseInputScript("1 hold \"A\"\nhold \"B\"\nrelease\n");
        CHECK(twice.errors.size() == 1 && twice.errors[0].find("line 2") != std::string::npos && twice.errors[0].find("not been released") != std::string::npos);
        const Script bare = parseInputScript("1 hold\nrelease now\n");
        CHECK(bare.errors.size() >= 2);
        struct HoldTarget : FakeTarget {
            std::string hold(const std::string& label) override { calls.push_back("hold " + label); return refusal(label); }
            std::string release() override { calls.push_back("release"); return std::string(); }
        };
        HoldTarget ht;
        ht.states["kit.tracks"] = "2";
        Driver d(s, ht);
        said.clear();
        d.tick(1, say);
        d.tick(2, say);
        d.tick(3, say);
        d.tick(4, say);
        d.tick(5, say);
        d.tick(6, say);
        CHECK((ht.calls == std::vector<std::string>{"hold Altitude", "state kit.tracks", "release", "hold Speed#2", "release"}) && d.allRun());
        FakeTarget plain;   // the older interface: cannot hold
        Driver d2(s, plain);
        said.clear();
        for (long k = 1; k <= 6; ++k) { d2.tick(k, say); }
        CHECK(d2.report().failed >= 2 && anySaid("cannot hold a press") && anySaid("cannot release"));
    }
    // a word comparison is exact, and != works on words and numbers
    {
        const Script s = parseInputScript("1 state w == abc\nstate w != abd\nstate n != 4\nstate n == 3.0\nstate w == ABC\n");
        FakeTarget t;
        t.states["w"] = "abc";
        t.states["n"] = "3";
        Driver d(s, t);
        said.clear();
        d.tick(1, say);
        CHECK(d.report().failed == 1);   // only "ABC"
    }

    return testSummary("test_slint_host_input");
}
