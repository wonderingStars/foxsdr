// notices_logic.hpp - THE NEW WINDOW'S ONE NOTICE AREA (0.99.114): a slim bar above the status bar that says one thing at a time.
//
// WHY ONE AREA. Two features each wanted to tell the person something the program found out for itself: the computer cannot keep up with the radio (samples are being dropped), and a
// recording ended without the person pressing Stop. A bar of each at the same height would stack on one another and on the "Sound muted by" bar. So there is ONE place, a small queue
// behind it, and every feature posts into it. This unit is the queue: pure, no Slint, no engine header, so every rule is a test with no window (tests/test_slint_host_notices.cpp).
//
// THE RULES (the designs' own: docs of NL-10 and NL-11, decisions of 2026-11-24):
//   - ONE MESSAGE AT A TIME. The queue shows the most important entry (an event the person must know about before a standing condition), the newest of equals first. The others wait; the
//     bar says how many (more()).
//   - A MESSAGE IS ONE EPISODE. post() carries the feature's own episode number. The same episode posted again (the host polls the engine's fact every tick) changes nothing - not
//     even the text's place in the queue; a NEW episode under the same key replaces the old and is shown again.
//   - HIDE. The Hide key dismisses the message on show: it does not come back for the same episode, however often the fact is read again, and it goes for good when the feature
//     withdraws it. A later episode is a new message and is shown.
//   - WITHDRAWN. A feature that sees its condition end (the drop warning's three clean minutes, a stop, a change of source) withdraws the entry at once; the bar goes or the next
//     entry takes its place.
//   - AT LAUNCH nothing replays: markSeen() makes an episode the person has already been told (or that happened before this window opened) count as shown.
//   - A SMALL QUEUE: at most kMaxEntries; when a new entry would be the fifth, the least important, oldest one is dropped.
//   - NEVER MOVES THE PAGE, NEVER TAKES THE KEYBOARD: those two are the window's (ui/main.slint draws the bar over the page, takes no layout room and holds no focus); the queue has no
//     notion of either.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace foxsdr::slinthost::notice {

enum class Tone { Warn, Err };

// Who posts. The order is the importance: an event the person has to know about (a recording ended; they may be looking at another page) before a standing condition (samples are being
// dropped; it stays until it clears), which is already marked on the receiver chip.
enum class Kind { RecordingEnded = 0, DropWarning = 1 };

struct Entry {
    std::string key;           // one entry per key ("drop.1", "rec"); the feature chooses it
    Kind kind = Kind::DropWarning;
    std::string text;
    Tone tone = Tone::Warn;
    std::uint64_t episode = 0;
    std::uint64_t order = 0;   // the queue's own counter: larger = newer
};

class NoticeQueue {
public:
    static constexpr std::size_t kMaxEntries = 4;

    // Adds the entry, replaces the one of the same key when the episode is newer, or only refreshes its text when the episode is the one it already holds. An episode the person has
    // hidden, or that markSeen() marked, is ignored. Returns true when anything the window draws changed.
    bool post(const std::string& key, Kind kind, const std::string& text, Tone tone, std::uint64_t episode);
    // The feature's condition has ended: the entry of that key goes, shown or waiting. Returns true when anything the window draws changed.
    bool withdraw(const std::string& key);
    // The Hide key: the entry on show is dismissed for its episode. Returns false when nothing was on show.
    bool hide();
    // `episode` of `key` counts as already told (the window's start: the engine's current episode is not news). Posts of that episode and older are ignored.
    void markSeen(const std::string& key, std::uint64_t episode);

    bool shown() const { return current() != nullptr; }
    const Entry* current() const;          // the entry on show, nullptr when there is none
    std::size_t more() const;              // how many others wait behind it
    std::size_t size() const { return entries_.size(); }
    // the key of the entry on show ("" when none): the glue needs it to name a Hide in a log or a test
    std::string currentKey() const;

private:
    std::vector<Entry> entries_;
    struct Seen { std::string key; std::uint64_t episode = 0; };
    std::vector<Seen> seen_;
    std::uint64_t counter_ = 0;
    std::uint64_t seenOf(const std::string& key) const;
    void setSeen(const std::string& key, std::uint64_t episode);
};

// What the window is told, in plain values (the Slint properties' own types).
struct Shown {
    bool shown = false;
    std::string text;
    bool error = false;     // red ground; amber otherwise
    int more = 0;
};
Shown shownOf(const NoticeQueue& q);

// A line that is never longer than `maxBytes` and never ends inside a UTF-8 character (a bar that elides is the window's business; a sentence a test or a log is handed is ours).
std::string clampedLine(const std::string& text, std::size_t maxBytes);

}  // namespace foxsdr::slinthost::notice
