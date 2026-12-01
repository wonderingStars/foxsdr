// test_radio_refusal_popup.cpp - A REFUSED RADIO CHOICE SAYS WHY (0.99.113): the data a refusal carries, the popup's words and the state machine both windows drive
// (core/radio_refusal_popup.hpp). No window, no engine: the engine half is tests/test_engine_api_source_refusal.cpp; the classic window's wiring is
// tests/test_refusal_popup_app.cpp; the new window's Source error line is src/slint/tests/test_slint_host_signal.cpp.
//
//   B  THE DATA: a patch-part refusal is recognised from applied[0]/applied[1] and the status, never from words; a receiver-held refusal, a transmitter-held one, an
//      answer that is not BUSY, an answer of another op, and a BUSY that was not a refusal are NOT patch-part refusals.
//   C  THE POPUP: raised once for the answer to a ticket THIS window noted, when that answer is a patch-part refusal - and for nothing else: not for a receiver-held refusal,
//      not for another kind of refusal, not for an answer to a ticket never noted (another session's command, a script, a remote client). "Open the Patch page" opens the
//      page and closes it; "Close" closes it and opens nothing; neither does anything else (the hooks are the whole of what a key can reach). A second refused click shows
//      it again; a gate that says no keeps it away.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include <cstdio>
#include <cstring>
#include <string>

#include "test_check.hpp"
#include "core/radio_refusal_popup.hpp"
#include "foxsdr_api.h"

#define CHECK_EQ(a, b) CHECK((a) == (b))

namespace rf = cascade::core::refusal;

namespace {

FoxCommandResult answer(std::uint32_t op, std::int32_t status, std::uint64_t ticket, int holderKind, int number) {
    FoxCommandResult r{};
    r.structSize = sizeof(r);
    r.op = op;
    r.status = status;
    r.ticket = ticket;
    r.flags = status == FOXAPI_OK ? 0u : FOXAPI_RESULT_REFUSED;
    r.applied[0] = holderKind;
    r.applied[1] = number;
    std::snprintf(r.message, sizeof(r.message), "%s", status == FOXAPI_OK ? "" : "in use by something");
    return r;
}

struct Hooked {
    int shows = 0, hides = 0, patchPages = 0;
    bool gate = true;
    rf::Popup last;
    rf::RefusalPopup popup{rf::RefusalPopup::Hooks{[this] { return gate; }, [this](const rf::Popup& p) { ++shows; last = p; }, [this] { ++hides; }, [this] { ++patchPages; }, [](int part) { return part == 1 ? std::string("Aerial B200") : std::string(); }}};
};

void testThePopupWords() {
    const rf::Popup p = rf::popupFor("B200 (serial ending 4ZDB)", "Aerial B200");
    CHECK_EQ(p.title, std::string("Radio in use"));
    CHECK_EQ(p.text, std::string("B200 (serial ending 4ZDB) is set as the radio of the part \"Aerial B200\" on the Patch page. Change or remove that part, or start the patch to use the radio there."));
    CHECK_EQ(p.goLabel, std::string("Open the Patch page"));
    CHECK_EQ(p.stayLabel, std::string("Close"));
    // no screen label: the Source line's own whole sentence (never a fragment glued on), no number anywhere
    CHECK_EQ(rf::popupFor("", "Aerial B200").text, std::string("This radio is set as the radio of the part \"Aerial B200\" on the Patch page. Change or remove that part, or start the patch to use the radio there."));
    // a part with its caption cleared still shows its kind; two parts with the same caption are named alike (the page shows nothing else to tell them apart)
    CHECK(rf::popupFor("", "  ").text.find("the part \"Radio\" on the Patch page") != std::string::npos);
    CHECK_EQ(rf::popupFor("x", "Radio").text, rf::popupFor("x", "Radio").text);
    CHECK(rf::popupFor("", "Radio 4").text.find("Radio part") == std::string::npos);
}

void testTheData() {
    int part = -1;
    CHECK(rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 4), part) && part == 4);
    CHECK(rf::isPatchPartRefusal(answer(FOXAPI_OP_RADIO_ADD, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 2), part) && part == 2);
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderReceiver, 2), part));
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderTransmitter, 0), part));
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_NOT_FOUND, 1, rf::kHolderPatchPart, 4), part));
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_OK, 1, rf::kHolderPatchPart, 4), part));
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SET_GAIN, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 4), part));
    FoxCommandResult notRefused = answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 4);
    notRefused.flags = 0;
    CHECK(!rf::isPatchPartRefusal(notRefused, part));
    // never from words: a message that names a patch radio but carries no data is not a patch-part refusal
    FoxCommandResult words = answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderNone, 0);
    std::snprintf(words.message, sizeof(words.message), "%s", "in use by patch radio 3");
    CHECK(!rf::isPatchPartRefusal(words, part));
}

