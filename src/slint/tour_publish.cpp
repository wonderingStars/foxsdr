// tour_publish.cpp - see tour_publish.hpp.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "tour_publish.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace foxsdr::slinttour {

namespace {

using Clock = std::chrono::steady_clock;

bool envOn(const char* name) {
    const char* e = std::getenv(name);
    return e != nullptr && e[0] != '\0' && e[0] != '0';
}
std::string envText(const char* name) {
    const char* e = std::getenv(name);
    return e != nullptr ? std::string(e) : std::string();
}

constexpr long kStopSettleMs = 300;          // after a stop's control was made visible: a folding rail animates for 160 ms; the rectangle is read after this
constexpr float kCardW = 380.f;
constexpr float kCardGuessH = 170.f;

Rect intersect(const Rect& a, const Rect& b) {
    const float x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const float x1 = std::min(a.right(), b.right()), y1 = std::min(a.bottom(), b.bottom());
    if (x1 <= x0 || y1 <= y0) { return {}; }
    return {x0, y0, x1 - x0, y1 - y0};
}

std::string rectText(const Rect& r) {
    char b[96];
    std::snprintf(b, sizeof b, "%.0f,%.0f,%.0f,%.0f", static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.w), static_cast<double>(r.h));
    return b;
}

TourRect toSlint(const Rect& r) { return TourRect{r.x, r.y, r.w, r.h}; }
Rect fromSlint(const TourRect& r) { return Rect{r.x, r.y, r.w, r.h}; }

}  // namespace

struct TourPublisher::Impl {
    Env env;
    Flow flow;
    long tickNo = 0;
    bool haveStart = false;
    Clock::time_point windowUp;
    Clock::time_point radioStep;
    Clock::time_point stopEntered;
    long settleMs = 4000;
    bool broken = false;
    bool seamOff = false;
    bool saveInBounded = false;
    std::string radioSeam;
    Saved saved;
    bool haveSaved = false;
    int enteredStop = 0;
    Rect lastTarget{};
    Rect lastCard{};
    int restores = 0;

    explicit Impl(Env e)
        : env(std::move(e)),
          flow(Flow::Hooks{[this](CountKind k, int s) { if (env.note) { env.note(k, s); } },
                           [this](State s) { persist(s); }}) {
        if (const std::string ms = envText("FOXSDR_SLINT_TOUR_SETTLE_MS"); !ms.empty()) { settleMs = std::max(0L, std::atol(ms.c_str())); }
        saveInBounded = envOn("FOXSDR_SLINT_TOUR_SAVE");
        radioSeam = env.bounded ? envText("FOXSDR_SLINT_TOUR_RADIO") : std::string();
        State existing = readStateFile(env.settingsDir);
        const bool brandNew = env.brandNewProfile || (env.bounded && std::getenv("FOXSDR_SLINT_FIRSTRUN") != nullptr);
        State s = stateForNewProfile(existing, brandNew);
        if (env.bounded) {   // a bounded run never reads or writes the person's file unless it is told to; the seam sets the state
            const std::string seam = envText("FOXSDR_SLINT_TOUR_STATE");
            s = seam == "pending" ? State::Pending : seam == "never" ? State::Never : seam == "absent" ? State::Absent : (saveInBounded ? s : stateForNewProfile(State::Absent, brandNew));
        }
        flow.setState(s);
        if (s != existing) { persist(s); }
        if (envOn("FOXSDR_SLINT_TOUR_OFF")) { seamOff = true; flow.setSwitchedOff(true); }
    }

