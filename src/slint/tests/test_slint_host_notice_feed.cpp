// What the new window posts into its notice area, and when (src/slint/notice_feed_logic.hpp): the drop warning's fact becomes a message per radio and goes when the episode does. A fake
// engine: a map of facts.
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
        // every advice has its own second line
        for (const char* advice : {"saver", "clock", "busy", "other"}) {
            NoticeQueue qa;
            NoticeFeed fa(qa);
            Facts g;
            g.v["fact.radio.1.dropNote"] = std::string("1 ") + advice + " radio";
            fa.pollDrop(1, g.fn());
            CHECK(qa.shown() && qa.current()->text.rfind("FoxSDR is losing part of the signal: this computer cannot keep up with the radio. ", 0) == 0);
        }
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
        // radio 2 alone is losing: the second radio's own episode numbers are its own
        NoticeQueue q2;
        NoticeFeed feed2(q2);
        Facts g;
        g.v["fact.radio.2.dropNote"] = "5 busy radio";
        feed2.pollDrop(2, g.fn());
        CHECK(q2.size() == 1 && q2.current()->key == "drop.2" && q2.current()->episode == 5);
        CHECK(feed2.dropSentence().rfind("Radio 2: ", 0) == 0);
    }
    return testSummary("test_slint_host_notice_feed");
}
