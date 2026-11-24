// What the new window posts into its notice area, and when (src/slint/notice_feed_logic.hpp): the drop warning's fact becomes a message per radio and goes when the episode does; the
// recording-ended fact becomes one only for a cause the person did not choose, never at launch, never twice. A fake engine: a map of facts.
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "notice_feed_logic.hpp"
#include "notices_logic.hpp"
#include "test_check.hpp"

#include <map>
#include <string>

using namespace foxsdr::slinthost::notice;

namespace {

struct Facts {
    std::map<std::string, std::string> v;
    FactFn fn() {
        return [this](const std::string& key, std::string& out) {
            const auto it = v.find(key);
            if (it == v.end()) { return false; }
            out = it->second;
            return true;
        };
    }
};

const char* const kRadioBusy = "FoxSDR is losing part of the signal: this computer cannot keep up with the radio. Lower the sample rate or close other programs.";
const char* const kSignalSaver = "FoxSDR is losing part of the signal: this computer cannot keep up with the signal source. Battery saver is on. Plug in the power or turn it off.";

}  // namespace

int main() {
    {   // THE DROP WARNING: an episode is a message, with the words made from the fact; it goes when the episode does
        NoticeQueue q;
        NoticeFeed feed(q);
        Facts f;
        CHECK(!feed.pollDrop(1, f.fn()) && !q.shown() && feed.dropSentence().empty());   // no fact at all
        f.v["fact.radio.1.dropNote"] = "";
        CHECK(!feed.pollDrop(1, f.fn()) && !q.shown());
        f.v["fact.radio.1.dropNote"] = "1 busy radio";
        CHECK(feed.pollDrop(1, f.fn()));
        CHECK(q.shown() && q.current()->text == kRadioBusy && q.current()->tone == Tone::Warn && q.current()->kind == Kind::DropWarning);
        CHECK(feed.dropSentence() == kRadioBusy);
        CHECK(!feed.pollDrop(1, f.fn()));                                             // the next tick: nothing changed
        // THE HIDE KEY: dismissed for the episode, however often the fact is read; the chip's sentence stays
        CHECK(q.hide());
        CHECK(!feed.pollDrop(1, f.fn()) && !q.shown());
        CHECK(feed.dropSentence() == kRadioBusy);
        // the episode ends: the chip's sentence goes; a NEW episode is shown again
        f.v["fact.radio.1.dropNote"] = "";
        feed.pollDrop(1, f.fn());
        CHECK(!q.shown() && feed.dropSentence().empty());
        f.v["fact.radio.1.dropNote"] = "2 saver signal";
        CHECK(feed.pollDrop(1, f.fn()) && q.shown() && q.current()->text == kSignalSaver);
        // withdrawn when the fact says so
        f.v["fact.radio.1.dropNote"] = "";
        CHECK(feed.pollDrop(1, f.fn()) && !q.shown());
        // a fact that is not one is no episode
        f.v["fact.radio.1.dropNote"] = "garbage";
        feed.pollDrop(1, f.fn());
        CHECK(!q.shown() && feed.dropSentence().empty());
    }
    {   // SEVERAL RADIOS: each has its own message, named by its radio; a radio that goes takes its message
        NoticeQueue q;
        NoticeFeed feed(q);
        Facts f;
        f.v["fact.radio.1.dropNote"] = "1 busy radio";
        f.v["fact.radio.2.dropNote"] = "1 other radio";
        feed.pollDrop(2, f.fn());
        CHECK(q.size() == 2 && q.more() == 1);
        CHECK(q.current()->text.rfind("Radio ", 0) == 0);
        CHECK(feed.dropSentence().rfind("Radio 1: ", 0) == 0);                      // the chip's: the first radio that is losing samples
        // radio 2 closed: its fact may linger for a pass, the count says it is gone
        feed.pollDrop(1, f.fn());
        CHECK(q.size() == 1);
        CHECK(q.current()->text == kRadioBusy);                                    // one radio again: no tag
        // radio 1 alone is losing: the second radio's own episode numbers are its own
        NoticeQueue q2;
        NoticeFeed feed2(q2);
        Facts g;
        g.v["fact.radio.2.dropNote"] = "5 busy radio";
        feed2.pollDrop(2, g.fn());
        CHECK(q2.size() == 1 && q2.current()->key == "drop.2" && q2.current()->episode == 5);
        CHECK(feed2.dropSentence().rfind("Radio 2: ", 0) == 0);
    }
    {   // THE RECORDING ENDED: nothing replays at launch
        NoticeQueue q;
        NoticeFeed feed(q);
        Facts f;
        f.v["fact.recorder.ended"] = "7 fault iq 1 -";                             // an event from before this window opened
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        // a new one is news
        f.v["fact.recorder.ended"] = "8 rate iq 1 -";
        CHECK(feed.pollRecording(f.fn()));
        CHECK(q.shown() && q.current()->kind == Kind::RecordingEnded && q.current()->episode == 8);
        CHECK(q.current()->text == "The sample rate changed, so the I/Q recording ended. What was recorded up to then is kept. The Recorder section shows where.");
        CHECK(!feed.pollRecording(f.fn()));                                         // the same event on the next tick: nothing
        // hidden, and not shown again
        CHECK(q.hide());
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        // a cause the person chose is the Recorder section's line only
        f.v["fact.recorder.ended"] = "9 source iq 1 -";
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        f.v["fact.recorder.ended"] = "10 removed iqaudio 2 -";
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        // the disk is an error tone; a later event replaces an earlier one still on the bar
        f.v["fact.recorder.ended"] = "11 fault audio 1 -";
        feed.pollRecording(f.fn());
        CHECK(q.current()->episode == 11 && q.current()->tone == Tone::Warn);
        f.v["fact.recorder.ended"] = "12 disk iq 1 -";
        feed.pollRecording(f.fn());
        CHECK(q.size() == 1 && q.current()->episode == 12 && q.current()->tone == Tone::Err);
        // a radio other than the first is named
        f.v["fact.recorder.ended"] = "13 patch iq 3 a";
        feed.pollRecording(f.fn());
        CHECK(q.current()->text.rfind("Radio 3: The patch took over the radio, so the I/Q recording ended.", 0) == 0);
        CHECK(q.current()->text.find("still running") != std::string::npos);
        // an event that is not parsable, or older than the one seen, changes nothing
        f.v["fact.recorder.ended"] = "nonsense";
        CHECK(!feed.pollRecording(f.fn()));
        f.v["fact.recorder.ended"] = "5 fault iq 1 -";
        CHECK(!feed.pollRecording(f.fn()));
        CHECK(q.current()->episode == 13);
    }
    {   // AT LAUNCH WITH NOTHING ENDED YET: the first event ever (number 1) is news
        NoticeQueue q;
        NoticeFeed feed(q);
        Facts f;
        CHECK(!feed.pollRecording(f.fn()));                                         // no fact yet (the engine's facts are not there): nothing is looked at, nothing is baselined
        f.v["fact.recorder.ended"] = "3 fault iq 1 -";                              // ...so an event that is already there when the fact first appears is still "from before", not news
        CHECK(!feed.pollRecording(f.fn()) && !q.shown());
        NoticeQueue q0;
        NoticeFeed feed0(q0);
        Facts g;
        g.v["fact.recorder.ended"] = "";                                            // the fact exists and says nothing has ended
        CHECK(!feed0.pollRecording(g.fn()));
        g.v["fact.recorder.ended"] = "1 fault iqaudio 1 -";
        CHECK(feed0.pollRecording(g.fn()) && q0.shown());
        CHECK(q0.current()->text.find("the I/Q and audio recordings ended") != std::string::npos);
        // (the first feed went on from seq 3)
        f.v["fact.recorder.ended"] = "4 fault iqaudio 1 -";
        CHECK(feed.pollRecording(f.fn()) && q.shown());
        CHECK(q.current()->text.find("the I/Q and audio recordings ended") != std::string::npos);
    }
    {   // the two features share the one bar: the event shows first, the drop warning waits behind it and comes back when it is hidden
        NoticeQueue q;
        NoticeFeed feed(q);
        Facts f;
        f.v["fact.recorder.ended"] = "";
        feed.pollRecording(f.fn());
        f.v["fact.radio.1.dropNote"] = "1 busy radio";
        feed.pollDrop(1, f.fn());
        CHECK(q.current()->kind == Kind::DropWarning);
        f.v["fact.recorder.ended"] = "1 patch iq 1 -";
        feed.pollRecording(f.fn());
        CHECK(q.current()->kind == Kind::RecordingEnded && q.more() == 1);
        q.hide();
        CHECK(q.shown() && q.current()->kind == Kind::DropWarning);
    }
    return testSummary("test_slint_host_notice_feed");
}
