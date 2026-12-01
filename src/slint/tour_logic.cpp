// tour_logic.cpp - see tour_logic.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "tour_logic.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>

namespace foxsdr::slinttour {

// ---------------------------------------------------------------------------------------------------- state
const char* stateName(State s) {
    switch (s) {
        case State::Pending: return "pending";
        case State::Never: return "never";
        default: return "absent";
    }
}
std::string stateToText(State s) { return std::string("{\"state\":\"") + stateName(s) + "\"}\n"; }
State stateFromText(const std::string& text) {
    const auto at = text.find("\"state\"");
    if (at == std::string::npos) { return State::Absent; }
    const auto colon = text.find(':', at);
    if (colon == std::string::npos) { return State::Absent; }
    const auto q1 = text.find('"', colon);
    if (q1 == std::string::npos) { return State::Absent; }
    const auto q2 = text.find('"', q1 + 1);
    if (q2 == std::string::npos) { return State::Absent; }
    const std::string word = text.substr(q1 + 1, q2 - q1 - 1);
    if (word == "pending") { return State::Pending; }
    if (word == "never") { return State::Never; }
    return State::Absent;
}
State readStateFile(const std::string& settingsDir) {
    if (settingsDir.empty()) { return State::Absent; }
    std::ifstream f(std::filesystem::path(settingsDir) / "tour.json", std::ios::binary);
    if (!f) { return State::Absent; }
    return stateFromText(std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
}
bool writeStateFile(const std::string& settingsDir, State s) {
    if (settingsDir.empty()) { return false; }
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(settingsDir, ec);
    const fs::path path = fs::path(settingsDir) / "tour.json";
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) { return false; }
        out << stateToText(s);
        if (!out.good()) { return false; }
    }
    fs::rename(tmp, path, ec);   // replaces an existing file on Windows and POSIX alike (std::filesystem::rename)
    if (ec) { std::error_code ignore; fs::remove(tmp, ignore); return false; }
    return true;
}
State stateForNewProfile(State existing, bool brandNewProfile) {
    if (existing == State::Never) { return State::Never; }
    if (existing == State::Pending) { return State::Pending; }
    return brandNewProfile ? State::Pending : State::Absent;
}

// ---------------------------------------------------------------------------------------------------- offer
bool shouldOffer(const OfferInputs& in) {
    if (in.active || in.offeredThisSession) { return false; }
    if (in.state != State::Pending) { return false; }
    if (!in.siteOn || !in.answeredInTime || in.modalBusy) { return false; }
    if (in.bounded && !in.seamForce) { return false; }
    return true;
}
bool menuEntryAllowed(bool siteOn, bool active) { return siteOn && !active; }

// ---------------------------------------------------------------------------------------------------- radio check
Verdict radioVerdict(const RadioInputs& in) {
    const bool capped = in.msInStep >= kRadioCapMs;
    if (!capped && (!in.scanSent || in.busy || !in.setupDone)) { return Verdict::Wait; }
    if (in.deviceRows > 0) { return Verdict::Found; }
    if (in.rtlWrongDriver) { return Verdict::NoneWrongDriver; }
    return Verdict::None;
}

std::string countToken(CountKind k, int step) {
    switch (k) {
        case CountKind::Started: return "tour.started";
        case CountKind::Finished: return "tour.finished";
        default: break;
    }
    return "tour.skip" + std::to_string(std::clamp(step, 0, kStops));
}

// ---------------------------------------------------------------------------------------------------- placement
bool rectUsable(const Rect& r, float winW, float winH) {
    constexpr float eps = 0.5f;
    return r.w >= 8.f && r.h >= 8.f && r.x >= -eps && r.y >= -eps && r.right() <= winW + eps && r.bottom() <= winH + eps;
}

Rect placeCaption(const Rect& t, float cw, float ch, float ww, float wh, float margin, float gap) {
    // A card larger than the room is made to fit the room: the result is never outside the window.
    cw = std::min(cw, std::max(0.f, ww - 2 * margin));
    ch = std::min(ch, std::max(0.f, wh - 2 * margin));
    const auto clampX = [&](float x) { return std::clamp(x, margin, std::max(margin, ww - margin - cw)); };
    const auto clampY = [&](float y) { return std::clamp(y, margin, std::max(margin, wh - margin - ch)); };
    if (t.bottom() + gap + ch <= wh - margin) { return {clampX(t.x + t.w / 2 - cw / 2), t.bottom() + gap, cw, ch}; }     // below
    if (t.y - gap - ch >= margin) { return {clampX(t.x + t.w / 2 - cw / 2), t.y - gap - ch, cw, ch}; }                    // above
    if (t.right() + gap + cw <= ww - margin) { return {t.right() + gap, clampY(t.y + t.h / 2 - ch / 2), cw, ch}; }       // right
    if (t.x - gap - cw >= margin) { return {t.x - gap - cw, clampY(t.y + t.h / 2 - ch / 2), cw, ch}; }                    // left
    return {clampX((ww - cw) / 2), clampY((wh - ch) / 2), cw, ch};                                                        // the middle
}