    void persist(State s) {
        if (env.bounded && !saveInBounded) { return; }
        writeStateFile(env.settingsDir, s);
    }
    long nowMsSince(Clock::time_point t) const { return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t).count()); }

    // ---- what the window is shown
    void publish() {
        auto& g = env.ui->global<Tour>();
        const View v = flow.view();
        g.set_open(v.phase != Phase::Idle);
        g.set_phase(v.phase == Phase::Card ? 1 : v.phase == Phase::Radio ? 2 : v.phase == Phase::Stop ? 3 : v.phase == Phase::End ? 4 : 0);
        g.set_step(v.stop);
        g.set_shown(v.shown);
        g.set_total(v.total);
        g.set_has_back(v.hasBack);
        g.set_has_next(v.hasNext);
        g.set_end_card(v.endCard);
        g.set_highlight(v.highlight);
        g.set_radio(v.radio == Verdict::Found ? 1 : v.radio == Verdict::None ? 2 : v.radio == Verdict::NoneWrongDriver ? 3 : 0);
        g.set_decoders(cardDecoderCount());
        if (v.phase != Phase::Stop) {
            g.set_stop(0);
            g.set_target(toSlint({}));
            g.set_card(toSlint({}));
        }
    }

    // ---- the window put back (F7)
    void restoreWindow() {
        if (haveSaved && env.capture && env.restore) {
            for (const RestoreStep& s : restoreSteps(saved, env.capture())) { env.restore(s); }
            ++restores;
        }
        haveSaved = false;
        enteredStop = 0;
        env.ui->global<Tour>().set_stop(0);
        auto& kf = env.ui->global<KeyFocus>();
        kf.set_released(kf.get_released() + 1);          // the keyboard goes back to the window's shortcut scope
    }
    void afterChange() {
        if (flow.takeRestoreDue()) { restoreWindow(); }
        publish();
    }
    void fail(const char* where) {
        std::fprintf(stderr, "foxsdr-slint: the first-launch tour failed (%s): it is switched off for this run\n", where);
        broken = true;
        flow.setSwitchedOff(true);
        if (flow.takeRestoreDue()) { try { restoreWindow(); } catch (...) {} }
        try { publish(); } catch (...) {}
    }

    // ---- the keys
    void act(const std::string& id) {
        if (broken) { return; }
        try {
            const View v = flow.view();
            if (id == "show") {
                flow.showMeAround();
                radioStep = Clock::now();
            } else if (id == "not-now") { flow.notNow(); }
            else if (id == "never") { flow.dontShowAgain(); }
            else if (id == "next") { toNext(); }
            else if (id == "enter") {
                if (v.phase == Phase::Card) { flow.showMeAround(); radioStep = Clock::now(); }
                else if (v.phase == Phase::Radio || (v.phase == Phase::Stop && v.hasNext)) { toNext(); }
            }
            else if (id == "back") { flow.back(); if (flow.view().phase == Phase::Radio) { radioStep = Clock::now(); } }
            else if (id == "skip" || id == "escape") { flow.escape(); }
            else if (id == "remind") { flow.remindNextTime(); }
            else if (id == "radio-setup") { flow.skip(); afterChange(); if (env.openRadioSetup) { env.openRadioSetup(); } return; }   // ends the tour (skipped at step 0), then the page opens by its normal route
            else if (id == "generator") {
                if (v.phase == Phase::Radio) { if (env.selectGenerator) { env.selectGenerator(); } toNext(); }   // the only thing the tour ever changes, and only on this key
            }
            afterChange();
        } catch (...) { fail("key"); }
    }
    void toNext() {
        const bool fromRadio = flow.view().phase == Phase::Radio;
        if (fromRadio && !haveSaved && env.capture) { saved = env.capture(); haveSaved = true; flow.markNavigated(); }   // taken before the first stop moves anything
        flow.next();
    }

    // ---- every tick
    RadioFacts facts() const {
        RadioFacts f;
        if (!radioSeam.empty()) {                       // the bounded run's stand-in inventory
            f.scanSent = true; f.setupDone = true;
            f.deviceRows = radioSeam == "found" ? 1 : 0;
            f.rtlWrongDriver = radioSeam == "driver";
            return f;
        }
        if (env.radioFacts) { f = env.radioFacts(); }
        return f;
    }

    void tick(long n) {
        tickNo = n;
        if (broken || env.ui == nullptr) { return; }
        try {
            if (!haveStart) { haveStart = true; windowUp = Clock::now(); }
            flow.setUpdateSettled(nowMsSince(windowUp) >= settleMs);
            if (seamOff && !flow.switchedOff()) { flow.setSwitchedOff(true); }
            const View v0 = flow.view();
            if (v0.phase == Phase::Idle) {
                // never in the first moments (the first-run wizard opens at tick 6 and is a sheet: modal-busy keeps the card behind it)
                if (tickNo > 10) {
                    const bool busy = env.ui->get_modal_busy();
                    const bool seam = envOn("FOXSDR_SLINT_TOUR");
                    if (guardedStart([&] { return flow.offer(busy, env.bounded, seam); })) { publish(); }
                }
                if (flow.takeRestoreDue()) { restoreWindow(); publish(); }   // switched off while it was up
                return;
            }
            if (flow.takeRestoreDue()) { restoreWindow(); publish(); return; }
            auto& g = env.ui->global<Tour>();
            const float W = env.ui->get_win_w(), H = env.ui->get_win_h();
            if (v0.phase == Phase::Radio) {
                RadioInputs in;
                const RadioFacts f = facts();
                in.msInStep = nowMsSince(radioStep);
                in.scanSent = f.scanSent; in.busy = f.busy; in.setupDone = f.setupDone; in.deviceRows = f.deviceRows; in.rtlWrongDriver = f.rtlWrongDriver;
                flow.setRadioVerdict(radioVerdict(in));
                enteredStop = 0;
            } else if (v0.phase == Phase::Stop) {
                const int stop = v0.stop;
                if (stop != enteredStop) {          // just arrived at this stop: make its control visible, then wait for the layout
                    enteredStop = stop;
                    stopEntered = Clock::now();
                    g.set_stop(stop);
                    g.set_raw(toSlint({}));
                    const bool ok = env.prepare ? env.prepare(stop) : true;
                    if (!ok) { flow.reportTarget(stop, false); afterChange(); return; }
                } else if (flow.targetPending() && nowMsSince(stopEntered) >= kStopSettleMs) {
                    const Rect vis = visibleTarget(stop, W, H);
                    flow.reportTarget(stop, rectUsable(vis, W, H));
                }
                const View v = flow.view();
                if (v.phase == Phase::Stop && v.stop == stop) {
                    if (v.highlight) {
                        const Rect vis = visibleTarget(stop, W, H);
                        const float ch = g.get_card_h() > 1.f ? g.get_card_h() : kCardGuessH;
                        const Rect card = placeCaption(vis, std::min(kCardW, W - 24.f), ch, W, H);
                        g.set_target(toSlint(vis));
                        g.set_card(toSlint(card));
                        lastTarget = vis; lastCard = card;
                    } else {
                        g.set_card(toSlint({}));   // not shown until the target is known
                    }
                }
            }
            publish();
        } catch (...) { fail("tick"); }
    }

    Rect visibleTarget(int stop, float W, float H) {
        const Rect raw = fromSlint(env.ui->global<Tour>().get_raw());
        Rect clip{0.f, 0.f, W, H};
        if (stop == 1) { clip = intersect(clip, fromSlint(env.ui->get_tour_panel())); }   // a row of the sections panel shows only what the panel shows
        return intersect(raw, clip);
    }

    bool startByHand() {
        if (broken || env.ui == nullptr) { return false; }
        try {
            const bool ok = flow.startByHand();
            if (ok) { radioStep = Clock::now(); publish(); }
            return ok;
        } catch (...) { fail("start"); return false; }
    }
};

