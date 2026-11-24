// notice_feed_logic.hpp - WHAT THE NEW WINDOW POSTS INTO THE NOTICE AREA, and when (0.99.114).
//
// The notice area (notices_logic.hpp) is one bar and a small queue; this unit is the glue between the engine's facts and it, pure and without Slint so a test holds each rule:
//   - fact.radio.<n>.dropNote (core/drop_warning.hpp): "" while radio n is not losing samples, else "<episode> <advice> <radio|signal>". An active one is posted under key "drop.<n>"
//     with the episode as its episode number, in the person's words (made here from the fact's words, translated); the end of the episode withdraws it; a radio that went away
//     withdraws its entry. With several radios each sentence names its radio. The Hide key dismisses an episode for good (the queue's rule); the receiver chip keeps its amber value.
//   - fact.recorder.ended (core/recording_end.hpp): the newest "a recording ended" event. AT LAUNCH NOTHING REPLAYS: the first look only takes the engine's current number as seen.
//     A later event is posted under key "rec" when it is one the person did not choose (recend::tellsTheUser), with its number as the episode.
// Nothing here is stored, logged or sent.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "notices_logic.hpp"

namespace foxsdr::slinthost::notice {

// The engine's facts as the host reads them: the whole key ("fact.radio.1.dropNote"), the value into `out`; false when the engine has no such fact.
using FactFn = std::function<bool(const std::string& key, std::string& out)>;

class NoticeFeed {
public:
    explicit NoticeFeed(NoticeQueue& queue) : queue_(queue) {}

    // One look at the drop warning of each of the radios 1..radioCount (at least 1). Returns true when what the bar shows may have changed.
    bool pollDrop(unsigned radioCount, const FactFn& fact);
    // One look at the newest recording-ended event.
    bool pollRecording(const FactFn& fact);

    // The sentence of the first radio that is losing samples, "" when none: the receiver chip's detail, which stays after the person hid the bar.
    const std::string& dropSentence() const { return dropSentence_; }

private:
    NoticeQueue& queue_;
    std::vector<bool> posted_;       // posted_[n - 1]: radio n has an entry in the queue
    std::string dropSentence_;
    bool recLooked_ = false;
    std::uint64_t recSeen_ = 0;
};

}  // namespace foxsdr::slinthost::notice