// ---------------------------------------------------------------------------------------------------- restore
std::vector<RestoreStep> restoreSteps(const Saved& saved, const Saved& now) {
    std::vector<RestoreStep> v;
    if (now.view != saved.view) { v.push_back({RestoreStep::Kind::View, saved.view}); }
    if (now.bank != saved.bank) { v.push_back({RestoreStep::Kind::Bank, saved.bank}); }
    if (now.railFolded != saved.railFolded) { v.push_back({RestoreStep::Kind::Rail, saved.railFolded ? 1 : 0}); }
    if (now.openSections != saved.openSections) { v.push_back({RestoreStep::Kind::Sections, static_cast<int>(saved.openSections)}); }
    if (now.panelScroll != saved.panelScroll) { v.push_back({RestoreStep::Kind::Scroll, static_cast<int>(saved.panelScroll)}); }
    return v;
}

// ---------------------------------------------------------------------------------------------------- the flow
Flow::Flow(Hooks h) : hooks_(std::move(h)) {}

void Flow::note(CountKind k, int step) {
    // Each once a session - and once in each counting period: what was handed on in an earlier period (while Usage reporting was off, say, when it was dropped) is no reason to hold back the same thing now.
    const std::uint64_t period = hooks_.period ? hooks_.period() : 0;
    if (period != countedPeriod_) {
        countedPeriod_ = period;
        periodStart_ = counts_.size();
    }
    for (std::size_t i = periodStart_; i < counts_.size(); ++i) {
        if (counts_[i].first == k && (k != CountKind::Skipped || counts_[i].second == step)) { return; }
    }
    counts_.emplace_back(k, step);
    if (hooks_.note) { hooks_.note(k, step); }
}

void Flow::leave() {
    phase_ = Phase::Idle;
    stop_ = 0;
    restoreDue_ = true;
}

void Flow::setSiteOn(bool on, long msSinceWindowUp) {
    siteOn_ = on;
    if (on && firstOnMs_ < 0) { firstOnMs_ = std::max(0L, msSinceWindowUp); }
    if (!on && phase_ != Phase::Idle) {
        lastExit_ = -1;
        leave();                 // closes at once: no count, state untouched
    }
}

OfferInputs Flow::offerInputs(bool modalBusy, bool bounded, bool seamForce) const {
    OfferInputs in;
    in.state = state_;
    in.siteOn = siteOn_;
    in.answeredInTime = answeredInTime();
    in.modalBusy = modalBusy;
    in.bounded = bounded;
    in.seamForce = seamForce;
    in.offeredThisSession = offered_;
    in.active = phase_ != Phase::Idle;
    return in;
}

bool Flow::offer(bool modalBusy, bool bounded, bool seamForce) {
    if (!shouldOffer(offerInputs(modalBusy, bounded, seamForce))) { return false; }
    phase_ = Phase::Card;
    offered_ = true;
    navigated_ = false;
    out_.fill(false);
    known_.fill(false);
    return true;
}

bool Flow::startByHand() {
    if (!menuEntryAllowed(siteOn_, phase_ != Phase::Idle)) { return false; }
    phase_ = Phase::Card;
    offered_ = true;
    navigated_ = false;
    out_.fill(false);
    known_.fill(false);
    return true;
}

void Flow::showMeAround() {
    if (phase_ != Phase::Card) { return; }
    note(CountKind::Started, 0);
    phase_ = Phase::Radio;
    radio_ = Verdict::Wait;
}

void Flow::notNow() {
    if (phase_ != Phase::Card) { return; }
    lastExit_ = -1;
    leave();                     // stays pending; not counted: the tour was not taken
}

void Flow::dontShowAgain() {
    if (phase_ == Phase::Card) {
        state_ = State::Never;
        if (hooks_.persist) { hooks_.persist(state_); }
        lastExit_ = -1;
        leave();
        return;
    }
    if (phase_ != Phase::Idle && view().endCard) {
        state_ = State::Never;
        if (hooks_.persist) { hooks_.persist(state_); }
        note(CountKind::Finished, 0);
        lastExit_ = kStops + 1;
        leave();
    }
}