void testThePopup() {
    {   // appears for the patch-part refusal of this window's own click, once
        Hooked h;
        h.popup.noteSubmitted(7, "B200 EDR04ZDB2");
        CHECK(h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 7, rf::kHolderPatchPart, 1)));
        CHECK(h.popup.open() && h.popup.part() == 1 && h.shows == 1);
        CHECK(h.last.text.find("B200 EDR04ZDB2") == 0 && h.last.text.find("the part \"Aerial B200\"") != std::string::npos);
        // the same answer is not shown again (its ticket was spent)
        CHECK(!h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 7, rf::kHolderPatchPart, 1)));
        CHECK_EQ(h.shows, 1);
        // a second click that is refused again may show it again
        h.popup.dismiss();
        h.popup.noteSubmitted(8, "B200 EDR04ZDB2");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 8, rf::kHolderPatchPart, 1));
        CHECK_EQ(h.shows, 2);
        CHECK_EQ(h.popup.shown(), 2);
    }
    {   // not for a receiver-held refusal, the transmitter, another refusal, an accepted choice
        Hooked h;
        h.popup.noteSubmitted(1, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderReceiver, 2));
        h.popup.noteSubmitted(2, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 2, rf::kHolderTransmitter, 0));
        h.popup.noteSubmitted(3, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_NOT_FOUND, 3, rf::kHolderNone, 0));
        h.popup.noteSubmitted(4, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_OK, 4, rf::kHolderNone, 0));
        CHECK(!h.popup.open() && h.shows == 0 && h.popup.shown() == 0);
    }
    {   // not for an answer to a different session's (or a script's) command: its ticket was never noted here
        Hooked h;
        h.popup.noteSubmitted(5, "x");
        CHECK(!h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 99, rf::kHolderPatchPart, 1)));
        CHECK(!h.popup.open() && h.shows == 0);
        h.popup.noteSubmitted(0, "x");   // a submit that was not taken (ticket 0) notes nothing
        CHECK(!h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 0, rf::kHolderPatchPart, 1)));
        CHECK(h.shows == 0);
    }
    {   // "Open the Patch page": the page opens, the popup closes; nothing else
        Hooked h;
        h.popup.noteSubmitted(1, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 1));
        h.popup.goToPatchPage();
        CHECK(!h.popup.open() && h.patchPages == 1 && h.hides == 1);
        h.popup.goToPatchPage();   // closed already: a second press does nothing
        CHECK(h.patchPages == 1 && h.hides == 1);
    }
    {   // "Close": closes, opens nothing
        Hooked h;
        h.popup.noteSubmitted(1, "x");
        h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 1));
        h.popup.dismiss();
        CHECK(!h.popup.open() && h.patchPages == 0 && h.hides == 1);
    }
    {   // the gate: a window that may not show it never does
        Hooked h;
        h.gate = false;
        h.popup.noteSubmitted(1, "x");
        CHECK(h.popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 1)));
        CHECK(!h.popup.open() && h.shows == 0);
    }
    {   // a refused add (Radio 2-8) for a patch part's device raises it the same way
        Hooked h;
        h.popup.noteSubmitted(3, "RTL-SDR");
        h.popup.onAnswer(answer(FOXAPI_OP_RADIO_ADD, FOXAPI_BUSY, 3, rf::kHolderPatchPart, 2));
        CHECK(h.popup.open() && h.popup.part() == 2);
    }
}

