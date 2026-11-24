// test_recording_end.cpp - "A RECORDING ENDED WITHOUT YOUR PRESSING STOP": the pure part (core/recording_end.hpp, 0.99.114, design NL-10): the causes, the ledger, the fact and the words.
//
//   1  THE LEDGER numbers each ending from 1; the SAME ending said twice in a second is one event; another cause, kind, radio or a later second is a new one.
//   2  THE FACT round-trips every cause, kind and radio, and a malformed one is "nothing".
//   3  WHO IS TOLD: the causes the person did not choose get a notice; a source they picked and a radio they removed do not.
//   4  THE WORDS: one sentence per cause, exact; each says what ended it, that the file up to then is kept and where the Recorder section is; the patch sentence says an audio take goes on;
//      the 4 GB sentence offers the cure; a radio other than the first is named; none holds a file name or a folder.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <string>

#include "core/recording_end.hpp"
#include "test_check.hpp"

using namespace cascade::core::recend;

namespace {
const char* const kTail = " What was recorded up to then is kept. The Recorder section shows where.";
}

int main() {
    {   // 1: the ledger
        Ledger l;
        CHECK(l.seq() == 0 && l.last().seq == 0 && factValue(l.last()).empty());
        const Event a = l.note(Cause::RateChanged, kIq, 1, false, 10.0);
        CHECK(a.seq == 1 && a.cause == Cause::RateChanged && a.kinds == kIq && a.radio == 1);
        // the same ending, said again within a second: the same event, no new number
        CHECK(l.note(Cause::RateChanged, kIq, 1, false, 10.5).seq == 1 && l.seq() == 1);
        // after the second has passed: a new ending
        CHECK(l.note(Cause::RateChanged, kIq, 1, false, 12.0).seq == 2);
        // another cause, another kind, another radio: new events
        CHECK(l.note(Cause::RadioFault, kIq, 1, false, 12.1).seq == 3);
        CHECK(l.note(Cause::RadioFault, kIq | kAudio, 1, false, 12.2).seq == 4);
        CHECK(l.note(Cause::RadioFault, kIq | kAudio, 2, false, 12.3).seq == 5);
        // nothing to say: nothing recorded
        CHECK(l.note(Cause::None, kIq, 1, false, 20.0).seq == 5 && l.seq() == 5);
        CHECK(l.note(Cause::RadioFault, 0, 1, false, 20.0).seq == 5 && l.seq() == 5);
        // the radio is at least 1 and the kinds only the two bits
        const Event b = l.note(Cause::SizeLimit, 0xFFu, 0, false, 30.0);
        CHECK(b.radio == 1 && b.kinds == (kIq | kAudio));
        // a clock that went backwards is not "within a second"
        Ledger m;
        m.note(Cause::PatchTook, kIq, 1, false, 100.0);
        CHECK(m.note(Cause::PatchTook, kIq, 1, false, 50.0).seq == 2);
    }
    {   // 2: the fact
        for (int c = 1; c < static_cast<int>(Cause::kCount); ++c) {
            for (const unsigned kinds : {kIq, kAudio, kIq | kAudio}) {
                for (const bool goesOn : {false, true}) {
                    Event e;
                    e.seq = 41 + static_cast<unsigned>(c);
                    e.cause = static_cast<Cause>(c);
                    e.kinds = kinds;
                    e.radio = 8;
                    e.audioGoesOn = goesOn;
                    const Parsed p = parseFact(factValue(e));
                    CHECK(p.ok && p.event.seq == e.seq && p.event.cause == e.cause && p.event.kinds == kinds && p.event.radio == 8u && p.event.audioGoesOn == goesOn);
                }
            }
        }
        Event e;
        e.seq = 3; e.cause = Cause::PatchTook; e.kinds = kIq; e.radio = 1; e.audioGoesOn = true;
        CHECK(factValue(e) == "3 patch iq 1 a");
        e.cause = Cause::DiskRefused; e.kinds = kIq | kAudio; e.audioGoesOn = false;
        CHECK(factValue(e) == "3 disk iqaudio 1 -");
        for (const char* bad : {"", "x", "1 patch iq 1", "1 patch iq 1 a b", "0 patch iq 1 -", "1 nothing iq 1 -", "1 none iq 1 -", "1 patch cd 1 -", "1 patch iq 0 -", "1 patch iq x -",
                                "a 1 patch iq 1 -", "1 patch iq 1 z", "1  patch iq 1 -", "-1 patch iq 1 -", "1 patch iq 1234 -"}) {
            CHECK(!parseFact(bad).ok);
        }
        CHECK(causeFromWord("rate") == Cause::RateChanged && causeFromWord("remote") == Cause::RemoteStop && causeFromWord("") == Cause::None && causeFromWord("Rate") == Cause::None);
    }
    {   // 3: who is told
        CHECK(tellsTheUser(Cause::PatchTook) && tellsTheUser(Cause::RateChanged) && tellsTheUser(Cause::RadioFault) && tellsTheUser(Cause::DiskRefused));
        CHECK(tellsTheUser(Cause::SizeLimit) && tellsTheUser(Cause::PluginEnded) && tellsTheUser(Cause::RemoteStop));
        CHECK(!tellsTheUser(Cause::SourceChanged) && !tellsTheUser(Cause::RadioRemoved) && !tellsTheUser(Cause::None));
    }
    {   // 4: the words, cause by cause
        Event e;
        e.seq = 1; e.radio = 1; e.kinds = kIq;
        e.cause = Cause::PatchTook;
        CHECK(sentence(e) == std::string("The patch took over the radio, so the I/Q recording ended.") + kTail);
        e.audioGoesOn = true;   // an audio take was running: it goes on, and now records the receiver's own output
        CHECK(sentence(e) == std::string("The patch took over the radio, so the I/Q recording ended.") + kTail + " The audio recording is still running, but it now records the receiver's own output, not the patch radio.");
        e.audioGoesOn = false;
        e.cause = Cause::RateChanged;
        CHECK(sentence(e) == std::string("The sample rate changed, so the I/Q recording ended.") + kTail);
        e.cause = Cause::RadioFault;
        CHECK(sentence(e) == std::string("The radio stopped, so the I/Q recording ended.") + kTail);
        e.kinds = kAudio;
        CHECK(sentence(e) == std::string("The radio stopped, so the audio recording ended.") + kTail);
        e.kinds = kIq | kAudio;
        CHECK(sentence(e) == std::string("The radio stopped, so the I/Q and audio recordings ended.") + kTail);
        e.cause = Cause::PluginEnded;
        e.kinds = kAudio;
        CHECK(sentence(e) == std::string("The plugin that started the recording stopped, so the audio recording ended.") + kTail);
        e.cause = Cause::RemoteStop;
        e.kinds = kIq;
        CHECK(sentence(e) == std::string("Another program or the web page stopped the recording, so the I/Q recording ended.") + kTail);
        e.cause = Cause::SizeLimit;
        CHECK(sentence(e) == std::string("The recording reached the 4 GB limit of a WAV file and ended. Choose RF64 as the I/Q take file, or set a file size limit, to go on into a new file.") + kTail);
        e.cause = Cause::DiskRefused;
        CHECK(sentence(e) == std::string("The disk would not take the file, so nothing more is being kept. Free some space, then stop and start the recording.") + kTail);
        e.cause = Cause::SourceChanged;
        CHECK(sentence(e) == std::string("The source changed, so the I/Q recording ended.") + kTail);
        e.cause = Cause::RadioRemoved;
        CHECK(sentence(e) == std::string("The radio was closed, so its recording ended.") + kTail);
        e.cause = Cause::None;
        CHECK(sentence(e).empty() && noticeText(e).empty());
        // the add-on is the patch's alone
        e.cause = Cause::RadioFault; e.audioGoesOn = true;
        CHECK(sentence(e).find("still running") == std::string::npos);
        // every sentence of every cause says what it must: what ended it (a verb of ending or the disk's "nothing more is being kept"), that it is kept, and where the Recorder section is
        for (int c = 1; c < static_cast<int>(Cause::kCount); ++c) {
            Event x;
            x.seq = 1; x.radio = 1; x.kinds = kIq | kAudio; x.cause = static_cast<Cause>(c);
            const std::string s = sentence(x);
            CHECK(!s.empty());
            CHECK(s.find("ended") != std::string::npos || s.find("nothing more is being kept") != std::string::npos);
            CHECK(s.find("is kept") != std::string::npos && s.find("The Recorder section shows where.") != std::string::npos);
            // no file name, no folder, no path: a sentence is the same words for everyone
            CHECK(s.find('/') == std::string::npos || s.find("I/Q") != std::string::npos);
            CHECK(s.find('\\') == std::string::npos && s.find(".wav") == std::string::npos && s.find(".sigmf") == std::string::npos && s.find(':') == std::string::npos);
        }
        // a radio other than the first is named; the first is not
        e.cause = Cause::RateChanged; e.kinds = kIq; e.audioGoesOn = false; e.radio = 1;
        CHECK(noticeText(e) == sentence(e));
        e.radio = 4;
        CHECK(noticeText(e) == "Radio 4: " + sentence(e));
    }
    return testSummary("test_recording_end");
}
