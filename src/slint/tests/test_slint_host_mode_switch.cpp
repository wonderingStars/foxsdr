// THE MODE CONTROL'S RULES (0.99.121, lane MS1; src/core/window_mode.hpp and src/slint/mode_switch_host.hpp): which choices the control offers in each face, the words under them,
// what each choice does (the same window at once, or the existing hand-over), and that Simple <-> Standard goes through lane SV1's own view switch and sends the engine nothing.
// No window, no engine, no hand-over program (the hand-over itself is tests/test_window_handover_view.cpp's).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "mode_switch_host.hpp"

#include "core/window_mode.hpp"
#include "core/window_mode_store.hpp"
#include "simple_view_logic.hpp"
#include "test_check.hpp"

#include <algorithm>
#include <string>
#include <vector>

namespace wm = cascade::core::windowmode;
namespace h = cascade::core::handover;
using wm::Face;
using wm::Kind;

namespace {

bool endsWith(const std::string& s, const std::string& tail) { return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0; }
bool has(const std::string& s, const std::string& part) { return s.find(part) != std::string::npos; }

void words() {
    CHECK(std::string(wm::faceWord(Face::Simple)) == "simple");
    CHECK(std::string(wm::faceWord(Face::Standard)) == "standard");
    CHECK(std::string(wm::faceWord(Face::Legacy)) == "legacy");
    Face f = Face::Legacy;
    CHECK(wm::faceFromWord("simple", f) && f == Face::Simple);
    CHECK(wm::faceFromWord(" Standard\n", f) && f == Face::Standard);
    CHECK(wm::faceFromWord("LEGACY", f) && f == Face::Legacy);
    f = Face::Standard;
    CHECK(!wm::faceFromWord("easy", f) && f == Face::Standard);   // an unknown word changes nothing
    CHECK(!wm::faceFromWord("", f));
    // the face in front, from the two facts a window knows
    CHECK(wm::faceOf(true, false) == Face::Legacy);
    CHECK(wm::faceOf(true, true) == Face::Legacy);   // the Legacy window has no Simple view: the flag is the new window's
    CHECK(wm::faceOf(false, true) == Face::Simple);
    CHECK(wm::faceOf(false, false) == Face::Standard);
}

void texts() {
    // the three words the tree and the setup already use, each with one short line under it
    CHECK(wm::faceName(Face::Simple) == "Simple");
    CHECK(wm::faceName(Face::Standard) == "Standard");
    CHECK(wm::faceName(Face::Legacy) == "Classic");   // lane SV2 (0.99.122): the word the setup uses; the saved word stays "legacy"
    CHECK(wm::faceLine(Face::Simple) == "Big buttons, the things most people do");
    CHECK(wm::faceLine(Face::Standard) == "Every control");
    CHECK(wm::faceLine(Face::Legacy) == "The old window");
    CHECK(wm::controlTitle() == "Change the view");
    for (Face f : {Face::Simple, Face::Standard, Face::Legacy}) {
        const std::string label = wm::controlLabel(f);
        CHECK(has(label, wm::faceName(f)));       // the face in front is NAMED, so a screen reader announces it
        CHECK(has(label, "View"));
    }
    CHECK(wm::controlLabel(Face::Simple) != wm::controlLabel(Face::Standard));
}

void choicesInEachFace() {
    for (Face front : {Face::Simple, Face::Standard, Face::Legacy}) {
        const std::vector<wm::Choice> c = wm::choices(front);
        CHECK(c.size() == 3);
        if (c.size() != 3) { continue; }
        // always the three, always in this order, with the face in front marked
        CHECK(c[0].face == Face::Simple && c[1].face == Face::Standard && c[2].face == Face::Legacy);
        int now = 0;
        for (const wm::Choice& k : c) {
            if (k.current) { ++now; CHECK(k.face == front); }
            CHECK(k.name == wm::faceName(k.face));
            CHECK(!k.line.empty());
            CHECK(has(k.accessible, k.name) && has(k.accessible, wm::faceLine(k.face)));   // the screen reader hears the name and what it is
            CHECK(has(k.accessible, "Showing now.") == k.current);                          // ... and which one is in front
            // a choice that closes this window says so; one that changes in place does not
            const bool crosses = (front == Face::Legacy) != (k.face == Face::Legacy);
            CHECK(k.otherWindow == crosses);
            CHECK(has(k.line, "This window closes and reopens.") == crosses);
            CHECK(has(k.line, wm::faceLine(k.face)));
            if (crosses) { CHECK(endsWith(k.line, "This window closes and reopens.")); }
            // TWO SENTENCES NEVER RUN TOGETHER (0.99.121 showed "The old window This window closes and reopens."): the second stands on its own line, and the spoken one has its stop
            if (crosses) { CHECK(endsWith(k.line, "\nThis window closes and reopens.")); }
            if (crosses) { CHECK(has(k.accessible, ". This window closes and reopens.")); }
            else { CHECK(k.line == wm::faceLine(k.face)); }
        }
        CHECK(now == 1);
        // what a press can go to: the other two, in order
        const std::vector<Face> o = wm::offered(front);
        CHECK(o.size() == 2);
        for (Face f : o) { CHECK(f != front); }
        CHECK(std::is_sorted(o.begin(), o.end()));
    }
    CHECK(wm::offered(Face::Simple) == (std::vector<Face>{Face::Standard, Face::Legacy}));
    CHECK(wm::offered(Face::Standard) == (std::vector<Face>{Face::Simple, Face::Legacy}));
    CHECK(wm::offered(Face::Legacy) == (std::vector<Face>{Face::Simple, Face::Standard}));
}

void plans() {
    // the same face: nothing
    for (Face f : {Face::Simple, Face::Standard, Face::Legacy}) { CHECK(wm::planFor(f, f).kind == Kind::Stay); }
    // Simple <-> Standard: in the same window, at once
    {
        const wm::Plan p = wm::planFor(Face::Simple, Face::Standard);
        CHECK(p.kind == Kind::InPlace && !p.simple);
        const wm::Plan q = wm::planFor(Face::Standard, Face::Simple);
        CHECK(q.kind == Kind::InPlace && q.simple);
    }
    // to Legacy: the existing hand-over, the saved Simple/Standard choice left as it is (Keep)
    for (Face f : {Face::Simple, Face::Standard}) {
        const wm::Plan p = wm::planFor(f, Face::Legacy);
        CHECK(p.kind == Kind::HandOver && p.from == h::Window::New && p.target == h::Window::Legacy && p.view == h::View::Keep);
    }
    // from Legacy to Simple or Standard: the hand-over to the new window, opening in the face that was chosen
    {
        const wm::Plan p = wm::planFor(Face::Legacy, Face::Simple);
        CHECK(p.kind == Kind::HandOver && p.from == h::Window::Legacy && p.target == h::Window::New && p.view == h::View::Simple);
        const wm::Plan q = wm::planFor(Face::Legacy, Face::Standard);
        CHECK(q.kind == Kind::HandOver && q.from == h::Window::Legacy && q.target == h::Window::New && q.view == h::View::Standard);
    }
}

// THE NEW WINDOW'S SIDE over lane SV1's own view switch (foxsdr::simpleview::Session: the rules of SimpleViewPublisher::setSimple).
struct Rig {
    foxsdr::simpleview::Session session{""};
    // the other two stores of the mode: stand-ins written only through core windowmode::setMode's ports (core/window_mode_store.hpp)
    std::string look;                                      // AppConfig::uiLook
    h::Window choice = h::Window::New;                     // the hand-over's window-choice
    bool agrees() const { return wm::agree(wm::Stores{look, session.simple(), choice}); }
    int setCalls = 0;
    int legacyCalls = 0;
    std::size_t actsSent = 0;   // acts the switch asked the engine to do
    foxsdr::slinthost::ModeSwitchHost host{foxsdr::slinthost::ModeSwitchHost::Hooks{
        [this] { return session.simple(); },
        [this](Face face) {
            ++setCalls;
            wm::StorePorts p;
            p.setSimple = [this](bool simple) { actsSent += session.setSimple(simple).size(); };
            p.setUiLook = [this](const std::string& w) { look = w; };
            p.setWindowChoice = [this](h::Window w) { choice = w; };
            wm::setMode(face, p);
        },
        [this] { ++legacyCalls; },
        [this](Face face) { ++againCalls; againFace = face; }}};
    int againCalls = 0;
    Face againFace = Face::Legacy;
};

void newWindowSide() {
    // 0.99.122: the face already in front, chosen again, changes nothing but is told to the window (a visit from Simple keeps Standard on it)
    {
        Rig r;
        r.host.choose(Face::Standard);
        CHECK(r.setCalls == 0 && r.legacyCalls == 0);
        CHECK(r.againCalls == 1 && r.againFace == Face::Standard);
    }
    // Standard in front: the control offers Simple and Legacy
    {
        Rig r;
        CHECK(r.host.inFront() == Face::Standard);
        CHECK(r.host.rows().size() == 3 && r.host.rows()[1].current);
        r.host.choose(Face::Simple);
        CHECK(r.setCalls == 1 && r.legacyCalls == 0);
        CHECK(r.session.simple() && r.host.inFront() == Face::Simple);   // the face in front is READ from the switch
        CHECK(r.session.saved() == "1");                                   // saved by SV1's own rule
        CHECK(r.actsSent == 0);                                            // nothing sent to the engine: the radio keeps playing
        CHECK(r.look == "simple" && r.choice == h::Window::New && r.agrees());   // all three stores say Simple
        r.host.choose(Face::Standard);
        CHECK(r.setCalls == 2 && r.legacyCalls == 0 && !r.session.simple() && r.host.inFront() == Face::Standard);
        CHECK(r.session.saved().empty());
        CHECK(r.actsSent == 0);
        CHECK(r.look == "standard" && r.choice == h::Window::New && r.agrees());   // and all three say Standard
    }
    // the face already in front: nothing at all
    {
        Rig r;
        r.host.choose(Face::Standard);
        CHECK(r.setCalls == 0 && r.legacyCalls == 0);
        r.session.setSimple(true);
        r.host.choose(Face::Simple);
        CHECK(r.setCalls == 0 && r.legacyCalls == 0);
    }
    // Legacy: the existing hand-over's entry, from either face, and the view switch is NOT touched (the saved choice stays what it was)
    for (bool simple : {false, true}) {
        Rig r;
        r.session.setSimple(simple);
        r.host.choose(Face::Legacy);
        CHECK(r.legacyCalls == 1 && r.setCalls == 0);
        CHECK(r.look.empty() && r.choice == h::Window::New && r.agrees());   // nothing is written before the other program is really opening (it may stay, or fail)
        CHECK(r.session.simple() == simple && r.host.inFront() == (simple ? Face::Simple : Face::Standard));   // a hand-over that does not happen leaves the control showing the face in front
    }
    // the control's rows follow the face really in front (Simple up: the second row is no longer the current one)
    {
        Rig r;
        r.session.setSimple(true);
        const auto rows = r.host.rows();
        CHECK(rows.size() == 3 && rows[0].current && !rows[1].current && !rows[2].current);
        CHECK(!rows[1].otherWindow && rows[2].otherWindow);
    }
}

}  // namespace

int main() {
    words();
    texts();
    choicesInEachFace();
    plans();
    newWindowSide();
    return testSummary("test_slint_host_mode_switch");
}
