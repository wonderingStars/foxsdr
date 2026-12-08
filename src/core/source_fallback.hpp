// source_fallback.hpp - what the receiver says, remembers and shows when a
// radio it recognised ends up replaced by the signal generator (0.99.36).
//
// THE REPORT. A beta tester with an RSP1A, and a second user with an RSPdx -
// two different radios, the second one reachable only through the SDRplay API
// - both wrote "the RSP is recognized initially, but the program then switches
// to an internal source". The owner: "the same bug recurring". Nothing here
// could reproduce it on hardware (there is no RSP on this desk); what the code
// and the stored field logs show is a set of paths that each end on the
// generator, several of them without a word on the screen, and one of them
// making the NEXT launch start on the generator too:
//
//   - The dead-service fault told the user "Reconnect it and pick the source
//     again" (and the driver's own sentence "then open the radio again"). Since
//     0.99.28 an SDRplay session that has been lost refuses every open until
//     FoxSDR restarts, so doing what the screen said closed the dead radio,
//     failed to open it, and left the receiver on the generator.
//   - That failed open then left nothing remembered: the exit save wrote
//     "siggen", so the next start - after the user HAD restarted the service
//     and FoxSDR - came up on the generator as well.
//   - A re-scan while an API radio was open dropped its row (see
//     source::withClaimedSdrPlayRows), so the combo's selection index pointed
//     at whatever row slid into its place.
//
// Each rule the Source section applies is here, pure, so tests/
// test_source_fallback.cpp can hold it to account without a window, a radio
// or an SDRplay install.
//
// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once

#include <string>
#include <vector>

#include "core/hpsdr_words.hpp"
#include "core/tune_control.hpp"