// D  THE RUNNING-PATCH QUESTION (lane E38): the engine answers kHolderPatchRunning when the patch is RUNNING and the window shows a running patch wherever the person is. The window ASKS, in
//    one sentence with two keys: "Stop the patch" is the window's own STOP and nothing else; "Keep it running" only puts the sheet away. Never raised for a window with no STOP of its own,
//    never for the stopped-patch refusal's popup, and the two never mix.
void testTheRunningPatchQuestion() {
    int part = -1;
    CHECK(rf::isPatchRunningRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchRunning, 4), part) && part == 4);
    CHECK(!rf::isPatchPartRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchRunning, 4), part));   // the old popup's test does not take it
    CHECK(!rf::isPatchRunningRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchPart, 4), part));
    CHECK(!rf::isPatchRunningRefusal(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_OK, 1, rf::kHolderPatchRunning, 4), part));
    const rf::Popup p = rf::popupForRunning("B200", "Aerial");
    CHECK_EQ(p.text, std::string("The running patch is using B200 (the part \"Aerial\"). Stop the patch to use it here?"));
    CHECK_EQ(p.goLabel, std::string("Stop the patch"));
    CHECK_EQ(p.stayLabel, std::string("Keep it running"));
    CHECK_EQ(rf::popupForRunning("", "Aerial").text, std::string("The running patch is using this radio (the part \"Aerial\"). Stop the patch to use it here?"));
    CHECK_EQ(rf::sourceSentence(rf::kHolderPatchRunning, 3, "Aerial"), std::string("This radio is in use by the part \"Aerial\" of the running patch. Stop the patch to use it here."));
    int shows = 0, stops = 0, pages = 0, hides = 0;
    rf::Popup last;
    rf::RefusalPopup popup(rf::RefusalPopup::Hooks{[] { return true; }, [&](const rf::Popup& q) { ++shows; last = q; }, [&] { ++hides; }, [&] { ++pages; }, [](int) { return std::string("Aerial"); },
                                                   [&] { ++stops; }});
    popup.noteSubmitted(1, "B200");
    CHECK(popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchRunning, 4)));
    CHECK(popup.open() && shows == 1 && last.goLabel == "Stop the patch");
    popup.goToPatchPage();   // the first key
    CHECK(stops == 1 && pages == 0 && hides == 1 && !popup.open());   // STOP, and not the Patch page
    popup.noteSubmitted(2, "B200");
    popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 2, rf::kHolderPatchRunning, 4));
    popup.dismiss();   // the second key
    CHECK(stops == 1 && hides == 2 && !popup.open());   // nothing stopped
    // the old popup still opens the page and never stops anything
    popup.noteSubmitted(3, "B200");
    popup.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 3, rf::kHolderPatchPart, 4));
    popup.goToPatchPage();
    CHECK(stops == 1 && pages == 1);
    // a window with no STOP of its own is never asked
    int shows2 = 0;
    rf::RefusalPopup bare(rf::RefusalPopup::Hooks{[] { return true; }, [&](const rf::Popup&) { ++shows2; }, nullptr, nullptr, nullptr});
    bare.noteSubmitted(1, "x");
    CHECK(bare.onAnswer(answer(FOXAPI_OP_SELECT_SOURCE, FOXAPI_BUSY, 1, rf::kHolderPatchRunning, 4)));
    CHECK(!bare.open() && shows2 == 0);
}

}  // namespace

int main() {
    std::printf("test_radio_refusal\n");
    testThePopupWords();
    testTheData();
    testThePopup();
    testTheRunningPatchQuestion();
    return testSummary("test_radio_refusal_popup");
}
