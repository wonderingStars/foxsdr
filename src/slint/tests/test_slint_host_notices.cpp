// The new window's one notice area, as a queue (src/slint/notices_logic.hpp): one message at a time, a small queue behind it, a Hide key that dismisses an episode for good, a message
// withdrawn by the feature that posted it, and nothing replayed at launch. No window: the rules only (the bar's look and place are tests/test_slint_notices_screen.cpp).
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notices_logic.hpp"
#include "test_check.hpp"

#include <string>

using namespace foxsdr::slinthost::notice;

int main() {
    {   // nothing posted: nothing on show; an empty key or text is not a message
        NoticeQueue q;
        CHECK(!q.shown() && q.current() == nullptr && q.more() == 0 && q.size() == 0);
        CHECK(!q.post("", Kind::DropWarning, "text", Tone::Warn, 1));
        CHECK(!q.post("k", Kind::DropWarning, "", Tone::Warn, 1));
        CHECK(!q.shown());
        CHECK(!q.hide());        // Hide with nothing on show does nothing
        CHECK(!q.withdraw("k"));
        const Shown s = shownOf(q);
        CHECK(!s.shown && s.text.empty() && s.more == 0);
    }
    {   // one message: on show, with its tone
        NoticeQueue q;
        CHECK(q.post("drop.1", Kind::DropWarning, "Losing samples", Tone::Warn, 1));
        const Shown s = shownOf(q);
        CHECK(s.shown && s.text == "Losing samples" && !s.error && s.more == 0);
        CHECK(q.post("rec", Kind::RecordingEnded, "A recording ended", Tone::Err, 1));
        CHECK(shownOf(q).error);
    }
    {   // ONE AT A TIME: the event is on show before the standing condition, whichever came first; the other waits and is counted
        NoticeQueue q;
        q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 1);
        CHECK(q.currentKey() == "drop.1");
        q.post("rec", Kind::RecordingEnded, "rec", Tone::Warn, 5);
        CHECK(q.currentKey() == "rec" && q.more() == 1 && shownOf(q).more == 1);
        // of two of one kind, the newer shows
        q.post("rec2", Kind::RecordingEnded, "rec two", Tone::Warn, 6);
        CHECK(q.currentKey() == "rec2" && q.more() == 2);
        // importance, not age, decides between kinds: a standing condition posted LATER does not push an event off the bar
        NoticeQueue r;
        r.post("rec", Kind::RecordingEnded, "rec", Tone::Warn, 1);
        r.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 1);
        CHECK(r.currentKey() == "rec" && r.more() == 1);
    }
    {   // THE SAME EPISODE posted again (the host reads the engine's fact every tick) changes nothing; its text may be refreshed (a language change), and that is a change only for the one on show
        NoticeQueue q;
        CHECK(q.post("drop.1", Kind::DropWarning, "one", Tone::Warn, 7));
        CHECK(!q.post("drop.1", Kind::DropWarning, "one", Tone::Warn, 7));
        CHECK(q.post("drop.1", Kind::DropWarning, "ein", Tone::Warn, 7));
        CHECK(shownOf(q).text == "ein" && q.size() == 1);
        // a newer episode of the same key replaces it and is shown again
        CHECK(q.post("drop.1", Kind::DropWarning, "again", Tone::Warn, 8));
        CHECK(shownOf(q).text == "again" && q.size() == 1);
    }
    {   // HIDE dismisses the one on show for its episode: the same episode never comes back, a later one does
        NoticeQueue q;
        q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 3);
        CHECK(q.hide());
        CHECK(!q.shown() && q.size() == 0);
        CHECK(!q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 3));    // the fact is still there next tick: still hidden
        CHECK(!q.shown());
        CHECK(!q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 2));    // an older one neither
        CHECK(q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 4));     // the next episode is news
        CHECK(q.shown());
        // Hide takes the one on show only: the one behind it takes its place
        NoticeQueue r;
        r.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 1);
        r.post("rec", Kind::RecordingEnded, "rec", Tone::Warn, 1);
        CHECK(r.hide());
        CHECK(r.currentKey() == "drop.1" && r.more() == 0);
    }
    {   // WITHDRAWN by the feature: the bar goes, or the next takes its place; a waiting one going changes only the count (and returns false: nothing on screen moved)
        NoticeQueue q;
        q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 1);
        q.post("rec", Kind::RecordingEnded, "rec", Tone::Warn, 1);
        CHECK(!q.withdraw("drop.1"));
        CHECK(q.currentKey() == "rec" && q.more() == 0);
        CHECK(q.withdraw("rec"));
        CHECK(!q.shown());
        CHECK(!q.withdraw("rec"));
        // a withdrawn episode ends the episode only: the feature's next one has a new number and shows
        CHECK(q.post("drop.1", Kind::DropWarning, "drop", Tone::Warn, 2));
    }
    {   // AT LAUNCH NOTHING REPLAYS: the episode the engine already holds counts as told
        NoticeQueue q;
        q.markSeen("rec", 9);
        CHECK(!q.post("rec", Kind::RecordingEnded, "old", Tone::Warn, 9));
        CHECK(!q.post("rec", Kind::RecordingEnded, "older", Tone::Warn, 4));
        CHECK(!q.shown());
        CHECK(q.post("rec", Kind::RecordingEnded, "new", Tone::Warn, 10));
        CHECK(shownOf(q).text == "new");
        // a mark never goes back
        q.markSeen("rec", 3);
        q.hide();
        CHECK(!q.post("rec", Kind::RecordingEnded, "new", Tone::Warn, 10));
    }
    {   // A SMALL QUEUE: the fifth makes room by dropping the least important, oldest one
        NoticeQueue q;
        for (int i = 1; i <= 3; ++i) { q.post("drop." + std::to_string(i), Kind::DropWarning, "drop " + std::to_string(i), Tone::Warn, 1); }
        q.post("rec", Kind::RecordingEnded, "rec", Tone::Warn, 1);
        CHECK(q.size() == NoticeQueue::kMaxEntries);
        q.post("rec2", Kind::RecordingEnded, "rec two", Tone::Warn, 1);
        CHECK(q.size() == NoticeQueue::kMaxEntries);
        // drop.1 (a standing condition, the oldest) went; both events and the two newer drops stay
        CHECK(!q.withdraw("drop.1"));                       // gone already: nothing to withdraw
        CHECK(q.withdraw("rec2") && q.currentKey() == "rec");
        CHECK(q.withdraw("rec") && q.currentKey() == "drop.3");   // of equals the newer shows
    }
    {   // a line is clamped to a length and never inside a UTF-8 character
        CHECK(clampedLine("short", 10) == "short");
        CHECK(clampedLine("abcdef", 3) == "abc");
        const std::string two = "a\xC3\xA9" "b";               // a, e-acute (2 bytes), b
        CHECK(clampedLine(two, 2) == "a");                       // byte 2 is the middle of the e-acute: cut before it
        CHECK(clampedLine(two, 3) == "a\xC3\xA9");
        CHECK(clampedLine("", 5).empty());
    }
    return testSummary("test_slint_host_notices");
}