namespace cascade::gui {

// --- 1. the advice under "Device stopped" -----------------------------------
//
// The Source section prints the driver's own fault sentence and then, for
// every fault, "Reconnect it and pick the source again, or switch to the
// signal generator." That is right for an unplugged dongle and WRONG for a
// driver that has already said picking it again cannot work until FoxSDR is
// restarted - the SDRplay lost-session sentences all end that way - OR to
// restart the SDRplay API service, which a replug does not cure either (the
// stall sentence ends "... then restart the SDRplay API service and FoxSDR").
// False means the generic line must not be shown: the driver's sentence is the
// whole instruction. src/slint/signal_logic.cpp applies the same rule through
// this function.
inline bool reconnectAdviceApplies(const std::string& faultMessage) {
    return faultMessage.find("restart FoxSDR") == std::string::npos &&
           faultMessage.find("restart the SDRplay API service") == std::string::npos;
}

// --- 2. what a failed switch leaves the config naming ------------------------
//
// The receiver closes the radio it has BEFORE it opens another (the 0.62.0
// field-crash rule), so a failed open leaves the generator running. Before
// 0.99.36 nothing was remembered on that path, and the exit save wrote
// "siggen": one failed attempt - including re-opening an RSP whose service had
// died, as the screen told the user to - was enough for every later launch to
// start on the generator.
//
// `alreadyKept` is what the receiver already remembers (a startup restore that
// failed); `closed` is the radio it closed to make the attempt, built with
// rememberedSourceAfterFailedOpen from the LIVE values it was running with.
// The radio that last WORKED is what is remembered, never the one that just
// failed: a row that cannot open (the native row of an RSP the SDRplay
// service owns, for one) must not become the radio every later start tries.
inline RememberedSource rememberAfterFailedSwitch(const RememberedSource& alreadyKept,
                                                  const RememberedSource& closed) {
    if (alreadyKept.valid()) { return alreadyKept; }
    if (closed.valid()) { return closed; }
    return RememberedSource{};
}

// --- 3. the sentence on the screen ------------------------------------------
//
// Which radio, why, and where the receiver is now. `why` is the driver's own
// reason - which for every SDRplay failure also says what to do - verbatim
// apart from a trailing full stop. What is remembered for the next start is
// NOT repeated here: the Source section already says it, in its own
// translated note, whenever a radio is being remembered.
//
// THE TAIL IS HOW THE REST OF THE PROGRAM KNOWS A RADIO FAILED TO OPEN (hardware check 2026-11-17, docs/multi-radio-records/hw-findings.md item 4): the receiver runs
// on the signal generator in the radio's place and nothing else said so on the status bar. standInSentence() is true for exactly the sentences this function builds, and
// the engine's `source.standin` fact is that test applied to the receiver's error line while the generator is the live source.
inline constexpr const char kStandInTail[] = ". The receiver is running on the signal generator.";
// WHO THE SENTENCE NAMES (lane HL1). An HPSDR protocol 1 radio asked for by an address (or by none) has no name of its own: the list's type label ("HPSDR protocol 1:
// Hermes, Red Pitaya, ...") filled the status bar and read as the name of a radio that was running. A found radio keeps its name.
inline std::string notOpenedName(const std::string& kind, const std::string& label) {
    return kind == "hpsdr1" && label.find(" (at ") == std::string::npos ? std::string(cascade::core::hpsdrwords::kTheRadio) : label;
}
inline std::string radioNotOpenedSentence(const std::string& wanted, const std::string& why) {
    std::string reason = why;
    while (!reason.empty() && (reason.back() == '.' || reason.back() == ' ')) { reason.pop_back(); }
    std::string s = wanted + " did not open";
    if (!reason.empty()) { s += ": " + reason; }
    s += kStandInTail;
    return s;
}
// True when `sentence` says a radio did not open and the generator stands in (what radioNotOpenedSentence builds).
inline bool standInSentence(const std::string& sentence) {
    const std::string tail = kStandInTail;
    return sentence.size() > tail.size() && sentence.compare(sentence.size() - tail.size(), tail.size(), tail) == 0 && sentence.find(" did not open") != std::string::npos;
}
// The engine's `source.standin` fact: "1" when the generator is the live source and the error line is such a sentence.
inline bool generatorStandsIn(const std::string& sourceKind, const std::string& sourceError) {
    return sourceKind == "siggen" && standInSentence(sourceError);
}

// --- 3b. picking the row of a radio that has died ------------------------------
//
// Picking the row that is already selected was a no-op - right for a radio
// that is playing, and a dead end for one that has died: an unplugged RSP
// stays listed and ticked (the process still holds it), the screen says
// "Reconnect it and pick the source again", and picking it did nothing at all
// (the 0c59853 review). A pick of the selected row now goes through when the
// installed radio is dead or the receiver has latched its fault: the dead
// radio is closed and opened again, for every family, which is what the
// sentence on the screen promised.
inline bool pickOpensRow(int picked, int selected, bool installedRadioDead) {
    return picked != selected || installedRadioDead;
}

// --- 4. the combo selection across a re-scan ---------------------------------
//
// The Source combo is one list: the generator, the I/Q file, the sound card,
// the native rows, then the SoapySDR rows - and the selection is an INDEX
// into it. A re-scan that adds, drops or reorders any native row moves every
// row after it, and the index then names a different radio (the RSP's row
// gone and the Pluto's row slid into its place, or a B200's Soapy row shifted
// by one). So the selection is found again by what it IS.
//
// Each list is index-aligned with the combo; an entry is the row's family
// ("siggen", "file", "soundcard", a native driver key, "soapy") and its args.
// The first `fixedRows` rows (the generator, the file and the sound card -
// AppWindow::kNativeRowBase of them) never move, and are never searched for a
// radio's key. A row that is no longer listed answers -1, which the combo
// already reads as "the live source, by its own name".
//
// THE COUNT IS A PARAMETER, not a literal 2, because the sound card row
// proved the literal wrong the day it was merged in: with the keys one
// row short, every index past the file row named the row BEFORE it, so the
// sound card's selection fell off the end on every re-scan and a radio's
// could land on its neighbour.
struct SourceRowKey {
    std::string kind;
    std::string args;
    bool operator==(const SourceRowKey& o) const { return kind == o.kind && args == o.args; }
};

// --- 5. the lamp on the Source section ---------------------------------------
//
// A RADIO THE GENERATOR IS STANDING IN FOR lights the section's lamp (0.99.36):
// a saved radio or sound card is remembered for the config and not open, and
// the generator is what runs. NOT WHILE A SOUND CARD IS STILL OPENING: a
// restored card, a card handed back by the patch page and a card re-Opened
// with new settings all sit on the generator, remembered, for the second or
// so their open takes on its worker - an ordinary start, not a fault. The
// lamp lights if that open fails, when the remembered card really is not
// running. (An I/Q file is said in the section's own words, not the lamp.)
inline bool radioNotOpenLamp(const RememberedSource& keep, bool hasDevice,
                             const std::string& liveKind, bool soundCardOpenPending) {
    return keep.valid() && keep.kind != "file" && !hasDevice && liveKind == "siggen" &&
           !soundCardOpenPending;
}

// THE SAME RULE OVER WHAT THE WINDOW'S ENGINE API SESSION SAYS (window port group 11, API 0.3 8.10): the kept
// source's kind (fact.source.keep: "" none), a radio being open (FOXAPI_RX_DEVICE_OPEN), the generator being the
// source in use (DEVICES entry 0 is ACTIVE) and a sound card being opened (FOXAPI_SRC_CARD_OPENING).
inline bool radioNotOpenLampFromSession(const std::string& keepKind, bool hasDevice, bool generatorInUse,
                                        bool soundCardOpenPending) {
    return !keepKind.empty() && keepKind != "file" && !hasDevice && generatorInUse && !soundCardOpenPending;
}

inline int refindSourceRow(const std::vector<SourceRowKey>& before, int sel,
                           const std::vector<SourceRowKey>& after, int fixedRows) {
    if (sel >= 0 && sel < fixedRows) { return sel; }
    if (sel < 0 || sel >= static_cast<int>(before.size())) { return -1; }
    const SourceRowKey& was = before[static_cast<std::size_t>(sel)];
    for (std::size_t i = static_cast<std::size_t>(fixedRows); i < after.size(); ++i) {
        if (after[i] == was) { return static_cast<int>(i); }
    }
    return -1;
}

}  // namespace cascade::gui