TourPublisher::TourPublisher(Env env) : p_(std::make_unique<Impl>(std::move(env))) {}
TourPublisher::~TourPublisher() = default;

void TourPublisher::wire() {
    Impl* I = p_.get();
    if (I->env.ui == nullptr) { return; }
    I->env.ui->global<Tour>().on_act([I](slint::SharedString id, slint::SharedString) { I->act(std::string(id)); });
    I->publish();
}
void TourPublisher::tick(long n) { p_->tick(n); }
bool TourPublisher::startByHand() { return p_->startByHand(); }
bool TourPublisher::entryAllowed() const { return !p_->broken && menuEntryAllowed(p_->flow.switchedOff(), p_->flow.active()); }
void TourPublisher::escape() { p_->act("escape"); }
bool TourPublisher::active() const { return p_->flow.active(); }
void TourPublisher::setSwitchedOff(bool off) { p_->flow.setSwitchedOff(off); if (p_->env.ui != nullptr) { p_->afterChange(); } }
void TourPublisher::setUpdateSettled(bool s) { p_->flow.setUpdateSettled(s); }

std::string TourPublisher::readState(const std::string& what, std::string& out) const {
    const Impl& I = *p_;
    const View v = I.flow.view();
    if (what == "state") { out = stateName(I.flow.state()); return {}; }
    if (what == "phase") { out = std::to_string(v.phase == Phase::Card ? 1 : v.phase == Phase::Radio ? 2 : v.phase == Phase::Stop ? 3 : v.phase == Phase::End ? 4 : 0); return {}; }
    if (what == "open") { out = I.flow.active() ? "1" : "0"; return {}; }
    if (what == "step") { out = std::to_string(v.stop); return {}; }
    if (what == "shown") { out = std::to_string(v.shown); return {}; }
    if (what == "total") { out = std::to_string(v.total); return {}; }
    if (what == "radio") { out = std::to_string(v.radio == Verdict::Found ? 1 : v.radio == Verdict::None ? 2 : v.radio == Verdict::NoneWrongDriver ? 3 : 0); return {}; }
    if (what == "off") { out = I.flow.switchedOff() ? "1" : "0"; return {}; }
    if (what == "settled") { out = I.flow.updateSettled() ? "1" : "0"; return {}; }
    if (what == "offered") { out = I.flow.offeredThisSession() ? "1" : "0"; return {}; }
    if (what == "entry") { out = const_cast<TourPublisher*>(this)->entryAllowed() ? "1" : "0"; return {}; }
    if (what == "restores") { out = std::to_string(I.restores); return {}; }
    if (what == "decoders") { out = std::to_string(cardDecoderCount()); return {}; }
    if (what == "highlight") { out = v.highlight ? "1" : "0"; return {}; }
    if (what == "target") { out = rectText(I.lastTarget); return {}; }
    if (what == "card") { out = rectText(I.lastCard); return {}; }
    if (what == "raw") { out = rectText(fromSlint(I.env.ui->global<Tour>().get_raw())); return {}; }
    if (what == "cardinside") {
        const float W = I.env.ui->get_win_w(), H = I.env.ui->get_win_h();
        const Rect c = fromSlint(I.env.ui->global<Tour>().get_card());
        out = (c.w > 0 && c.x >= 0 && c.y >= 0 && c.right() <= W + 0.5f && c.bottom() <= H + 0.5f) ? "1" : "0";
        return {};
    }
    if (what == "left") {
        std::string s;
        for (int n = 1; n <= kStops; ++n) { if (I.flow.leftOut(n)) { s += std::to_string(n); } }
        out = s.empty() ? "-" : s;
        return {};
    }
    if (what == "counts") {
        std::string s;
        for (const auto& c : I.flow.counts()) { s += (s.empty() ? "" : " ") + countToken(c.first, c.second); }
        out = s.empty() ? "-" : s;
        return {};
    }
    if (what.rfind("count.", 0) == 0) {
        const std::string tok = "tour." + what.substr(6);
        int n = 0;
        for (const auto& c : I.flow.counts()) { n += countToken(c.first, c.second) == tok ? 1 : 0; }
        out = std::to_string(n);
        return {};
    }
    return "no such tour state: " + what;
}

}  // namespace foxsdr::slinttour
