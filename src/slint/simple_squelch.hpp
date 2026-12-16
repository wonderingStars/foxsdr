// FoxSDR Slint front end - THE SIMPLE VIEW'S SQUELCH IS OPEN (0.99.122). Simple has no squelch control, so a threshold or an automatic squelch that came from
// Standard or Classic left it silent with nothing on screen to undo it. While Simple plays a station of its Radio page the squelch of that radio is opened, and
// leaving Simple gives back what was there unless somebody else has set it since. Pure: the host (main.cpp) says when, and sends what this asks for.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <map>
#include <optional>
#include <vector>

namespace foxsdr::simplesquelch {

inline constexpr double kOpenDb = -200.0;   // what the left end of a squelch slider sends
inline bool isOpen(double db) { return db <= -199.0; }

struct Now { double db = kOpenDb; bool autoOn = false; };
enum class What { AutoOff, Threshold, AutoOn };
struct Send { What what; int radio; double db = 0.0; };

class Keeper {
public:
    // True on the tick Simple starts playing a station, or plays it on another radio.
    bool newlyPlaying(bool playing, int radio) {
        const bool edge = playing && (!playing_ || radio != radio_);
        playing_ = playing;
        radio_ = radio;
        return edge;
    }
    // Simple plays a station on `radio`: AUTO off first, then the open threshold; nothing at all when it is open already.
    std::vector<Send> open(int radio, Now now) {
        std::vector<Send> out;
        if (!now.autoOn && isOpen(now.db)) { return out; }
        auto it = kept_.find(radio);
        // What to give back is the newest value somebody else set. Until the radio has been seen open, ours is still on its way: keep what we had.
        if (it == kept_.end() || it->second.seenOpen) { kept_[radio] = Kept{now, false}; }
        if (now.autoOn) { out.push_back({What::AutoOff, radio}); }
        out.push_back({What::Threshold, radio, kOpenDb});
        return out;
    }
    // Every tick while Simple plays: the radio as it is.
    void saw(int radio, Now now) {
        const auto it = kept_.find(radio);
        if (it != kept_.end() && !now.autoOn && isOpen(now.db)) { it->second.seenOpen = true; }
    }
    bool holds() const { return !kept_.empty(); }
    // Simple is left: `read` says how a radio is now (nothing when it is gone). A radio that is no longer as we left it is somebody else's and stays.
    template <class Read>
    std::vector<Send> leave(Read read) {
        std::vector<Send> out;
        for (const auto& [radio, kept] : kept_) {
            const std::optional<Now> now = read(radio);
            if (!now || (kept.seenOpen && (now->autoOn || !isOpen(now->db)))) { continue; }
            if (!isOpen(kept.was.db)) { out.push_back({What::Threshold, radio, kept.was.db}); }
            if (kept.was.autoOn) { out.push_back({What::AutoOn, radio}); }   // after the threshold: a threshold turns AUTO off
        }
        kept_.clear();
        return out;
    }

private:
    struct Kept { Now was; bool seenOpen = false; };
    std::map<int, Kept> kept_;
    bool playing_ = false;
    int radio_ = 0;
};

}  // namespace foxsdr::simplesquelch
