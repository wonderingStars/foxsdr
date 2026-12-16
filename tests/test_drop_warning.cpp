// test_drop_warning.cpp - THE ON-SCREEN "SAMPLES ARE BEING DROPPED" WARNING'S RULE (core/drop_warning.hpp, 0.99.114), every case a function call with no engine and no window.
//
//   1  RAISE: one minute that lost 10% or more raises; 9.9% once does not.
//   2  TWO IN A ROW: two minutes each at 1% or more raise; 1% once, or 1% / 0.9% / 1%, does not.
//   3  A START-UP BLIP DOES NOT WARN: the 7,168 samples (3.5 ms at 2.048 MS/s) the 0.05% report floor was written for, in a 60 s minute, leave no episode, however often; a rate change's
//      excused absence is not `dropped`; one 3.3% minute does not warn.
//   4  A STOPPED MINUTE (nothing read) is neutral: it neither raises, nor counts as clean, nor breaks a run.
//   5  CLEARING needs THREE clean minutes (under 0.2%); a bad or middling minute in between restarts the count; bad/clean/bad/clean is exactly one raise and one clear.
//   6  A CHANGE (a rate change, a source switch, a stop) ends an episode at once, forgets the counts, and the minute it fell in is not judged.
//   7  AFTER A CLEAR a new episode raises again, with a NEW number (a window that hid the first does not mistake the second for it).
//   8  THE ADVICE: battery saver, a slowed clock while busy, busy, otherwise; the generator has its own words.
//   9  THE FACT round-trips; a malformed value is "no episode"; every sentence is a tr() key (English here), no word comes from the machine.
//  10  THE LOG LINES fit DiagLog::kLineBytes with the stamp and the widest radio tag, and survive the upload scrub whole.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdint>
#include <map>
#include <string>

#include "core/diag_log.hpp"
#include "core/drop_warning.hpp"
#include "test_check.hpp"

using namespace cascade::core::dropwarn;

namespace {

constexpr std::uint64_t kRead = 120000000ull;   // a minute at 2 MS/s

Minute minute(double share, std::uint64_t busyMs = 0, std::uint64_t lenMs = 60000, std::uint64_t read = kRead) {
    Minute m;
    m.read = read;
    m.dropped = static_cast<std::uint64_t>(share * static_cast<double>(read) + 0.5);
    m.busyNs = busyMs * 1000000ull;
    m.lenMs = lenMs;
    return m;
}

}  // namespace

