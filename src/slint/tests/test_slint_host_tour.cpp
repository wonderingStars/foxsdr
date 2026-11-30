// LANE UI, first-launch tour: the pure rules of tour_logic.cpp (design TOUR-DESIGN-2026-11-24.md sections 1-3, 7, 8).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "test_check.hpp"
#include "tour_logic.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace foxsdr::slinttour;

namespace {

struct Rig {
    std::vector<std::pair<CountKind, int>> notes;
    std::vector<State> persisted;
    Flow flow;
    Rig() : flow(Flow::Hooks{[this](CountKind k, int s) { notes.emplace_back(k, s); }, [this](State s) { persisted.push_back(s); }}) {}
    // a window that is ready to offer
    void ready(State s = State::Pending) {
        flow.setState(s);
        flow.setUpdateSettled(true);
    }
    bool offer(bool busy = false) { return flow.offer(busy, false, false); }
    // the tour to its first stop
    void toFirstStop() {
        CHECK(offer());
        flow.showMeAround();
        flow.setRadioVerdict(Verdict::Found);
        flow.next();
        flow.reportTarget(1, true);
    }
    // to stop n, every target usable
    void toStop(int n) {
        toFirstStop();
        for (int i = 1; i < n; ++i) { flow.next(); flow.reportTarget(i + 1, true); }
    }
};

bool inside(const Rect& r, float w, float h) { return r.x >= 0 && r.y >= 0 && r.right() <= w + 0.01f && r.bottom() <= h + 0.01f; }
bool overlaps(const Rect& a, const Rect& b) { return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom(); }

void testState() {
    CHECK(stateFromText(stateToText(State::Pending)) == State::Pending);
    CHECK(stateFromText(stateToText(State::Never)) == State::Never);
    CHECK(stateFromText(stateToText(State::Absent)) == State::Absent);
    CHECK(stateFromText("") == State::Absent);
    CHECK(stateFromText("garbage {{{") == State::Absent);
    CHECK(stateFromText("{\"state\":") == State::Absent);
    CHECK(stateFromText("{\"state\":\"surprise\"}") == State::Absent);
    CHECK(stateFromText("{ \"state\" : \"never\" }") == State::Never);
    // a brand-new profile becomes pending; an updating profile does not; never is never overwritten
    CHECK(stateForNewProfile(State::Absent, true) == State::Pending);
    CHECK(stateForNewProfile(State::Absent, false) == State::Absent);
    CHECK(stateForNewProfile(State::Never, true) == State::Never);
    CHECK(stateForNewProfile(State::Never, false) == State::Never);
    CHECK(stateForNewProfile(State::Pending, false) == State::Pending);
}

void testOffer() {
    OfferInputs in;
    in.state = State::Pending;
    in.updateSettled = true;
    CHECK(shouldOffer(in));
    { auto b = in; b.state = State::Absent; CHECK(!shouldOffer(b)); }      // an updated profile is never offered
    { auto b = in; b.state = State::Never; CHECK(!shouldOffer(b)); }       // never wins
    { auto b = in; b.switchedOff = true; CHECK(!shouldOffer(b)); }
    { auto b = in; b.updateSettled = false; CHECK(!shouldOffer(b)); }       // waits for the update answer
    { auto b = in; b.modalBusy = true; CHECK(!shouldOffer(b)); }           // never over another sheet, the wizard included
    { auto b = in; b.bounded = true; CHECK(!shouldOffer(b)); }             // never in a bounded run ...
    { auto b = in; b.bounded = true; b.seamForce = true; CHECK(shouldOffer(b)); }   // ... unless the seam says so
    { auto b = in; b.offeredThisSession = true; CHECK(!shouldOffer(b)); }  // once a session
    { auto b = in; b.active = true; CHECK(!shouldOffer(b)); }
    // the menu entry: by hand whatever the state, not while switched off, not over a running tour
    CHECK(menuEntryAllowed(false, false));
    CHECK(!menuEntryAllowed(true, false));
    CHECK(!menuEntryAllowed(false, true));

    Rig r;                                   // the same through the flow
    r.flow.setState(State::Pending);
    CHECK(!r.offer());                       // the update answer has not settled
    r.flow.setUpdateSettled(true);
    CHECK(r.offer(true) == false);           // another sheet is up
    CHECK(r.offer());
    CHECK(r.flow.view().phase == Phase::Card);
    CHECK(!r.offer());                       // once a session
}

void testRadioSettle() {
    RadioInputs in;
    CHECK(radioVerdict(in) == Verdict::Wait);                       // nothing known yet
    in.scanSent = true; in.setupDone = true; in.busy = true;
    CHECK(radioVerdict(in) == Verdict::Wait);                       // the busy line is still up
    in.busy = false;
    CHECK(radioVerdict(in) == Verdict::None);                       // settled, no device rows
    in.deviceRows = 1;
    CHECK(radioVerdict(in) == Verdict::Found);
    in.deviceRows = 0; in.rtlWrongDriver = true;
    CHECK(radioVerdict(in) == Verdict::NoneWrongDriver);
    in.deviceRows = 2;
    CHECK(radioVerdict(in) == Verdict::Found);                      // a found radio outranks a driver finding
    // the cap: 6 s, then it speaks with what is known
    RadioInputs w;
    w.msInStep = kRadioCapMs - 1;
    CHECK(radioVerdict(w) == Verdict::Wait);
    w.msInStep = kRadioCapMs;
    CHECK(radioVerdict(w) == Verdict::None);
    w.deviceRows = 1;
    CHECK(radioVerdict(w) == Verdict::Found);
    CHECK(kRadioCapMs == 6000);
    CHECK(kUpdateSettleMs == 4000);
}

void testHappyPath() {
    Rig r;
    r.ready();
    CHECK(r.offer());
    CHECK(r.flow.counts().empty());                  // being offered counts nothing
    r.flow.showMeAround();
    CHECK(r.flow.view().phase == Phase::Radio);
    CHECK(r.flow.view().radio == Verdict::Wait);
    r.flow.setRadioVerdict(Verdict::Found);
    CHECK(r.flow.view().radio == Verdict::Found);
    r.flow.next();
    CHECK(r.flow.view().phase == Phase::Stop);
    CHECK(r.flow.view().stop == 1);
    CHECK(!r.flow.view().highlight);                  // until the window reports the target
    r.flow.reportTarget(1, true);
    CHECK(r.flow.view().highlight);
    CHECK(r.flow.view().shown == 1 && r.flow.view().total == 8);
    for (int n = 2; n <= 8; ++n) {
        CHECK(r.flow.view().hasNext);
        CHECK(!r.flow.view().endCard);
        r.flow.next();
        CHECK(r.flow.view().stop == n);
        r.flow.reportTarget(n, true);
        CHECK(r.flow.view().shown == n);
    }
    CHECK(r.flow.view().endCard);
    CHECK(!r.flow.view().hasNext);
    r.flow.next();                                    // there is no Next on the last page
    CHECK(r.flow.view().stop == 8);
    r.flow.remindNextTime();
    CHECK(!r.flow.active());
    CHECK(r.flow.state() == State::Pending);         // remind = stays pending
    CHECK(r.notes.size() == 2);                       // started, finished: nothing else
    CHECK(r.notes[0] == std::make_pair(CountKind::Started, 0));
    CHECK(r.notes[1] == std::make_pair(CountKind::Finished, 0));
    CHECK(r.persisted.empty());                       // the tour wrote no state
}

void testCardEnds() {
    {   // Not now: stays pending, no count
        Rig r; r.ready(); r.offer();
        r.flow.notNow();
        CHECK(!r.flow.active());
        CHECK(r.flow.state() == State::Pending);
        CHECK(r.notes.empty());
        CHECK(r.persisted.empty());
    }
    {   // Esc on the card is Not now
        Rig r; r.ready(); r.offer();
        r.flow.escape();
        CHECK(!r.flow.active());
        CHECK(r.flow.state() == State::Pending);
        CHECK(r.notes.empty());
    }
    {   // a click outside the card is Not now
        Rig r; r.ready(); r.offer();
        r.flow.clickOutside();
        CHECK(!r.flow.active() && r.flow.state() == State::Pending && r.notes.empty());
    }
    {   // Don't show again on the card: never, persisted, no count
        Rig r; r.ready(); r.offer();
        r.flow.dontShowAgain();
        CHECK(!r.flow.active());
        CHECK(r.flow.state() == State::Never);
        CHECK(r.persisted.size() == 1 && r.persisted[0] == State::Never);
        CHECK(r.notes.empty());
        CHECK(!r.offer());                            // and it is not offered again
        CHECK(r.flow.startByHand());                  // the menu still works
    }
}

void testSkips() {
    for (int n = 1; n <= 7; ++n) {   // Skip at stop n counts skip<n>
        Rig r; r.ready(); r.toStop(n);
        r.flow.skip();
        CHECK(!r.flow.active());
        CHECK(r.flow.takeRestoreDue());
        CHECK(r.notes.size() == 2);
        CHECK(r.notes[1] == std::make_pair(CountKind::Skipped, n));
        CHECK(countToken(CountKind::Skipped, n) == "tour.skip" + std::to_string(n));
        CHECK(r.flow.state() == State::Pending);
    }
    {   // Esc and a click outside are Skip
        Rig r; r.ready(); r.toStop(3);
        r.flow.escape();
        CHECK(r.notes.back() == std::make_pair(CountKind::Skipped, 3));
        Rig q; q.ready(); q.toStop(5);
        q.flow.clickOutside();
        CHECK(q.notes.back() == std::make_pair(CountKind::Skipped, 5));
    }
    {   // skip at the radio check is step 0
        Rig r; r.ready(); r.offer(); r.flow.showMeAround();
        r.flow.skip();
        CHECK(r.notes.size() == 2 && r.notes[1] == std::make_pair(CountKind::Skipped, 0));
        CHECK(countToken(CountKind::Skipped, 0) == "tour.skip0");
    }
    {   // on the last page, Esc / Skip / click outside is the end, not a skip
        Rig r; r.ready(); r.toStop(8);
        r.flow.escape();
        CHECK(r.notes.size() == 2 && r.notes[1] == std::make_pair(CountKind::Finished, 0));
        CHECK(r.flow.state() == State::Pending);
    }
    CHECK(countToken(CountKind::Started, 0) == "tour.started");
    CHECK(countToken(CountKind::Finished, 5) == "tour.finished");
    CHECK(countToken(CountKind::Skipped, 99) == "tour.skip8");
}

void testNeverAtEnd() {
    Rig r; r.ready(); r.toStop(8);
    r.flow.dontShowAgain();
    CHECK(!r.flow.active());
    CHECK(r.flow.state() == State::Never);
    CHECK(r.persisted.size() == 1 && r.persisted[0] == State::Never);
    CHECK(r.notes.size() == 2 && r.notes[1] == std::make_pair(CountKind::Finished, 0));
    // the end keys do nothing before the end
    Rig q; q.ready(); q.toStop(4);
    q.flow.dontShowAgain();
    CHECK(q.flow.active() && q.flow.state() == State::Pending && q.persisted.empty());
    q.flow.remindNextTime();
    CHECK(q.flow.active());
}

void testOncePerSession() {
    Rig r; r.ready(); r.toStop(2);
    r.flow.skip();
    CHECK(r.flow.startByHand());                      // retaken by hand
    r.flow.showMeAround();
    r.flow.next();
    r.flow.reportTarget(1, true);
    r.flow.next(); r.flow.reportTarget(2, true);
    r.flow.skip();                                    // the same step again
    r.flow.startByHand();
    r.flow.showMeAround();
    CHECK(r.notes.size() == 2);                       // started once, skip2 once
    int started = 0, skip2 = 0;
    for (auto& n : r.notes) { started += n.first == CountKind::Started; skip2 += n.first == CountKind::Skipped && n.second == 2; }
    CHECK(started == 1 && skip2 == 1);
}

void testSwitch() {
    {   // switched off before the card: nothing offered, no menu
        Rig r; r.ready();
        r.flow.setSwitchedOff(true);
        CHECK(!r.offer());
        CHECK(!r.flow.startByHand());
        CHECK(r.flow.switchedOff());
        r.flow.setSwitchedOff(false);                 // and it comes back when lifted
        CHECK(r.offer());
    }
    {   // a running tour closes at once: no count, state untouched, restore due
        Rig r; r.ready(); r.toStop(4);
        const size_t before = r.notes.size();
        r.flow.setSwitchedOff(true);
        CHECK(!r.flow.active());
        CHECK(r.notes.size() == before);
        CHECK(r.flow.takeRestoreDue());
        CHECK(r.flow.state() == State::Pending);
        CHECK(r.persisted.empty());
    }
    {   // it can only switch off: the person's never stays never when it is switched back on
        Rig r; r.ready(State::Never);
        r.flow.setSwitchedOff(true);
        r.flow.setSwitchedOff(false);
        CHECK(!r.offer());
        CHECK(r.flow.state() == State::Never);
    }
}

void testLeftOut() {
    {   // stop 3 is hidden: Next from 2 passes over it, the counter follows
        Rig r; r.ready(); r.toStop(2);
        r.flow.next();
        CHECK(r.flow.view().stop == 3 && r.flow.targetPending());
        r.flow.reportTarget(3, false);
        CHECK(r.flow.leftOut(3));
        CHECK(r.flow.view().stop == 4);
        CHECK(r.flow.view().total == 7);
        CHECK(r.flow.view().shown == 3);              // 1, 2, 4 -> the third of seven
        r.flow.reportTarget(4, true);
        r.flow.back();                                // Back passes over it too
        CHECK(r.flow.view().stop == 2);
        r.flow.reportTarget(2, true);
        r.flow.next();
        CHECK(r.flow.view().stop == 4);
    }
    {   // the last stop is left out: the flow ends on the closing card with no highlight
        Rig r; r.ready(); r.toStop(7);
        r.flow.next();
        CHECK(r.flow.view().stop == 8);
        r.flow.reportTarget(8, false);
        CHECK(r.flow.view().phase == Phase::End);
        CHECK(r.flow.view().endCard && !r.flow.view().highlight);
        CHECK(r.flow.view().total == 7 && r.flow.view().shown == 7);
        r.flow.back();
        CHECK(r.flow.view().stop == 7);
        r.flow.reportTarget(7, true);
        CHECK(r.flow.view().endCard);                 // stop 7 is now the last page
        r.flow.dontShowAgain();
        CHECK(r.flow.state() == State::Never);
    }
    {   // the first stop is left out: the tour starts at 2; Back from it returns to the radio check
        Rig r; r.ready(); r.offer(); r.flow.showMeAround(); r.flow.next();
        r.flow.reportTarget(1, false);
        CHECK(r.flow.view().stop == 2);
        r.flow.reportTarget(2, true);
        CHECK(r.flow.view().shown == 1 && r.flow.view().total == 7);
        r.flow.back();
        CHECK(r.flow.view().phase == Phase::Radio);
    }
    {   // every stop left out: the flow ends on the closing card and can be left
        Rig r; r.ready(); r.offer(); r.flow.showMeAround(); r.flow.next();
        for (int i = 1; i <= 8; ++i) { if (r.flow.view().phase == Phase::Stop) { r.flow.reportTarget(r.flow.view().stop, false); } }
        CHECK(r.flow.view().phase == Phase::End);
        CHECK(r.flow.view().total == 0);
        r.flow.remindNextTime();
        CHECK(!r.flow.active());
    }
    {   // going back over a left-out stop that is the lowest: lands on the radio check, not on nothing
        Rig r; r.ready(); r.toStop(1);
        r.flow.next();
        r.flow.reportTarget(2, false);
        CHECK(r.flow.view().stop == 3);
        r.flow.reportTarget(3, true);
        r.flow.back();
        CHECK(r.flow.view().stop == 1);
    }
}

void testRestoreDue() {
    // every way of leaving sets the restore flag exactly once
    auto run = [](const char* what, const std::function<void(Rig&)>& leave, int stop) {
        Rig r; r.ready(); r.toStop(stop);
        leave(r);
        CHECK(!r.flow.active());
        const bool first = r.flow.takeRestoreDue();
        const bool second = r.flow.takeRestoreDue();
        if (!first || second) { std::printf("      restore flag wrong after %s\n", what); }
        CHECK(first);
        CHECK(!second);
    };
    run("skip", [](Rig& r) { r.flow.skip(); }, 3);
    run("escape", [](Rig& r) { r.flow.escape(); }, 3);
    run("click outside", [](Rig& r) { r.flow.clickOutside(); }, 3);
    run("remind", [](Rig& r) { r.flow.remindNextTime(); }, 8);
    run("never", [](Rig& r) { r.flow.dontShowAgain(); }, 8);
    run("switch", [](Rig& r) { r.flow.setSwitchedOff(true); }, 3);
    {
        Rig r; r.ready(); r.offer(); r.flow.showMeAround();
        r.flow.skip();
        CHECK(r.flow.takeRestoreDue());
    }
    // the saved window state is put back: the steps are exactly the differences, in the order the window needs
    Saved saved; saved.bank = 0; saved.view = 0; saved.railFolded = false; saved.openSections = 0x6; saved.panelScroll = 0;
    Saved now = saved;
    CHECK(restoreSteps(saved, now).empty());
    now.bank = 1; now.view = 1; now.railFolded = true; now.openSections = 0x7; now.panelScroll = 120;
    const auto steps = restoreSteps(saved, now);
    CHECK(steps.size() == 5);
    CHECK(steps[0].kind == RestoreStep::Kind::View && steps[0].value == 0);
    CHECK(steps[1].kind == RestoreStep::Kind::Bank && steps[1].value == 0);
    CHECK(steps[2].kind == RestoreStep::Kind::Rail && steps[2].value == 0);
    CHECK(steps[3].kind == RestoreStep::Kind::Sections && steps[3].value == 0x6);
    CHECK(steps[4].kind == RestoreStep::Kind::Scroll && steps[4].value == 0);
    now.bank = 0;
    CHECK(restoreSteps(saved, now).size() == 4);
}

void testStateFile() {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / "foxsdr-tour-test-state";
    std::error_code ec;
    fs::remove_all(dir, ec);
    CHECK(readStateFile(dir.string()) == State::Absent);                 // no file: absent (an updated profile)
    CHECK(readStateFile("") == State::Absent);
    CHECK(!writeStateFile("", State::Pending));                          // nowhere to keep it
    CHECK(writeStateFile(dir.string(), State::Pending));
    CHECK(readStateFile(dir.string()) == State::Pending);
    CHECK(writeStateFile(dir.string(), State::Never));                   // replaces
    CHECK(readStateFile(dir.string()) == State::Never);
    CHECK(!fs::exists(dir / "tour.json.tmp"));
    {   // a damaged file reads as absent, never as an offer
        std::ofstream f(dir / "tour.json", std::ios::binary | std::ios::trunc);
        f << " not json";
    }
    CHECK(readStateFile(dir.string()) == State::Absent);
    // the whole life: a new profile writes pending; Don't show again writes never and the next launch does not offer
    CHECK(writeStateFile(dir.string(), stateForNewProfile(readStateFile(dir.string()), true)));
    CHECK(readStateFile(dir.string()) == State::Pending);
    Rig r;
    r.flow.setState(readStateFile(dir.string()));
    r.flow.setUpdateSettled(true);
    CHECK(r.offer());
    r.flow.dontShowAgain();
    CHECK(r.persisted.size() == 1);
    CHECK(writeStateFile(dir.string(), r.persisted.back()));
    Rig next;                                                            // the next launch
    next.flow.setState(stateForNewProfile(readStateFile(dir.string()), false));
    next.flow.setUpdateSettled(true);
    CHECK(!next.offer());
    fs::remove_all(dir, ec);
}

void testPlacement() {
    const float sizes[][2] = {{1024, 640}, {1440, 900}, {2560, 1440}, {800, 600}};
    // targets in the places the real controls are: top-left, strip, centre, rail, status bar right end, window corners, a very wide strip
    for (const auto& s : sizes) {
        const float W = s[0], H = s[1];
        const Rect targets[] = {
            {10, 40, 200, 30},            // the source key (top left)
            {W - 120, 50, 92, 64},        // START (top right)
            {200, 120, W - 400, H - 300}, // spectrum and waterfall (almost the whole centre)
            {20, 300, 56, 48},            // a rail key
            {W - 260, H - 28, 250, 24},   // status bar right end
            {0, 0, W, 40},                // a whole bar across the top
            {0, H - 30, W, 30},           // the status bar across the bottom
            {W / 2 - 4, H / 2 - 4, 8, 8}, // the smallest usable
            {0, 0, W, H},                 // the whole window (a target that leaves no room)
        };
        for (const Rect& t : targets) {
            for (float cw : {340.f, 420.f}) {
                for (float ch : {120.f, 220.f}) {
                    const Rect c = placeCaption(t, cw, ch, W, H);
                    if (!inside(c, W, H)) { std::printf("      caption outside: win %gx%g target %g,%g %gx%g card %gx%g -> %g,%g %gx%g\n", W, H, t.x, t.y, t.w, t.h, cw, ch, c.x, c.y, c.w, c.h); }
                    CHECK(inside(c, W, H));
                    CHECK(c.w <= cw + 0.01f && c.h <= ch + 0.01f);
                }
            }
        }
        // where there is room the card does not cover its target
        const Rect small{W / 2 - 50, H / 2 - 20, 100, 40};
        CHECK(!overlaps(placeCaption(small, 340, 120, W, H), small));
        const Rect top{20, 40, 200, 30};
        const Rect below = placeCaption(top, 340, 120, W, H);
        CHECK(below.y >= top.bottom());                                   // below when there is room
        const Rect bottomBar{W / 2 - 50, H - 30, 100, 24};
        CHECK(placeCaption(bottomBar, 340, 120, W, H).bottom() <= bottomBar.y);   // above when below has none
        CHECK(!overlaps(placeCaption(bottomBar, 340, 120, W, H), bottomBar));
    }
    // a card larger than the window is cut to it
    const Rect big = placeCaption({10, 10, 50, 20}, 5000, 5000, 640, 480);
    CHECK(inside(big, 640, 480));
    // usable targets
    CHECK(rectUsable({10, 10, 8, 8}, 640, 480));
    CHECK(!rectUsable({10, 10, 7, 30}, 640, 480));
    CHECK(!rectUsable({10, 10, 30, 7}, 640, 480));
    CHECK(!rectUsable({-20, 10, 30, 30}, 640, 480));
    CHECK(!rectUsable({620, 10, 30, 30}, 640, 480));
    CHECK(!rectUsable({10, 470, 30, 30}, 640, 480));
    CHECK(rectUsable({0, 0, 640, 480}, 640, 480));
}

void testGuardedStart() {
    int ran = 0;
    CHECK(guardedStart([&] { ++ran; return true; }));
    CHECK(ran == 1);
    CHECK(!guardedStart([&] { ++ran; return false; }));
    CHECK(!guardedStart([&]() -> bool { throw std::runtime_error("the window could not lay the card out"); }));
    CHECK(!guardedStart([&]() -> bool { throw 7; }));
    CHECK(!guardedStart({}));
    CHECK(ran == 2);
}

void testHandStart() {
    Rig r;                                            // no state, never offered ...
    r.flow.setUpdateSettled(true);
    CHECK(!r.offer());
    CHECK(r.flow.startByHand());                      // ... but the menu starts it at the card
    CHECK(r.flow.view().phase == Phase::Card);
    CHECK(!r.flow.startByHand());                     // not over a running tour
    r.flow.notNow();
    CHECK(r.flow.state() == State::Absent);           // not-now by hand changes nothing
    CHECK(cardDecoderCount() == kCardDecoderCount);
    CHECK(kMaxRadios == 8 && kStops == 8);
}

}  // namespace

int main() {
    testState();
    testOffer();
    testRadioSettle();
    testHappyPath();
    testCardEnds();
    testSkips();
    testNeverAtEnd();
    testOncePerSession();
    testSwitch();
    testLeftOut();
    testRestoreDue();
    testStateFile();
    testPlacement();
    testGuardedStart();
    testHandStart();
    return testSummary("test_slint_host_tour");
}
