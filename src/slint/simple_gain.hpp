// FoxSDR Slint front end - THE SIMPLE VIEW'S GAIN (0.99.122, job SG1; the owner: "on the simple view they is no gain ... add gain to all the ones that will need it").
// A minus, bars, plus and Auto row on every Simple page that receives from the chosen radio; the Aircraft page starts at the radio's highest gain.
//
// WHAT IT PROMISES
//  * A page's gain is that page's: remembered on this PC, and handed back when the page (or Simple) is left, so that FM is never left at the gain aircraft want.
//  * Nothing a person set elsewhere is overwritten: a gain somebody else set while Simple held one stays, and nothing is handed back over it.
//  * The write is the engine's own "no readback" gain write, which the engine does not save as the radio's gain: the person's saved gain is never touched, so even a crash
//    on the Aircraft page leaves the next start on their own gain. (An Airspy and the automatic-gain switch ARE saved by the engine, so what was there before is also
//    remembered here and put back at the next start.)
// Pure: the publisher says which page is up, main.cpp reads the radio and sends what this asks for.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "core/gain_step.hpp"

namespace foxsdr::simplegain {

// The radio's gain stage Simple drives, as it is now.
struct Dev {
    int radio = 1;              // the radio's number, 1 the first
    std::string stage;          // as the radio lists it
    double lo = 0.0, hi = 0.0, step = 0.0, db = 0.0;
    bool autoHas = false, autoOn = false;
};
struct Setting {
    bool autoOn = false;
    double db = 0.0;
};
// What a person chose on a page ("radio", or the plugin's run id).
struct Choice {
    std::string page, stage;
    Setting set;
};
// What the radio had before Simple changed it.
struct Held {
    int radio = 1;
    std::string stage;
    Setting was;
};
struct Send {
    bool isAuto = false;        // the automatic-gain switch; else a gain write
    int radio = 1;
    std::string stage;
    bool on = false;            // isAuto
    double db = 0.0;            // else
};
// The page that is up and may have a gain of its own.
struct Page {
    std::string id;             // "" none: give back what was there
    bool aircraft = false;
};

inline constexpr int kMaxBars = 10;
inline constexpr double kSameDb = 0.05;       // two readings of one gain (the engine keeps them as floats)
inline constexpr double kVhfFromHz = 64e6;    // an RX888 takes its VHF path above this (half its sample clock)

// Whether there is anything to turn: a stage with a range.
inline bool adjustable(const Dev& d) { return !d.stage.empty() && std::isfinite(d.lo) && std::isfinite(d.hi) && d.hi > d.lo; }
// An HPSDR's one stage is an attenuator: more of it is less gain.
inline bool inverted(const Dev& d) { return d.stage.find("Attenuator") != std::string::npos; }
// One bar per step of the radio where it has ten or fewer, else ten across its range.
inline int barsOf(const Dev& d) {
    if (!adjustable(d)) { return 0; }
    if (!(d.step > 0.0)) { return kMaxBars; }
    const double steps = std::round((d.hi - d.lo) / d.step);
    return static_cast<int>(std::clamp(steps, 1.0, static_cast<double>(kMaxBars)));
}
// The gain of bar k: 0 the radio's lowest, barsOf() its highest, on the radio's own steps.
inline double levelDb(const Dev& d, int k) {
    const int n = barsOf(d);
    if (n == 0) { return d.db; }
    const double at = static_cast<double>(std::clamp(k, 0, n)) / n;
    const double db = inverted(d) ? d.hi - (d.hi - d.lo) * at : d.lo + (d.hi - d.lo) * at;
    return cascade::core::snapGainDb(db, d.lo, d.hi, d.step);
}
// Where a gain sits, 0 lowest .. 1 highest.
inline double positionOf(const Dev& d, double db) {
    if (!adjustable(d) || !std::isfinite(db)) { return 0.0; }
    const double at = std::clamp((db - d.lo) / (d.hi - d.lo), 0.0, 1.0);
    return inverted(d) ? 1.0 - at : at;
}
inline int litOf(const Dev& d, double db) { return static_cast<int>(std::lround(positionOf(d, db) * barsOf(d))); }
// One press of minus (-1) or plus (+1) from `from`: the next bar's gain, nothing when already at that end. A bar less than a quarter bar away is passed over:
// 29.7 dB is not a press away from 29.8, which the radio would not even move for.
inline std::optional<double> nextDb(const Dev& d, double from, int dir) {
    const int n = barsOf(d);
    if (n == 0) { return std::nullopt; }
    const double here = positionOf(d, from);
    const double slack = 0.25 / n;
    for (int i = 0; i <= n; ++i) {
        const int k = dir > 0 ? i : n - i;
        const double at = positionOf(d, levelDb(d, k));
        if (dir > 0 ? at > here + slack : at < here - slack) { return levelDb(d, k); }
    }
    const double end = levelDb(d, dir > 0 ? n : 0);   // ...but the radio's highest and lowest are always reachable
    if (std::fabs(end - from) >= kSameDb) { return end; }
    return std::nullopt;
}
// The radio's stage list: which one Simple's row drives. The first, as the Standard view's gain dial does; an RX888 above its HF range has a VHF one.
struct Stage {
    std::string name;
    double lo = 0.0, hi = 0.0, step = 0.0, db = 0.0;
};
inline int stageFor(const std::vector<Stage>& stages, double centreHz) {
    if (stages.empty()) { return -1; }
    if (centreHz >= kVhfFromHz && stages.front().name.rfind("HF ", 0) == 0) {
        for (std::size_t i = 0; i < stages.size(); ++i) {
            if (stages[i].name == "VHF RF") { return static_cast<int>(i); }
        }
    }
    return 0;
}

inline bool matches(const Dev& d, const Setting& s) { return s.autoOn ? d.autoOn : (!d.autoOn && std::fabs(d.db - s.db) < kSameDb); }

class Keeper {
public:
    // What an earlier run of the program left owing.
    void load(const std::optional<Held>& held) {
        held_ = held;
        key_.clear();
    }
    // A key of the row was pressed: what is chosen is applied again, even if it is what was last asked for.
    void again() { key_.clear(); }
    const std::optional<Held>& held() const { return held_; }
    // Once a tick. page: nothing = leave things as they are ("More" is looked through). Nothing at all is done while there is no radio to read.
    std::vector<Send> tick(const std::optional<Page>& page, const std::optional<Dev>& dev, const std::vector<Choice>& chosen) {
        if (!dev || !adjustable(*dev)) {
            gap_ = true;
            return {};
        }
        if (gap_) {   // the radio is (back) here and may have been opened again with its own gain: what the page wants is asked afresh
            gap_ = false;
            key_.clear();
            sent_ = Sent::Nothing;
            seen_ = false;
        }
        std::vector<Send> out;
        if (held_ && (held_->radio != dev->radio || held_->stage != dev->stage)) {
            // another radio is chosen: the one left gets its own back (it cannot be read from here). The same radio number with another stage is another device: nothing is sent.
            if (held_->radio != dev->radio) { restore(*held_, out); }
            drop();
        }
        if (page) { aim(*page, *dev, chosen); }
        drive(*dev, out);
        return out;
    }
    // What the row shows: the setting on its way, else the radio's own.
    Setting shown(const Dev& dev) const {
        if (held_ && !seen_ && held_->radio == dev.radio && held_->stage == dev.stage) { return {target_.autoOn, target_.autoOn ? dev.db : target_.db}; }
        return {dev.autoOn, dev.db};
    }
    // The program closes: everything that was there goes back at once (and stays remembered, in case it is not applied).
    std::vector<Send> closing(const std::optional<Dev>& dev) {
        std::vector<Send> out;
        if (!held_ || (dev && dev->radio == held_->radio && dev->stage == held_->stage && matches(*dev, held_->was))) { return out; }
        restore(*held_, out);
        return out;
    }

private:
    static Send gainSend(const Held& h, double db) { return Send{false, h.radio, h.stage, false, db}; }
    static Send autoSend(const Held& h, bool on) { return Send{true, h.radio, h.stage, on, 0.0}; }
    static void restore(const Held& h, std::vector<Send>& out) {
        if (h.was.autoOn) {   // the number first: the engine keeps what stood when Auto went on as the radio's manual gain
            out.push_back(gainSend(h, h.was.db));
            out.push_back(autoSend(h, true));
        } else {
            out.push_back(autoSend(h, false));
            out.push_back(gainSend(h, h.was.db));
        }
    }
    void drop() {
        held_.reset();
        key_.clear();
        sent_ = Sent::Nothing;
        seen_ = false;
        returning_ = false;
    }
    // What the page wants, taken once: when the page, the radio or the choice changes. After that the radio is not fought over.
    void aim(const Page& page, const Dev& dev, const std::vector<Choice>& chosen) {
        std::optional<Setting> want;
        for (const Choice& c : chosen) {
            if (!page.id.empty() && c.page == page.id && c.stage == dev.stage && (!c.set.autoOn || dev.autoHas)) { want = c.set; }
        }
        // AIRCRAFT START AT THE RADIO'S HIGHEST GAIN when the person has not chosen one there: their bursts at 1090 MHz (and 978) are short and weak, the radio's
        // ordinary default loses most of them, and other ADS-B programs default to the highest gain for the same reason.
        if (!want && page.aircraft) { want = Setting{false, levelDb(dev, barsOf(dev))}; }
        const std::string key = page.id + "|" + std::to_string(dev.radio) + "|" + dev.stage + "|" +
                                (want ? (want->autoOn ? std::string("a") : std::to_string(std::llround(want->db * 10.0))) : std::string("-"));
        if (key == key_) { return; }
        key_ = key;
        if (!want) {
            returning_ = false;
            if (!held_) { return; }
            target_ = held_->was;
            returning_ = true;
        } else {
            if (!held_) {
                if (matches(dev, *want)) { return; }   // it is like that already: nothing to give back
                held_ = Held{dev.radio, dev.stage, {dev.autoOn, dev.db}};
            }
            target_ = *want;
            returning_ = false;
        }
        sent_ = Sent::Nothing;
        seen_ = false;
    }
    void drive(const Dev& dev, std::vector<Send>& out) {
        if (!held_) { return; }
        if (seen_) {
            if (!returning_ && !matches(dev, target_)) {   // somebody else has set it since: it is theirs, and nothing is given back over it
                const std::string key = key_;
                drop();
                key_ = key;
            }
            return;
        }
        if (matches(dev, target_)) {
            seen_ = true;
            if (returning_) {
                const std::string key = key_;
                drop();
                key_ = key;
            }
            return;
        }
        // One step at a time, each asked once: Auto off before a number can be written, and a number before Auto goes on.
        if (target_.autoOn) {
            if (sent_ == Sent::AutoOn) { return; }
            if (returning_ && !dev.autoOn && std::fabs(dev.db - target_.db) >= kSameDb) { out.push_back(gainSend(*held_, target_.db)); }
            out.push_back(autoSend(*held_, true));
            sent_ = Sent::AutoOn;
        } else if (dev.autoOn) {
            if (sent_ == Sent::AutoOff) { return; }
            out.push_back(autoSend(*held_, false));
            sent_ = Sent::AutoOff;
        } else {
            if (sent_ == Sent::Gain) { return; }
            out.push_back(gainSend(*held_, target_.db));
            sent_ = Sent::Gain;
        }
    }

    enum class Sent { Nothing, AutoOff, Gain, AutoOn };
    std::optional<Held> held_;
    Setting target_;
    std::string key_;
    Sent sent_ = Sent::Nothing;
    bool seen_ = false;       // the radio has been seen as asked
    bool returning_ = false;  // on the way back to what was there
    bool gap_ = false;        // there was no radio to read
};

// A press of minus / plus (dir -1 / +1) or of Auto (dir 0) on `page`: what is now chosen there; nothing when the press does nothing.
inline std::optional<Choice> pressed(const std::string& page, const Dev& dev, const Setting& now, int dir) {
    if (page.empty() || !adjustable(dev)) { return std::nullopt; }
    if (dir == 0) {
        if (!dev.autoHas) { return std::nullopt; }
        return Choice{page, dev.stage, {!now.autoOn, now.autoOn ? dev.db : now.db}};
    }
    const double from = now.autoOn ? dev.db : now.db;
    const std::optional<double> next = nextDb(dev, from, dir);
    if (!next && !now.autoOn) { return std::nullopt; }
    return Choice{page, dev.stage, {false, next ? *next : from}};
}

}  // namespace foxsdr::simplegain