void Flow::remindNextTime() {
    if (phase_ == Phase::Idle || !view().endCard) { return; }
    note(CountKind::Finished, 0);
    lastExit_ = kStops + 1;
    leave();
}

void Flow::setRadioVerdict(Verdict v) {
    if (phase_ == Phase::Radio) { radio_ = v; }
}

int Flow::nextOpen(int from, int dir) const {
    for (int n = from + dir; n >= 1 && n <= kStops; n += dir) {
        if (!out_[static_cast<std::size_t>(n - 1)]) { return n; }
    }
    return 0;
}

bool Flow::leftOut(int stop) const { return stop >= 1 && stop <= kStops && out_[static_cast<std::size_t>(stop - 1)]; }

void Flow::goStop(int n, int dir) {
    phase_ = Phase::Stop;
    stop_ = n;
    dir_ = dir;
    known_[static_cast<std::size_t>(n - 1)] = false;       // the window prepares it and reports again, every visit
}

void Flow::next() {
    switch (phase_) {
        case Phase::Radio: {
            const int n = nextOpen(0, +1);
            if (n != 0) { goStop(n, +1); } else { phase_ = Phase::End; }
            return;
        }
        case Phase::Stop: {
            const int n = nextOpen(stop_, +1);
            if (n != 0) { goStop(n, +1); }        // the last page has no Next: nothing happens
            return;
        }
        default: return;
    }
}

void Flow::back() {
    switch (phase_) {
        case Phase::Stop: {
            const int n = nextOpen(stop_, -1);
            if (n != 0) { goStop(n, -1); } else { phase_ = Phase::Radio; stop_ = 0; }
            return;
        }
        case Phase::End: {
            const int n = nextOpen(kStops + 1, -1);
            if (n != 0) { goStop(n, -1); } else { phase_ = Phase::Radio; }
            return;
        }
        default: return;
    }
}

void Flow::skip() {
    switch (phase_) {
        case Phase::Idle: return;
        case Phase::Card: notNow(); return;
        case Phase::Radio:
            note(CountKind::Skipped, 0);
            lastExit_ = 0;
            leave();
            return;
        case Phase::Stop:
            if (view().endCard) { remindNextTime(); return; }          // the last page: leaving it is the end, not a skip
            note(CountKind::Skipped, stop_);
            lastExit_ = stop_;
            leave();
            return;
        case Phase::End: remindNextTime(); return;
    }
}

void Flow::escape() { skip(); }

void Flow::reportTarget(int stop, bool usable) {
    if (phase_ != Phase::Stop || stop != stop_) { return; }
    known_[static_cast<std::size_t>(stop - 1)] = true;
    if (usable) { return; }
    out_[static_cast<std::size_t>(stop - 1)] = true;
    const int n = nextOpen(stop, dir_);
    if (n != 0) { goStop(n, dir_); return; }
    if (dir_ > 0) { phase_ = Phase::End; stop_ = 0; return; }       // nothing further the way we were going
    const int m = nextOpen(stop, +1);
    if (m != 0) { goStop(m, +1); } else { phase_ = Phase::End; stop_ = 0; }
}

View Flow::view() const {
    View v;
    v.phase = phase_;
    int outs = 0;
    for (bool o : out_) { outs += o ? 1 : 0; }
    v.total = kStops - outs;
    switch (phase_) {
        case Phase::Radio: v.radio = radio_; break;
        case Phase::Stop: {
            v.stop = stop_;
            int shown = 0;
            for (int n = 1; n <= stop_; ++n) { shown += out_[static_cast<std::size_t>(n - 1)] ? 0 : 1; }
            v.shown = shown;
            v.hasBack = true;
            v.hasNext = nextOpen(stop_, +1) != 0;
            v.endCard = !v.hasNext;
            v.highlight = known_[static_cast<std::size_t>(stop_ - 1)];
            break;
        }
        case Phase::End:
            v.shown = v.total;
            v.hasBack = true;
            v.endCard = true;
            break;
        default: break;
    }
    return v;
}

bool Flow::takeRestoreDue() {
    const bool d = restoreDue_;
    restoreDue_ = false;
    return d;
}

int cardDecoderCount() { return kCardDecoderCount; }

bool guardedStart(const std::function<bool()>& start) {
    try {
        return start ? start() : false;
    } catch (...) {
        return false;
    }
}

}  // namespace foxsdr::slinttour