int main() {
    {   // 1: one heavy minute raises; just under 10% does not
        State s;
        CHECK(!s.onMinute(minute(0.099)).raised && !s.active());
        State t;
        const Result r = t.onMinute(minute(0.10));
        CHECK(r.raised && !r.cleared && t.active() && t.episode() == 1);
        State u;
        CHECK(u.onMinute(minute(0.60)).raised);
    }
    {   // 2: two in a row at 1% raise; 1% once, or broken by a lesser minute, does not
        State s;
        CHECK(!s.onMinute(minute(0.01)).raised);
        CHECK(s.onMinute(minute(0.01)).raised && s.active());
        State t;
        CHECK(!t.onMinute(minute(0.01)).raised);
        CHECK(!t.onMinute(minute(0.009)).raised);
        CHECK(!t.onMinute(minute(0.01)).raised && !t.active());
        // 1% then a clean minute then 1% is not "in a row"
        State u;
        u.onMinute(minute(0.01)); u.onMinute(minute(0.0)); u.onMinute(minute(0.01));
        CHECK(!u.active());
        // exactly 1% is in; one sample under is out (whole fractions: no rounding)
        State v;
        Minute edge;
        edge.read = 1000000; edge.dropped = 10000;
        CHECK(!v.onMinute(edge).raised);
        CHECK(v.onMinute(edge).raised);
        State w;
        edge.dropped = 9999;
        w.onMinute(edge);
        CHECK(!w.onMinute(edge).raised);
    }
    {   // 3: THE START-UP BLIP DOES NOT WARN
        State s;
        Minute blip;
        blip.read = 122880000ull;      // a minute at 2.048 MS/s
        blip.dropped = 7168;           // the documented blip: 3.5 ms
        for (int i = 0; i < 10; ++i) { CHECK(!s.onMinute(blip).raised); }
        CHECK(!s.active() && s.episode() == 0 && factValue(s).empty());
        // the share of that blip is far under both bars
        CHECK(blip.dropped * kRaiseRunDen < blip.read);
        // a rate change's excused absence is counted apart as `absent` and is not in `dropped`: a minute with nothing dropped is clean
        State t;
        Minute pause = minute(0.0);
        for (int i = 0; i < 5; ++i) { CHECK(!t.onMinute(pause).raised); }
        // one 3.3% minute (the most a rate change that overruns its excuse costs) does not raise; repeated it does, and that is the rule
        State u;
        CHECK(!u.onMinute(minute(0.033)).raised);
        CHECK(!u.onMinute(minute(0.0)).raised && !u.active());
    }
    {   // 4: a stopped minute is neutral
        State s;
        s.onMinute(minute(0.02));                                  // one bad minute
        Minute stopped;                                            // read = 0
        CHECK(!s.onMinute(stopped).raised && !s.active());         // does not raise, does not break the run...
        CHECK(s.onMinute(minute(0.02)).raised);                    // ...so the second bad minute still makes two in a row
        // and does not count as clean
        State t;
        t.onMinute(minute(0.5));
        t.onMinute(minute(0.0)); t.onMinute(minute(0.0));          // two clean
        t.onMinute(stopped);
        CHECK(t.active());                                         // a stopped minute is not the third
        CHECK(t.onMinute(minute(0.0)).cleared);                    // the third clean minute is
    }
    {   // 5: clearing needs three clean minutes; the count restarts; one raise and one clear
        State s;
        CHECK(s.onMinute(minute(0.5)).raised);
        CHECK(!s.onMinute(minute(0.0)).cleared && !s.onMinute(minute(0.0)).cleared);
        CHECK(s.active());
        const Result third = s.onMinute(minute(0.0));
        CHECK(third.cleared && !s.active());
        // a bad minute in between restarts the count
        State t;
        t.onMinute(minute(0.5));
        t.onMinute(minute(0.0)); t.onMinute(minute(0.0));
        CHECK(!t.onMinute(minute(0.3)).cleared && t.active());     // 30% in the middle
        CHECK(!t.onMinute(minute(0.0)).cleared && !t.onMinute(minute(0.0)).cleared);
        CHECK(t.onMinute(minute(0.0)).cleared);
        // a middling minute (0.5%: not bad, not clean) restarts it as well
        State u;
        u.onMinute(minute(0.5));
        u.onMinute(minute(0.0)); u.onMinute(minute(0.0));
        u.onMinute(minute(0.005));
        CHECK(u.active());
        CHECK(!u.onMinute(minute(0.0)).cleared && !u.onMinute(minute(0.0)).cleared && u.onMinute(minute(0.0)).cleared);
        // 0.2% is not under 0.2%
        State v;
        v.onMinute(minute(0.5));
        Minute edge;
        edge.read = 1000000; edge.dropped = 2000;
        v.onMinute(edge); v.onMinute(edge); v.onMinute(edge);
        CHECK(v.active());
        // bad / clean / bad / clean (heavy, then clean x3 clears, then again): exactly one raise and one clear per episode
        State w;
        int raises = 0, clears = 0;
        const double seq[] = {0.5, 0.0, 0.5, 0.0, 0.0, 0.0, 0.0};
        for (const double share : seq) {
            const Result r = w.onMinute(minute(share));
            raises += r.raised ? 1 : 0;
            clears += r.cleared ? 1 : 0;
        }
        CHECK(raises == 1 && clears == 1 && !w.active());
    }
    {   // 6: a change ends an episode at once, forgets the counts, and the minute it fell in is not judged
        State s;
        s.onMinute(minute(0.5));
        CHECK(s.active());
        CHECK(s.onChange());
        CHECK(!s.active() && factValue(s).empty());
        CHECK(!s.onMinute(minute(0.9)).raised);                    // the minute the change fell in holds two regimes: not judged
        CHECK(s.onMinute(minute(0.9)).raised);                     // the next one is
        // the counts are forgotten: a bad minute before the change does not pair with one after it
        State t;
        t.onMinute(minute(0.02));
        t.onChange();
        t.onMinute(minute(0.02));                                  // skipped
        CHECK(!t.onMinute(minute(0.02)).raised);                   // only the first bad minute since
        CHECK(t.onMinute(minute(0.02)).raised);
        // a change with no episode reports no clear
        State u;
        CHECK(!u.onChange());
        // arming the minute clock (what built the stream is behind it) leaves nothing to skip: the first minute of a session is judged
        State w;
        w.onChange();
        w.onArm();
        CHECK(w.onMinute(minute(0.9)).raised);
        // a stopped minute does not use up the skipped one
        State v;
        v.onChange();
        Minute stopped;
        v.onMinute(stopped);
        CHECK(!v.onMinute(minute(0.9)).raised);                    // this is the skipped one
        CHECK(v.onMinute(minute(0.9)).raised);
    }
    {   // 7: after a clear the next episode raises again with a new number
        State s;
        s.onMinute(minute(0.5));
        const std::uint64_t first = s.episode();
        s.onMinute(minute(0.0)); s.onMinute(minute(0.0)); s.onMinute(minute(0.0));
        CHECK(!s.active() && s.episode() == first);                // the number is kept, the fact is empty
        CHECK(s.onMinute(minute(0.5)).raised && s.episode() == first + 1);
        // and after a change
        s.onChange();
        s.onMinute(minute(0.5));
        CHECK(s.onMinute(minute(0.5)).raised && s.episode() == first + 2);
    }
    {   // 8: the advice, first match wins
        Minute m = minute(0.5, 59000);                             // busy 98% of the minute
        m.batterySaver = true; m.clockPercent = 40;
        CHECK(adviceFor(m) == Advice::BatterySaver);               // the saver beats everything
        m.batterySaver = false;
        CHECK(adviceFor(m) == Advice::SlowClock);                  // slowed clock while busy
        m.clockPercent = 70;
        CHECK(adviceFor(m) == Advice::Busy);                       // 70% is not under 70%
        m.clockPercent = -1;
        CHECK(adviceFor(m) == Advice::Busy);                       // an unknown clock is not a slow one
        Minute idle = minute(0.5, 6000);                           // busy 10%: something paused the thread
        idle.clockPercent = 40;
        CHECK(adviceFor(idle) == Advice::Other);                   // a slow clock without a busy thread is not the explanation
        Minute edge = minute(0.5, 48000);                          // exactly 80% of the minute is not "over"
        CHECK(adviceFor(edge) == Advice::Other);
        edge.busyNs += 1000000ull;
        CHECK(adviceFor(edge) == Advice::Busy);
        Minute nolen = minute(0.5, 1000, 0);
        CHECK(adviceFor(nolen) == Advice::Other);                  // no length, no busy claim
        // the advice and the source are kept for the episode and travel in the fact
        State s;
        Minute gen = minute(0.5, 59000);
        gen.signalGenerator = true;
        s.onMinute(gen);
        CHECK(s.advice() == Advice::Busy && s.signalGenerator());
        CHECK(factValue(s) == "1 busy signal");
        State r;
        Minute radio = minute(0.5, 59000);
        radio.batterySaver = true;
        r.onMinute(radio);
        CHECK(factValue(r) == "1 saver radio");
    }
    {   // 8b (0.99.122, lane SF2): the radio's link - samples that never arrived, which no ring dropped
        const double line = 0.85, rate = 61.44e6;
        const std::uint64_t got = 82000000ull;                                   // a USB 2 B200 at 61.44 MS/s, one minute
        CHECK(linkLoss(got, rate, 60000, line) == static_cast<std::uint64_t>(rate * 60.0) - got);
        CHECK(linkLoss(510, 10.0, 60000, line) == 0);                            // 85% of 600 exactly: not under the line
        CHECK(linkLoss(509, 10.0, 60000, line) == 91);
        CHECK(linkLoss(600, 10.0, 60000, line) == 0 && linkLoss(700, 10.0, 60000, line) == 0);
        CHECK(linkLoss(0, rate, 60000, line) == 0);                              // stopped
        CHECK(linkLoss(got, 0.0, 60000, line) == 0 && linkLoss(got, -1.0, 60000, line) == 0);
        CHECK(linkLoss(got, rate, 20000, line) == 0 && linkLoss(got, rate, 44999, line) == 0 && linkLoss(got, rate, 65001, line) == 0);   // not a minute
        CHECK(linkLoss(got, rate, 45000, line) > 0 && linkLoss(got, rate, 65000, line) > 0);
        // the advice: the machine's own reasons come first, then the link
        Minute m = minute(0.39, 6000);
        m.linkShort = true;
        CHECK(adviceFor(m) == Advice::Link);
        m.batterySaver = true;
        CHECK(adviceFor(m) == Advice::BatterySaver);
        m.batterySaver = false;
        Minute busy = minute(0.39, 59000);
        busy.linkShort = true;
        CHECK(adviceFor(busy) == Advice::Busy);
        State s;
        CHECK(!s.fromLink());
        s.onMinute(m);
        CHECK(s.advice() == Advice::Link && s.fromLink() && factValue(s) == "1 link radio");
        const Parsed p = parseFact(factValue(s));
        CHECK(p.active && p.advice == Advice::Link && !p.signalGenerator);
        CHECK(sentence(Advice::Link, false) == "FoxSDR is losing part of the signal: the radio's samples are not all arriving. Lower the sample rate, or try another USB port.");
        CHECK(raisedLogText(s).find("advice=link source=radio") != std::string::npos);
    }
    {   // 9: the fact, and the sentences
        State s;
        CHECK(factValue(s).empty());
        Minute m = minute(0.5, 59000);
        m.clockPercent = 30;
        s.onMinute(m);
        CHECK(factValue(s) == "1 clock radio");
        const Parsed p = parseFact(factValue(s));
        CHECK(p.active && p.episode == 1 && p.advice == Advice::SlowClock && !p.signalGenerator);
        CHECK(!parseFact("").active && !parseFact("x").active && !parseFact("1 busy").active && !parseFact("a 1 busy radio").active);
        CHECK(!parseFact("1 loud radio").active && !parseFact("1 busy tv").active && !parseFact("0 busy radio").active && !parseFact(" busy radio").active);
        CHECK(parseFact("12 other signal").active && parseFact("12 other signal").signalGenerator && parseFact("12 other signal").episode == 12);
        // the words (English in force): the radio and the signal-source variants, and each advice
        CHECK(firstLine(false) == "FoxSDR is losing part of the signal: this computer cannot keep up with the radio.");
        CHECK(firstLine(true) == "FoxSDR is losing part of the signal: this computer cannot keep up with the signal source.");
        // CHANGED 14 Dec 2026 (main session's decision, from the translation lane's reading of Microsoft's pages): the setting is "Energy saver" on newer Windows 11, so the text names both.
        // Was: "Battery saver is on. Plug in the power or turn it off."
        CHECK(adviceLine(Advice::BatterySaver, false) == "Battery saver (called Energy saver on newer Windows 11) is on. Plug in the power or turn it off.");
        CHECK(adviceLine(Advice::SlowClock, false) == "The processor is running slowed down. Plug in the power, or let it cool.");
        CHECK(adviceLine(Advice::Busy, false) == "Lower the sample rate or close other programs.");
        CHECK(adviceLine(Advice::Other, false) == "Close other programs, then restart the radio.");
        CHECK(adviceLine(Advice::Other, true) == "Close other programs, then restart the receiver.");
        CHECK(sentence(Advice::Busy, true) == firstLine(true) + " " + adviceLine(Advice::Busy, true));
        // no radio advice for the generator: "radio" is in no generator sentence
        for (const Advice a : {Advice::BatterySaver, Advice::SlowClock, Advice::Busy, Advice::Other}) { CHECK(sentence(a, true).find("radio") == std::string::npos); }
        CHECK(chipValue() == "LOSING SAMPLES");
    }
    {   // 10: the log lines fit the log's line with its stamp and the widest radio tag, and are not changed by the upload scrub (a cut or masked line loses its numbers)
        State s;
        Minute m = minute(1.0, 60000);
        m.clockPercent = 12; m.signalGenerator = true;
        s.onMinute(m);
        const std::string tag = " [radio 8]";
        const std::string raised = raisedLogText(s) + tag;
        const std::size_t kStamp = 18;
        CHECK(kStamp + raised.size() < static_cast<std::size_t>(cascade::core::DiagLog::kLineBytes - 1));
        CHECK(cascade::core::scrubUploadLine(raised) == raised);
        CHECK(raisedLogText(s).find("advice=clock") != std::string::npos && raisedLogText(s).find("source=signal") != std::string::npos && raisedLogText(s).find("busy_pct=100") != std::string::npos);
        for (const bool byChange : {true, false}) {
            const std::string cleared = std::string(clearedLogText(byChange)) + tag;
            CHECK(kStamp + cleared.size() < static_cast<std::size_t>(cascade::core::DiagLog::kLineBytes - 1));
            CHECK(cascade::core::scrubUploadLine(cleared) == cleared);
        }
        // fixed words and numbers: no device, path or user text can be in it by construction (the share is a number)
        CHECK(raisedLogText(s).find("share=100.00%") != std::string::npos);
    }
    {   // 11 (lane KM1, 0.99.121): the sentence the windows show for the first radio that is losing samples
        std::map<std::string, std::string> facts;
        const auto fact = [&](const std::string& key, std::string& out) {
            const auto it = facts.find(key);
            if (it == facts.end()) { return false; }
            out = it->second;
            return true;
        };
        CHECK(firstSentence(1, fact).empty());                                    // no fact at all: nothing to say
        facts["fact.radio.1.dropNote"] = "";
        CHECK(firstSentence(1, fact).empty());                                    // "" = no episode
        facts["fact.radio.1.dropNote"] = "3 busy radio";
        CHECK(firstSentence(1, fact) == sentence(Advice::Busy, false));           // one radio: the plain sentence
        facts["fact.radio.1.dropNote"] = "3 other signal";
        CHECK(firstSentence(1, fact) == sentence(Advice::Other, true));
        facts["fact.radio.1.dropNote"] = "";
        facts["fact.radio.2.dropNote"] = "1 saver radio";
        CHECK(firstSentence(1, fact).empty());                                    // radio 2 is not counted while one radio is open
        CHECK(firstSentence(2, fact) == "Radio 2: " + sentence(Advice::BatterySaver, false));   // with several radios the sentence names its radio
        facts["fact.radio.1.dropNote"] = "2 clock radio";
        CHECK(firstSentence(2, fact) == "Radio 1: " + sentence(Advice::SlowClock, false));      // the first radio that has one
        facts["fact.radio.1.dropNote"] = "garbage";
        CHECK(firstSentence(2, fact) == "Radio 2: " + sentence(Advice::BatterySaver, false));   // an unreadable fact says nothing
        facts["fact.radio.1.dropNote"] = "2 clock radio";
        CHECK(firstSentence(0, fact) == sentence(Advice::SlowClock, false));                    // a count of 0 is read as 1
    }
    return testSummary("test_drop_warning");
}
