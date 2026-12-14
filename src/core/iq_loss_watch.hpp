// iq_loss_watch.hpp - WHICH RUNNING I/Q DECODERS ARE BEING DENIED A PART OF THE STREAM (lane MU1, 0.99.120).
//
// PluginRunner::processIq withholds blocks from the decoders while the DSP thread is behind and COUNTS the frames each one was not handed
// (IqInstance::shedFrames, said in the log every ten seconds as "iq-shed: <name> was not handed N ms of the stream"). The count was only ever
// in the log: a decoder that is denied a fifth of the stream decodes nothing, and the screen said nothing about it (the owner's DAB radio on
// 9 Dec 2026, "dab radio say muted").
//
// THIS IS THE JUDGEMENT, with no clock, no thread and no lock of its own: the engine hands it the runner's counts (the bounded publish read)
// each pass, with the time, and asks who has lost more than kLossFraction of the last kWindowS seconds of the stream. A decoder is listed
// while it is over the line and the next kWindowS seconds after the loss ends are what take it out again, so the notice clears within
// kWindowS plus one sample spacing (about 11 s) of the loss ending.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

namespace cascade::core {

// One running I/Q decoder as the runner counts it: the module file (what a Stop key acts on), the name the user knows it by, and the
// frames of the radio's stream it was not handed since it started (cumulative).
struct IqShedRow {
    std::string key;
    std::string name;
    std::uint64_t shedFrames = 0;
};

class IqLossWatch {
public:
    // The stretch of time the loss is judged over, and the share of the stream a decoder may miss before it is said (more than this).
    static constexpr double kWindowS = 10.0;
    static constexpr double kLossFraction = 0.02;
    // The least a decoder has been watched before it can be judged, and the closest two readings that are kept.
    static constexpr double kMinWatchS = 2.0;
    static constexpr double kSpacingS = 0.5;

    struct Starved {
        std::string key;
        std::string name;
    };

    // One reading: `nowS` is any steady clock in seconds, `rateHz` the rate of the stream the decoders are fed (the radio's), `rows` the
    // running I/Q decoders with their cumulative counts. A decoder that is no longer in `rows` is forgotten. A rate that is not known
    // (<= 0) judges nothing and leaves the verdict as it was. Returns true when the verdict (who is listed) changed.
    bool sample(double nowS, double rateHz, const std::vector<IqShedRow>& rows) {
        // Who is running now; the same module twice counts as the one that lost most (both are fed the same stream).
        std::vector<IqShedRow> now;
        for (const IqShedRow& r : rows) {
            bool merged = false;
            for (IqShedRow& n : now) {
                if (n.key == r.key) {
                    if (r.shedFrames > n.shedFrames) { n.shedFrames = r.shedFrames; }
                    merged = true;
                    break;
                }
            }
            if (!merged) { now.push_back(r); }
        }
        bool changed = false;
        for (std::size_t i = 0; i < tracks_.size();) {
            bool still = false;
            for (const IqShedRow& n : now) { still = still || n.key == tracks_[i].key; }
            if (still) { ++i; } else { changed = changed || tracks_[i].over; tracks_.erase(tracks_.begin() + static_cast<std::ptrdiff_t>(i)); }   // (stopped: if it was named, the notice changes)
        }
        for (const IqShedRow& n : now) {
            Track* t = nullptr;
            for (Track& k : tracks_) { if (k.key == n.key) { t = &k; break; } }
            if (t == nullptr) {
                tracks_.push_back({n.key, n.name, {}, false});
                t = &tracks_.back();
            }
            t->name = n.name;
            if (!t->history.empty() && n.shedFrames < t->history.back().second) { t->history.clear(); t->over = false; changed = true; }   // started again: the count began again
            if (t->history.empty() || nowS - t->history.back().first >= kSpacingS) { t->history.emplace_back(nowS, n.shedFrames); }
            else { t->history.back().second = n.shedFrames; }   // (the newest reading is always the latest count)
            // The reading at or before the start of the window is the one the loss is measured from; older ones are let go.
            while (t->history.size() >= 2 && t->history[1].first <= nowS - kWindowS) { t->history.pop_front(); }
            if (rateHz <= 0.0) { continue; }
            const double watchedS = nowS - t->history.front().first;
            if (watchedS < kMinWatchS) { continue; }
            const double lost = static_cast<double>(t->history.back().second - t->history.front().second);
            const bool over = lost > kLossFraction * rateHz * watchedS;
            if (over != t->over) { t->over = over; changed = true; }
        }
        return changed;
    }

    // The decoders over the line, in the order they were first seen.
    std::vector<Starved> starved() const {
        std::vector<Starved> out;
        for (const Track& t : tracks_) { if (t.over) { out.push_back({t.key, t.name}); } }
        return out;
    }

    // What the window reads (fact.plugin.starved): one decoder a line, "<module file>\t<name>"; "" while none is over the line.
    std::string text() const {
        std::string s;
        for (const Starved& v : starved()) {
            if (!s.empty()) { s += '\n'; }
            s += v.key;
            s += '\t';
            s += v.name;
        }
        return s;
    }

private:
    struct Track {
        std::string key;
        std::string name;
        std::deque<std::pair<double, std::uint64_t>> history;   // (time, cumulative frames not handed)
        bool over = false;
    };
    std::vector<Track> tracks_;
};

}  // namespace cascade::core
